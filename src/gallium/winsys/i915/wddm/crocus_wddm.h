// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include "transport.h"

struct pipe_resource;
struct pipe_screen;

// The driver for Gen 4 and 5. It talks to a number like to a file of Linux, see crocus_wddm.c.
// The transport is copied and closed together with the screen, also if this fails.
struct pipe_screen *crocus_wddm_create(const struct i915_transport *);
const struct i915_transport *crocus_wddm_transport(int fd);
int crocus_wddm_ok(int fd); // No submission has failed so far

// Wraps an allocation that somebody else created. The result goes into a winsys_handle of
// WINSYS_HANDLE_TYPE_SHARED. As long as a texture made from it exists, it is the same every time.
// The last one releases the allocation. A stride means that the allocation has X tiles.
unsigned crocus_wddm_import(int fd, i915_handle handle, uint64_t bytes, unsigned tile_stride);
void crocus_wddm_forget(int fd, i915_handle handle); // If no texture came out of it
// The memory behind a texture
struct fri915_surface;
bool crocus_wddm_surface(int fd, struct pipe_resource *, struct fri915_surface *);
