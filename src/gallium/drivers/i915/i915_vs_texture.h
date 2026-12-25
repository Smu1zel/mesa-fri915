/* SPDX-License-Identifier: MIT */

#ifndef I915_VS_TEXTURE_H
#define I915_VS_TEXTURE_H

struct i915_context;
struct i915_texture;
struct pipe_transfer;

void i915_vs_textures_init(struct i915_context *i915);
void i915_vs_textures_destroy(struct i915_context *i915);

void i915_vs_textures_prepare(struct i915_context *i915);

void i915_vs_texture_written(struct i915_texture *tex, const struct pipe_transfer *transfer,
                             const void *map);

#endif
