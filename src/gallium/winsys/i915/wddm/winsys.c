// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include "frontend/winsys_handle.h"
#include "i915/i915_winsys.h"
#include "shaders.h"
#include "transport.h"

// Buffers for vertices and texture updates are replaced all the time, so idle ones are kept.
enum { CACHE = 32, CACHE_BYTES = 48 << 20 };

struct wddm {
   struct i915_winsys base;
   struct i915_transport io;
   CRITICAL_SECTION guard; // Cache only
   struct i915_winsys_buffer *cache[CACHE];
   unsigned cached; // Bytes
   volatile LONG errors, submitted, completed;
};

struct i915_winsys_buffer {
   volatile LONG refs;
   i915_handle handle;
   unsigned size;
   bool vertex;
};

struct batch {
   struct i915_winsys_batchbuffer base;
   uint32_t words[I915_MAX_WORDS];
   struct i915_reloc relocs[I915_MAX_RELOCS];
   struct i915_winsys_buffer *bos[I915_MAX_BUFFERS];
   uint8_t written[I915_MAX_BUFFERS];
   unsigned nr_bos, start_bos;
   uint64_t bytes, start_bytes; // Total size of the referenced buffers
   bool broken;
};

struct pipe_fence_handle { volatile LONG refs; LONG id; unsigned mark; };

static struct wddm *wddm(struct i915_winsys *ws) { return (struct wddm *)ws; }

static struct i915_winsys_buffer *
new_buffer(struct wddm *w, unsigned size, unsigned stride, bool vertex)
{
   if (!size || size > w->io.aperture_mb * (1024u * 1024u) / 2) return NULL;
   struct i915_winsys_buffer *bo = calloc(1, sizeof(*bo));
   if (!bo) return NULL;
   bo->handle = w->io.alloc(w->io.device, size, stride);
   if (!bo->handle) { free(bo); return NULL; }
   bo->refs = 1;
   bo->size = size;
   bo->vertex = vertex;
   return bo;
}

static struct i915_winsys_buffer *
create(struct i915_winsys *ws, unsigned size, enum i915_winsys_buffer_type type)
{
   struct wddm *w = wddm(ws);
   struct i915_winsys_buffer *bo = NULL;
   if (type == I915_NEW_VERTEX) {
      EnterCriticalSection(&w->guard);
      for (unsigned i = 0; i < CACHE && w->cache[i]; i++) {
         struct i915_winsys_buffer *old = w->cache[i]; // Oldest first
         if (old->size < size || old->size / 2 > size) continue;
         // The rest were retired later, so they are no more likely to be idle.
         if (!w->io.idle(w->io.device, old->handle)) break;
         memmove(&w->cache[i], &w->cache[i + 1], (CACHE - 1 - i) * sizeof(old));
         w->cache[CACHE - 1] = NULL;
         w->cached -= old->size;
         bo = old;
         bo->refs = 1;
         break;
      }
      LeaveCriticalSection(&w->guard);
   }
   return bo ? bo : new_buffer(w, size, 4096, type == I915_NEW_VERTEX);
}

static struct i915_winsys_buffer *
surface(struct i915_winsys *ws, unsigned *stride, unsigned height,
        enum i915_winsys_buffer_tile *tile, enum i915_winsys_buffer_type type)
{
   if (!*stride || *stride > UINT32_MAX - 63 || !height) return NULL;
   if (*tile != I915_TILE_NONE && ws->unfenced_tiles && *stride <= 8192 && height <= 8192) {
      // A page is 512 bytes by 8 rows, or 128 bytes by 32 rows on the G33 class. The 3D
      // engine hangs if the pitch is not a power of two.
      const unsigned width = *tile == I915_TILE_Y ? 128 : 512;
      unsigned pitch = width;
      while (pitch < *stride) pitch *= 2;
      *stride = pitch;
      height = (height + 4096 / width - 1) & ~(4096 / width - 1);
      return new_buffer(wddm(ws), height * *stride, *stride, false);
   }
   *tile = I915_TILE_NONE;
   *stride = (*stride + 63) & ~63u;
   // Rows 2048 bytes apart fight for the same cache lines when they are drawn to, see IgfxPitch.
   // The CPU fills the dynamic ones, and GPU-Z does that without a look at the pitch.
   if (type != I915_NEW_DYNAMIC && *stride < 8192 && !(*stride & 2047)) *stride += 64;
   if (height > UINT32_MAX / *stride) return NULL;
   return new_buffer(wddm(ws), height * *stride, *stride, false);
}

static void destroy_buffer(struct wddm *w, struct i915_winsys_buffer *bo)
{
   w->io.release(w->io.device, bo->handle);
   free(bo);
}

static void release(struct i915_winsys *ws, struct i915_winsys_buffer *bo)
{
   struct wddm *w = wddm(ws);
   if (!bo || InterlockedDecrement(&bo->refs)) return;
   if (!bo->vertex || bo->size > CACHE_BYTES / 2) {
      destroy_buffer(w, bo);
      return;
   }
   EnterCriticalSection(&w->guard);
   while (w->cache[CACHE - 1] || (w->cache[0] && w->cached + bo->size > CACHE_BYTES)) {
      struct i915_winsys_buffer *oldest = w->cache[0];
      memmove(w->cache, w->cache + 1, (CACHE - 1) * sizeof(bo));
      w->cache[CACHE - 1] = NULL;
      w->cached -= oldest->size;
      destroy_buffer(w, oldest);
   }
   unsigned i = 0;
   while (w->cache[i]) i++;
   w->cache[i] = bo;
   w->cached += bo->size;
   LeaveCriticalSection(&w->guard);
}

static void share(struct i915_winsys *ws, struct i915_winsys_buffer *bo) { InterlockedIncrement(&bo->refs); }

static void *map(struct i915_winsys *ws, struct i915_winsys_buffer *bo, bool write)
{
   struct wddm *w = wddm(ws);
   return bo ? w->io.lock(w->io.device, bo->handle, write ? I915_LOCK_WRITE : I915_LOCK_READ) : NULL;
}

static void unmap(struct i915_winsys *ws, struct i915_winsys_buffer *bo)
{
   struct wddm *w = wddm(ws);
   if (!w->io.unlock(w->io.device, bo->handle)) InterlockedIncrement(&w->errors);
}

static int write_bo(struct i915_winsys *ws, struct i915_winsys_buffer *bo,
                    size_t off, size_t len, const void *data)
{
   if (off > bo->size || len > bo->size - off) return -1;
   uint8_t *ptr = map(ws, bo, true);
   if (!ptr) return -1;
   memcpy(ptr + off, data, len);
   unmap(ws, bo);
   return 0;
}

static struct i915_winsys_batchbuffer *new_batch(struct i915_winsys *ws)
{
   struct batch *b = calloc(1, sizeof(*b));
   if (!b) return NULL;
   b->base.iws = ws;
   b->base.map = b->base.ptr = b->base.ptr_start = (uint8_t *)b->words;
   b->base.size = sizeof(b->words);
   return &b->base;
}

static int find(const struct batch *b, const struct i915_winsys_buffer *bo)
{
   for (unsigned i = b->nr_bos; i--;) // Recent buffers repeat the most
      if (b->bos[i] == bo) return i;
   return -1;
}

// False asks the driver to flush and try again with an empty batch.
static bool validate(struct i915_winsys_batchbuffer *bb,
                     struct i915_winsys_buffer **bos, int n)
{
   // Blits check after adding up to two relocations of their own.
   enum { SPARE = 8 };
   struct batch *b = (struct batch *)bb;
   uint64_t bytes = b->bytes;
   if (!bb->relocs) return true;
   if (bb->relocs + n + SPARE > I915_MAX_RELOCS || b->nr_bos + n + SPARE > I915_MAX_BUFFERS)
      return false;
   for (int i = 0; i < n; i++)
      if (bos[i] && find(b, bos[i]) < 0) bytes += bos[i]->size;
   return bytes <= wddm(bb->iws)->io.aperture_mb * (1024ull * 1024ull) / 2;
}

static int reloc(struct i915_winsys_batchbuffer *bb, struct i915_winsys_buffer *bo,
                 enum i915_winsys_buffer_usage usage, unsigned off, bool fenced)
{
   struct batch *b = (struct batch *)bb;
   const bool write = usage == I915_USAGE_RENDER || usage == I915_USAGE_2D_TARGET;
   int slot = bo ? find(b, bo) : -1;
   if (!bo || bb->relocs == I915_MAX_RELOCS || (slot < 0 && b->nr_bos == I915_MAX_BUFFERS) ||
       (size_t)(bb->ptr - bb->map) > bb->size - 4) {
      b->broken = true;
      return -1;
   }
   if (slot < 0) {
      slot = b->nr_bos++;
      InterlockedIncrement(&bo->refs);
      b->bos[slot] = bo;
      b->written[slot] = false;
      b->bytes += bo->size;
   }
   b->written[slot] |= write;
   // Nothing has a fence, so a fenced relocation needs nothing more.
   b->relocs[bb->relocs++] = (struct i915_reloc){(bb->ptr - bb->map) / 4, slot, off, write};
   memset(bb->ptr, 0, 4);
   bb->ptr += 4;
   return 0;
}

static bool uses(struct i915_winsys_batchbuffer *bb, struct i915_winsys_buffer *bo)
{ return find((struct batch *)bb, bo) >= 0; }

static void start(struct i915_winsys_batchbuffer *bb)
{
   struct batch *b = (struct batch *)bb;
   bb->ptr_start = bb->ptr;
   bb->reloc_count_start = bb->relocs;
   b->start_bos = b->nr_bos;
   b->start_bytes = b->bytes;
}

static void drop_buffers(struct batch *b, unsigned keep)
{
   while (b->nr_bos > keep) release(b->base.iws, b->bos[--b->nr_bos]);
}

static void restart(struct i915_winsys_batchbuffer *bb)
{
   struct batch *b = (struct batch *)bb;
   drop_buffers(b, b->start_bos);
   b->bytes = b->start_bytes;
   bb->ptr = bb->ptr_start;
   bb->relocs = bb->reloc_count_start;
}

static void reference(struct i915_winsys *ws, struct pipe_fence_handle **p,
                      struct pipe_fence_handle *f)
{
   if (f) InterlockedIncrement(&f->refs);
   if (*p && !InterlockedDecrement(&(*p)->refs)) free(*p);
   *p = f;
}

static void flush(struct i915_winsys_batchbuffer *bb, struct pipe_fence_handle **out,
                  enum i915_winsys_flush_flags flags)
{
   struct batch *b = (struct batch *)bb;
   struct wddm *w = wddm(bb->iws);
   const unsigned count = (bb->ptr - bb->map) / 4;
   if (count) {
      i915_handle handles[I915_MAX_BUFFERS];
      for (unsigned i = 0; i < b->nr_bos; i++) handles[i] = b->bos[i]->handle;
      // A refused stream loses its drawing but does no other harm.
      if (b->broken || !w->io.submit(w->io.device, b->words, count, b->relocs, bb->relocs,
                                     handles, b->written, b->nr_bos)) {
         if (InterlockedIncrement(&w->errors) <= 8)
            fprintf(stderr, "i915: lost a batch of %u words, %u buffers%s\n", count, b->nr_bos,
                    b->broken ? " (too many relocations)" : "");
      }
      InterlockedIncrement(&w->submitted);
   }
   if (out) {
      struct pipe_fence_handle *f = calloc(1, sizeof(*f));
      if (f) {
         f->id = w->submitted;
         if (f->id - w->completed > 0 && w->io.mark) f->mark = w->io.mark(w->io.device);
      }
      reference(bb->iws, out, f);
   }
   drop_buffers(b, 0);
   b->bytes = b->start_bytes = 0;
   b->start_bos = 0;
   b->broken = false;
   bb->ptr = bb->ptr_start = bb->map;
   bb->relocs = bb->reloc_count_start = 0;
}

static void destroy_batch(struct i915_winsys_batchbuffer *bb)
{
   drop_buffers((struct batch *)bb, 0);
   free(bb);
}

static void completed(struct wddm *w, LONG id)
{
   LONG old = w->completed;
   while (id - old > 0) {
      const LONG seen = InterlockedCompareExchange(&w->completed, id, old);
      if (seen == old) break;
      old = seen;
   }
}

static int signalled(struct i915_winsys *ws, struct pipe_fence_handle *f)
{
   struct wddm *w = wddm(ws);
   if (!f || f->id - w->completed <= 0) return 1;
   if (!f->mark) return ws->fence_finish(ws, f);
   if (!w->io.reached(w->io.device, f->mark, 0)) return 0;
   completed(w, f->id);
   return 1;
}

static int done(struct i915_winsys *ws, struct pipe_fence_handle *f)
{
   struct wddm *w = wddm(ws);
   if (f && f->id - w->completed > 0) {
      if (f->mark && w->io.reached(w->io.device, f->mark, 5000)) {
         completed(w, f->id);
         return 1;
      }
      // Without a mark, wait for the whole queue.
      const LONG now = w->submitted;
      if (!w->io.wait(w->io.device)) InterlockedIncrement(&w->errors);
      completed(w, now);
   }
   return 1; // Even if the device is lost. Nothing would signal it later.
}

static bool busy(struct i915_winsys *ws, struct i915_winsys_buffer *bo)
{ return !wddm(ws)->io.idle(wddm(ws)->io.device, bo->handle); }
static int aperture(struct i915_winsys *ws) { return wddm(ws)->io.aperture_mb; }
static int fd(struct i915_winsys *ws) { return -1; }
static bool export_bo(struct i915_winsys *ws, struct i915_winsys_buffer *bo,
                      struct winsys_handle *h, unsigned stride) { return false; }

// Wraps an allocation that somebody else created. The transport knows it does
// not own such a handle and ignores the release.
static struct i915_winsys_buffer *import_bo(struct i915_winsys *ws, struct winsys_handle *h,
       unsigned height, enum i915_winsys_buffer_tile *tile, unsigned *stride)
{
   const uint64_t bytes = (uint64_t)h->stride * height;
   if (!h->handle || !h->stride || !height || bytes > UINT32_MAX) return NULL;
   struct i915_winsys_buffer *bo = calloc(1, sizeof(*bo));
   if (!bo) return NULL;
   bo->handle = (i915_handle)(uintptr_t)h->handle;
   bo->refs = 1;
   bo->size = bytes;
   *tile = I915_TILE_NONE;
   *stride = h->stride;
   return bo;
}

static void destroy(struct i915_winsys *ws)
{
   struct wddm *w = wddm(ws);
   for (unsigned i = 0; i < CACHE && w->cache[i]; i++) destroy_buffer(w, w->cache[i]);
   w->io.close(w->io.device);
   DeleteCriticalSection(&w->guard);
   i915_wddm_close_shaders();
   free(w);
}

int i915_wddm_ok(struct i915_winsys *ws) { return !wddm(ws)->errors; }
i915_handle i915_wddm_handle(const struct i915_winsys_buffer *bo) { return bo->handle; }

int i915_wddm_present(struct i915_winsys *ws, struct i915_winsys_buffer *bo, void *window,
                      unsigned width, unsigned height)
{
   struct wddm *w = wddm(ws);
   return w->io.present && w->io.present(w->io.device, bo->handle, window, width, height);
}

const struct i915_transport *i915_wddm_transport(struct i915_winsys *ws) { return &wddm(ws)->io; }

struct i915_winsys *i915_wddm_create(const struct i915_transport *io)
{
   struct wddm *w = calloc(1, sizeof(*w));
   if (!w) return NULL;
   InitializeCriticalSection(&w->guard);
   i915_wddm_open_shaders();
   w->io = *io;
   w->base = (struct i915_winsys){
      .require_draw_flush = true, .append_vertices = true, .unfenced_tiles = io->tiles != 0,
      .resets = io->resets,
      .pci_id = io->pci_id, .aperture_size = aperture, .get_fd = fd, .destroy = destroy,
      .buffer_create = create, .buffer_create_tiled = surface, .buffer_map = map,
      .buffer_unmap = unmap, .buffer_write = write_bo, .buffer_destroy = release,
      .buffer_reference = share,
      .buffer_is_busy = busy, .buffer_from_handle = import_bo, .buffer_get_handle = export_bo,
      .batchbuffer_create = new_batch, .batchbuffer_destroy = destroy_batch,
      .batchbuffer_reloc = reloc, .validate_buffers = validate, .batchbuffer_flush = flush,
      .batchbuffer_uses = uses,
      .emit_start = start, .emit_restart = restart, .fence_reference = reference,
      .shader_load = i915_wddm_load_shader, .shader_store = i915_wddm_store_shader,
      .fence_finish = done, .fence_signalled = signalled,
   };
   return &w->base;
}
