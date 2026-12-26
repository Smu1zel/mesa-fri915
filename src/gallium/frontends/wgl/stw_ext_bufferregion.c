/*
 * SPDX-License-Identifier: MIT
 */

/**
 * \file stw_ext_bufferregion.c
 * WGL_ARB_buffer_region: copies of parts of a window's buffers
 */

#include "main/mtypes.h"
#include "state_tracker/st_context.h"

#include <windows.h>

#define WGL_WGLEXT_PROTOTYPES

#include <GL/gl.h>
#include <GL/wglext.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"

#include "stw_context.h"
#include "stw_device.h"
#include "stw_framebuffer.h"
#include "stw_st.h"

#define COLOR_BITS (WGL_FRONT_COLOR_BUFFER_BIT_ARB | WGL_BACK_COLOR_BUFFER_BIT_ARB)
#define DEPTH_BITS (WGL_DEPTH_BUFFER_BIT_ARB | WGL_STENCIL_BUFFER_BIT_ARB)

enum { FRONT, BACK, DEPTH_STENCIL, NUM_BUFFERS };

static const struct {
   UINT type;
   enum st_attachment_type attachment;
} buffers[NUM_BUFFERS] = {
   [FRONT] = {WGL_FRONT_COLOR_BUFFER_BIT_ARB, ST_ATTACHMENT_FRONT_LEFT},
   [BACK] = {WGL_BACK_COLOR_BUFFER_BIT_ARB, ST_ATTACHMENT_BACK_LEFT},
   [DEPTH_STENCIL] = {DEPTH_BITS},
};

struct stw_buffer_region {
   struct stw_buffer_region *next;
   HDC hdc;
   UINT type;
   int width, height;
   struct pipe_resource *saved[NUM_BUFFERS];
};

/* Protects the list and everything in it */
static CRITICAL_SECTION region_mutex;
static INIT_ONCE region_once = INIT_ONCE_STATIC_INIT;
static struct stw_buffer_region *regions;

static BOOL CALLBACK
init_mutex(PINIT_ONCE once, PVOID param, PVOID *context)
{
   InitializeCriticalSection(&region_mutex);
   return TRUE;
}

/* Leaves the mutex locked if the handle is a region */
static struct stw_buffer_region *
lock_region(HANDLE handle)
{
   struct stw_buffer_region *region;

   InitOnceExecuteOnce(&region_once, init_mutex, NULL, NULL);
   EnterCriticalSection(&region_mutex);
   for (region = regions; region; region = region->next)
      if (region == (struct stw_buffer_region *)handle)
         return region;
   LeaveCriticalSection(&region_mutex);
   SetLastError(ERROR_INVALID_HANDLE);
   return NULL;
}

static void
free_contents(struct stw_buffer_region *region)
{
   for (unsigned i = 0; i < NUM_BUFFERS; i++)
      pipe_resource_reference(&region->saved[i], NULL);
   region->width = region->height = 0;
}

/* The bits that belong to the requested halves of a depth and stencil value */
static uint32_t
value_mask(enum pipe_format format, UINT type)
{
   uint32_t depth;

   switch (format) {
   case PIPE_FORMAT_Z24_UNORM_S8_UINT:
      depth = 0x00ffffff;
      break;
   case PIPE_FORMAT_S8_UINT_Z24_UNORM:
      depth = 0xffffff00;
      break;
   default:
      return ~0u;
   }
   return (type & WGL_DEPTH_BUFFER_BIT_ARB ? depth : 0) |
          (type & WGL_STENCIL_BUFFER_BIT_ARB ? ~depth : 0);
}

/* Copy only depth or only stencil. */
static bool
copy_masked(struct pipe_context *pipe, struct pipe_resource *dst, int x, int y,
            struct pipe_resource *src, const struct pipe_box *box, uint32_t mask)
{
   struct pipe_transfer *from, *to;
   const uint8_t *s;
   uint8_t *d;

   s = pipe_texture_map(pipe, src, 0, 0, PIPE_MAP_READ, box->x, box->y, box->width,
                        box->height, &from);
   if (!s)
      return false;
   d = pipe_texture_map(pipe, dst, 0, 0, PIPE_MAP_READ_WRITE, x, y, box->width, box->height,
                        &to);
   if (d) {
      for (int row = 0; row < box->height; row++) {
         const uint32_t *a = (const uint32_t *)(s + row * from->stride);
         uint32_t *b = (uint32_t *)(d + row * to->stride);
         for (int i = 0; i < box->width; i++)
            b[i] = (b[i] & ~mask) | (a[i] & mask);
      }
      pipe_texture_unmap(pipe, to);
   }
   pipe_texture_unmap(pipe, from);
   return d != NULL;
}

/* Depth and stencil belong to the context, the colors to the window. */
static struct pipe_resource *
get_buffer(struct stw_framebuffer *fb, struct stw_context *current, unsigned i)
{
   struct gl_framebuffer *window;

   if (i != DEPTH_STENCIL)
      return stw_get_framebuffer_resource(fb->drawable, buffers[i].attachment);
   window = current ? current->st->ctx->WinSysDrawBuffer : NULL;
   if (!window || window->drawable != fb->drawable ||
       !window->Attachment[BUFFER_DEPTH].Renderbuffer)
      return NULL;
   return window->Attachment[BUFFER_DEPTH].Renderbuffer->texture;
}

/* The pipe of the current context with everything drawn, or one for this call */
static struct pipe_context *
begin_copy(struct stw_context **current)
{
   *current = stw_current_context();
   if (*current) {
      st_context_flush((*current)->st, 0, NULL, NULL, NULL);
      return (*current)->st->pipe;
   }
   return stw_dev->screen->context_create(stw_dev->screen, NULL, 0);
}

static void
end_copy(struct stw_context *current, struct pipe_context *pipe)
{
   pipe->flush(pipe, NULL, 0);
   if (!current)
      pipe->destroy(pipe);
}

WINGDIAPI HANDLE APIENTRY
wglCreateBufferRegionARB(HDC hDC, int iLayerPlane, UINT uType)
{
   struct stw_buffer_region *region;
   struct stw_framebuffer *fb;

   if (!stw_dev || !uType || uType & ~(COLOR_BITS | DEPTH_BITS) || iLayerPlane) {
      SetLastError(ERROR_INVALID_DATA);
      return NULL;
   }
   fb = stw_framebuffer_from_hdc(hDC);
   if (!fb) {
      SetLastError(ERROR_INVALID_DATA);
      return NULL;
   }
   stw_framebuffer_unlock(fb);

   region = CALLOC_STRUCT(stw_buffer_region);
   if (!region) {
      SetLastError(ERROR_NO_SYSTEM_RESOURCES);
      return NULL;
   }
   region->hdc = hDC;
   region->type = uType;

   InitOnceExecuteOnce(&region_once, init_mutex, NULL, NULL);
   EnterCriticalSection(&region_mutex);
   region->next = regions;
   regions = region;
   LeaveCriticalSection(&region_mutex);
   return (HANDLE)region;
}

WINGDIAPI VOID APIENTRY
wglDeleteBufferRegionARB(HANDLE hRegion)
{
   struct stw_buffer_region *region = lock_region(hRegion);

   if (!region)
      return;
   for (struct stw_buffer_region **p = &regions; *p; p = &(*p)->next) {
      if (*p == region) {
         *p = region->next;
         break;
      }
   }
   free_contents(region);
   LeaveCriticalSection(&region_mutex);
   FREE(region);
}

WINGDIAPI BOOL APIENTRY
wglSaveBufferRegionARB(HANDLE hRegion, int x, int y, int width, int height)
{
   struct stw_buffer_region *region = lock_region(hRegion);
   struct pipe_context *pipe = NULL;
   struct stw_context *current;
   struct stw_framebuffer *fb;
   DWORD error = ERROR_SUCCESS;

   if (!region)
      return FALSE;
   if (width < 0 || height < 0) {
      LeaveCriticalSection(&region_mutex);
      SetLastError(ERROR_INVALID_DATA);
      return FALSE;
   }
   if (region->width != width || region->height != height)
      free_contents(region);
   if (!width || !height) {
      LeaveCriticalSection(&region_mutex);
      return TRUE;
   }

   pipe = begin_copy(&current);
   fb = pipe ? stw_framebuffer_from_hdc(region->hdc) : NULL;
   if (fb) {
      region->width = width;
      region->height = height;
      for (unsigned i = 0; i < NUM_BUFFERS; i++) {
         struct pipe_resource *src;
         struct pipe_box box;
         int left, right, top, bottom;

         if (!(region->type & buffers[i].type))
            continue;
         src = get_buffer(fb, current, i);
         if (!src) {
            /* Nothing has been drawn there yet. */
            pipe_resource_reference(&region->saved[i], NULL);
            continue;
         }
         if (region->saved[i] && region->saved[i]->format != src->format)
            pipe_resource_reference(&region->saved[i], NULL);
         if (!region->saved[i]) {
            struct pipe_resource templ = {0};

            templ.target = PIPE_TEXTURE_2D;
            templ.format = src->format;
            templ.width0 = width;
            templ.height0 = height;
            templ.depth0 = templ.array_size = 1;
            templ.bind = i == DEPTH_STENCIL ? PIPE_BIND_DEPTH_STENCIL :
                         PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
            region->saved[i] = pipe->screen->resource_create(pipe->screen, &templ);
            if (!region->saved[i]) {
               error = ERROR_NO_SYSTEM_RESOURCES;
               break;
            }
         }

         /* OpenGL counts from the bottom, the textures of windows from the top. */
         left = MAX2(x, 0);
         right = MIN2((int64_t)x + width, src->width0);
         top = MAX2((int)src->height0 - (int64_t)y - height, 0);
         bottom = MIN2((int)src->height0 - (int64_t)y, src->height0);
         if (left >= right || top >= bottom)
            continue;
         u_box_2d(left, top, right - left, bottom - top, &box);
         pipe->resource_copy_region(pipe, region->saved[i], 0, left - x,
                                    top - ((int)src->height0 - y - height), 0, src, 0, &box);
      }
      stw_framebuffer_unlock(fb);
   } else {
      error = pipe ? ERROR_INVALID_DATA : ERROR_NO_SYSTEM_RESOURCES;
   }
   if (pipe)
      end_copy(current, pipe);
   if (error)
      free_contents(region);
   LeaveCriticalSection(&region_mutex);
   if (error)
      SetLastError(error);
   return !error;
}

WINGDIAPI BOOL APIENTRY
wglRestoreBufferRegionARB(HANDLE hRegion, int x, int y, int width, int height, int xSrc,
                          int ySrc)
{
   struct stw_buffer_region *region = lock_region(hRegion);
   struct pipe_context *pipe;
   struct stw_context *current;
   struct stw_framebuffer *fb;
   bool front = false;
   DWORD error = ERROR_SUCCESS;

   if (!region)
      return FALSE;
   if (width < 0 || height < 0) {
      LeaveCriticalSection(&region_mutex);
      SetLastError(ERROR_INVALID_DATA);
      return FALSE;
   }
   if (!width || !height || !region->width) {
      LeaveCriticalSection(&region_mutex);
      return TRUE;
   }

   pipe = begin_copy(&current);
   fb = pipe ? stw_framebuffer_from_hdc(region->hdc) : NULL;
   if (fb) {
      for (unsigned i = 0; i < NUM_BUFFERS; i++) {
         struct pipe_resource *dst, *src = region->saved[i];
         struct pipe_box box;
         int64_t left, right, low, high;
         int dst_x, dst_y;
         uint32_t mask;

         if (!(region->type & buffers[i].type) || !src)
            continue;
         dst = get_buffer(fb, current, i);
         if (!dst || dst->format != src->format)
            continue;

         /* The part of the source that is in the region and lands in the window */
         left = MAX3((int64_t)xSrc, 0, (int64_t)xSrc - x);
         right = MIN3((int64_t)xSrc + width, region->width, (int64_t)dst->width0 + xSrc - x);
         low = MAX3((int64_t)ySrc, 0, (int64_t)ySrc - y);
         high = MIN3((int64_t)ySrc + height, region->height, (int64_t)dst->height0 + ySrc - y);
         if (left >= right || low >= high)
            continue;
         u_box_2d(left, region->height - high, right - left, high - low, &box);
         dst_x = left - xSrc + x;
         dst_y = dst->height0 - (high - ySrc + y);

         mask = i == DEPTH_STENCIL ? value_mask(src->format, region->type) : ~0u;
         if (mask == ~0u)
            pipe->resource_copy_region(pipe, dst, 0, dst_x, dst_y, 0, src, 0, &box);
         else if (mask && !copy_masked(pipe, dst, dst_x, dst_y, src, &box, mask))
            error = ERROR_NO_SYSTEM_RESOURCES;
         front |= i == FRONT;
      }
      stw_framebuffer_unlock(fb);
      if (front && current)
         fb->drawable->flush_front(current->st, fb->drawable, ST_ATTACHMENT_FRONT_LEFT);
   } else {
      error = pipe ? ERROR_INVALID_DATA : ERROR_NO_SYSTEM_RESOURCES;
   }
   if (pipe)
      end_copy(current, pipe);
   LeaveCriticalSection(&region_mutex);
   if (error)
      SetLastError(error);
   return !error;
}
