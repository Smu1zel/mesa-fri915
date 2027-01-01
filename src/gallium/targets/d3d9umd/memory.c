/* SPDX-License-Identifier: MIT */
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>

#include "frontend/winsys_handle.h"
#include "pipe/p_screen.h"
#include "util/u_inlines.h"
#include "util/u_math.h"

#include "i915/i915_resource.h"
#include "i915/i915_screen.h"
#include "i915/i915_winsys.h"
#include "i915/wddm/driver.h"

#include "ddi.h"
#include "memory.h"

struct umd_memory {
   struct pipe_screen *screen;
   unsigned bytes;
   /* Gen 3 */
   struct i915_winsys *ws;
   struct i915_winsys_buffer *buffer;
   /* Gen 4 and 5. The textures share the allocation, and this one keeps it. */
   const struct i915_transport *io;
   i915_handle handle;
   struct pipe_resource *keeper;
};

static bool create_gen3(struct umd_memory *m, unsigned pitch, struct umd_runtime *rt, const struct umd_surface *desc)
{
   m->ws = i915_screen(m->screen)->iws;
   if (!desc) return (m->buffer = m->ws->buffer_create(m->ws, m->bytes, I915_NEW_TEXTURE)) != NULL;
   struct winsys_handle h = {.type = WINSYS_HANDLE_TYPE_SHARED, .stride = pitch};
   enum i915_winsys_buffer_tile tile;
   unsigned stride;
   const D3DKMT_HANDLE handle = umd_runtime_create(rt, desc);
   if (!handle) return false;
   h.handle = (HANDLE)(uintptr_t)handle;
   m->buffer = m->ws->buffer_from_handle(m->ws, &h, DIV_ROUND_UP(m->bytes, pitch), &tile, &stride);
   if (!m->buffer) umd_runtime_release(rt, handle);
   return m->buffer != NULL;
}

static bool create_gen4(struct umd_memory *m, unsigned pitch, struct umd_runtime *rt, const struct umd_surface *desc)
{
   const struct pipe_resource t = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R8_UNORM, .width0 = 64, .height0 = 1,
      .depth0 = 1, .array_size = 1, .usage = PIPE_USAGE_DEFAULT, .bind = PIPE_BIND_SAMPLER_VIEW,
   };
   m->io = fri915_screen_transport(m->screen);
   m->bytes = align(m->bytes, 4096);
   m->handle = desc ? umd_runtime_create(rt, desc) : m->io->alloc(m->io->device, m->bytes, pitch);
   if (!m->handle) return false;
   m->keeper = fri915_screen_import(m->screen, &t, m->handle, m->bytes, 0, pitch, false);
   if (!m->keeper) m->io->release(m->io->device, m->handle);
   return m->keeper != NULL;
}

struct umd_memory *umd_memory_create(struct pipe_screen *screen, unsigned bytes, unsigned pitch,
                                     struct umd_runtime *rt, const struct umd_surface *desc)
{
   struct umd_memory *m = calloc(1, sizeof(*m));
   if (!m) return NULL;
   m->screen = screen;
   m->bytes = bytes;
   if (fri915_screen_transport(screen)->generation >= 4 ? create_gen4(m, pitch, rt, desc) :
                                                          create_gen3(m, pitch, rt, desc)) return m;
   free(m);
   return NULL;
}

void umd_memory_destroy(struct umd_memory *m)
{
   if (!m) return;
   if (m->ws) m->ws->buffer_destroy(m->ws, m->buffer);
   pipe_resource_reference(&m->keeper, NULL);
   free(m);
}

void *umd_memory_map(struct umd_memory *m, bool write)
{
   return m->ws ? m->ws->buffer_map(m->ws, m->buffer, write) :
                  m->io->lock(m->io->device, m->handle, write ? I915_LOCK_WRITE : I915_LOCK_READ);
}

void umd_memory_unmap(struct umd_memory *m)
{
   if (m->ws) m->ws->buffer_unmap(m->ws, m->buffer);
   else m->io->unlock(m->io->device, m->handle);
}

bool umd_memory_busy(struct umd_memory *m)
{
   return m->ws ? m->ws->buffer_is_busy(m->ws, m->buffer) : !m->io->idle(m->io->device, m->handle);
}

D3DKMT_HANDLE umd_memory_handle(const struct umd_memory *m)
{
   return m->ws ? i915_wddm_handle(m->buffer) : (D3DKMT_HANDLE)m->handle;
}

struct pipe_resource *umd_memory_texture(struct umd_memory *m, const struct pipe_resource *templ, unsigned offset,
                                         unsigned pitch)
{
   return m->ws ? i915_texture_view(m->screen, templ, m->buffer, offset, pitch) :
                  fri915_screen_import(m->screen, templ, m->handle, m->bytes, offset, pitch, false);
}
