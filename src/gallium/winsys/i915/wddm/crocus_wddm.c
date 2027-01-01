// SPDX-License-Identifier: MIT
// Crocus is written for the i915 kernel driver of Linux. This file answers those calls with the
// Windows driver, so crocus and its buffer cache stay almost as they are.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <windows.h>
#include "drm-uapi/i915_drm.h"
#include "crocus/crocus_resource.h"
#include "crocus/crocus_screen.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include "pipe/p_screen.h"
#include "crocus_wddm.h"
#include "driver.h"
#include "settings.h"

enum { DEVICES = 64, FIRST_FD = 0x46520000, BATCH_END = 0x05000000 };

struct bo {
   i915_handle handle; // Zero until somebody maps or draws with it. Command buffers never are.
   uint64_t size;
   uint8_t *map; // Locked from the first use of the CPU to the end
   uint32_t tiling, swizzle, stride;
   uint32_t made; // The stride that Windows knows
   bool made_tiled; // Windows knows that there are X tiles, see i915_wddm_show
   bool shown;      // It has to know
   LONG used; // Number of the last submission with it
   bool taken, imported;
};

struct sync {
   LONG id; // Submission, zero before that
   unsigned mark;
   bool taken;
};

struct context { unsigned generation; bool taken; };

struct table {
   void *items;
   unsigned count, next; // Entry 0 is not used.
};

struct wddm {
   struct i915_transport io;
   SRWLOCK gate; // Tables
   CRITICAL_SECTION queue; // Submission and its arrays
   struct table bos, syncs, contexts;
   volatile LONG submitted, completed, errors;
   unsigned generation;
   bool unsettled; // There is memory from before a reset
   uint32_t words[I915_MAX_STATE_WORDS];
   struct i915_reloc relocs[I915_MAX_STATE_RELOCS];
   i915_handle handles[I915_MAX_STATE_BUFFERS];
   uint8_t written[I915_MAX_STATE_BUFFERS];
};

static struct wddm *devices[DEVICES];

static struct wddm *from(int fd)
{
   const unsigned i = (unsigned)fd - FIRST_FD;
   return i < DEVICES ? devices[i] : NULL;
}

#define BO(w, n) ((n) && (n) < (w)->bos.count && ((struct bo *)(w)->bos.items)[n].taken \
                  ? &((struct bo *)(w)->bos.items)[n] : NULL)
#define SYNC(w, n) ((n) && (n) < (w)->syncs.count && ((struct sync *)(w)->syncs.items)[n].taken \
                    ? &((struct sync *)(w)->syncs.items)[n] : NULL)
#define CONTEXT(w, n) ((n) && (n) < (w)->contexts.count && \
                       ((struct context *)(w)->contexts.items)[n].taken \
                       ? &((struct context *)(w)->contexts.items)[n] : NULL)

// Finds a free entry and clears it. The caller marks it as taken.
static unsigned grab(struct table *t, unsigned size, unsigned taken)
{
   for (;;) {
      for (unsigned i = 1; i < t->count; i++) {
         const unsigned n = (t->next + i) % t->count;
         uint8_t *item = (uint8_t *)t->items + (size_t)n * size;
         if (!n || *(bool *)(item + taken)) continue;
         memset(item, 0, size);
         t->next = n;
         return n;
      }
      const unsigned count = t->count ? t->count * 2 : 256;
      void *items = realloc(t->items, (size_t)count * size);
      if (!items) return 0;
      memset((uint8_t *)items + (size_t)t->count * size, 0, (size_t)(count - t->count) * size);
      t->next = t->count ? t->count - 1 : 0;
      t->items = items;
      t->count = count;
   }
}
#define GRAB(t, type) grab(t, sizeof(type), offsetof(type, taken))

static int fail(int code) { errno = code; return -1; }

static void completed(struct wddm *w, LONG id)
{
   LONG old = w->completed;
   while (id - old > 0) {
      const LONG seen = InterlockedCompareExchange(&w->completed, id, old);
      if (seen == old) break;
      old = seen;
   }
}

// After a reset of the GPU the buffers have other, empty memory. What the CPU wrote is still in the
// old one, as long as it is locked. Needs the gate exclusively.
static void refresh(struct wddm *w)
{
   if (!w->io.resets || w->generation == *w->io.resets) return;
   w->generation = *w->io.resets;
   w->unsettled = w->io.settle != NULL;
   for (unsigned i = 1; i < w->bos.count; i++) {
      struct bo *bo = BO(w, i);
      if (!bo || !bo->map) continue;
      uint8_t *map = w->io.lock(w->io.device, bo->handle, I915_LOCK_KEEP);
      if (!map) continue;
      if (map != bo->map) memcpy(map, bo->map, bo->size); // The old one stays, see settle
      bo->map = map;
   }
}

static bool stale(const struct wddm *w) { return w->io.resets && w->generation != *w->io.resets; }

static bool back(struct wddm *w, struct bo *bo)
{
   if (!bo->handle) {
      bo->made = bo->stride ? bo->stride : 4096;
      bo->made_tiled = bo->shown && bo->tiling == I915_TILING_X && w->io.alloc_tiled;
      bo->handle = (bo->made_tiled ? w->io.alloc_tiled : w->io.alloc)(w->io.device, (unsigned)bo->size, bo->made);
   }
   return bo->handle != 0;
}

static int create(struct wddm *w, struct drm_i915_gem_create *a)
{
   if (!a->size || a->size > w->io.aperture_mb * (1024ull * 1024ull) / 2) return fail(ENOMEM);
   AcquireSRWLockExclusive(&w->gate);
   a->handle = GRAB(&w->bos, struct bo);
   struct bo *bo = a->handle ? &((struct bo *)w->bos.items)[a->handle] : NULL;
   if (bo) *bo = (struct bo){.size = a->size, .taken = true};
   ReleaseSRWLockExclusive(&w->gate);
   return bo ? 0 : fail(ENOMEM);
}

unsigned crocus_wddm_import(int fd, i915_handle handle, uint64_t bytes, unsigned tile_stride)
{
   struct wddm *w = from(fd);
   if (!w || !handle || !bytes) return 0;
   AcquireSRWLockExclusive(&w->gate);
   for (unsigned i = 1; i < w->bos.count; i++) {
      const struct bo *bo = BO(w, i);
      if (!bo || !bo->imported || bo->handle != handle) continue;
      ReleaseSRWLockExclusive(&w->gate);
      return i;
   }
   const unsigned n = GRAB(&w->bos, struct bo);
   if (n) {
      struct bo *bo = &((struct bo *)w->bos.items)[n];
      *bo = (struct bo){.handle = handle, .size = bytes, .taken = true, .imported = true};
      if (tile_stride) {
         bo->tiling = I915_TILING_X;
         bo->swizzle = w->io.swizzle[0];
         bo->stride = tile_stride;
      }
   }
   ReleaseSRWLockExclusive(&w->gate);
   return n;
}

void crocus_wddm_forget(int fd, i915_handle handle)
{
   struct wddm *w = from(fd);
   if (!w) return;
   AcquireSRWLockExclusive(&w->gate);
   for (unsigned i = 1; i < w->bos.count; i++) {
      struct bo *bo = BO(w, i);
      if (bo && bo->imported && bo->handle == handle) bo->taken = false;
   }
   ReleaseSRWLockExclusive(&w->gate);
}

bool crocus_wddm_surface(int fd, struct pipe_resource *resource, struct fri915_surface *out)
{
   struct wddm *w = from(fd);
   const struct crocus_resource *res = (struct crocus_resource *)resource;
   if (!w || !res->bo) return false;
   AcquireSRWLockExclusive(&w->gate);
   struct bo *bo = BO(w, res->bo->gem_handle);
   out->handle = bo && back(w, bo) ? bo->handle : 0;
   ReleaseSRWLockExclusive(&w->gate);
   out->stride = res->surf.row_pitch_B;
   out->x_tiles = res->surf.tiling == ISL_TILING_X;
   out->linear = res->surf.tiling == ISL_TILING_LINEAR;
   return out->handle != 0;
}

static int destroy(struct wddm *w, unsigned handle)
{
   AcquireSRWLockExclusive(&w->gate);
   struct bo *bo = BO(w, handle);
   struct bo old = {0};
   if (bo) { old = *bo; bo->taken = false; }
   ReleaseSRWLockExclusive(&w->gate);
   if (!bo) return fail(ENOENT);
   if (old.map) w->io.unlock(w->io.device, old.handle);
   if (old.handle) w->io.release(w->io.device, old.handle);
   return 0;
}

// The pointer stays valid until the buffer goes away, or until the GPU is reset.
static int map(struct wddm *w, struct drm_i915_gem_mmap *a)
{
   uint8_t *ptr = NULL;
   AcquireSRWLockShared(&w->gate);
   struct bo *bo = BO(w, a->handle);
   if (bo && !stale(w)) ptr = bo->map;
   ReleaseSRWLockShared(&w->gate);
   if (!ptr) {
      AcquireSRWLockExclusive(&w->gate);
      refresh(w);
      bo = BO(w, a->handle);
      if (bo && !bo->map && back(w, bo)) bo->map = w->io.lock(w->io.device, bo->handle, I915_LOCK_KEEP);
      if (bo) ptr = bo->map;
      ReleaseSRWLockExclusive(&w->gate);
   }
   a->addr_ptr = (uintptr_t)ptr;
   return ptr ? 0 : fail(ENOMEM);
}

static bool look(struct wddm *w, unsigned handle, struct bo *out)
{
   AcquireSRWLockShared(&w->gate);
   const struct bo *bo = BO(w, handle);
   if (bo) *out = *bo;
   ReleaseSRWLockShared(&w->gate);
   return bo != NULL;
}

// A buffer gets its number just before Windows gets the stream. Until then it looks idle there.
static void handed_over(struct wddm *w, const struct bo *bo)
{
   if (bo->used - w->submitted <= 0) return;
   EnterCriticalSection(&w->queue);
   LeaveCriticalSection(&w->queue);
}

static bool idle(struct wddm *w, const struct bo *bo)
{
   if (!bo->handle) return true;
   if (!bo->imported && bo->used - w->completed <= 0) return true;
   handed_over(w, bo);
   if (!w->io.idle(w->io.device, bo->handle)) return false;
   if (!bo->imported) completed(w, bo->used); // The GPU takes one after another.
   return true;
}

static int busy(struct wddm *w, struct drm_i915_gem_busy *a)
{
   struct bo bo;
   if (!look(w, a->handle, &bo)) return fail(ENOENT);
   a->busy = !idle(w, &bo);
   return 0;
}

static int wait_bo(struct wddm *w, struct drm_i915_gem_wait *a)
{
   struct bo bo;
   if (!look(w, a->bo_handle, &bo)) return fail(ENOENT);
   if (idle(w, &bo)) return 0;
   if (a->timeout_ns >= 0) {
      const ULONGLONG end = GetTickCount64() + a->timeout_ns / 1000000;
      while (!idle(w, &bo)) {
         if (GetTickCount64() >= end) return fail(ETIME);
         Sleep(1);
      }
      return 0;
   }
   // The kernel waits when a buffer is locked. Not to read, because then it only waits for streams
   // that write to the buffer, and the last one may have read it.
   if (w->io.lock(w->io.device, bo.handle, I915_LOCK_WRITE)) w->io.unlock(w->io.device, bo.handle);
   else InterlockedIncrement(&w->errors);
   if (!bo.imported) completed(w, bo.used);
   return 0;
}

// For a buffer that Windows describes wrongly. Needs the gate exclusively.
static void discard(struct wddm *w, struct bo *bo)
{
   if (bo->map) w->io.unlock(w->io.device, bo->handle);
   if (bo->handle) w->io.release(w->io.device, bo->handle);
   bo->handle = 0;
   bo->map = NULL;
}

static int set_tiling(struct wddm *w, struct drm_i915_gem_set_tiling *a)
{
   int result = 0;
   AcquireSRWLockExclusive(&w->gate);
   struct bo *bo = BO(w, a->handle);
   if (!bo) result = fail(ENOENT);
   else {
      bo->tiling = a->tiling_mode;
      bo->shown = false; // The buffer may have been a picture for a window before.
      // Windows only learns the stride of a linear picture when its memory is made. Crocus sets it
      // before it uses the buffer, so there is nothing in the old memory that anybody wants.
      if (bo->handle && a->tiling_mode == I915_TILING_NONE && a->stride &&
          (a->stride != bo->made || bo->made_tiled)) discard(w, bo);
      bo->stride = a->stride;
      bo->swizzle = a->tiling_mode == I915_TILING_X ? w->io.swizzle[0] :
                    a->tiling_mode == I915_TILING_Y ? w->io.swizzle[1] : I915_BIT_6_SWIZZLE_NONE;
      a->swizzle_mode = bo->swizzle;
      a->stride = bo->stride;
   }
   ReleaseSRWLockExclusive(&w->gate);
   return result;
}

void i915_wddm_show(int fd, unsigned handle)
{
   struct wddm *w = from(fd);
   if (!w) return;
   AcquireSRWLockExclusive(&w->gate);
   struct bo *bo = BO(w, handle);
   if (bo) {
      bo->shown = true;
      if (!bo->made_tiled || bo->made != bo->stride) discard(w, bo);
   }
   ReleaseSRWLockExclusive(&w->gate);
}

static int get_tiling(struct wddm *w, struct drm_i915_gem_get_tiling *a)
{
   struct bo bo;
   if (!look(w, a->handle, &bo)) return fail(ENOENT);
   a->tiling_mode = bo.tiling;
   a->swizzle_mode = a->phys_swizzle_mode = bo.swizzle;
   return 0;
}

static int open_import(struct wddm *w, struct drm_gem_open *a)
{
   struct bo bo;
   if (!look(w, a->name, &bo) || !bo.imported) return fail(ENOENT);
   a->handle = a->name;
   a->size = bo.size;
   return 0;
}

static int get_param(struct wddm *w, struct drm_i915_getparam *a)
{
   switch (a->param) {
   case I915_PARAM_CHIPSET_ID: *a->value = w->io.pci_id; return 0;
   case I915_PARAM_REVISION: *a->value = 0; return 0;
   case I915_PARAM_MMAP_GTT_VERSION: *a->value = 1; return 0;
   default: return fail(EINVAL);
   }
}

static int get_context_param(struct wddm *w, struct drm_i915_gem_context_param *a)
{
   if (a->param != I915_CONTEXT_PARAM_GTT_SIZE) return fail(EINVAL);
   a->value = w->io.aperture_mb * (1024ull * 1024ull);
   return 0;
}

static int new_context(struct wddm *w, struct drm_i915_gem_context_create *a)
{
   AcquireSRWLockExclusive(&w->gate);
   a->ctx_id = GRAB(&w->contexts, struct context);
   if (a->ctx_id)
      ((struct context *)w->contexts.items)[a->ctx_id] =
         (struct context){.generation = w->io.resets ? *w->io.resets : 0, .taken = true};
   ReleaseSRWLockExclusive(&w->gate);
   return a->ctx_id ? 0 : fail(ENOMEM);
}

// Contexts keep pointers into buffers until they notice the reset and are replaced. After the last
// one the old memory can go. Needs the gate exclusively.
static void settle(struct wddm *w)
{
   if (!w->unsettled || stale(w)) return;
   for (unsigned i = 1; i < w->contexts.count; i++) {
      const struct context *c = CONTEXT(w, i);
      if (c && c->generation != w->generation) return;
   }
   w->unsettled = false;
   w->io.settle(w->io.device);
}

static int end_context(struct wddm *w, unsigned id)
{
   AcquireSRWLockExclusive(&w->gate);
   struct context *c = CONTEXT(w, id);
   if (c) c->taken = false;
   settle(w);
   ReleaseSRWLockExclusive(&w->gate);
   return c ? 0 : fail(ENOENT);
}

static bool lost(struct wddm *w, unsigned id)
{
   AcquireSRWLockShared(&w->gate);
   const struct context *c = CONTEXT(w, id);
   const bool result = c && w->io.resets && c->generation != *w->io.resets;
   ReleaseSRWLockShared(&w->gate);
   return result;
}

static int reset_stats(struct wddm *w, struct drm_i915_reset_stats *a)
{
   a->batch_active = 0;
   a->batch_pending = lost(w, a->ctx_id);
   return 0;
}

static int new_sync(struct wddm *w, struct drm_syncobj_create *a)
{
   AcquireSRWLockExclusive(&w->gate);
   a->handle = GRAB(&w->syncs, struct sync);
   if (a->handle)
      ((struct sync *)w->syncs.items)[a->handle] =
         (struct sync){.id = a->flags & DRM_SYNCOBJ_CREATE_SIGNALED ? w->completed : 0, .taken = true};
   ReleaseSRWLockExclusive(&w->gate);
   return a->handle ? 0 : fail(ENOMEM);
}

static int end_sync(struct wddm *w, unsigned handle)
{
   AcquireSRWLockExclusive(&w->gate);
   struct sync *s = SYNC(w, handle);
   if (s) s->taken = false;
   ReleaseSRWLockExclusive(&w->gate);
   return s ? 0 : fail(ENOENT);
}

static int64_t now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1000000000ll + t.tv_nsec;
}

static int wait_sync(struct wddm *w, unsigned handle, int64_t end, unsigned flags)
{
   for (;;) {
      struct sync s = {0};
      AcquireSRWLockShared(&w->gate);
      const struct sync *found = SYNC(w, handle);
      if (found) s = *found;
      ReleaseSRWLockShared(&w->gate);
      if (!s.taken) return fail(ENOENT);
      const int64_t left = end - now();
      const DWORD ms = left <= 0 ? 0 : left >= 5000000000ll ? 5000 : (DWORD)((left + 999999) / 1000000);
      if (!s.id) { // Another thread has yet to submit it.
         if (!(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) return fail(EINVAL);
         if (!ms) return fail(ETIME);
         Sleep(1);
         continue;
      }
      if (s.id - w->completed <= 0) return 0;
      if (!s.mark && w->io.mark) {
         // Marks are few, so only those that somebody asks for get one. It may be a bit late.
         EnterCriticalSection(&w->queue);
         const LONG latest = w->submitted;
         s.mark = w->io.mark(w->io.device);
         LeaveCriticalSection(&w->queue);
         if (s.mark) {
            AcquireSRWLockExclusive(&w->gate);
            struct sync *own = SYNC(w, handle);
            if (own && own->id == s.id) {
               own->mark = s.mark;
               own->id = s.id = latest;
            }
            ReleaseSRWLockExclusive(&w->gate);
         }
      }
      if (s.mark) {
         if (w->io.reached(w->io.device, s.mark, ms)) {
            completed(w, s.id);
            return 0;
         }
         if (ms < 5000) return fail(ETIME);
      }
      // Without a mark, or if it takes suspiciously long, wait for the whole queue. This returns
      // even if the device is lost, when nothing would signal the mark.
      const LONG latest = w->submitted;
      if (!w->io.wait(w->io.device)) InterlockedIncrement(&w->errors);
      completed(w, latest);
      return 0;
   }
}

static int wait_syncs(struct wddm *w, struct drm_syncobj_wait *a)
{
   const uint32_t *handles = (const uint32_t *)(uintptr_t)a->handles;
   for (unsigned i = 0; i < a->count_handles; i++)
      if (wait_sync(w, handles[i], a->timeout_nsec, a->flags)) return -1;
   return 0;
}

static int by_word(const void *a, const void *b)
{
   const struct i915_reloc *x = a, *y = b;
   return x->word < y->word ? -1 : x->word > y->word;
}

struct build {
   struct wddm *w;
   const struct drm_i915_gem_exec_object2 *objects;
   int16_t *slots; // One per object, -1 without
   unsigned state, state_bytes; // Object with the tables
   unsigned relocs, buffers;
};

// Turns the relocations of one part into those of the kernel. Needs the gate exclusively.
static const char *
translate(struct build *b, const struct drm_i915_gem_exec_object2 *part, unsigned base, unsigned count)
{
   struct wddm *w = b->w;
   const struct drm_i915_gem_relocation_entry *r =
      (const struct drm_i915_gem_relocation_entry *)(uintptr_t)part->relocs_ptr;
   const unsigned first = b->relocs;
   bool sorted = true;
   for (unsigned i = 0; i < part->relocation_count; i++, r++) {
      if (r->offset & 3 || r->offset / 4 >= count) continue; // In a part that was not used after all
      if (b->relocs == I915_MAX_STATE_RELOCS) return "too many addresses";
      struct i915_reloc *out = &w->relocs[b->relocs++];
      const struct drm_i915_gem_exec_object2 *object = &b->objects[r->target_handle];
      out->word = base + (unsigned)r->offset / 4;
      out->offset = r->delta;
      out->write = r->write_domain != 0;
      if (r->target_handle == b->state) {
         out->buffer = I915_BUFFER_STATE;
         if (out->offset >= b->state_bytes) return "an address outside the tables";
      } else {
         struct bo *bo = BO(w, object->handle);
         if (!bo || !r->target_handle || !back(w, bo)) return "a missing buffer";
         if (b->slots[r->target_handle] < 0) {
            if (b->buffers == I915_MAX_STATE_BUFFERS - 1) return "too many buffers";
            w->handles[b->buffers] = bo->handle;
            w->written[b->buffers] = 0;
            b->slots[r->target_handle] = b->buffers++;
         }
         out->buffer = b->slots[r->target_handle];
         w->written[out->buffer] |= out->write != 0;
         // Programs may name vertices past the end of a buffer. Those should not cost the batch.
         if (out->offset >= bo->size) out->offset &= 0xfff;
      }
      w->words[out->word] = 0;
      if (b->relocs - first > 1 && out->word <= out[-1].word) sorted = false;
   }
   if (!sorted) {
      qsort(&w->relocs[first], b->relocs - first, sizeof(w->relocs[0]), by_word);
      for (unsigned i = first + 1; i < b->relocs; i++)
         if (w->relocs[i].word == w->relocs[i - 1].word) return "two addresses in one place";
   }
   return NULL;
}

// Crocus never leaves its tables empty, so that no address in them is zero. Returns whether anything is in them.
static bool has_tables(const struct drm_i915_gem_exec_object2 *objects, unsigned state)
{
   if (objects[state].rsvd1 > 1) return true;
   const struct drm_i915_gem_relocation_entry *r =
      (const struct drm_i915_gem_relocation_entry *)(uintptr_t)objects[0].relocs_ptr;
   for (unsigned i = 0; i < objects[0].relocation_count; i++)
      if (r[i].target_handle == state) return true;
   return false;
}

// Crocus passes its own copies of the commands and the tables, see submit_batch.
static int execute(struct wddm *w, struct drm_i915_gem_execbuffer2 *a)
{
   const struct drm_i915_gem_exec_object2 *objects =
      (const struct drm_i915_gem_exec_object2 *)(uintptr_t)a->buffers_ptr;
   const unsigned nr = a->buffer_count;
   const uint32_t *commands = (const uint32_t *)(uintptr_t)objects[0].rsvd2;
   unsigned count = (unsigned)objects[0].rsvd1 / 4, state_words = 0;
   const char *problem = NULL;
   struct build b = {.w = w, .objects = objects, .slots = malloc(nr * sizeof(int16_t))};
   if (!b.slots) return fail(ENOMEM);
   memset(b.slots, 0xff, nr * sizeof(int16_t));
   for (unsigned i = 1; i < nr && !b.state; i++)
      if (objects[i].rsvd2) b.state = i;
   // Without tables, the kernel can recognize a stream that only copies a picture, see IGFX_EXEC_PICTURE.
   // Such a stream has to be shorter.
   if (b.state && count <= I915_MAX_WORDS && objects[0].relocation_count <= I915_MAX_RELOCS &&
       !has_tables(objects, b.state)) b.state = 0;
   if (count && commands[count - 1] == BATCH_END) count--; // The kernel adds its own.
   if (count && commands[0] == BATCH_END) count = 0;

   EnterCriticalSection(&w->queue);
   if (count) {
      if (b.state) {
         state_words = ((unsigned)objects[b.state].rsvd1 + 3) / 4;
         b.state_bytes = state_words * 4;
      }
      if (count > I915_MAX_STATE_PART || state_words > I915_MAX_STATE_PART) problem = "too large";
      else {
         memcpy(w->words, commands, count * 4);
         if (state_words)
            memcpy(w->words + count, (const void *)(uintptr_t)objects[b.state].rsvd2, state_words * 4);
         AcquireSRWLockExclusive(&w->gate);
         refresh(w);
         problem = translate(&b, &objects[0], 0, count);
         if (!problem && b.state) problem = translate(&b, &objects[b.state], count, state_words);
         const LONG id = w->submitted + 1;
         for (unsigned i = 1; i < nr && !problem; i++)
            if (b.slots[i] >= 0) BO(w, objects[i].handle)->used = id;
         ReleaseSRWLockExclusive(&w->gate);
         if (!problem && !w->io.submit_state(w->io.device, w->words, count, state_words, w->relocs,
                                             b.relocs, w->handles, w->written, b.buffers))
            problem = "refused";
      }
      // A refused stream loses its drawing but does no other harm.
      if (problem && lost(w, (unsigned)a->rsvd1)) problem = NULL; // With the rest, by a reset
      if (problem && InterlockedIncrement(&w->errors) <= 8)
         fprintf(stderr, "crocus: lost a batch of %u + %u words, %u buffers: %s\n", count, state_words,
                 b.buffers, problem);
      InterlockedIncrement(&w->submitted);
   }
   const LONG id = w->submitted;
   if (a->flags & I915_EXEC_FENCE_ARRAY) {
      const struct drm_i915_gem_exec_fence *f =
         (const struct drm_i915_gem_exec_fence *)(uintptr_t)a->cliprects_ptr;
      // The GPU takes one stream after another, so there is nothing to wait for.
      AcquireSRWLockExclusive(&w->gate);
      for (unsigned i = 0; i < a->num_cliprects; i++) {
         struct sync *s = f[i].flags & I915_EXEC_FENCE_SIGNAL ? SYNC(w, f[i].handle) : NULL;
         if (s) { s->id = id; s->mark = 0; }
      }
      ReleaseSRWLockExclusive(&w->gate);
   }
   LeaveCriticalSection(&w->queue);
   free(b.slots);
   return lost(w, (unsigned)a->rsvd1) ? fail(EIO) : 0; // Crocus then starts over with its state.
}

int i915_wddm_ioctl(int fd, unsigned long request, void *arg)
{
   struct wddm *w = from(fd);
   if (!w) return fail(EBADF);
   switch (request) {
   case DRM_IOCTL_I915_GEM_CREATE: return create(w, arg);
   case DRM_IOCTL_GEM_CLOSE: return destroy(w, ((struct drm_gem_close *)arg)->handle);
   case DRM_IOCTL_GEM_OPEN: return open_import(w, arg);
   case DRM_IOCTL_I915_GEM_MMAP: return map(w, arg);
   case DRM_IOCTL_I915_GEM_BUSY: return busy(w, arg);
   case DRM_IOCTL_I915_GEM_WAIT: return wait_bo(w, arg);
   case DRM_IOCTL_I915_GEM_MADVISE: ((struct drm_i915_gem_madvise *)arg)->retained = 1; return 0;
   case DRM_IOCTL_I915_GEM_SET_DOMAIN: return 0;
   case DRM_IOCTL_I915_GEM_SET_TILING: return set_tiling(w, arg);
   case DRM_IOCTL_I915_GEM_GET_TILING: return get_tiling(w, arg);
   case DRM_IOCTL_I915_GEM_EXECBUFFER2: return execute(w, arg);
   case DRM_IOCTL_I915_GETPARAM: return get_param(w, arg);
   case DRM_IOCTL_I915_GEM_CONTEXT_CREATE: return new_context(w, arg);
   case DRM_IOCTL_I915_GEM_CONTEXT_DESTROY:
      return end_context(w, ((struct drm_i915_gem_context_destroy *)arg)->ctx_id);
   case DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM: return 0;
   case DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM: return get_context_param(w, arg);
   case DRM_IOCTL_I915_GET_RESET_STATS: return reset_stats(w, arg);
   case DRM_IOCTL_SYNCOBJ_CREATE: return new_sync(w, arg);
   case DRM_IOCTL_SYNCOBJ_DESTROY: return end_sync(w, ((struct drm_syncobj_destroy *)arg)->handle);
   case DRM_IOCTL_SYNCOBJ_WAIT: return wait_syncs(w, arg);
   case DRM_IOCTL_I915_GEM_GET_APERTURE: {
      // Crocus fills three quarters of it with a batch. Windows needs room to move things.
      struct drm_i915_gem_get_aperture *a = arg;
      a->aper_size = a->aper_available_size = w->io.aperture_mb * (1024ull * 1024ull) / 3 * 2;
      return 0;
   }
   default: return fail(ENODEV);
   }
}

int i915_wddm_swizzle(int fd)
{
   const struct wddm *w = from(fd);
   if (!w) return -1;
   const unsigned x = w->io.swizzle[0], y = w->io.swizzle[1];
   if (x == I915_BIT_6_SWIZZLE_NONE && y == I915_BIT_6_SWIZZLE_NONE) return 0;
   return x == I915_BIT_6_SWIZZLE_9_10 && y == I915_BIT_6_SWIZZLE_9 ? 1 : -1;
}

void i915_wddm_close(int fd)
{
   struct wddm *w = from(fd);
   if (!w) return;
   devices[(unsigned)fd - FIRST_FD] = NULL;
   for (unsigned i = 1; i < w->bos.count; i++) {
      struct bo *bo = BO(w, i);
      if (!bo) continue;
      if (bo->map) w->io.unlock(w->io.device, bo->handle);
      if (bo->handle) w->io.release(w->io.device, bo->handle);
   }
   w->io.close(w->io.device);
   DeleteCriticalSection(&w->queue);
   free(w->bos.items);
   free(w->syncs.items);
   free(w->contexts.items);
   free(w);
}

const struct i915_transport *crocus_wddm_transport(int fd)
{
   const struct wddm *w = from(fd);
   return w ? &w->io : NULL;
}

int crocus_wddm_ok(int fd)
{
   const struct wddm *w = from(fd);
   return w && !w->errors;
}

struct pipe_screen *crocus_wddm_create(const struct i915_transport *io)
{
   static const driOptionDescription options[] = {
#include "crocus/driinfo_crocus.h"
   };
   struct wddm *w = calloc(1, sizeof(*w));
   int fd = 0;
   if (!w) { io->close(io->device); return NULL; }
   w->io = *io;
   w->generation = io->resets ? *io->resets : 0;
   InitializeSRWLock(&w->gate);
   InitializeCriticalSection(&w->queue);
   for (unsigned i = 0; i < DEVICES && !fd; i++)
      if (!InterlockedCompareExchangePointer((void *volatile *)&devices[i], w, NULL)) fd = FIRST_FD + i;
   if (!fd) {
      io->close(io->device);
      DeleteCriticalSection(&w->queue);
      free(w);
      return NULL;
   }
   driOptionCache info = {0}, values = {0};
   driParseOptionInfo(&info, options, ARRAY_SIZE(options));
   const struct pipe_screen_config config = {.options = &values, .options_info = &info};
   struct pipe_screen *screen = crocus_screen_create(fd, &config);
   driDestroyOptionCache(&values);
   driDestroyOptionInfo(&info);
   if (!screen) i915_wddm_close(fd);
   else {
      ((struct crocus_screen *)screen)->anisotropy = fri915_3d_settings().anisotropy;
      ((struct crocus_screen *)screen)->tiled_windows = io->alloc_tiled != NULL;
   }
   return screen;
}
