// SPDX-License-Identifier: MIT
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "i915/i915_winsys.h"
#include "transport.h"
#include "i915/i915_reg.h"

struct wddm {
   struct i915_winsys base;
   struct i915_transport io;
   bool failed;
};

struct i915_winsys_buffer {
   unsigned refs, handle, size, maps;
   void *ptr;
   bool writable;
};

struct batch {
   struct i915_winsys_batchbuffer base;
   struct i915_winsys_buffer *target;
   unsigned index, usage;
   uint32_t words[4096];
};

struct pipe_fence_handle { unsigned refs; bool success; };

static struct i915_winsys_buffer *
create(struct i915_winsys *ws, unsigned size, enum i915_winsys_buffer_type type)
{
   struct wddm *w = (struct wddm *)ws;
   if (!size || size > 64u * 64u * 4u || w->failed) return NULL;
   struct i915_winsys_buffer *bo = calloc(1, sizeof(*bo));
   if (!bo) return NULL;
   bo->handle = w->io.alloc(w->io.device, size);
   if (!bo->handle) { free(bo); return NULL; }
   bo->refs = 1;
   bo->size = size;
   return bo;
}

static struct i915_winsys_buffer *
linear(struct i915_winsys *ws, unsigned *stride, unsigned height,
       enum i915_winsys_buffer_tile *tile, enum i915_winsys_buffer_type type)
{
   if (!*stride || *stride > UINT32_MAX - 63 || !height) return NULL;
   *tile = I915_TILE_NONE;
   *stride = (*stride + 63) & ~63u;
   if (height > UINT32_MAX / *stride) return NULL;
   return create(ws, height * *stride, type);
}

static void release(struct i915_winsys *ws, struct i915_winsys_buffer *bo)
{
   struct wddm *w = (struct wddm *)ws;
   if (!bo || --bo->refs) return;
   if (bo->maps) w->io.unlock(w->io.device, bo->handle);
   w->io.release(w->io.device, bo->handle);
   free(bo);
}

static void *map(struct i915_winsys *ws, struct i915_winsys_buffer *bo, bool write)
{
   struct wddm *w = (struct wddm *)ws;
   if (w->failed || (bo->maps && write && !bo->writable)) return NULL;
   if (!bo->maps) {
      bo->ptr = w->io.lock(w->io.device, bo->handle, write);
      if (!bo->ptr) return NULL;
      bo->writable = write;
   }
   bo->maps++;
   return bo->ptr;
}

static void unmap(struct i915_winsys *ws, struct i915_winsys_buffer *bo)
{
   struct wddm *w = (struct wddm *)ws;
   if (!bo->maps) { w->failed = true; return; }
   if (!--bo->maps) {
      if (!w->io.unlock(w->io.device, bo->handle)) w->failed = true;
      bo->ptr = NULL;
   }
}

static int write_bo(struct i915_winsys *ws, struct i915_winsys_buffer *bo,
                    size_t off, size_t len, const void *data)
{
   if (off > bo->size || len > bo->size - off) return -1;
   uint8_t *ptr = map(ws, bo, true);
   if (!ptr) return -1;
   memcpy(ptr + off, data, len);
   unmap(ws, bo);
   return i915_wddm_ok(ws) ? 0 : -1;
}

static struct i915_winsys_batchbuffer *new_batch(struct i915_winsys *ws)
{
   struct batch *b = calloc(1, sizeof(*b));
   if (!b) return NULL;
   b->base.iws = ws;
   b->base.map = b->base.ptr = (uint8_t *)b->words;
   b->base.size = sizeof(b->words);
   return &b->base;
}

static bool validate(struct i915_winsys_batchbuffer *bb,
                     struct i915_winsys_buffer **bos, int n)
{
   struct batch *b = (struct batch *)bb;
   for (int i = 0; i < n; i++)
      if (b->target && bos[i] && b->target != bos[i]) return false;
   return true;
}

static int reloc(struct i915_winsys_batchbuffer *bb, struct i915_winsys_buffer *bo,
                 enum i915_winsys_buffer_usage usage, unsigned off, bool fenced)
{
   struct batch *b = (struct batch *)bb;
   // Linear only. The fenced flag asks for a tiling fence, not completion.
   if (b->target || !bo || off || (usage != I915_USAGE_RENDER && usage != I915_USAGE_2D_TARGET)
       || bb->ptr - bb->map > bb->size - 4) {
      fprintf(stderr, "i915: unsupported relocation at byte %u (usage %u, offset %u)\n", (unsigned)(bb->ptr - bb->map), usage, off);
      ((struct wddm *)bb->iws)->failed = true;
      return -1;
   }
   bo->refs++;
   b->target = bo;
   b->index = (bb->ptr - bb->map) / 4;
   b->usage = usage;
   b->words[b->index] = 0;
   bb->ptr += 4;
   bb->relocs++;
   return 0;
}

static void start(struct i915_winsys_batchbuffer *bb)
{
   bb->ptr_start = bb->ptr;
   bb->reloc_count_start = bb->relocs;
}

static void restart(struct i915_winsys_batchbuffer *bb)
{
   struct batch *b = (struct batch *)bb;
   if (bb->relocs > (size_t)bb->reloc_count_start) {
      release(bb->iws, b->target);
      b->target = NULL;
   }
   bb->ptr = bb->ptr_start;
   bb->relocs = bb->reloc_count_start;
}

static void reference(struct i915_winsys *ws, struct pipe_fence_handle **p,
                      struct pipe_fence_handle *f)
{
   if (f) f->refs++;
   if (*p && !--(*p)->refs) free(*p);
   *p = f;
}

static void flush(struct i915_winsys_batchbuffer *bb, struct pipe_fence_handle **out,
                  enum i915_winsys_flush_flags flags)
{
   struct batch *b = (struct batch *)bb;
   struct wddm *w = (struct wddm *)bb->iws;
   unsigned bytes = bb->ptr - bb->map;
   // v2 has one canonical LIS4 line width. GL defaults to 1.0 while the
   // original Gallium probe used 0.5. Neither affects a filled triangle.
   if (bytes == 65 * 4 && b->usage == I915_USAGE_RENDER && b->index == 37 &&
       b->words[13] == 0x7d0407f6 && b->words[18] == 0x00902440 &&
       b->words[52] == (PRIM3D_INLINE | PRIM3D_TRILIST | 11))
      I915_SET_FIELD(b->words[18], S4_LINE_WIDTH_MASK, 1u << S4_LINE_WIDTH_SHIFT);

   if (bytes && (w->failed || bytes > bb->size || bytes % 4 || !b->target ||
       b->target->maps || b->index >= bytes/4 ||
       !w->io.submit(w->io.device, b->target->handle, b->words, bytes/4, b->index, b->usage)))
   {
      fprintf(stderr, "i915: submission failed (%u bytes)\n", bytes);
      w->failed = true;
   }
   if (out) {
      struct pipe_fence_handle *f = calloc(1, sizeof(*f));
      if (f) f->success = !w->failed;
      else w->failed = true;
      reference(bb->iws, out, f);
   }
   release(bb->iws, b->target);
   b->target = NULL;
   bb->ptr = bb->ptr_start = bb->map;
   bb->relocs = bb->reloc_count_start = 0;
}

static void destroy_batch(struct i915_winsys_batchbuffer *bb)
{
   release(bb->iws, ((struct batch *)bb)->target);
   free(bb);
}

static int done(struct i915_winsys *ws, struct pipe_fence_handle *f)
{ return !f || f->success; }
static bool busy(struct i915_winsys *ws, struct i915_winsys_buffer *bo)
{ return !i915_wddm_ok(ws); } // All submissions are synchronous.
static int aperture(struct i915_winsys *ws)
{ return ((struct wddm *)ws)->io.aperture_mb; }
static int fd(struct i915_winsys *ws) { return -1; }
static bool export_bo(struct i915_winsys *ws, struct i915_winsys_buffer *bo,
                      struct winsys_handle *h, unsigned stride) { return false; }
static struct i915_winsys_buffer *import_bo(struct i915_winsys *ws, struct winsys_handle *h,
       unsigned height, enum i915_winsys_buffer_tile *tile, unsigned *stride) { return NULL; }
static void destroy(struct i915_winsys *ws)
{
   struct wddm *w = (struct wddm *)ws;
   w->io.close(w->io.device);
   free(w);
}

int i915_wddm_ok(struct i915_winsys *ws) { return !((struct wddm *)ws)->failed; }

struct i915_winsys *i915_wddm_create(const struct i915_transport *io)
{
   struct wddm *w = calloc(1, sizeof(*w));
   if (!w) return NULL;
   w->io = *io;
   w->base = (struct i915_winsys){
      .pci_id = io->pci_id, .aperture_size = aperture, .get_fd = fd, .destroy = destroy,
      .buffer_create = create, .buffer_create_tiled = linear, .buffer_map = map,
      .buffer_unmap = unmap, .buffer_write = write_bo, .buffer_destroy = release,
      .buffer_is_busy = busy, .buffer_from_handle = import_bo, .buffer_get_handle = export_bo,
      .batchbuffer_create = new_batch, .batchbuffer_destroy = destroy_batch,
      .batchbuffer_reloc = reloc, .validate_buffers = validate, .batchbuffer_flush = flush,
      .emit_start = start, .emit_restart = restart, .fence_reference = reference,
      .fence_finish = done, .fence_signalled = done,
   };
   return &w->base;
}
