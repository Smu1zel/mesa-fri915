/**************************************************************************
 *
 * Copyright 2007 VMware, Inc.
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

#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_prim.h"
#include "draw/draw_context.h"
#include "draw/draw_vbuf.h"
#include "draw/draw_vertex.h"
#include "draw/draw_prim_assembler.h"
#include "draw/draw_pt.h"
#include "draw/draw_vs.h"
#include "draw/draw_gs.h"


struct fetch_pipeline_middle_end {
   struct draw_pt_middle_end base;
   struct draw_context *draw;

   struct pt_emit *emit;
   struct pt_so_emit *so_emit;
   struct pt_fetch *fetch;
   struct pt_post_vs *post_vs;

   unsigned vertex_data_offset;
   unsigned vertex_size;
   unsigned input_prim;
   unsigned opt;

   /* Fetched and shaded vertices. They are kept, because the heap of Windows returns memory of
    * this size to the system, and touching new pages takes longer than small shaders.
    */
   struct {
      char *memory;
      size_t size;
   } spare[2];
};


/** cast wrapper */
static inline struct fetch_pipeline_middle_end *
fetch_pipeline_middle_end(struct draw_pt_middle_end *middle)
{
   return (struct fetch_pipeline_middle_end *) middle;
}


/**
 * Prepare/validate middle part of the vertex pipeline.
 * NOTE: if you change this function, also look at the LLVM
 * function llvm_middle_end_prepare() for similar changes.
 */
static void
fetch_pipeline_prepare(struct draw_pt_middle_end *middle,
                       enum mesa_prim prim,
                       unsigned opt,
                       unsigned *max_vertices)
{
   struct fetch_pipeline_middle_end *fpme = fetch_pipeline_middle_end(middle);
   struct draw_context *draw = fpme->draw;
   struct draw_vertex_shader *vs = draw->vs.vertex_shader;
   struct draw_geometry_shader *gs = draw->gs.geometry_shader;
   unsigned instance_id_index = ~0;
   const unsigned gs_out_prim = (gs ? gs->output_primitive :
                                 u_assembled_prim(prim));
   unsigned nr_vs_outputs = draw_total_vs_outputs(draw);
   unsigned nr = MAX2(vs->info.num_inputs, nr_vs_outputs);
   unsigned point_line_clip = draw->rasterizer->fill_front == PIPE_POLYGON_MODE_POINT ||
                              draw->rasterizer->fill_front == PIPE_POLYGON_MODE_LINE ||
                              gs_out_prim == MESA_PRIM_POINTS ||
                              gs_out_prim == MESA_PRIM_LINE_STRIP;

   if (gs) {
      nr = MAX2(nr, gs->info.num_outputs + 1);
   }

   /* Scan for instanceID system value.
    */
   for (unsigned i = 0; i < vs->info.num_inputs; i++) {
      if (vs->info.input_semantic_name[i] == TGSI_SEMANTIC_INSTANCEID) {
         instance_id_index = i;
         break;
      }
   }

   fpme->input_prim = prim;
   fpme->opt = opt;

   /* Always leave room for the vertex header whether we need it or
    * not.  It's hard to get rid of it in particular because of the
    * viewport code in draw_pt_post_vs.c.
    */
   fpme->vertex_size = sizeof(struct vertex_header) + nr * 4 * sizeof(float);
   /* Vectors should not cross cache lines, see get_vertices */
   fpme->vertex_size = align(fpme->vertex_size, 16);

   draw_pt_fetch_prepare(fpme->fetch,
                         vs->info.num_inputs,
                         fpme->vertex_size,
                         instance_id_index);
   draw_pt_post_vs_prepare(fpme->post_vs,
                           draw->clip_xy,
                           draw->clip_z,
                           draw->clip_user,
                           point_line_clip ? draw->guard_band_points_lines_xy :
                                             draw->guard_band_xy,
                           draw->bypass_viewport,
                           draw->rasterizer->clip_halfz,
                           (draw->vs.edgeflag_output ? true : false));

   draw_pt_so_emit_prepare(fpme->so_emit, false);

   if (!(opt & PT_PIPELINE)) {
      draw_pt_emit_prepare(fpme->emit, gs_out_prim, max_vertices);

      *max_vertices = MAX2(*max_vertices, 4096);
   }
   else {
      /* limit max fetches by limiting max_vertices */
      *max_vertices = 4096;
   }

   /* No need to prepare the shader.
    */
   vs->prepare(vs, draw);

   /* Make sure that the vertex size didn't change at any point above */
   assert(nr_vs_outputs == draw_total_vs_outputs(draw));
}


static void
fetch_pipeline_bind_parameters(struct draw_pt_middle_end *middle)
{
   /* No-op since the vertex shader executor and drawing pipeline
    * just grab the constants, viewport, etc. from the draw context state.
    */
}


static void
fetch(struct pt_fetch *fetch,
      const struct draw_fetch_info *fetch_info,
      unsigned first, unsigned count,
      char *output)
{
   if (fetch_info->linear) {
      draw_pt_fetch_run_linear(fetch, fetch_info->start + first,
                               count, output);
   }
   else {
      draw_pt_fetch_run(fetch, fetch_info->elts + first, count, output);
   }
}


static void
pipeline(struct fetch_pipeline_middle_end *fpme,
         const struct draw_vertex_info *vert_info,
         const struct draw_prim_info *prim_info)
{
   if (prim_info->linear)
      draw_pipeline_run_linear(fpme->draw, vert_info, prim_info);
   else
      draw_pipeline_run(fpme->draw, vert_info, prim_info);
}


static void
emit(struct pt_emit *emit,
     const struct draw_vertex_info *vert_info,
     const struct draw_prim_info *prim_info)
{
   if (prim_info->linear) {
      draw_pt_emit_linear(emit, vert_info, prim_info);
   }
   else {
      draw_pt_emit(emit, vert_info, prim_info);
   }
}


/* The attributes lie at a multiple of 16 bytes, and so does clip_pos. */
#define VERTEX_SHIFT (-(int)offsetof(struct vertex_header, data) & 15)

static struct vertex_header *
get_vertices(struct fetch_pipeline_middle_end *fpme, unsigned which, size_t size)
{
   if (fpme->spare[which].size < size) {
      align_free(fpme->spare[which].memory);
      fpme->spare[which].memory = align_malloc(size + VERTEX_SHIFT, 16);
      fpme->spare[which].size = fpme->spare[which].memory ? size : 0;
   }
   char *memory = fpme->spare[which].memory;
   return memory ? (struct vertex_header *)(memory + VERTEX_SHIFT) : NULL;
}


static void
put_vertices(struct fetch_pipeline_middle_end *fpme, struct vertex_header *verts)
{
   for (unsigned i = 0; i < ARRAY_SIZE(fpme->spare); i++)
      if ((char *)verts == fpme->spare[i].memory + VERTEX_SHIFT)
         return;
   FREE(verts);
}


struct outside {
   struct pt_post_vs *post_vs;
   unsigned stride;
   bool need_pipeline;
};

static void
outside(void *cookie, void *output, unsigned count)
{
   struct outside *o = cookie;
   struct draw_vertex_info info = {
      .verts = (struct vertex_header *)((char *)output - offsetof(struct vertex_header, data)),
      .vertex_size = o->stride,
      .stride = o->stride,
      .count = count,
   };
   o->need_pipeline |= draw_pt_post_vs_run(o->post_vs, &info, NULL);
}


/* How many vertices are fetched before they are shaded. A few of them stay in the first cache. */
static unsigned
block_size(const struct fetch_pipeline_middle_end *fpme, unsigned count)
{
   const struct tgsi_shader_info *info = &fpme->draw->vs.vertex_shader->info;
   const unsigned block = MAX2(12288 / fpme->vertex_size, 16) & ~3;
   if (!(fpme->opt & PT_SHADE) || info->uses_vertexid || info->uses_vertexid_nobase || count <= block * 3 / 2)
      return count;
   return block;
}


/* Fetches and shades the vertices. There is memory for one block of input. */
static bool
draw_vertex_shader_run(struct fetch_pipeline_middle_end *fpme,
                       struct draw_vertex_shader *vshader,
                       const struct draw_buffer_info *constants,
                       const struct draw_fetch_info *fetch_info,
                       const struct draw_vertex_info *input_verts,
                       unsigned block,
                       struct draw_vertex_info *output_verts,
                       bool clip, bool *clipped, bool *need_pipeline)
{
   output_verts->vertex_size = input_verts->vertex_size;
   output_verts->stride = input_verts->vertex_size;
   output_verts->count = input_verts->count;
   output_verts->verts = get_vertices(fpme, 1, output_verts->vertex_size *
                                               align(output_verts->count, 4) +
                                               DRAW_EXTRA_VERTICES_PADDING);
   if (!output_verts->verts)
      return false;

   struct outside o = {.post_vs = fpme->post_vs, .stride = input_verts->vertex_size};
   struct draw_vs_clip how = {.outside = outside, .cookie = &o};
   const bool simple = clip && vshader->run_clipped && draw_pt_post_vs_simple(fpme->post_vs, &how);
   const unsigned stride = input_verts->vertex_size;
   bool done = false;
   for (unsigned first = 0, count; first < input_verts->count; first += count) {
      const float (*in)[4] = (const float (*)[4])input_verts->verts->data;
      float (*out)[4] = (float (*)[4])((char *)output_verts->verts->data + first * stride);
      const unsigned *elts = fetch_info->elts ? fetch_info->elts + first : NULL;
      count = MIN2(input_verts->count - first, block);

      fetch(fpme->fetch, fetch_info, first, count, (char *)input_verts->verts);
      vshader->more = first > 0;
      if (first ? done : simple)
         done = vshader->run_clipped(fpme->draw, vshader, in, out, constants, count, stride, stride, elts, &how);
      if (!done)
         vshader->run_linear(fpme->draw, vshader, in, out, constants, count, stride, stride, elts);
      vshader->more = false;
   }
   if (done) {
      *clipped = true;
      *need_pipeline = o.need_pipeline;
   }
   return true;
}


static void
fetch_pipeline_generic(struct draw_pt_middle_end *middle,
                       const struct draw_fetch_info *fetch_info,
                       const struct draw_prim_info *in_prim_info)
{
   struct fetch_pipeline_middle_end *fpme = fetch_pipeline_middle_end(middle);
   struct draw_context *draw = fpme->draw;
   struct draw_vertex_shader *vshader = draw->vs.vertex_shader;
   struct draw_geometry_shader *gshader = draw->gs.geometry_shader;
   struct draw_prim_info gs_prim_info[TGSI_MAX_VERTEX_STREAMS];
   struct draw_vertex_info fetched_vert_info;
   struct draw_vertex_info vs_vert_info;
   struct draw_vertex_info gs_vert_info[TGSI_MAX_VERTEX_STREAMS];
   struct draw_vertex_info *vert_info;
   struct draw_prim_info ia_prim_info;
   struct draw_vertex_info ia_vert_info;
   const struct draw_prim_info *prim_info = in_prim_info;
   bool free_prim_info = false;
   unsigned opt = fpme->opt;
   int num_vertex_streams = 1;
   bool clipped = false, need_pipeline = false;

   fetched_vert_info.count = fetch_info->count;
   fetched_vert_info.vertex_size = fpme->vertex_size;
   fetched_vert_info.stride = fpme->vertex_size;
   const unsigned block = block_size(fpme, fetch_info->count);
   fetched_vert_info.verts = get_vertices(fpme, 0, fpme->vertex_size * align(block, 4) +
                                                   DRAW_EXTRA_VERTICES_PADDING);
   if (!fetched_vert_info.verts) {
      assert(0);
      return;
   }
   if (draw->collect_statistics) {
      draw->statistics.ia_vertices += prim_info->count;
      draw->statistics.ia_primitives +=
         u_decomposed_prims_for_vertices(prim_info->prim, fetch_info->count);
      draw->statistics.vs_invocations += fetch_info->count;
   }

   vert_info = &fetched_vert_info;

   /* Fetch and run the shader.
    * Need fetch info to get vertex id correct.
    */
   if (fpme->opt & PT_SHADE) {
      if (!draw_vertex_shader_run(fpme, vshader,
                                  draw->pt.user.constants[MESA_SHADER_VERTEX],
                                  fetch_info,
                                  vert_info,
                                  block,
                                  &vs_vert_info,
                                  /* Nobody wants the position from before */
                                  !gshader && !draw->so.num_targets &&
                                  !draw_prim_assembler_is_required(draw, prim_info, vert_info),
                                  &clipped, &need_pipeline))
         return;

      put_vertices(fpme, vert_info->verts);
      vert_info = &vs_vert_info;
   } else {
      fetch(fpme->fetch, fetch_info, 0, fetch_info->count, (char *)fetched_vert_info.verts);
   }

   /* Finished with fetch:
    */
   fetch_info = NULL;

   if ((fpme->opt & PT_SHADE) && gshader) {
      draw_geometry_shader_run(draw, gshader,
                               draw->pt.user.constants[MESA_SHADER_GEOMETRY],
                               vert_info,
                               prim_info,
                               &vshader->info,
                               NULL,
                               gs_vert_info,
                               gs_prim_info);

      put_vertices(fpme, vert_info->verts);
      vert_info = &gs_vert_info[0];
      prim_info = &gs_prim_info[0];
      num_vertex_streams = gshader->num_vertex_streams;

      /*
       * pt emit can only handle ushort number of vertices (see
       * render->allocate_vertices).
       * vsplit guarantees there's never more than 4096, however GS can
       * easily blow this up (by a factor of 256 (or even 1024) max).
       */
      if (vert_info->count > 65535) {
         opt |= PT_PIPELINE;
      }
   } else {
      if (draw_prim_assembler_is_required(draw, prim_info, vert_info)) {
         draw_prim_assembler_run(draw, prim_info, vert_info,
                                 &ia_prim_info, &ia_vert_info);

         if (ia_vert_info.count) {
            put_vertices(fpme, vert_info->verts);
            vert_info = &ia_vert_info;
            prim_info = &ia_prim_info;
            free_prim_info = true;
         }
      }
   }
   if (prim_info->count == 0) {
//      debug_printf("GS/IA didn't emit any vertices!\n");

      put_vertices(fpme, vert_info->verts);
      if (free_prim_info) {
         FREE(prim_info->primitive_lengths);
      }
      return;
   }


   /* Stream output needs to be done before clipping.
    *
    * XXX: Stream output surely needs to respect the prim_info->elt
    *      lists.
    */
   draw_pt_so_emit(fpme->so_emit, num_vertex_streams, vert_info, prim_info);

   /* rasterization stream selection */
   if ((fpme->opt & PT_SHADE) && gshader) {
      unsigned rs = draw->rasterizer->rasterization_stream;
      if (rs < gshader->num_vertex_streams) {
         vert_info = &gs_vert_info[rs];
         prim_info = &gs_prim_info[rs];
      }
   }

   draw_stats_clipper_primitives(draw, prim_info);

   /*
    * if there's no position, need to stop now, or the latter stages
    * will try to access non-existent position output.
    */
   if (draw_current_shader_position_output(draw) != -1) {
      if (clipped ? need_pipeline : draw_pt_post_vs_run(fpme->post_vs, vert_info, prim_info)) {
         opt |= PT_PIPELINE;
      }

      /* Do we need to run the pipeline?
       */
      draw_pt_choose_variant(draw, vert_info);
      if (opt & PT_PIPELINE) {
         pipeline(fpme, vert_info, prim_info);
      }
      else {
         emit(fpme->emit, vert_info, prim_info);
      }
   }
   put_vertices(fpme, vert_info->verts);
   if (free_prim_info) {
      FREE(prim_info->primitive_lengths);
   }
}


static inline unsigned
prim_type(unsigned prim, unsigned flags)
{
   if (flags & DRAW_LINE_LOOP_AS_STRIP)
      return MESA_PRIM_LINE_STRIP;
   else
      return prim;
}


static void
fetch_pipeline_run(struct draw_pt_middle_end *middle,
                   unsigned start,
                   const unsigned *fetch_elts,
                   unsigned fetch_count,
                   const uint16_t *draw_elts,
                   unsigned draw_count,
                   unsigned prim_flags)
{
   struct fetch_pipeline_middle_end *fpme = fetch_pipeline_middle_end(middle);
   struct draw_fetch_info fetch_info;
   struct draw_prim_info prim_info;

   fetch_info.linear = false;
   fetch_info.start = start;
   fetch_info.elts = fetch_elts;
   fetch_info.count = fetch_count;

   prim_info.linear = false;
   prim_info.start = start - fpme->draw->start_index;
   prim_info.count = draw_count;
   prim_info.elts = draw_elts;
   prim_info.prim = prim_type(fpme->input_prim, prim_flags);
   prim_info.flags = prim_flags;
   prim_info.primitive_count = 1;
   prim_info.primitive_lengths = &draw_count;

   fetch_pipeline_generic(middle, &fetch_info, &prim_info);
}


static void
fetch_pipeline_linear_run(struct draw_pt_middle_end *middle,
                          unsigned start,
                          unsigned count,
                          unsigned prim_flags)
{
   struct fetch_pipeline_middle_end *fpme = fetch_pipeline_middle_end(middle);
   struct draw_fetch_info fetch_info;
   struct draw_prim_info prim_info;

   fetch_info.linear = true;
   fetch_info.start = start;
   fetch_info.count = count;
   fetch_info.elts = NULL;

   prim_info.linear = true;
   prim_info.start = start - fpme->draw->start_index;
   prim_info.count = count;
   prim_info.elts = NULL;
   prim_info.prim = prim_type(fpme->input_prim, prim_flags);
   prim_info.flags = prim_flags;
   prim_info.primitive_count = 1;
   prim_info.primitive_lengths = &count;

   fetch_pipeline_generic(middle, &fetch_info, &prim_info);
}


static bool
fetch_pipeline_linear_run_elts(struct draw_pt_middle_end *middle,
                               unsigned start,
                               unsigned count,
                               const uint16_t *draw_elts,
                               unsigned draw_start,
                               unsigned draw_count)
{
   struct fetch_pipeline_middle_end *fpme = fetch_pipeline_middle_end(middle);
   struct draw_fetch_info fetch_info;
   struct draw_prim_info prim_info;

   fetch_info.linear = true;
   fetch_info.start = start;
   fetch_info.count = count;
   fetch_info.elts = NULL;

   prim_info.linear = false;
   prim_info.start = draw_start - fpme->draw->start_index;
   prim_info.count = draw_count;
   prim_info.elts = draw_elts;
   prim_info.prim = fpme->input_prim;
   prim_info.flags = 0;
   prim_info.primitive_count = 1;
   prim_info.primitive_lengths = &draw_count;

   fetch_pipeline_generic(middle, &fetch_info, &prim_info);

   return true;
}


static void
fetch_pipeline_finish(struct draw_pt_middle_end *middle)
{
   /* nothing to do */
}


static void
fetch_pipeline_destroy(struct draw_pt_middle_end *middle)
{
   struct fetch_pipeline_middle_end *fpme = fetch_pipeline_middle_end(middle);

   if (fpme->fetch)
      draw_pt_fetch_destroy(fpme->fetch);

   if (fpme->emit)
      draw_pt_emit_destroy(fpme->emit);

   if (fpme->so_emit)
      draw_pt_so_emit_destroy(fpme->so_emit);

   if (fpme->post_vs)
      draw_pt_post_vs_destroy(fpme->post_vs);

   align_free(fpme->spare[0].memory);
   align_free(fpme->spare[1].memory);

   FREE(middle);
}


struct draw_pt_middle_end *
draw_pt_fetch_pipeline_or_emit(struct draw_context *draw)
{
   struct fetch_pipeline_middle_end *fpme =
      CALLOC_STRUCT(fetch_pipeline_middle_end);
   if (!fpme)
      goto fail;

   fpme->base.prepare        = fetch_pipeline_prepare;
   fpme->base.bind_parameters  = fetch_pipeline_bind_parameters;
   fpme->base.run            = fetch_pipeline_run;
   fpme->base.run_linear     = fetch_pipeline_linear_run;
   fpme->base.run_linear_elts = fetch_pipeline_linear_run_elts;
   fpme->base.finish         = fetch_pipeline_finish;
   fpme->base.destroy        = fetch_pipeline_destroy;

   fpme->draw = draw;

   fpme->fetch = draw_pt_fetch_create(draw);
   if (!fpme->fetch)
      goto fail;

   fpme->post_vs = draw_pt_post_vs_create(draw);
   if (!fpme->post_vs)
      goto fail;

   fpme->emit = draw_pt_emit_create(draw);
   if (!fpme->emit)
      goto fail;

   fpme->so_emit = draw_pt_so_emit_create(draw);
   if (!fpme->so_emit)
      goto fail;

   return &fpme->base;

 fail:
   if (fpme)
      fetch_pipeline_destroy(&fpme->base);

   return NULL;
}
