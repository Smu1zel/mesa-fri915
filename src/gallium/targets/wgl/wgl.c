/**************************************************************************
 *
 * Copyright 2009-2010 VMware, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDERS, AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 *
 **************************************************************************/

/**
 * @file
 * Softpipe/LLVMpipe support.
 *
 * @author Jose Fonseca <jfonseca@vmware.com>
 */


#ifdef GALLIUM_I915
#include "state_tracker/st_context.h" /* Has to come before windows.h */
#endif

#include <windows.h>

#include "util/u_debug.h"
#include "stw_winsys.h"
#include "stw_device.h"
#include "gdi/gdi_sw_winsys.h"
#include "pipe/p_screen.h"
#include "pipe/p_context.h"

#ifdef GALLIUM_I915
#include "i915/wddm/driver.h"
#include "i915/wddm/profile.h"
#include "i915/wddm/settings.h"
#include <math.h>
#include <stdio.h>
#include "stw_context.h"
#include "util/os_misc.h"
#include "util/os_time.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
static bool use_i915; /* Or crocus */
static const struct i915_transport *i915_io;
static fri915_stats_fn i915_profile;

static struct pipe_screen *
create_i915(void)
{
   // Keep the bridge loaded for the lifetime of the screen callbacks.
   static HMODULE bridge;
   if (!bridge) {
      /* The bridge is installed next to this DLL, not next to the program. */
      WCHAR path[MAX_PATH];
      HMODULE self;
      if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              (LPCWSTR)&use_i915, &self))
         return NULL;
      DWORD len = GetModuleFileNameW(self, path, ARRAY_SIZE(path));
      if (!len || len >= ARRAY_SIZE(path))
         return NULL;
#ifdef _WIN64
      static const WCHAR bridge_name[] = L"fri915-kmt64.dll";
#else
      static const WCHAR bridge_name[] = L"fri915-kmt.dll";
#endif
      WCHAR *name = wcsrchr(path, L'\\');
      if (!name || (name + 1 - path) + ARRAY_SIZE(bridge_name) > ARRAY_SIZE(path))
         return NULL;
      wcscpy(name + 1, bridge_name);
      bridge = LoadLibraryW(path);
   }
   i915_open_fn open = bridge ? (i915_open_fn)(void *)GetProcAddress(bridge, "fri915_open") : NULL;
   struct i915_transport io = {.version = I915_TRANSPORT_VERSION};
   if (!open || !open(&io))
      return NULL;
   i915_profile = (fri915_stats_fn)(void *)GetProcAddress(bridge, "fri915_profile");
   struct pipe_screen *screen = fri915_screen_create(&io);
   if (screen)
      i915_io = fri915_screen_transport(screen);
   return screen;
}

static bool
presentable(const struct pipe_resource *res)
{
   return res && res->width0 && res->height0 &&
          (res->format == PIPE_FORMAT_B8G8R8A8_UNORM ||
           res->format == PIPE_FORMAT_B8G8R8X8_UNORM);
}

static struct stw_shared_surface *
shared_open_i915(struct pipe_screen *screen, HANDLE share)
{
   const struct i915_transport *io = use_i915 ? i915_io : NULL;
   struct i915_shared *surface = io ? CALLOC_STRUCT(i915_shared) : NULL;
   /* On failure the surface stays empty: composing then only uses up the token. */
   if (surface)
      io->open_shared(io->device, share, surface);
   return (struct stw_shared_surface *)surface;
}

static void
shared_close_i915(struct pipe_screen *screen, struct stw_shared_surface *surface)
{
   const struct i915_transport *io = i915_io;
   io->close_shared(io->device, (struct i915_shared *)surface);
   FREE(surface);
}

static bool
vblank_i915(struct pipe_screen *screen, HWND window)
{
   if (!use_i915)
      return false;
   const struct i915_transport *io = i915_io;
   return io->vblank && io->vblank(io->device, window);
}

static int
choose_swap_interval_i915(int wanted)
{
   const enum fri915_vsync vsync = use_i915 ? fri915_3d_settings().vsync : FRI915_VSYNC_PROGRAM;
   return vsync == FRI915_VSYNC_OFF ? 0 : vsync == FRI915_VSYNC_ON ? MAX2(wanted, 1) : wanted;
}

/* FRI915_ICD_STATS=<file> writes a line about the frame times every second. */
static void
count_frame(void)
{
   static int state;
   static int64_t start, last, worst, square;
   static unsigned frames;
   const char *path = state >= 0 ? os_get_option("FRI915_ICD_STATS") : NULL;
   if (!path) {
      state = -1;
      return;
   }
   const int64_t now = os_time_get_nano() / 1000, cost = now - last;
   if (last) {
      frames++;
      worst = MAX2(worst, cost);
      square += cost * cost;
   } else {
      start = now;
   }
   last = now;
   if (now - start < 1000000)
      return;
   FILE *f = fopen(path, "a");
   if (f) {
      const double mean = (double)(now - start) / frames;
      fprintf(f, "%.1f frames/s, worst %.1f ms, deviation %.2f ms\n", 1e6 / mean, worst / 1e3,
              sqrt(MAX2((double)square / frames - mean * mean, 0)) / 1e3);
      fclose(f);
   }
   start = now;
   worst = square = frames = 0;
}

/* With desktop composition on, a window can't be drawn to directly. */
static void
compose_i915(struct pipe_screen *screen, struct pipe_resource *res,
             struct stw_shared_surface *dest, LPCRECT rect, ULONGLONG token)
{
   const struct i915_transport *io = i915_io;
   struct fri915_surface surface;
   struct stw_context *current = stw_current_context();
   struct i915_frame frame = {.token = token};
   struct fri915_stats *stats = i915_profile ? i915_profile(sizeof(*stats)) : NULL;
   count_frame();
   if (current)
      current->st->pipe->flush(current->st->pipe, NULL, 0);
   if (presentable(res) && fri915_screen_surface(screen, res, &surface)) {
      frame.handle = surface.handle;
      frame.pitch = surface.stride;
      frame.tiled = surface.x_tiles;
      frame.width = MIN2(res->width0, (unsigned)MAX2(rect->right - rect->left, 0));
      frame.height = MIN2(res->height0, (unsigned)MAX2(rect->bottom - rect->top, 0));
      frame.x = rect->left;
      frame.y = rect->top;
   }
   if (io->compose(io->device, &frame, (struct i915_shared *)dest) && stats && stats->active)
      stats->presents++;
}

static bool
luid_i915(struct pipe_screen *screen, HDC dc, LUID *luid)
{
   if (!use_i915)
      return false;
   const struct i915_transport *io = i915_io;
   luid->LowPart = io->luid[0];
   luid->HighPart = (LONG)io->luid[1];
   return true;
}

static void
present_i915(struct pipe_context *ctx, struct pipe_resource *res, HDC dc)
{
   if (!ctx || !presentable(res))
      return;
   struct fri915_stats *stats = i915_profile ? i915_profile(sizeof(*stats)) : NULL;
   count_frame();
   ctx->flush(ctx, NULL, 0);
   struct fri915_surface surface;
   if (i915_io->present && fri915_screen_surface(ctx->screen, res, &surface) &&
       i915_io->present(i915_io->device, surface.handle, WindowFromDC(dc), res->width0, res->height0)) {
      if (stats && stats->active)
         stats->presents++;
      return;
   }
   /* Bitmaps and other targets without a window go through GDI. */
   struct pipe_transfer *transfer = NULL;
   void *pixels = pipe_texture_map(ctx, res, 0, 0, PIPE_MAP_READ,
                                   0, 0, res->width0, res->height0, &transfer);
   if (!pixels)
      return;
   BITMAPINFO info = {0};
   info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
   info.bmiHeader.biWidth = transfer->stride / 4;
   info.bmiHeader.biHeight = -(LONG)res->height0;
   info.bmiHeader.biPlanes = 1;
   info.bmiHeader.biBitCount = 32;
   int64_t start = stats && stats->active ? fri915_now() : 0;
   int lines = SetDIBitsToDevice(dc, 0, 0, res->width0, res->height0, 0, 0,
                                 0, res->height0, pixels, &info, DIB_RGB_COLORS);
   if (stats && stats->active) {
      stats->gdi += fri915_now() - start;
      stats->presents++;
      if (!lines) stats->errors++;
   }
   if (!lines)
      fprintf(stderr, "i915 GDI present failed\n");
   pipe_texture_unmap(ctx, transfer);
}
#endif

#ifdef GALLIUM_SOFTPIPE
#include "softpipe/sp_texture.h"
#include "softpipe/sp_screen.h"
#include "softpipe/sp_public.h"
#endif

#ifdef GALLIUM_LLVMPIPE
#include "llvmpipe/lp_texture.h"
#include "llvmpipe/lp_screen.h"
#include "llvmpipe/lp_public.h"
#endif

#ifdef GALLIUM_D3D12
#include "d3d12/wgl/d3d12_wgl_public.h"
#endif

#ifdef GALLIUM_ZINK
#include "zink/zink_public.h"
#endif

#ifdef GALLIUM_LLVMPIPE
static bool use_llvmpipe = false;
#endif
#ifdef GALLIUM_D3D12
static bool use_d3d12 = false;
#endif
#ifdef GALLIUM_ZINK
static bool use_zink = false;
#endif

static const char *created_driver_name = NULL;

/* this must outlive later option lookups, which reuse the getenv buffer on windows */
DEBUG_GET_ONCE_OPTION(gallium_driver, "GALLIUM_DRIVER", "")

static struct pipe_screen *
wgl_screen_create_by_name(HDC hDC, const char* driver, struct sw_winsys *winsys)
{
   struct pipe_screen* screen = NULL;

#ifdef GALLIUM_LLVMPIPE
   if (strcmp(driver, "llvmpipe") == 0) {
      screen = llvmpipe_create_screen(winsys);
      if (screen)
         use_llvmpipe = true;
   }
#endif
#ifdef GALLIUM_D3D12
   if (strcmp(driver, "d3d12") == 0) {
      screen = d3d12_wgl_create_screen(winsys, hDC);
      if (screen)
         use_d3d12 = true;
   }
#endif
#ifdef GALLIUM_ZINK
   if (strcmp(driver, "zink") == 0) {
      screen = zink_create_screen(winsys, NULL);
      if (screen)
         use_zink = true;
   }
#endif
#ifdef GALLIUM_SOFTPIPE
   if (strcmp(driver, "softpipe") == 0) {
      screen = softpipe_create_screen(winsys);
   }
#endif

   return screen;
}

static struct pipe_screen *
wgl_screen_create(HDC hDC)
{
   struct sw_winsys *winsys;
   UNUSED bool sw_only = debug_get_bool_option("LIBGL_ALWAYS_SOFTWARE", false);

#ifdef GALLIUM_I915
   const char *name = debug_get_option("GALLIUM_DRIVER", "");
   if (!sw_only && (!name[0] || !strcmp(name, "i915") || !strcmp(name, "crocus"))) {
      struct pipe_screen *screen = create_i915();
      if (screen) {
         created_driver_name = i915_io->generation >= 4 ? "crocus" : "i915";
         use_i915 = true;
         return screen;
      }
      fprintf(stderr, "Cannot open Fri915 WDDM screen\n");
      if (name[0])
         return NULL;
   }
#endif
   winsys = gdi_create_sw_winsys(gdi_sw_acquire_hdc_by_value, gdi_sw_release_hdc_by_value);
   if (!winsys)
      return NULL;

   const char *const drivers[] = {
      debug_get_option_gallium_driver(),
#ifdef GALLIUM_D3D12
      sw_only ? "" : "d3d12",
#endif
#ifdef GALLIUM_ZINK
      sw_only ? "" : "zink",
#endif
#if defined(GALLIUM_LLVMPIPE)
      "llvmpipe",
#endif
#if defined(GALLIUM_SOFTPIPE)
      "softpipe",
#endif
   };

   /* If the default driver screen creation fails, fall back to the next option in the
    * sorted list. Don't do this if GALLIUM_DRIVER is specified.
    */
   for (unsigned i = 0; i < ARRAY_SIZE(drivers); ++i) {
      struct pipe_screen* screen = wgl_screen_create_by_name(hDC, drivers[i], winsys);
      if (screen) {
         created_driver_name = drivers[i];
         return screen;
      }
      if (i == 0 && drivers[i][0] != '\0')
         break;
   }

   winsys->destroy(winsys);
   return NULL;
}


static void
wgl_present(struct pipe_screen *screen,
            struct pipe_context *ctx,
            struct pipe_resource *res,
            HDC hDC)
{
#ifdef GALLIUM_I915
   if (use_i915) {
      present_i915(ctx, res, hDC);
      return;
   }
#endif
   /* This will fail if any interposing layer (trace, debug, etc) has
    * been introduced between the gallium frontends and the pipe driver.
    *
    * Ideally this would get replaced with a call to
    * pipe_screen::flush_frontbuffer().
    *
    * Failing that, it may be necessary for intervening layers to wrap
    * other structs such as this stw_winsys as well...
    */

#if defined(HAVE_SWRAST)
   struct sw_winsys *winsys = NULL;
   struct sw_displaytarget *dt = NULL;
#endif

#ifdef GALLIUM_LLVMPIPE
   if (use_llvmpipe) {
      winsys = llvmpipe_screen(screen)->winsys;
      dt = llvmpipe_resource(res)->dt;
      gdi_sw_display(winsys, dt, hDC);
      return;
   }
#endif

#ifdef GALLIUM_D3D12
   if (use_d3d12) {
      d3d12_wgl_present(screen, ctx, res, hDC);
      return;
   }
#endif

#ifdef GALLIUM_ZINK
   if (use_zink) {
      screen->flush_frontbuffer(screen, ctx, res, 0, 0, hDC, 0, NULL);
      return;
   }
#endif

#ifdef GALLIUM_SOFTPIPE
   winsys = softpipe_screen(screen)->winsys,
   dt = softpipe_resource(res)->dt,
   gdi_sw_display(winsys, dt, hDC);
#endif
}


#if WINVER >= 0xA00 && !defined(GALLIUM_I915)
static bool
wgl_get_adapter_luid(struct pipe_screen* screen,
   HDC hDC,
   LUID* adapter_luid)
{
   if (!stw_dev || !stw_dev->callbacks.pfnGetAdapterLuid)
      return false;

   stw_dev->callbacks.pfnGetAdapterLuid(hDC, adapter_luid);
   return true;
}
#endif


static struct stw_winsys_framebuffer *
wgl_create_framebuffer(struct pipe_screen *screen,
                       HWND hWnd,
                       int iPixelFormat)
{
#ifdef GALLIUM_D3D12
   if (use_d3d12)
      return d3d12_wgl_create_framebuffer(screen, hWnd, iPixelFormat);
#endif
   return NULL;
}

static const char *
wgl_get_name(void)
{
   return created_driver_name;
}


static const struct stw_winsys stw_winsys = {
   &wgl_screen_create,
   &wgl_present,
#ifdef GALLIUM_I915
   &luid_i915,
#elif WINVER >= 0xA00
   &wgl_get_adapter_luid,
#else
   NULL, /* get_adapter_luid */
#endif
#ifdef GALLIUM_I915
   &shared_open_i915,
   &shared_close_i915,
   &compose_i915,
#else
   NULL, /* shared_surface_open */
   NULL, /* shared_surface_close */
   NULL, /* compose */
#endif
   &wgl_create_framebuffer,
   &wgl_get_name,
#ifdef GALLIUM_I915
   &vblank_i915,
   &choose_swap_interval_i915,
#endif
};


EXTERN_C BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved);


BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
   switch (fdwReason) {
   case DLL_PROCESS_ATTACH:
      stw_init(&stw_winsys);
      stw_init_thread();
      break;

   case DLL_THREAD_ATTACH:
      stw_init_thread();
      break;

   case DLL_THREAD_DETACH:
      stw_cleanup_thread();
      break;

   case DLL_PROCESS_DETACH:
      if (lpvReserved == NULL) {
         // We're being unloaded from the process.
         stw_cleanup_thread();
         stw_cleanup();
      } else {
         // Process itself is terminating, and all threads and modules are
         // being detached.
         //
         // The order threads (including llvmpipe rasterizer threads) are
         // destroyed can not be relied up, so it's not safe to cleanup.
         //
         // However global destructors (e.g., LLVM's) will still be called, and
         // if Microsoft OPENGL32.DLL's DllMain is called after us, it will
         // still try to invoke DrvDeleteContext to destroys all outstanding,
         // so set stw_dev to NULL to return immediately if that happens.
         stw_dev = NULL;
      }
      break;
   }
   return true;
}
