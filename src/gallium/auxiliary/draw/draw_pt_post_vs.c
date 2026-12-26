/**************************************************************************
 *
 * Copyright 2008 VMware, Inc.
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
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL VMWARE AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 **************************************************************************/

#include "util/u_memory.h"
#include "util/u_math.h"
#include "util/u_prim.h"
#include "pipe/p_context.h"
#include "draw/draw_context.h"
#include "draw/draw_private.h"
#include "draw/draw_pt.h"
#include "draw/draw_vs.h"

#define DO_CLIP_XY           0x1
#define DO_CLIP_FULL_Z       0x2
#define DO_CLIP_HALF_Z       0x4
#define DO_CLIP_USER         0x8
#define DO_VIEWPORT          0x10
#define DO_EDGEFLAG          0x20
#define DO_CLIP_XY_GUARD_BAND 0x40


struct pt_post_vs {
   struct draw_context *draw;

   unsigned flags;

   bool (*run)(struct pt_post_vs *pvs,
               struct draw_vertex_info *info,
               const struct draw_prim_info *prim_info);
};


static inline void
initialize_vertex_header(struct vertex_header *header)
{
   header->clipmask = 0;
   header->edgeflag = 1;
   header->pad = 0;
   header->vertex_id = UNDEFINED_VERTEX_ID;
}


static inline float
dot4(const float *a, const float *b)
{
   return (a[0] * b[0] +
           a[1] * b[1] +
           a[2] * b[2] +
           a[3] * b[3]);
}


#define FLAGS (0)
#define TAG(x) x##_none
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_XY | DO_CLIP_FULL_Z | DO_VIEWPORT)
#define TAG(x) x##_xy_fullz_viewport
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_XY | DO_CLIP_HALF_Z | DO_VIEWPORT)
#define TAG(x) x##_xy_halfz_viewport
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_XY_GUARD_BAND | DO_CLIP_HALF_Z | DO_VIEWPORT)
#define TAG(x) x##_xy_gb_halfz_viewport
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_XY_GUARD_BAND | DO_CLIP_FULL_Z | DO_VIEWPORT)
#define TAG(x) x##_xy_gb_fullz_viewport
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_FULL_Z | DO_VIEWPORT)
#define TAG(x) x##_fullz_viewport
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_HALF_Z | DO_VIEWPORT)
#define TAG(x) x##_halfz_viewport
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_XY | DO_CLIP_FULL_Z | DO_CLIP_USER | DO_VIEWPORT)
#define TAG(x) x##_xy_fullz_user_viewport
#include "draw_cliptest_tmp.h"

#define FLAGS (DO_CLIP_XY | DO_CLIP_FULL_Z | DO_CLIP_USER | DO_VIEWPORT | DO_EDGEFLAG)
#define TAG(x) x##_xy_fullz_user_viewport_edgeflag
#include "draw_cliptest_tmp.h"



/* Don't want to create 64 versions of this function, so catch the
 * less common ones here.  This is looking like something which should
 * be code-generated, perhaps appended to the end of the vertex
 * shader.
 */
#define FLAGS (pvs->flags)
#define TAG(x) x##_generic
#include "draw_cliptest_tmp.h"


#if (DETECT_ARCH_X86 || DETECT_ARCH_X86_64) && defined(__SSE2__)
#include <emmintrin.h>

/* The usual flags without clip distances and viewport indices. Gives the same bits as the code
 * above.
 */
static ALWAYS_INLINE bool
cliptest_sse(struct pt_post_vs *pvs, struct draw_vertex_info *info, unsigned flags)
{
   const unsigned pos = draw_current_shader_position_output(pvs->draw);
   const struct pipe_viewport_state *vp = &pvs->draw->viewports[0];
   const __m128 scale = _mm_setr_ps(vp->scale[0], vp->scale[1], vp->scale[2], 0);
   const __m128 trans = _mm_setr_ps(vp->translate[0], vp->translate[1], vp->translate[2], 0);
   const __m128 xy = (flags & DO_CLIP_XY_GUARD_BAND) ? _mm_setr_ps(-0.5f, 0.5f, -0.5f, 0.5f) :
                                                       _mm_setr_ps(-1, 1, -1, 1);
   const __m128 z = _mm_setr_ps(1, -1, 0, 0);
   const __m128 zw = (flags & DO_CLIP_HALF_Z) ? _mm_setr_ps(0, 1, 0, 0) : _mm_setr_ps(1, 1, 0, 0);
   const __m128 last = _mm_castsi128_ps(_mm_setr_epi32(0, 0, 0, -1));
   const __m128 zero = _mm_setzero_ps(), one = _mm_set_ss(1.0f);
   struct vertex_header *out = info->verts;
   const bool aligned = !(info->stride & 15) && !((uintptr_t)out->data & 15);
   unsigned any = 0;

   for (unsigned i = 0; i < info->count;) {
      /* Four at once if all are inside */
      if (aligned && i + 4 <= info->count) {
         struct vertex_header *v[4];
         __m128 p[4];
         for (unsigned k = 0; k < 4; k++) {
            v[k] = (struct vertex_header *)((char *)out + k * info->stride);
            p[k] = _mm_load_ps(v[k]->data[pos]);
            _mm_store_ps(v[k]->clip_pos, p[k]);
         }
         _MM_TRANSPOSE4_PS(p[0], p[1], p[2], p[3]);
         const __m128 g = _mm_set1_ps((flags & DO_CLIP_XY_GUARD_BAND) ? 0.5f : 1.0f);
         const __m128 x = _mm_mul_ps(p[0], g), y = _mm_mul_ps(p[1], g), w = p[3];
         const __m128 front = (flags & DO_CLIP_HALF_Z) ? p[2] : _mm_add_ps(p[2], w);
         __m128 in = _mm_and_ps(_mm_cmpge_ps(_mm_sub_ps(w, x), zero), _mm_cmpge_ps(_mm_add_ps(x, w), zero));
         in = _mm_and_ps(in, _mm_and_ps(_mm_cmpge_ps(_mm_sub_ps(w, y), zero), _mm_cmpge_ps(_mm_add_ps(y, w), zero)));
         in = _mm_and_ps(in, _mm_and_ps(_mm_cmpge_ps(_mm_sub_ps(w, p[2]), zero), _mm_cmpge_ps(front, zero)));
         if (_mm_movemask_ps(in) == 15) {
            const __m128 r = _mm_div_ps(_mm_set1_ps(1.0f), w);
            for (unsigned k = 0; k < 3; k++)
               p[k] = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(p[k], r), _mm_set1_ps(vp->scale[k])),
                                 _mm_set1_ps(vp->translate[k]));
            p[3] = r;
            _MM_TRANSPOSE4_PS(p[0], p[1], p[2], p[3]);
            for (unsigned k = 0; k < 4; k++) {
               initialize_vertex_header(v[k]);
               _mm_store_ps(v[k]->data[pos], p[k]);
            }
            i += 4;
            out = (struct vertex_header *)((char *)out + 4 * info->stride);
            continue;
         }
      }

      float *position = out->data[pos];
      const __m128 p = _mm_loadu_ps(position);
      const __m128 w = _mm_shuffle_ps(p, p, 0xff);
      /* Comparisons must fail for NaNs */
      const __m128 a = _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(p, p, _MM_SHUFFLE(1, 1, 0, 0)), xy), w);
      unsigned inside = _mm_movemask_ps(_mm_cmpge_ps(a, zero));
      const __m128 b = _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(p, p, 0xaa), z), _mm_mul_ps(w, zw));
      inside |= (_mm_movemask_ps(_mm_cmpge_ps(b, zero)) & 3) << 4;
      const unsigned mask = inside ^ 0x3f;

      initialize_vertex_header(out);
      out->clipmask = mask;
      any |= mask;
      _mm_storeu_ps(out->clip_pos, p);
      if (mask == 0 || ((flags & DO_CLIP_XY_GUARD_BAND) && !(mask & ~0xfu))) {
         __m128 r = _mm_div_ss(one, w);
         r = _mm_shuffle_ps(r, r, 0);
         const __m128 v = _mm_add_ps(_mm_mul_ps(_mm_mul_ps(p, r), scale), trans);
         _mm_storeu_ps(position, _mm_or_ps(_mm_andnot_ps(last, v), _mm_and_ps(last, r)));
      }
      out = (struct vertex_header *)((char *)out + info->stride);
      i++;
   }
   return any != 0;
}

static bool
run_sse(struct pt_post_vs *pvs, struct draw_vertex_info *info, bool *need_pipeline)
{
   struct draw_context *draw = pvs->draw;
   if (draw_current_shader_uses_viewport_index(draw) ||
       draw_current_shader_num_written_clipdistances(draw))
      return false;
   switch (pvs->flags) {
#define CASE(f)                                            \
   case (f):                                               \
      *need_pipeline = cliptest_sse(pvs, info, (f));       \
      return true
   CASE(DO_CLIP_XY | DO_CLIP_FULL_Z | DO_VIEWPORT);
   CASE(DO_CLIP_XY | DO_CLIP_HALF_Z | DO_VIEWPORT);
   CASE(DO_CLIP_XY_GUARD_BAND | DO_CLIP_FULL_Z | DO_VIEWPORT);
   CASE(DO_CLIP_XY_GUARD_BAND | DO_CLIP_HALF_Z | DO_VIEWPORT);
#undef CASE
   default:
      return false;
   }
}
#else
static bool
run_sse(struct pt_post_vs *pvs, struct draw_vertex_info *info, bool *need_pipeline)
{
   return false;
}
#endif


bool
draw_pt_post_vs_simple(const struct pt_post_vs *pvs, struct draw_vs_clip *clip)
{
   const struct draw_context *draw = pvs->draw;
   const unsigned xy = pvs->flags & (DO_CLIP_XY | DO_CLIP_XY_GUARD_BAND);
   const unsigned z = pvs->flags & (DO_CLIP_FULL_Z | DO_CLIP_HALF_Z);
   if (!xy || !z || pvs->flags != (xy | z | DO_VIEWPORT) ||
       draw_current_shader_uses_viewport_index(draw) ||
       draw_current_shader_num_written_clipdistances(draw) ||
       draw_current_shader_position_output(draw) == -1)
      return false;
   clip->guard_band = xy == DO_CLIP_XY_GUARD_BAND;
   clip->half_z = z == DO_CLIP_HALF_Z;
   return true;
}


bool
draw_pt_post_vs_run(struct pt_post_vs *pvs,
                    struct draw_vertex_info *info,
                    const struct draw_prim_info *prim_info)
{
   bool need_pipeline;
   if (run_sse(pvs, info, &need_pipeline))
      return need_pipeline;
   return pvs->run(pvs, info, prim_info);
}


void
draw_pt_post_vs_prepare(struct pt_post_vs *pvs,
                        bool clip_xy,
                        bool clip_z,
                        bool clip_user,
                        bool guard_band,
                        bool bypass_viewport,
                        bool clip_halfz,
                        bool need_edgeflags)
{
   pvs->flags = 0;

   if (clip_xy && !guard_band) {
      pvs->flags |= DO_CLIP_XY;
      ASSIGN_4V(pvs->draw->plane[0], -1,  0,  0, 1);
      ASSIGN_4V(pvs->draw->plane[1],  1,  0,  0, 1);
      ASSIGN_4V(pvs->draw->plane[2],  0, -1,  0, 1);
      ASSIGN_4V(pvs->draw->plane[3],  0,  1,  0, 1);
   } else if (clip_xy && guard_band) {
      pvs->flags |= DO_CLIP_XY_GUARD_BAND;
      ASSIGN_4V(pvs->draw->plane[0], -0.5,  0,  0, 1);
      ASSIGN_4V(pvs->draw->plane[1],  0.5,  0,  0, 1);
      ASSIGN_4V(pvs->draw->plane[2],  0, -0.5,  0, 1);
      ASSIGN_4V(pvs->draw->plane[3],  0,  0.5,  0, 1);
   }

   if (clip_z) {
      if (clip_halfz) {
         pvs->flags |= DO_CLIP_HALF_Z;
         ASSIGN_4V(pvs->draw->plane[4],  0,  0,  1, 0);
      } else {
         pvs->flags |= DO_CLIP_FULL_Z;
         ASSIGN_4V(pvs->draw->plane[4],  0,  0,  1, 1);
      }
   }

   if (clip_user)
      pvs->flags |= DO_CLIP_USER;

   if (!bypass_viewport)
      pvs->flags |= DO_VIEWPORT;

   if (need_edgeflags)
      pvs->flags |= DO_EDGEFLAG;

   /* Now select the relevant function:
    */
   switch (pvs->flags) {
   case 0:
      pvs->run = do_cliptest_none;
      break;
   case DO_CLIP_XY | DO_CLIP_FULL_Z | DO_VIEWPORT:
      pvs->run = do_cliptest_xy_fullz_viewport;
      break;
   case DO_CLIP_XY | DO_CLIP_HALF_Z | DO_VIEWPORT:
      pvs->run = do_cliptest_xy_halfz_viewport;
      break;
   case DO_CLIP_XY_GUARD_BAND | DO_CLIP_HALF_Z | DO_VIEWPORT:
      pvs->run = do_cliptest_xy_gb_halfz_viewport;
      break;
   case DO_CLIP_XY_GUARD_BAND | DO_CLIP_FULL_Z | DO_VIEWPORT:
      pvs->run = do_cliptest_xy_gb_fullz_viewport;
      break;
   case DO_CLIP_FULL_Z | DO_VIEWPORT:
      pvs->run = do_cliptest_fullz_viewport;
      break;
   case DO_CLIP_HALF_Z | DO_VIEWPORT:
      pvs->run = do_cliptest_halfz_viewport;
      break;
   case DO_CLIP_XY | DO_CLIP_FULL_Z | DO_CLIP_USER | DO_VIEWPORT:
      pvs->run = do_cliptest_xy_fullz_user_viewport;
      break;
   case (DO_CLIP_XY | DO_CLIP_FULL_Z | DO_CLIP_USER |
         DO_VIEWPORT | DO_EDGEFLAG):
      pvs->run = do_cliptest_xy_fullz_user_viewport_edgeflag;
      break;
   default:
      pvs->run = do_cliptest_generic;
      break;
   }
}


struct pt_post_vs *
draw_pt_post_vs_create(struct draw_context *draw)
{
   struct pt_post_vs *pvs = CALLOC_STRUCT(pt_post_vs);
   if (!pvs)
      return NULL;

   pvs->draw = draw;

   return pvs;
}


void
draw_pt_post_vs_destroy(struct pt_post_vs *pvs)
{
   FREE(pvs);
}
