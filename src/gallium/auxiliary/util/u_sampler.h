/**************************************************************************
 *
 * Copyright 2010 VMware, Inc.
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


#ifndef U_SAMPLER_H
#define U_SAMPLER_H


#include "pipe/p_defines.h"
#include "util/format/u_formats.h"
#include "pipe/p_state.h"

#ifdef __cplusplus
extern "C" {
#endif


void
u_sampler_view_default_template(struct pipe_sampler_view *view,
                                const struct pipe_resource *texture,
                                enum pipe_format format);

/**
 * Apply the anisotropy that the user prefers to that of the program: 0 keeps the sampler as it
 * is, 1 turns anisotropic filtering off, and everything else is the new maximum.
 *
 * Samplers without mipmaps stay as they are, because menus, videos, and postprocessing use them
 * and would only become slower, or blurred. Shadow maps need their own filter.
 */
static inline void
u_sampler_override_anisotropy(struct pipe_sampler_state *state, unsigned anisotropy)
{
   if (anisotropy == 1)
      state->max_anisotropy = 0;
   else if (anisotropy && state->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
            state->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
            state->compare_mode == PIPE_TEX_COMPARE_NONE && !state->min_4x4 && !state->mag_4x4)
      state->max_anisotropy = anisotropy;
}

#ifdef __cplusplus
} /* extern "C" { */
#endif

#endif /* U_SAMPLER_H */
