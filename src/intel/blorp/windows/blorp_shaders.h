/* SPDX-License-Identifier: MIT */
/* In place of the header generated from blorp_shaders.cl, which takes LLVM to build. The other
 * shaders in there are for Vulkan only.
 */
#pragma once

#include "compiler/nir/nir_builder.h"

static inline nir_def *
blorp_check_in_bounds(nir_builder *b, nir_def *rect, nir_def *pos)
{
   nir_def *x = nir_channel(b, pos, 0);
   nir_def *y = nir_channel(b, pos, 1);
   nir_def *in_x = nir_iand(b, nir_uge(b, x, nir_channel(b, rect, 0)),
                            nir_ult(b, x, nir_channel(b, rect, 1)));
   nir_def *in_y = nir_iand(b, nir_uge(b, y, nir_channel(b, rect, 2)),
                            nir_ult(b, y, nir_channel(b, rect, 3)));
   return nir_iand(b, in_x, in_y);
}
