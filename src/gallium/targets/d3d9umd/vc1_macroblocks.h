/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vc1_header.h"

/* The older mode of DXVA 2 for VC-1, in which the program undoes the variable-length codes with the processor. It sends the macroblocks with
 * their vectors and coefficients. The chip has a mode with almost the same format, so a command for it is mostly a copy. The names in dxva.h
 * are DXVA_MBctrl_P_OffHostIDCT_1 and DXVA_TCoefSingle. */
#pragma pack(push, 1)
struct vc1_macroblock {
   uint16_t address, type;
   uint32_t location;    /* Of the first coefficient, in units of four bytes. The upper eight bits are zero. */
   uint16_t pattern;     /* Which blocks have coefficients, and which ones are intra */
   uint8_t sizes[6];     /* The size of the transforms in each block, and which of them have coefficients */
   int16_t vectors[4][2]; /* Missing in I pictures */
};
#pragma pack(pop)
enum { VC1_MACROBLOCK_BYTES = 32, VC1_INTRA_MACROBLOCK_BYTES = 16 };

/* The length of a command, and the most coefficients in a macroblock, both in units of four bytes */
enum { VC1_COMMAND_WORDS = 13, VC1_MOST_COEFFICIENTS = 384 };

/* What the macroblocks have in common */
struct vc1_macroblocks {
   enum vc1_coding coding;
   bool intra, backward;       /* The types of pictures: I, and B */
   bool bottom, fast_chroma;
   bool overlap;               /* Whether the edges between intra blocks are smoothed */
   unsigned width, height;     /* Of the picture, in macroblocks */
};

/* Writes the command without its first word, and copies the coefficients to a place that the command names in bytes. There are this many of
 * them in the source at most. Returns false if they are damaged. The command is not complete then. */
bool vc1_write_macroblock(const struct vc1_macroblocks *, const struct vc1_macroblock *, const uint32_t *coefficients, unsigned count,
                          uint32_t command[VC1_COMMAND_WORDS], uint32_t *to, unsigned to_bytes);
