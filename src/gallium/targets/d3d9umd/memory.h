/* SPDX-License-Identifier: MIT */
#pragma once
#include "runtime.h"

struct pipe_resource;
struct pipe_screen;

/* Linear memory that both the CPU and textures of any shape can use. Everything that was drawn
 * with it has to be on its way to the GPU before one of these calls. Needs ddi.h, like runtime.h. */
struct umd_memory;

/* With a description Windows knows it as a surface, so that the display can show it. */
struct umd_memory *umd_memory_create(struct pipe_screen *, unsigned bytes, unsigned pitch, struct umd_runtime *,
                                     const struct umd_surface *);
void umd_memory_destroy(struct umd_memory *);
void *umd_memory_map(struct umd_memory *, bool write); /* Waits */
void umd_memory_unmap(struct umd_memory *);
bool umd_memory_busy(struct umd_memory *);
D3DKMT_HANDLE umd_memory_handle(const struct umd_memory *);
struct pipe_resource *umd_memory_texture(struct umd_memory *, const struct pipe_resource *templ, unsigned offset,
                                         unsigned pitch);
