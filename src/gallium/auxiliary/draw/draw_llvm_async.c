/* SPDX-License-Identifier: MIT
 *
 * Compiles vertex shaders on other threads. LLVM needs 50 ms and more for one
 * on older processors, and a program asks for it in the middle of a frame. The
 * middle end runs the shader with the interpreter until the code is ready.
 *
 * The threads end when nothing is left to compile, so a program that is idle
 * or unloads the driver has none of them. All contexts share them.
 */
#include "draw_context.h"
#include "draw_llvm.h"
#include "draw_private.h"
#include "draw_vs.h"
#include "tgsi/tgsi_parse.h"
#include "util/u_cpu_detect.h"
#include "util/u_debug.h"
#include "util/u_memory.h"

#if DETECT_OS_WINDOWS

#include <windows.h>

#define MAX_THREADS 2

struct draw_llvm_job {
   struct list_head list;
   struct draw_llvm *llvm;
   struct llvm_vertex_shader *owner; /* NULL when it was deleted */

   /* The thread works on copies. The program may delete or replace the rest. */
   struct llvm_vertex_shader shader;
   struct draw_context *draw;
   unsigned num_inputs;
   unsigned thread;

   enum { WAITING, RUNNING, DONE } state;
   unsigned vertices; /* Interpreted so far. The most expensive one goes first. */
   struct draw_llvm_variant *variant;

   /* variable-sized, must be last */
   struct draw_llvm_variant_key key;
};

/* Never freed, so a thread can still leave when all contexts are gone. */
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE finished = CONDITION_VARIABLE_INIT;
static struct list_head jobs = {&jobs, &jobs};
static struct { HANDLE handle; bool active; } threads[MAX_THREADS];


static void
compile(struct draw_context *draw, struct draw_llvm_job *job)
{
   const struct draw_vertex_shader *vs = &job->shader.base;

   /* What draw_bind_vertex_shader() does, for the parts the compiler reads */
   draw->vs.vertex_shader = &job->shader.base;
   draw->vs.num_vs_outputs = vs->info.num_outputs;
   draw->vs.position_output = vs->position_output;
   draw->vs.edgeflag_output = vs->edgeflag_output;
   draw->vs.clipvertex_output = vs->clipvertex_output;
   draw->vs.ccdistance_output[0] = vs->ccdistance_output[0];
   draw->vs.ccdistance_output[1] = vs->ccdistance_output[1];
   draw->disk_cache_cookie = job->draw->disk_cache_cookie;
   draw->disk_cache_find_shader = job->draw->disk_cache_find_shader;
   draw->disk_cache_insert_shader = job->draw->disk_cache_insert_shader;
   job->variant = draw_llvm_create_variant(draw->llvm, job->num_inputs, &job->key);
}


static void
free_job(struct draw_llvm_job *job)
{
   list_del(&job->list);
   if (job->owner)
      job->owner->pending_jobs--;
   if (job->variant)
      draw_llvm_free_variant(job->variant);
   FREE((void *)job->shader.base.state.tokens);
   FREE(job);
}


static struct draw_llvm_job *
next_job(void)
{
   struct draw_llvm_job *best = NULL;
   list_for_each_entry(struct draw_llvm_job, job, &jobs, list) {
      if (job->state == WAITING && (!best || job->vertices > best->vertices))
         best = job;
   }
   return best;
}


static DWORD WINAPI
thread_main(void *arg)
{
   const unsigned self = (uintptr_t)arg;
   HMODULE module;

   /* LLVM contexts are for one thread at a time, so this one has its own. */
   struct draw_context *draw = CALLOC_STRUCT(draw_context);
   if (draw)
      draw->llvm = draw_llvm_create(draw, NULL);

   AcquireSRWLockExclusive(&lock);
   struct draw_llvm_job *job;
   while ((job = next_job())) {
      job->state = RUNNING;
      job->thread = self;
      ReleaseSRWLockExclusive(&lock);
      if (draw && draw->llvm)
         compile(draw, job);
      AcquireSRWLockExclusive(&lock);
      p_atomic_set(&job->state, DONE);
      if (!job->owner)
         free_job(job);
      WakeAllConditionVariable(&finished);
   }
   threads[self].active = false;
   ReleaseSRWLockExclusive(&lock);

   if (draw && draw->llvm)
      draw_llvm_destroy(draw->llvm);
   FREE(draw);

   /* start_thread() took this reference */
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                      GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                      (LPCWSTR)&lock, &module);
   FreeLibraryAndExitThread(module, 0);
}


/* Starts another thread if there is room. False if none runs at all. */
static bool
start_thread(void)
{
   const unsigned limit = CLAMP(util_get_cpu_caps()->nr_cpus - 1, 1, MAX_THREADS);
   bool running = false;
   HMODULE module;

   for (unsigned i = 0; i < limit; i++)
      running |= threads[i].active;
   for (unsigned i = 0; i < limit; i++) {
      if (threads[i].active)
         continue;
      if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&lock, &module))
         break;
      HANDLE handle = CreateThread(NULL, 2 << 20, thread_main, (void *)(uintptr_t)i,
                                   STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
      if (!handle) {
         FreeLibrary(module);
         break;
      }
      if (threads[i].handle)
         CloseHandle(threads[i].handle);
      threads[i].handle = handle;
      threads[i].active = true;
      return true;
   }
   return running;
}


/* Waits for a running job. Called with the lock. Windows ends all other threads
 * before a program's DLLs clean up, so the thread may be gone. */
static void
wait_for(struct draw_llvm_job *job)
{
   while (job->state == RUNNING) {
      if (!SleepConditionVariableSRW(&finished, &lock, 50, 0) && job->state == RUNNING &&
          WaitForSingleObject(threads[job->thread].handle, 0) == WAIT_OBJECT_0)
         break;
   }
}


/**
 * Asks for a variant of the bound vertex shader.
 * \return  it if it is ready or stored. Otherwise NULL, and *out is the job to
 *          ask again with draw_llvm_async_finish(), or NULL without threads.
 */
struct draw_llvm_variant *
draw_llvm_async_variant(struct draw_llvm *llvm, unsigned num_inputs,
                        const struct draw_llvm_variant_key *key,
                        struct draw_llvm_job **out)
{
   struct llvm_vertex_shader *shader = llvm_vertex_shader(llvm->draw->vs.vertex_shader);
   struct draw_llvm_job *job;

   *out = NULL;
   if (shader->pending_jobs) {
      AcquireSRWLockExclusive(&lock);
      list_for_each_entry(struct draw_llvm_job, j, &jobs, list) {
         if (j->owner == shader && j->num_inputs == num_inputs &&
             !memcmp(&j->key, key, shader->variant_key_size)) {
            *out = j;
            break;
         }
      }
      ReleaseSRWLockExclusive(&lock);
      if (*out)
         return draw_llvm_async_finish(out, false);
   }

   struct draw_llvm_variant *variant = draw_llvm_load_variant(llvm, num_inputs, key, true);
   if (variant)
      return variant;

   job = CALLOC(1, sizeof(*job) + shader->variant_key_size - sizeof(job->key));
   if (!job)
      return NULL;
   job->llvm = llvm;
   job->draw = llvm->draw;
   job->owner = shader;
   job->num_inputs = num_inputs;
   job->shader = *shader;
   job->shader.base.state.tokens = tgsi_dup_tokens(shader->base.state.tokens);
   memcpy(&job->key, key, shader->variant_key_size);
   if (!job->shader.base.state.tokens) {
      FREE(job);
      return NULL;
   }

   AcquireSRWLockExclusive(&lock);
   shader->pending_jobs++;
   list_addtail(&job->list, &jobs);
   if (start_thread())
      *out = job;
   else
      free_job(job);
   ReleaseSRWLockExclusive(&lock);
   return NULL;
}


/**
 * Takes the variant of a job, which must belong to the bound vertex shader.
 * \return  NULL if it is not ready. *job is then NULL if it never will be. With
 *          "now" that includes a job that has not started.
 */
struct draw_llvm_variant *
draw_llvm_async_finish(struct draw_llvm_job **out, bool now)
{
   struct draw_llvm_job *job = *out;
   struct draw_llvm_variant *variant;

   if (!now && p_atomic_read(&job->state) != DONE)
      return NULL;

   AcquireSRWLockExclusive(&lock);
   wait_for(job);
   variant = job->variant;
   if (variant) {
      variant->llvm = job->llvm;
      variant->shader = job->owner;
      job->variant = NULL;
   }
   free_job(job);
   ReleaseSRWLockExclusive(&lock);
   *out = NULL;
   return variant;
}


/** Notes that the interpreter had to work because this job is not done. */
void
draw_llvm_async_count(struct draw_llvm_job *job, unsigned vertices)
{
   job->vertices += vertices;
}


/** The shader is about to be deleted. */
void
draw_llvm_async_forget(struct llvm_vertex_shader *shader)
{
   if (!shader->pending_jobs)
      return;
   AcquireSRWLockExclusive(&lock);
   list_for_each_entry_safe(struct draw_llvm_job, job, &jobs, list) {
      if (job->owner != shader)
         continue;
      if (job->state == RUNNING) {
         job->owner = NULL; /* The thread frees it */
         shader->pending_jobs--;
      } else {
         free_job(job);
      }
   }
   ReleaseSRWLockExclusive(&lock);
}


/** The context is about to be destroyed. */
void
draw_llvm_async_stop(struct draw_llvm *llvm)
{
   bool again;
   AcquireSRWLockExclusive(&lock);
   do {
      again = false;
      list_for_each_entry_safe(struct draw_llvm_job, job, &jobs, list) {
         if (job->llvm != llvm)
            continue;
         if (job->state != RUNNING) {
            free_job(job);
            continue;
         }
         if (WaitForSingleObject(threads[job->thread].handle, 0) == WAIT_OBJECT_0) {
            list_del(&job->list); /* The process is ending */
         } else {
            SleepConditionVariableSRW(&finished, &lock, 50, 0);
         }
         again = true; /* The list may have changed */
         break;
      }
   } while (again);
   ReleaseSRWLockExclusive(&lock);
}

#else

struct draw_llvm_variant *
draw_llvm_async_variant(struct draw_llvm *llvm, unsigned num_inputs,
                        const struct draw_llvm_variant_key *key,
                        struct draw_llvm_job **out)
{
   *out = NULL;
   return NULL;
}

struct draw_llvm_variant *
draw_llvm_async_finish(struct draw_llvm_job **out, bool now)
{
   *out = NULL;
   return NULL;
}

void
draw_llvm_async_count(struct draw_llvm_job *job, unsigned vertices)
{
}

void
draw_llvm_async_forget(struct llvm_vertex_shader *shader)
{
}

void
draw_llvm_async_stop(struct draw_llvm *llvm)
{
}

#endif
