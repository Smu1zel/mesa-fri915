// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include "transport.h"

struct pipe_resource;
struct pipe_screen;

// The driver for the chip, i915 for Gen 3 or crocus for Gen 4 and 5. The transport is copied and
// closed together with the screen, also if this fails.
struct pipe_screen *fri915_screen_create(const struct i915_transport *);
const struct i915_transport *fri915_screen_transport(struct pipe_screen *);
bool fri915_screen_ok(struct pipe_screen *); // No submission has failed so far

struct fri915_surface {
   i915_handle handle;
   unsigned stride;
   bool x_tiles, linear;
};
bool fri915_screen_surface(struct pipe_screen *, struct pipe_resource *, struct fri915_surface *);
// A texture in an allocation of this transport that somebody else made, either linear or with X tiles.
// The last texture of it releases it. If this fails, it still belongs to the caller. Gen 3 takes
// neither an offset nor tiles. With tiles, the stride is a multiple of 512, and the allocation has to
// contain whole rows of tiles, which are 8 lines high.
struct pipe_resource *
fri915_screen_import(struct pipe_screen *, const struct pipe_resource *templ, i915_handle handle,
                     uint64_t bytes, unsigned offset, unsigned stride, bool x_tiles);
