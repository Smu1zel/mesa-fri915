/* SPDX-License-Identifier: MIT */
#pragma once
#include "runtime.h"
#include "pipe/p_state.h"

struct umd_memory;
struct pipe_context;
struct pipe_screen;

/* YUV surfaces and video processors (DXVA 2). The decoders are in decoder.h.
 * Needs ddi.h, like runtime.h. */

/* ---- Surfaces ---- */

/* One linear buffer with all planes. The rows of the first one come first. */
struct umd_yuv;

#define UMD_FOURCC(a, b, c, d) ((D3DDDIFORMAT)((a) | (b) << 8 | (c) << 16 | (UINT)(d) << 24))
/* The formats for decoders */
#define UMD_NV12 UMD_FOURCC('N', 'V', '1', '2')
#define UMD_IMC3 UMD_FOURCC('I', 'M', 'C', '3')

bool umd_yuv_format(D3DDDIFORMAT format);
bool umd_yuv_has_format(const struct umd_yuv *, D3DDDIFORMAT format);
/* The display can show one that belongs to an overlay, so it needs a description for the kernel driver. */
struct umd_yuv *umd_yuv_create(struct umd_runtime *, struct pipe_screen *, D3DDDIFORMAT, unsigned width,
                               unsigned height, bool overlay);
struct umd_memory *umd_yuv_memory(const struct umd_yuv *);
/* Where Y, U, and V of an IMC3 surface begin. All of them have the same pitch. In an NV12 surface, the place of V is the
 * one of the pairs of U and V. There is room for this many rows of Y. */
struct umd_yuv_planes { unsigned offset[3], pitch, rows; };
struct umd_yuv_planes umd_yuv_planes(const struct umd_yuv *);
/* Where the display finds the picture */
void umd_yuv_describe(const struct umd_yuv *, IGFX_OVERLAY *);
void umd_yuv_destroy(struct umd_yuv *);
/* Everything that was drawn has to be on its way to the GPU already. */
uint8_t *umd_yuv_map(struct umd_yuv *, bool write, unsigned *pitch);
void umd_yuv_unmap(struct umd_yuv *);
bool umd_yuv_busy(struct umd_yuv *);
/* Between two surfaces of the same format */
void umd_yuv_copy(struct pipe_context *pipe, struct umd_yuv *dst, int x, int y, struct umd_yuv *src, const RECT *from);
/* The same between memory that is laid out like a surface with this pitch and height. */
struct umd_pixels {
   uint8_t *data;
   unsigned pitch, height;
};
void umd_yuv_copy_memory(D3DDDIFORMAT format, struct umd_pixels dst, int x, int y, struct umd_pixels src, const RECT *from);
/* The color is A, Y, U, V from the highest byte down. */
void umd_yuv_fill_memory(D3DDDIFORMAT format, struct umd_pixels dst, const RECT *rect, uint32_t color);

/* ---- Drawing ---- */

/* Has a context of its own, which leaves the state of the program alone. Whoever uses it
 * flushes the other context before. */
struct umd_blender;

/* Not every generation of the chip has been tried with the filters for noise and sharpness and with looking for film. */
struct umd_blender *umd_blender_create(struct pipe_screen *screen, bool filters);
void umd_blender_destroy(struct umd_blender *);
struct pipe_context *umd_blender_context(struct umd_blender *);

struct umd_picture {
   struct umd_yuv *yuv;
   struct pipe_resource *rgb; /* If there is no yuv */
   unsigned level, layer;
};

HRESULT umd_blender_run(struct umd_blender *, const GUID *device, const struct umd_picture *target,
                        const D3DDDIARG_VIDEOPROCESSBLT *, const struct umd_picture *samples);
/* StretchRect to RGB */
HRESULT umd_blender_convert(struct umd_blender *, const struct umd_picture *target, const RECT *to,
                            const struct umd_picture *source, const RECT *from, bool linear);
/* A whole RGB picture, turned counterclockwise by a number of right angles */
HRESULT umd_blender_turn(struct umd_blender *, const struct umd_picture *target, const struct umd_picture *source, unsigned turn);

/* ---- Capabilities ---- */

/* Answers a question about capabilities, and fills the rest of the room for the answer with zeros. Both always return true. */
bool umd_give(const D3DDDIARG_GETCAPS *arg, const void *data, size_t bytes);
bool umd_give_count(const D3DDDIARG_GETCAPS *arg, UINT count);

/* The capabilities that concern video processors, with or without the filters. False if the question is about something else. */
bool umd_video_caps(const D3DDDIARG_GETCAPS *arg, bool filters);
