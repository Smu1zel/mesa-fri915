/* SPDX-License-Identifier: MIT */
#pragma once
#include "runtime.h"
#include "pipe/p_state.h"

struct umd_memory;
struct pipe_context;
struct pipe_screen;

/* YUV surfaces, decoders for MPEG-2 and H.264, and video processors (DXVA 2).
 * Needs ddi.h, like runtime.h. */

/* ---- Surfaces ---- */

/* One linear buffer with all planes. The rows of the first one come first. */
struct umd_yuv;

bool umd_yuv_format(D3DDDIFORMAT format);
/* The display can show one that belongs to an overlay, so it needs a description for the kernel driver. */
struct umd_yuv *umd_yuv_create(struct umd_runtime *, struct pipe_screen *, D3DDDIFORMAT, unsigned width,
                               unsigned height, bool overlay);
struct umd_memory *umd_yuv_memory(const struct umd_yuv *);
/* Where Y, U, and V of an IMC3 surface begin. All of them have the same pitch. In an NV12 surface, the place of V is the
 * one of the pairs of U and V. */
struct umd_yuv_planes { unsigned offset[3], pitch; };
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

/* ---- Decoding ---- */

struct umd_decoder;

struct umd_decode_data {
   D3DDDIFORMAT type; /* Picture parameters, macroblocks, residuals, matrices, slices, or their bits */
   const uint8_t *data;
   unsigned bytes, macroblocks;
};

struct umd_decoder *umd_decoder_create(struct umd_runtime *, struct pipe_screen *, const GUID *);
void umd_decoder_destroy(struct umd_decoder *);
void umd_decoder_target(struct umd_decoder *, struct umd_yuv *);
/* The surfaces that were created together with the target. A picture may refer to one that was not decoded. */
void umd_decoder_surfaces(struct umd_decoder *, struct umd_yuv *const *, unsigned count);
void umd_decoder_begin(struct umd_decoder *);
void umd_decoder_forget(struct umd_decoder *, const struct umd_yuv *);
HRESULT umd_decoder_execute(struct umd_decoder *, const struct umd_decode_data *, unsigned count);
/* The picture is complete. */
HRESULT umd_decoder_end(struct umd_decoder *);
/* Functions beyond decoding. The only one so far tells which pictures of H.264 and VC-1 are done. */
HRESULT umd_decoder_extension(struct umd_decoder *, unsigned function, void *out, unsigned bytes);

/* ---- Drawing ---- */

/* Has a context of its own, which leaves the state of the program alone. Whoever uses it
 * flushes the other context before. */
struct umd_blender;

struct umd_blender *umd_blender_create(struct pipe_screen *screen);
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

/* What the chip can decode. Of MPEG-2, it does either the motion compensation or everything from the slices on. For VC-1, programs can choose. */
enum { UMD_MPEG2_MOTION = 1, UMD_MPEG2_SLICES = 2, UMD_H264 = 4, UMD_VC1 = 8, UMD_VC1_MACROBLOCKS = 16 };

/* False if the question is about something else */
bool umd_video_caps(const D3DDDIARG_GETCAPS *arg, unsigned decoders);
/* The format of the surfaces for a decoder, or D3DDDIFMT_UNKNOWN if it is not one of these */
D3DDDIFORMAT umd_decoder_format(const GUID *, unsigned decoders);
