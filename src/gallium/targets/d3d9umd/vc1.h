/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* What programs send for VC-1: the structures of DXVA 2 as in dxva.h, which wants other headers. They were made for older
 * standards, so most of the names there do not tell what VC-1 uses them for. The names here do. */
#pragma pack(push, 1)
struct umd_vc1_picture {
   uint16_t target, smoothed;       /* Numbers of surfaces */
   uint16_t forward, backward;      /* The same for the references, or 0xffff */
   uint16_t width_minus1, height_minus1; /* In samples, or in macroblocks without UMD_VC1_ADVANCED. The height is that of the frame, also
                                          * for a field. */
   uint8_t block_sizes[5];
   uint8_t structure;               /* 1 and 2 are the top and the bottom field, and 3 is a frame. */
   uint8_t second_field, intra, bidirectional;
   uint8_t profile;                 /* UMD_VC1_* */
   uint8_t precision, chroma;
   uint8_t report[2];               /* The high byte comes first. */
   uint8_t readback, rounding;
   uint8_t entry;                   /* UMD_VC1_* from the header of the entry point */
   uint8_t quantizer;               /* The upper two bits are from the entry point, too. */
   uint8_t interlaced, filters;
   uint8_t sequence;                /* UMD_VC1_* from the header of the sequence */
   uint8_t vectors4, range_mapping, enlargement, resampling, step;
   uint16_t luma, chroma_scale;     /* Intensity compensation */
   uint8_t concealment[2];
};

struct umd_vc1_slice {
   uint16_t column, row;
   uint32_t bits, location;         /* With the start code. The location is in bytes. */
   uint8_t start_bit, reserved;
   uint16_t macroblock_bit;         /* Behind the headers. 0xffff means a skipped picture, which has no macroblocks. */
   uint16_t count, step, bad;
};

struct umd_vc1_status {
   uint16_t report;                 /* The number from the picture. 0 means that there is no report here. */
   uint16_t target, smoothed;
   uint8_t structure, buffer;       /* 0xff means all buffers. */
   uint8_t status, reserved;        /* 0 is good, and 2 is a significant problem. */
   uint16_t macroblocks;            /* 0xffff means that the driver has no estimate. */
};
#pragma pack(pop)

enum {
   UMD_VC1_ADVANCED = 1 << 3,       /* In the profile */

   UMD_VC1_TRANSFORMS = 1 << 0,     /* In the entry */
   UMD_VC1_DQUANT_SHIFT = 1,        /* Two bits */
   UMD_VC1_EXTENDED_VECTORS = 1 << 3,
   UMD_VC1_FAST_CHROMA = 1 << 4,
   UMD_VC1_LOOP_FILTER = 1 << 5,
   UMD_VC1_REFERENCE_DISTANCE = 1 << 6,
   UMD_VC1_PAN_SCAN = 1 << 7,

   UMD_VC1_OVERLAP = 1 << 6,        /* In the filters */

   UMD_VC1_EXTENDED_DIFFERENCES = 1 << 0, /* In the sequence */
   UMD_VC1_SEGMENTED = 1 << 1,
   UMD_VC1_INTERPOLATION = 1 << 3,
   UMD_VC1_FRAME_COUNTER = 1 << 4,
   UMD_VC1_INTERLACED = 1 << 5,
   UMD_VC1_PULLDOWN = 1 << 6,
   UMD_VC1_POSTPROCESSING = 1 << 7,
};

/* In the older mode, the program undoes the variable-length codes with the processor, and sends macroblocks instead of slices. Such a picture
 * has the same structure, but these members have another meaning. */
enum {
   UMD_VC1_INTENSITY = 1 << 4,      /* In the profile */
   UMD_VC1_HALF_CHROMA = 1 << 0,    /* In the precision */
   UMD_VC1_BILINEAR = 1 << 3,
   UMD_VC1_FRAME_OF_FIELDS = 2,     /* In "interlaced" */
   UMD_VC1_FILTER_EDGES = 1 << 1,   /* In the filters */
   UMD_VC1_REDUCED_RANGE = 1 << 5,  /* In the filters. The samples have half of their range. */
   UMD_VC1_WIDEN = 1 << 0,          /* In the enlargement. The picture for the screen has twice the width, but not the one for the references. */
   UMD_VC1_HEIGHTEN = 1 << 1,
   UMD_VC1_STRENGTH = 31,           /* In the step. The strength of the loop filter */
};
/* The sizes for a macroblock at most, in bytes */
enum { UMD_VC1_COMMAND_BYTES = 32, UMD_VC1_COEFFICIENT_BYTES = 1536, UMD_VC1_EDGE_BYTES = 6 };
