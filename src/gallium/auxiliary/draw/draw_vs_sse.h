/* SPDX-License-Identifier: MIT */

#ifndef DRAW_VS_SSE_H
#define DRAW_VS_SSE_H

#include <stdbool.h>

struct tgsi_token;
struct tgsi_shader_info;
struct draw_buffer_info;
struct tgsi_sampler;
struct vs_sse;

/* NULL if the processor or something in the shader is not supported. The interpreter runs it then. */
struct vs_sse_options {
   bool clamp_color;
   bool clip;               /* Clip test and viewport behind the shader, see vs_sse_clip */
   bool guard_band, half_z;
   unsigned position;       /* Output */
};

struct vs_sse *
vs_sse_create(const struct tgsi_token *tokens, const struct tgsi_shader_info *info,
              const struct vs_sse_options *options);

struct vs_sse_ids {
   unsigned instance;
   int base_vertex;
   unsigned start;          /* First vertex if elts is NULL */
   const unsigned *elts;
   struct tgsi_sampler *sampler;
   bool more;               /* The constants are the same as in the last run. */
};

/* The output then belongs to a vertex_header. Vertices that may be outside go to a function. */
struct vs_sse_clip {
   const float *scale, *translate;
   void (*outside)(void *cookie, void *output, unsigned count);
   void *cookie;
};

/* Input and output have room for a multiple of four vertices. With a clip test, they are not the same
 * and all vectors lie at multiples of 16 bytes. False if there is no memory.
 */
bool
vs_sse_run(struct vs_sse *vs, const void *input, void *output,
           const struct draw_buffer_info *constants, unsigned count,
           unsigned input_stride, unsigned output_stride,
           const struct vs_sse_ids *ids, const struct vs_sse_clip *clip);

void
vs_sse_destroy(struct vs_sse *vs);

#endif
