/* SPDX-License-Identifier: MIT */
#pragma once
#include "video.h"

/* MPEG-2 for the media pipeline of the 4 series. A fixed unit of the chip reads the variable-length codes of
 * the slices and starts a program for each macroblock, which does everything else. */
struct umd_media;

/* One picture of a video, as the headers in its stream describe it. */
struct umd_media_picture {
   unsigned width, height; /* In macroblocks. The height is that of the frame, also if this is only a field. */
   unsigned structure;     /* IGFX_VIDEO_TOP, IGFX_VIDEO_BOTTOM, or IGFX_VIDEO_FRAME */
   unsigned type;          /* 1 is an I picture, 2 a P picture, and 3 a B picture. */
   uint16_t codes;         /* f_code, with the horizontal one for the forward direction in the highest digit */
   uint16_t elements;      /* Elements of the picture coding extension, in the bits that DXVA gives them */
   struct umd_yuv *target;
   /* The pictures that this one refers to, for their top and bottom fields. Frames only use the first ones.
    * Pictures without a reference need any one here. */
   struct umd_yuv *forward[2], *backward[2];
};

/* As DXVA_SliceInfo in dxva.h, which wants other headers */
#pragma pack(push, 1)
struct umd_media_slice {
   uint16_t x, y; /* The first macroblock */
   uint32_t bits, location;
   uint8_t start_bit, reserved;
   uint16_t macroblock_bit; /* Counted from the location */
   uint16_t count, scale;
   uint16_t bad;
};
#pragma pack(pop)

struct umd_media *umd_media_create(struct umd_runtime *, struct pipe_screen *);
void umd_media_destroy(struct umd_media *);
/* The first one is for intra macroblocks, the second for all others. Both have the order of the zigzag scan,
 * and the old one stays if there is none. */
void umd_media_matrices(struct umd_media *, const uint16_t intra[64], const uint16_t inter[64]);
/* Everything that was drawn has to be on its way to the GPU already. */
bool umd_media_decode(struct umd_media *, const struct umd_media_picture *, const struct umd_media_slice *slices,
                      unsigned count, const uint8_t *data, unsigned bytes);
