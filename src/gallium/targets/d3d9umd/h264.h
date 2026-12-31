/* SPDX-License-Identifier: MIT */
#pragma once
#include "video.h"

/* H.264 for the 4 series. The bitstream engine of the chip reads the slices, and programs on the 3D engine draw
 * the macroblocks and smooth their edges. Needs ddi.h, like runtime.h. */
struct umd_h264;

/* The structures of DXVA 2 as in dxva.h, which wants other headers. An entry is the number of a surface or of a
 * reference in the lower seven bits, with a flag in the highest one, or 0xff if there is none. */
#pragma pack(push, 1)
struct umd_h264_picture {
   uint16_t width_minus1, height_minus1; /* In macroblocks. The height is that of the frame, also for a field. */
   uint8_t current;                      /* The flag means the bottom field. */
   uint8_t reference_count;
   uint16_t flags;                       /* UMD_H264_* */
   uint8_t luma_depth_minus8, chroma_depth_minus8;
   uint16_t reserved;
   uint32_t report;
   uint8_t references[16];               /* The flag means a long-term reference. */
   int32_t order[2];                     /* The picture order counts of the top and the bottom field */
   int32_t reference_order[16][2];
   int8_t init_qs_minus26, chroma_qp_offset, second_chroma_qp_offset;
   uint8_t continuation;                 /* Whether everything below is valid */
   int8_t init_qp_minus26;
   uint8_t active_minus1[2], reserved_a;
   uint16_t frame_numbers[16];
   uint32_t used_fields;                 /* Two bits for each reference: its top and its bottom field */
   uint16_t missing_frames, frame_number;
   uint8_t frame_number_bits, order_type, order_bits, order_delta_zero;
   uint8_t direct_8x8, cabac, order_present, slice_groups_minus1, slice_group_type;
   uint8_t deblocking_control, redundant_pictures, reserved_b;
   uint16_t slice_group_rate_minus1;
   uint8_t slice_groups[810];
};

struct umd_h264_matrices {
   uint8_t small[6][16], large[2][64]; /* In the order of the zigzag scan */
};

struct umd_h264_slice {
   uint32_t location, bytes; /* With the start code */
   uint16_t bad;
   uint16_t first, count;    /* Macroblocks */
   uint16_t bit;             /* Where the macroblocks begin, counted from behind the first byte of the slice */
   uint8_t type, luma_denominator, chroma_denominator, active_minus1[2];
   int8_t alpha_offset, beta_offset;
   uint8_t reserved;
   uint8_t lists[2][32];     /* Entries with the number of a reference. The flag means the bottom field. */
   int16_t weights[2][32][3][2]; /* For Y, Cb, and Cr, first the weight and then the offset */
   int8_t qs_delta, qp_delta;
   uint8_t redundant, spatial_direct, cabac_init, deblocking;
   uint16_t id;
};

struct umd_h264_status {
   uint32_t report;  /* The number from the picture. 0 means that there is no report here. */
   uint8_t current, field;
   uint8_t function; /* 1 is decoding. */
   uint8_t buffer;   /* 0xff means all of them. */
   uint8_t status;   /* 0 is good, and 2 is a significant problem. */
   uint8_t reserved;
   uint16_t macroblocks; /* 0xffff means that the driver has no estimate. */
};
#pragma pack(pop)

/* The flags of a picture */
enum {
   UMD_H264_FIELD = 1 << 0,
   UMD_H264_MBAFF = 1 << 1,
   UMD_H264_COLOR_TRANSFORM = 1 << 2,
   UMD_H264_CHROMA_SHIFT = 4, /* Two bits: 0 is only gray, and 1 is 4:2:0. */
   UMD_H264_REFERENCE = 1 << 6,
   UMD_H264_CONSTRAINED_INTRA = 1 << 7,
   UMD_H264_WEIGHTED = 1 << 8,
   UMD_H264_BIPREDICTION_SHIFT = 9, /* Two bits: 1 is explicit, and 2 is implicit. */
   UMD_H264_FRAMES_ONLY = 1 << 12,
   UMD_H264_TRANSFORM_8X8 = 1 << 13,
};

/* The tables of the programs have room for no more. */
enum { UMD_H264_MAX_COLUMNS = 128, UMD_H264_MAX_ROWS = 80, UMD_H264_MAX_MACROBLOCKS = 8192 };

struct umd_h264 *umd_h264_create(struct umd_runtime *, struct pipe_screen *);
void umd_h264_destroy(struct umd_h264 *);
/* What the program sends for one picture, which may arrive in several parts */
void umd_h264_begin(struct umd_h264 *);
void umd_h264_picture(struct umd_h264 *, const struct umd_h264_picture *);
void umd_h264_matrices(struct umd_h264 *, const struct umd_h264_matrices *);
bool umd_h264_slices(struct umd_h264 *, const struct umd_h264_slice *, unsigned count, const uint8_t *data, unsigned bytes);
/* Draws it. The surfaces are those that the numbers of the references mean, and some may be missing.
 * Everything that was drawn has to be on its way to the GPU already. */
bool umd_h264_end(struct umd_h264 *, struct umd_yuv *target, struct umd_yuv *const *surfaces, unsigned count);
void umd_h264_forget(struct umd_h264 *, const struct umd_yuv *);
/* Fills the list with the pictures that the chip has finished since the last call, the oldest first. */
void umd_h264_report(struct umd_h264 *, struct umd_h264_status *, unsigned count);
