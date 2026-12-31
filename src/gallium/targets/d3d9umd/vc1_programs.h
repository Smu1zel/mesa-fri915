/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The programs that draw the macroblocks of VC-1 on the 4 series, and what they expect from the driver */
enum vc1_program {
   VC1_DRAW_PROGRESSIVE,
   VC1_DRAW_FRAME_P,         /* Interlaced frames. I pictures can use either one. */
   VC1_DRAW_FRAME_B,
   VC1_DRAW_FIELD_P,
   VC1_DRAW_FIELD_B,
   /* The loop filter, in the order that the standard wants: each step needs the results of the one before for the whole picture. */
   VC1_FILTER_ROWS,          /* The edges between rows of blocks */
   VC1_FILTER_INNER_ROWS,    /* Those in the middle of blocks */
   VC1_FILTER_COLUMNS,
   VC1_FILTER_INNER_COLUMNS,
   VC1_FILTER_FRAME_ROWS,    /* All rows in interlaced frames, where each row of macroblocks has to wait for the one above */
   VC1_FILTER_FRAME_COLUMNS, /* And all columns, from the left to the right */
   VC1_REPEAT_COLUMN,        /* Repeats the last column of a picture up to the next multiple of four samples */
   VC1_OVERLAP_COLUMNS,      /* Overlap smoothing of the differences, first across the edges between columns of blocks */
   VC1_OVERLAP_ROWS,
   VC1_OVERLAP_FINISH,       /* And then the picture gets them. */
   VC1_COPY,                 /* Copies a picture, and can change the range of its samples */
   VC1_WIDEN,                /* The same with twice the width */
   VC1_HEIGHTEN,             /* And with twice the height */
   VC1_PROGRAMS,
   VC1_PASSES = VC1_PROGRAMS - VC1_FILTER_ROWS,
};

/* Places in the binding table of the programs that draw. Each one stands for a surface with Y, and one with pairs of U and V. */
enum {
   VC1_TARGET = 0,
   VC1_FROM_FRAMES = 2, /* The forward picture and then the backward one */
   VC1_FROM_FIELDS = 6, /* The top and the bottom field of the forward picture, and then those of the backward one */
   VC1_KEEP_DIFFERENCES = 14,
   VC1_REFERENCES = VC1_KEEP_DIFFERENCES - VC1_FROM_FRAMES,
   VC1_DRAW_SURFACES = 16,
};
/* And of the other programs: the picture that they change, and then its fields for the loop filter, the differences for overlap smoothing, or
 * the source of a copy */
enum { VC1_FILTER_FIELDS = 2, VC1_DIFFERENCES = 2, VC1_SOURCE = 2, VC1_PASS_SURFACES = 6 };

/* Differences have 16 bits. This one stands for a sample that overlap smoothing does not touch. */
enum { VC1_NO_DIFFERENCE = -32768 };

/* How to calculate samples between those of the reference. The first step works on columns of four samples, and the second one on
 * rows of four results. Each multiplies with its factors, adds half of the divisor, or a little less, and shifts. */
struct vc1_filter {
   int8_t columns[4], rows[4];
   int16_t round_columns, shift_columns, round_rows, shift_rows;
};

/* The number of lines behind the first one that a program can read at once */
enum { VC1_LUMA_LINES = 18, VC1_CHROMA_LINES = 8 };

/* What the programs get, in bytes */
struct vc1_constants {
   struct vc1_filter filters[16]; /* By the quarters of a sample, first the vertical ones and then the horizontal ones */
   uint16_t round_chroma;         /* 8 or 7 */
   uint16_t fast_chroma;          /* 1 if the vectors for the colors only have half samples */
   uint16_t chroma_mask;          /* What is left of these vectors then: all bits, or all but the lowest one */
   uint16_t overlap;              /* 1 if the differences have to be kept for overlap smoothing */
   uint32_t limits[4];            /* The last line at which reading from the forward Y, forward colors, backward Y, and backward colors can
                                   * start without leaving an interlaced picture. All bits are set for a progressive one. */
   int16_t shifts[2];             /* From the lines of this field to those of the top and of the bottom field, in quarters of lines */
   uint32_t intra;                /* The prediction of intra blocks, for four samples */
   uint32_t field_limits[8];      /* The same for reading from fields of a progressive picture: for each direction, Y and the colors of the top
                                   * field, and then those of the bottom one. All bits are set for an interlaced picture. */
};

/* The same for the programs of the loop filter. Besides, each one gets the eight bytes that the bitstream engine wrote about the edges of its
 * macroblock. The programs for overlap smoothing get as much of the inline data of the command for the macroblock instead, and the others a
 * word with its place. */
struct vc1_filter_constants {
   uint16_t luma[16], chroma[16]; /* The bit of the edge data for each sample along an edge */
   uint16_t quantizer;
   uint16_t reserved[15];
   uint16_t fields[16];           /* The bits for the columns in an interlaced frame, with the top field first */
};

struct vc1_overlap_constants {
   uint16_t round[8], round_pairs[8]; /* By the number of the line or of the column. For the colors, there are two values for each one. */
   uint16_t reserved[48];
};

struct vc1_copy_constants {
   int16_t scale[2], shift[2];    /* For Y and for the colors, in units of 1/64. The second ones have half of a unit for rounding. */
   int16_t reserved[60];
};

struct vc1_programs {
   uint32_t *words; /* To be freed by the caller */
   unsigned bytes, start[VC1_PROGRAMS];
};

bool vc1_programs_create(struct vc1_programs *, unsigned pci_id);
/* Fills the filters for a picture with this rounding (0 or 1). */
void vc1_fill_filters(struct vc1_filter filters[16], bool bilinear, unsigned rounding);
void vc1_fill_filter_constants(struct vc1_filter_constants *, unsigned quantizer);
void vc1_fill_overlap_constants(struct vc1_overlap_constants *);
