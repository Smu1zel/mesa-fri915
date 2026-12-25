// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>

struct i915_winsys;

// The store belongs to the whole program. The last one to close it frees it.
void i915_wddm_open_shaders(void);
void i915_wddm_close_shaders(void);
void *i915_wddm_load_shader(struct i915_winsys *, const uint8_t key[32], size_t *size); // For free()
void i915_wddm_store_shader(struct i915_winsys *, const uint8_t key[32], const void *data, size_t size);
