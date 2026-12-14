// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "util/u_inlines.h"
#include "util/u_simple_shaders.h"
#include "util/u_draw_quad.h"
#include "cso_cache/cso_context.h"
#include "i915/i915_public.h"
#include "i915/i915_context.h"
#include "i915/i915_resource.h"
#include "i915/i915_blit.h"
#include "i915/i915_reg.h"
#include "transport.h"
#include <windows.h>

// Capture runs the actual Gallium pipeline but never submits or fabricates pixels.
static unsigned live, captures;
static void *memory[16];
static unsigned alloc_mem(void *d, unsigned size)
{
   for (unsigned i = 1; i < 16; i++)
      if (!memory[i] && (memory[i] = calloc(1, size))) { live++; return i; }
   return 0;
}
static void free_mem(void *d, unsigned h) { free(memory[h]); memory[h] = NULL; live--; }
static void *lock_mem(void *d, unsigned h, int write) { return memory[h]; }
static int unlock_mem(void *d, unsigned h) { return 1; }
static void close_mem(void *d) {}
static int capture(void *d, unsigned h, const uint32_t *words, unsigned n,
                   unsigned index, unsigned usage)
{
   printf("capture bo=%u words=%u reloc=%u usage=%u\n", h, n, index, usage);
   for (unsigned i = 0; i < n; i++)
      printf("%08x%c", words[i], (i % 8 == 7 || i+1 == n) ? '\n' : ' ');
   captures++;
   return 1;
}

static bool check_callbacks(struct i915_winsys *ws)
{
   struct i915_winsys_buffer *bo = ws->buffer_create(ws, 4096, I915_NEW_VERTEX);
   struct i915_winsys_batchbuffer *bb = ws->batchbuffer_create(ws);
   struct pipe_fence_handle *f = NULL, *copy = NULL;
   uint32_t value = 0x91501234;
   bool ok = false;
   if (!bo || !bb || ws->buffer_write(ws, bo, 4092, 4, &value) ||
       !ws->buffer_write(ws, bo, 4093, 4, &value)) goto end;
   uint32_t *p = ws->buffer_map(ws, bo, false);
   if (!p) goto end;
   bool match = p[1023] == value;
   ws->buffer_unmap(ws, bo);
   if (!match || ws->buffer_is_busy(ws, bo)) goto end;
   ws->emit_start(bb);
   if (ws->batchbuffer_reloc(bb, bo, I915_USAGE_RENDER, 0, false)) goto end;
   ws->buffer_destroy(ws, bo);
   bo = NULL; // The pending relocation owns the last reference.
   ws->emit_restart(bb);
   if (bb->relocs || bb->ptr != bb->map) goto end;
   ws->batchbuffer_flush(bb, &f, I915_FLUSH_ASYNC);
   ws->fence_reference(ws, &copy, f);
   ws->fence_reference(ws, &f, NULL);
   ok = copy && ws->fence_signalled(ws, copy) && ws->fence_finish(ws, copy);
end:
   ws->fence_reference(ws, &copy, NULL);
   if (bo) ws->buffer_destroy(ws, bo);
   if (bb) ws->batchbuffer_destroy(bb);
   if (ok) puts("PASS map/write, relocation rollback and fence references");
   return ok && i915_wddm_ok(ws);
}

static bool run(struct pipe_screen *screen, struct i915_winsys *ws, bool offline, bool triangle)
{
   struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
   if (!ctx) return false;
   struct pipe_resource desc = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM,
      .width0 = 64, .height0 = 64, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET, .usage = PIPE_USAGE_STREAM,
   };
   struct pipe_resource *tex = screen->resource_create(screen, &desc);
   struct cso_context *cso = NULL;
   struct pipe_fence_handle *f = NULL;
   void *vs = NULL, *fs = NULL;
   bool ok = false;
   if (!tex) goto cleanup;
   struct i915_texture *t = i915_texture(tex);
   printf("linear stride=%u rows=%u\n", t->stride, t->total_nblocksy);
   if (t->stride != 256 || t->tiling != I915_TILE_NONE) goto cleanup;
   i915_fill_blit(i915_context(ctx), 4, XY_COLOR_BLT_WRITE_ALPHA | XY_COLOR_BLT_WRITE_RGB,
                  t->stride, t->buffer, 0, 0, 0, 64, 64, triangle ? 0xff102030 : 0xff2864c8);
   ctx->flush(ctx, &f, 0);
   if (!f || !screen->fence_finish(screen, ctx, f, 0)) goto cleanup;
   screen->fence_reference(screen, &f, NULL);
   if (triangle) {
      cso = cso_create_context(ctx, 0);
      struct pipe_surface st = { .format = desc.format };
      struct pipe_surface *surf = ctx->create_surface(ctx, tex, &st);
      if (!surf || !cso) goto cleanup;
      struct pipe_framebuffer_state fb = { .width = 64, .height = 64, .nr_cbufs = 1, .cbufs = {surf} };
      cso_set_framebuffer(cso, &fb);
      pipe_surface_reference(&surf, NULL);
      struct pipe_blend_state blend = {0};
      blend.rt[0].colormask = PIPE_MASK_RGBA;
      cso_set_blend(cso, &blend);
      struct pipe_depth_stencil_alpha_state ds = {0};
      cso_set_depth_stencil_alpha(cso, &ds);
      struct pipe_rasterizer_state rs = { .half_pixel_center = 1, .bottom_edge_rule = 1,
                                          .depth_clip_near = 1, .depth_clip_far = 1 };
      cso_set_rasterizer(cso, &rs);
      struct pipe_viewport_state vp = { .scale = {32,32,1}, .translate = {32,32,0},
         .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X, .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
         .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z, .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W };
      cso_set_viewport(cso, &vp);
      const enum tgsi_semantic sem[] = {TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_COLOR};
      const unsigned indices[] = {0,0};
      vs = util_make_vertex_passthrough_shader(ctx, 2, sem, indices, false);
      fs = util_make_fragment_passthrough_shader(ctx, TGSI_SEMANTIC_COLOR, TGSI_INTERPOLATE_LINEAR, false);
      if (!vs || !fs) goto cleanup;
      cso_set_vertex_shader_handle(cso, vs);
      cso_set_fragment_shader_handle(cso, fs);
      struct cso_velems_state ve = { .count = 2 };
      for (int i = 0; i < 2; i++) {
         ve.velems[i].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
         ve.velems[i].src_offset = 16*i;
         ve.velems[i].src_stride = 32;
      }
      float v[] = {0,-0.8125f,0,1, 1,0,0,1, 0.8125f,0.8125f,0,1, 0,1,0,1,
                   -0.8125f,0.8125f,0,1, 0,0,1,1};
      util_draw_user_vertices(cso, &ve, v, MESA_PRIM_TRIANGLES, 3);
      ctx->flush(ctx, &f, 0);
      if (!f || !screen->fence_finish(screen, ctx, f, OS_TIMEOUT_INFINITE)) goto cleanup;
   }
   if (!i915_wddm_ok(ws)) goto cleanup;
   if (offline) { ok = captures == (triangle ? 2u : 1u); goto cleanup; }
   uint32_t *p = ws->buffer_map(ws, t->buffer, false);
   if (!p) goto cleanup;
   unsigned changed = 0;
   for (int i = 0; i < 4096; i++)
      changed += p[i] != (triangle ? 0xff102030 : 0xff2864c8);
   printf("changed=%u center=%08x\n", changed, p[2080]);
   ok = triangle ? changed == 1352 && p[2080] == 0xff7d433f && p[0] == 0xff102030 : !changed;
   ws->buffer_unmap(ws, t->buffer);
cleanup:
   if (f) screen->fence_reference(screen, &f, NULL);
   if (cso) cso_destroy_context(cso);
   if (vs) ctx->delete_vs_state(ctx, vs);
   if (fs) ctx->delete_fs_state(ctx, fs);
   pipe_resource_reference(&tex, NULL);
   ctx->destroy(ctx);
   return ok && i915_wddm_ok(ws);
}

int main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   if (argc != 2 || (strcmp(argv[1],"capture") && strcmp(argv[1],"fill") && strcmp(argv[1],"triangle"))) {
      puts("Usage: i915-wddm-check capture | fill | triangle");
      return 2;
   }
   bool offline = !strcmp(argv[1], "capture");
   struct i915_transport io = {NULL, 0x2582, 247, alloc_mem, free_mem, lock_mem, unlock_mem, capture, close_mem};
   HMODULE dll = NULL;
   if (!offline) {
      dll = LoadLibraryA("fri915-kmt.dll");
      i915_open_fn open = dll ? (i915_open_fn)(void *)GetProcAddress(dll, "fri915_open") : NULL;
      if (!open || !open(&io)) { puts("Cannot open Fri915 transport"); return 1; }
   }
   struct i915_winsys *ws = i915_wddm_create(&io);
   if (!ws) { io.close(io.device); return 1; }
   struct pipe_screen *s = i915_screen_create(ws);
   if (!s) { ws->destroy(ws); return 1; }
   printf("%s: %s\n", offline ? "Offline" : "D3DKMT", s->get_name(s));
   bool ok = check_callbacks(ws) && run(s, ws, offline, strcmp(argv[1],"fill") != 0);
   s->destroy(s);
   if (dll) FreeLibrary(dll);
   ok = ok && !live;
   puts(!ok ? "FAIL" : offline ? "PASS capture only" : "PASS hardware readback");
   return ok ? 0 : 1;
}
