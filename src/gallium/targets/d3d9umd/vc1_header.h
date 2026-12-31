/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The headers of VC-1 pictures in the Advanced Profile (SMPTE 421M). The bitstream engine of the 4 series only reads
 * macroblocks, so everything in front of them has to be taken apart by the driver. That includes the bitplanes, which
 * hold one flag for each macroblock and have a coding of their own. */

/* What the headers of the sequence and of the entry point say. Programs pass it on with every picture. */
struct vc1_sequence {
   bool interlaced, progressive_segmented, pulldown, frame_counter, interpolation, postprocessing;
   bool pan_scan, reference_distance, loop_filter, fast_chroma, extended_vectors, extended_differences;
   bool variable_transform, overlap;
   uint8_t dquant, quantizer; /* Two bits each */
};

/* How a frame is coded, and the types of pictures. The numbers are those that the engine uses. */
enum vc1_coding { VC1_PROGRESSIVE, VC1_INTERLACED_FRAME, VC1_FIELDS };
enum vc1_type { VC1_I, VC1_P, VC1_B, VC1_BI, VC1_SKIPPED };
enum vc1_motion { VC1_MIXED, VC1_ONE_VECTOR, VC1_HALF_SAMPLES, VC1_HALF_SAMPLES_BILINEAR };

/* Bits for each macroblock in a byte of the planes. Their meaning depends on the type of the picture. */
enum {
   VC1_FIELD_TRANSFORM = 1, VC1_AC_PREDICTION = 2, VC1_OVERLAP = 4, /* I and BI pictures */
   VC1_DIRECT = 1,                                                 /* B pictures */
   VC1_SKIP = 2,                                                   /* P and B pictures */
   VC1_FOUR_VECTORS = 4,                                           /* P pictures */
   VC1_FORWARD = 4,                                                /* Fields of B pictures */
};

/* Changes the brightness of a reference before it is used */
struct vc1_intensity {
   bool used;
   uint8_t scale, shift; /* As they are in the stream, with six bits each */
};

struct vc1_header {
   /* These also hold for the second field, whose header does not repeat them. */
   enum vc1_coding coding;
   uint8_t field_types;     /* The types of both fields in one number, as in the stream */
   bool top_first, rounding;
   uint8_t reference_distance;
   uint8_t scale;           /* Where a B picture is between its references, in units of 1/256 */

   enum vc1_type type;
   uint8_t quantizer_index, quantizer;
   bool half_step, uniform;
   uint8_t alternative_quantizer, alternative_kind, alternative_edges; /* As the engine takes them */
   uint8_t overlap;         /* 0 is by the quantizer alone, 2 for all macroblocks, and 3 by the bitplane */
   bool two_references, same_parity; /* For fields. The second one tells which field it is if there is only one. */
   uint8_t vector_range, difference_range;
   enum vc1_motion motion;
   struct vc1_intensity intensity[2]; /* For the top and the bottom field of the reference */
   bool four_vectors;       /* Allowed in an interlaced frame */
   uint8_t vector_table, four_vector_table, two_vector_table, mode_table, coded_table;
   bool one_transform;      /* The whole picture uses the same size */
   uint8_t transform;
   uint8_t luma_table, chroma_table;
   bool dc_table;
   uint8_t raw;             /* The planes that are not here, but between the macroblocks */
   uint8_t coded;           /* The planes that are here */
   unsigned bits;           /* The length of the header, in the bytes as they are in the stream */
};

/* Reads the header of a picture, or that of the second field after the one of the first. The size is that of the picture in
 * macroblocks, and the planes need a byte for each of them. Returns false if the data is damaged. */
bool vc1_read_picture(struct vc1_header *, const struct vc1_sequence *, bool second_field, unsigned width, unsigned height,
                      uint8_t *planes, const uint8_t *data, unsigned bytes);

/* Reads the header of a slice, which may repeat that of the picture. Returns its length in bits, or 0 if it is damaged.
 * The planes are overwritten with the same contents. */
unsigned vc1_read_slice(const struct vc1_header *, const struct vc1_sequence *, bool second_field, unsigned width,
                        unsigned height, uint8_t *planes, const uint8_t *data, unsigned bytes, unsigned *row);
