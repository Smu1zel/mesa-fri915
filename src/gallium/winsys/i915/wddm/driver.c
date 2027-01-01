// SPDX-License-Identifier: MIT
#include "driver.h"
#include "settings.h"
#include "i915/i915_public.h"
#include "i915/i915_resource.h"
#include "i915/i915_screen.h"
#include "i915/i915_winsys.h"
#include "frontend/winsys_handle.h"
#include "pipe/p_screen.h"

#ifdef GALLIUM_CROCUS
#include "crocus_wddm.h"
#include "drm-uapi/drm_fourcc.h"

static int crocus_fd(struct pipe_screen *screen)
{
   const int fd = screen->get_screen_fd ? screen->get_screen_fd(screen) : -1;
   return crocus_wddm_transport(fd) ? fd : -1;
}
#endif

struct pipe_screen *fri915_screen_create(const struct i915_transport *io)
{
   if (io->generation >= 4) {
#ifdef GALLIUM_CROCUS
      return crocus_wddm_create(io);
#else
      io->close(io->device);
      return NULL;
#endif
   }
   struct i915_winsys *ws = i915_wddm_create(io);
   if (!ws) { io->close(io->device); return NULL; }
   struct pipe_screen *screen = i915_screen_create(ws);
   if (!screen) ws->destroy(ws);
   else i915_screen(screen)->anisotropy = fri915_3d_settings().anisotropy;
   return screen;
}

const struct i915_transport *fri915_screen_transport(struct pipe_screen *screen)
{
#ifdef GALLIUM_CROCUS
   const int fd = crocus_fd(screen);
   if (fd >= 0) return crocus_wddm_transport(fd);
#endif
   return i915_wddm_transport(i915_screen(screen)->iws);
}

bool fri915_screen_ok(struct pipe_screen *screen)
{
#ifdef GALLIUM_CROCUS
   const int fd = crocus_fd(screen);
   if (fd >= 0) return crocus_wddm_ok(fd);
#endif
   return i915_wddm_ok(i915_screen(screen)->iws);
}

bool fri915_screen_surface(struct pipe_screen *screen, struct pipe_resource *res, struct fri915_surface *out)
{
#ifdef GALLIUM_CROCUS
   const int fd = crocus_fd(screen);
   if (fd >= 0) return crocus_wddm_surface(fd, res, out);
#endif
   const struct i915_texture *t = i915_texture(res);
   out->handle = i915_wddm_handle(t->buffer);
   out->stride = t->stride;
   out->x_tiles = t->tiling == I915_TILE_X;
   out->linear = t->tiling == I915_TILE_NONE;
   return true;
}

struct pipe_resource *
fri915_screen_import(struct pipe_screen *screen, const struct pipe_resource *templ, i915_handle handle,
                     uint64_t bytes, unsigned offset, unsigned stride, bool x_tiles)
{
   struct winsys_handle h = {
      .type = WINSYS_HANDLE_TYPE_SHARED, .handle = (HANDLE)handle, .stride = stride, .offset = offset,
   };
#ifdef GALLIUM_CROCUS
   const int fd = crocus_fd(screen);
   if (fd >= 0) {
      // Crocus cannot recover from a surface that the chip does not support.
      if (x_tiles && (!stride || stride % 512 || offset || bytes < (uint64_t)stride * align(templ->height0, 8)))
         return NULL;
      const unsigned name = crocus_wddm_import(fd, handle, bytes, x_tiles ? stride : 0);
      if (!name) return NULL;
      h.handle = (HANDLE)(uintptr_t)name;
      h.modifier = x_tiles ? I915_FORMAT_MOD_X_TILED : DRM_FORMAT_MOD_LINEAR;
      struct pipe_resource *res = screen->resource_from_handle(screen, templ, &h, 0);
      if (!res) crocus_wddm_forget(fd, handle);
      return res;
   }
#endif
   return offset || x_tiles ? NULL : screen->resource_from_handle(screen, templ, &h, 0);
}
