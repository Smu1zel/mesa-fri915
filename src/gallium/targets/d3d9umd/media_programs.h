/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* The programs that rebuild the macroblocks of MPEG-2 on the 4 series, and what they expect from the driver */

/* One for each way of prediction, first those for frames and then those for fields. The order is that of the
 * number that the fixed unit gives to a macroblock, so the unit can use it without any changes. */
enum { MEDIA_WAYS = 8, MEDIA_PROGRAMS = 2 * MEDIA_WAYS };

/* Places in the binding table. Each one stands for the three surfaces of Y, U, and V. */
enum {
   MEDIA_TARGET = 0,
   MEDIA_FRAMES = 3,  /* The forward picture and then the backward one */
   MEDIA_FIELDS = 9,  /* The top and the bottom field of the forward picture, and then those of the backward one */
   MEDIA_SURFACES = 21,
};

/* What every program gets, in bytes: the matrices of the intra and the other macroblocks by row and column, and
 * the tables of the programs themselves. */
enum { MEDIA_MATRICES = 128, MEDIA_TABLES = 576, MEDIA_CONSTANTS = MEDIA_MATRICES + MEDIA_TABLES };

struct media_programs {
   uint32_t *words; /* To be freed by the caller */
   unsigned bytes, start[MEDIA_PROGRAMS];
   uint8_t tables[MEDIA_TABLES];
};

bool media_programs_create(struct media_programs *, unsigned pci_id);
