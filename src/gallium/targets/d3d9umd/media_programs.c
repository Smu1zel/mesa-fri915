/* SPDX-License-Identifier: MIT */
/* The programs that turn the output of the fixed MPEG-2 unit into pictures: inverse quantization, the inverse
 * DCT, motion compensation, and the sum of both. The unit starts one thread for each macroblock.
 *
 * The layout of what the unit delivers, the messages to the memory, and the DCT with its table follow the shaders
 * in src/shaders/mpeg2/vld of Intel's VA-API driver (https://github.com/intel/intel-vaapi-driver, commit
 * fd727a4e). Those leave out some rules of the standard, ISO/IEC 13818-2, which are here: the rounding, the range,
 * and the mismatch control of the coefficients (7.4), the vectors of the colors (7.6.3.7), and two vectors for one
 * macroblock of a field (7.6.7.3). Their notice:
 *
 * Copyright © 2009 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Zou Nan hai <nanhai.zou@intel.com>
 *    Yan Li <li.l.yan@intel.com>
 *    Liu Xi bin <xibin.liu@intel.com>
 */
#include <stdlib.h>
#include <string.h>
#include "media_programs.h"
#include "dev/intel_device_info.h"
#include "compiler/elk/elk_eu.h"
#include "util/ralloc.h"
#include "util/u_math.h"

/* The registers of 32 bytes. The chip fills the first ones: its own header, the constants, and what the fixed
 * unit found out about the macroblock. The others are free. The prediction and the inverse DCT come one after the
 * other, so they use the same ones for what they do not need afterwards. */
enum {
   THREAD = 0,
   MATRICES = 1,                              /* 8 bits for each coefficient, in two registers for each matrix */
   COSINES = MATRICES + MEDIA_MATRICES / 32,  /* 16 registers: each output has eight factors, all of them twice */
   SCALES = COSINES + 16,                     /* The quantizer scale by its code, linear and then not linear */
   MACROBLOCK = SCALES + 2,
   BLOCKS = MACROBLOCK + 1,                   /* Six blocks of 64 coefficients with 16 bits, by row and column */
   PICTURE = BLOCKS + 24,                     /* 16 lines of Y, 8 half lines of U, and those of V, all in 16 bits */
   QUANTIZER = PICTURE + 24,                  /* The matrix times the scale, 16 bits each */
   REQUEST = QUANTIZER + 4,                   /* The header of a message */
   POSITION,                                  /* Where a prediction is and how it is moved */
   VALUES,
   LINE,

   SAMPLES = LINE + 1,                        /* What a prediction reads: 17 lines of Y, and 9 half ones of U and V */
   SAMPLES_U = SAMPLES + 17, SAMPLES_V = SAMPLES_U + 5,
   SUMS = SAMPLES_V + 5,                      /* 17 lines */

   PRODUCTS = LINE + 1,                       /* 16 registers */
   RESULTS = PRODUCTS + 16,                   /* 8 registers with 32 bits */
   WORDS = RESULTS + 8,                       /* One block */
   WIDE = WORDS + 4,
   CLAMPED = WIDE + 2,
   LEVELS = CLAMPED + 2,
};
_Static_assert(SUMS + 17 <= 128 && LEVELS < 128, "a thread has 128 registers");
_Static_assert(!(RESULTS % 2) && !(WIDE % 2) && !(CLAMPED % 2), "compressed instructions need pairs that start with an even one");

/* The words about the macroblock, in bytes */
enum {
   MB_FLAGS = 2,        /* The kind of DCT, and the fields that the vectors refer to */
   MB_FIELD_DCT = 0x20,
   MB_BOTTOM = 0x1000,  /* For the first forward vector. The first backward, second forward, and second backward follow. */
   MB_QUANTIZER = 8,    /* The code of the scale with its type above it, the coded blocks, and the precision of DC */
   MB_SCALE = 0x3f, MB_CODED = 0xfc0, MB_LAST_CODED = 0x40, MB_PRECISION_SHIFT = 13,
   MB_STRUCTURE = 10,   /* Which field the picture is, or both bits for a frame */
   MB_IN_TOP = 1, MB_IN_BOTTOM = 2,
   MB_X = 12, MB_Y = 14, /* In samples */
   MB_VECTORS = 16,     /* In the same order, horizontal and vertical */
};

/* Registers of POSITION, in bytes */
enum { LUMA_XY = 0, CHROMA_XY = 8, LUMA_VECTOR = 16, CHROMA_VECTOR = 20 };
/* And of VALUES */
enum { SCALE = 0, CODED = 2, LEFT = 4, DC_SHIFT = 6, DC = 8, SHIFT = 16, HALF = 20 };

enum { BLOCK_BYTES = 128, LAST_BLOCK = BLOCKS * 32 + 5 * BLOCK_BYTES };

#define W ELK_REGISTER_TYPE_W
#define UW ELK_REGISTER_TYPE_UW
#define D ELK_REGISTER_TYPE_D
#define UD ELK_REGISTER_TYPE_UD
#define UB ELK_REGISTER_TYPE_UB

/* ---- Instructions ---- */

/* Values without gaps, from a byte of the register file on */
static struct elk_reg at(unsigned nr, unsigned byte, enum elk_reg_type type)
{
   struct elk_reg r = retype(elk_vec8_grf(nr + byte / 32, 0), type);
   r.subnr = byte % 32;
   return r;
}

/* The same value for all channels */
static struct elk_reg one(unsigned nr, unsigned byte, enum elk_reg_type type)
{
   return stride(at(nr, byte, type), 0, 1, 0);
}

/* Every other value: the low halves of wider ones, or room for results that must not be packed */
static struct elk_reg loose(unsigned nr, unsigned byte, enum elk_reg_type type)
{
   return stride(at(nr, byte, type), 16, 8, 2);
}

/* Relative to one of the address registers */
static struct elk_reg indirect(unsigned address, unsigned byte, enum elk_reg_type type)
{
   return stride(retype(elk_vec1_indirect(address, byte), type), 8, 8, 1);
}

/* Two registers need a compressed instruction. */
static elk_inst *emit(struct elk_codegen *p, enum elk_opcode opcode, unsigned channels, struct elk_reg to,
                      struct elk_reg a, struct elk_reg b)
{
   const unsigned step = to.hstride ? 1u << (to.hstride - 1) : 1;
   elk_inst *i = elk_next_insn(p, opcode);
   elk_inst_set_exec_size(p->devinfo, i, util_logbase2(channels));
   elk_inst_set_compression(p->devinfo, i, channels * step * type_sz(to.type) > 32);
   elk_set_dest(p, i, to);
   elk_set_src0(p, i, a);
   if (opcode != ELK_OPCODE_MOV) elk_set_src1(p, i, b);
   return i;
}

static elk_inst *move(struct elk_codegen *p, unsigned channels, struct elk_reg to, struct elk_reg from)
{
   return emit(p, ELK_OPCODE_MOV, channels, to, from, from);
}

static void saturate(struct elk_codegen *p, elk_inst *i) { elk_inst_set_saturate(p->devinfo, i, true); }
static void predicate(struct elk_codegen *p, elk_inst *i) { elk_inst_set_pred_control(p->devinfo, i, ELK_PREDICATE_NORMAL); }

static void compare(struct elk_codegen *p, unsigned channels, struct elk_reg a, unsigned condition, struct elk_reg b)
{
   elk_inst *i = emit(p, ELK_OPCODE_CMP, channels, retype(elk_null_reg(), a.type), a, b);
   elk_inst_set_cond_modifier(p->devinfo, i, condition);
}

/* The following instructions up to ELSE or ENDIF only run if the word has one of the bits. */
static void if_bits(struct elk_codegen *p, struct elk_reg word, unsigned bits)
{
   elk_inst *i = emit(p, ELK_OPCODE_AND, 1, retype(elk_null_reg(), UW), word, elk_imm_uw(bits));
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_NZ);
   elk_IF(p, ELK_EXECUTE_1);
}

/* The header is a register that becomes the first one of the message, and the contents are there already. */
static void send(struct elk_codegen *p, unsigned unit, struct elk_reg to, unsigned header, unsigned length,
                 unsigned response, unsigned function, bool last)
{
   elk_inst *i = elk_next_insn(p, ELK_OPCODE_SEND);
   elk_inst_set_exec_size(p->devinfo, i, ELK_EXECUTE_16);
   elk_set_dest(p, i, retype(to, UW));
   /* The chip copies as many values as there are channels. With 32 bits, that would be two registers. */
   elk_set_src0(p, i, at(header, 0, UW));
   elk_set_desc(p, i, elk_message_desc(p->devinfo, length, response, true) | function);
   elk_inst_set_sfid(p->devinfo, i, unit);
   elk_inst_set_eot(p->devinfo, i, last);
   elk_inst_set_base_mrf(p->devinfo, i, 0);
}

/* Places a block of samples in REQUEST, next to its position. */
static void size(struct elk_codegen *p, unsigned width, unsigned height)
{
   move(p, 1, one(REQUEST, 8, UD), elk_imm_ud((height - 1) << 16 | (width - 1)));
}

/* Lines with more than 16 samples take a register each, and others half of one. */
static void read_block(struct elk_codegen *p, unsigned to, unsigned surface, unsigned width, unsigned height)
{
   size(p, width, height);
   send(p, ELK_SFID_DATAPORT_READ, at(to, 0, UW), REQUEST, 1, width > 16 ? height : (height + 1) / 2,
        elk_dp_read_desc(p->devinfo, surface, 0, G45_DATAPORT_READ_MESSAGE_MEDIA_BLOCK_READ,
                         ELK_DATAPORT_READ_TARGET_SAMPLER_CACHE), false);
}

/* ---- Prediction ---- */

struct part {
   unsigned lines;       /* Of Y */
   unsigned start, step; /* Where the lines go in the macroblock */
   unsigned vector;      /* The first or the second one */
   bool fields;          /* From a field of the other picture */
   bool halve;           /* The macroblock is in a frame, but its lines are those of a field. */
   bool average;         /* With the prediction that is there already */
   bool dual;            /* Dual prime: the first vector is for the same field, and the derived one for the other */
};

/* Reads one line and one column more than the block has, for vectors between the samples. */
static void read_samples(struct elk_codegen *p, unsigned surface, unsigned lines)
{
   move(p, 2, at(REQUEST, 0, D), stride(at(POSITION, LUMA_XY, D), 2, 2, 1));
   for (unsigned y = 0; y < lines; y += 8) {
      read_block(p, SAMPLES + y, surface, 17, 8); /* The most that fits in one answer */
      emit(p, ELK_OPCODE_ADD, 1, one(REQUEST, 4, D), one(REQUEST, 4, D), elk_imm_d(8));
   }
   read_block(p, SAMPLES + lines, surface, 17, 1);
   move(p, 2, at(REQUEST, 0, D), stride(at(POSITION, CHROMA_XY, D), 2, 2, 1));
   read_block(p, SAMPLES_U, surface + 1, 9, lines / 2 + 1);
   read_block(p, SAMPLES_V, surface + 2, 9, lines / 2 + 1);
}

/* The mean of the samples around the position, rounded up at one half (7.6.4). Lines of Y have 16 samples and those
 * of the colors 8, and the source has twice as much room for each line. */
static void interpolate(struct elk_codegen *p, const struct part *part, unsigned to, unsigned from, unsigned width,
                        unsigned lines, bool half_x, bool half_y)
{
   const struct elk_reg sum = at(LINE, 0, UW);
   const bool both = half_x && half_y;
   const unsigned start = part->halve ? part->start : part->start * width / 16;
   if (both) {
      for (unsigned y = 0; y <= lines; y++) {
         const unsigned line = y * width * 2;
         emit(p, ELK_OPCODE_ADD, width, at(SUMS, line, UW), at(from, line, UB), at(from, line + 1, UB));
      }
   }
   for (unsigned y = 0; y < lines; y++) {
      const unsigned line = y * width * 2, next = line + width * 2;
      const struct elk_reg out = at(to, (start + y * part->step) * width * 2, UW);
      const struct elk_reg result = part->average ? sum : out;
      if (both) {
         emit(p, ELK_OPCODE_ADD, width, sum, at(SUMS, line, UW), at(SUMS, next, UW));
         emit(p, ELK_OPCODE_ADD, width, sum, sum, elk_imm_uw(2));
         emit(p, ELK_OPCODE_SHR, width, result, sum, elk_imm_uw(2));
      } else if (half_x || half_y) {
         emit(p, ELK_OPCODE_AVG, width, result, at(from, line, UB), at(from, half_x ? line + 1 : next, UB));
      } else {
         move(p, width, result, at(from, line, UB));
      }
      if (part->average) emit(p, ELK_OPCODE_AVG, width, out, out, sum);
   }
}

/* One program for each case is faster than one for all of them. */
static void interpolate_all(struct elk_codegen *p, const struct part *part, unsigned vector, bool color)
{
   if_bits(p, one(POSITION, vector + 2, UW), 1);
   for (int half_y = 1; half_y >= 0; half_y--) {
      if_bits(p, one(POSITION, vector, UW), 1);
      for (int half_x = 1; half_x >= 0; half_x--) {
         if (color) {
            interpolate(p, part, PICTURE + 16, SAMPLES_U, 8, part->lines / 2, half_x, half_y);
            interpolate(p, part, PICTURE + 20, SAMPLES_V, 8, part->lines / 2, half_x, half_y);
         } else {
            interpolate(p, part, PICTURE, SAMPLES, 16, part->lines, half_x, half_y);
         }
         if (half_x) elk_ELSE(p);
      }
      elk_ENDIF(p);
      if (half_y) elk_ELSE(p);
   }
   elk_ENDIF(p);
}

/* Direction 0 is forward and 1 backward. */
static void predict(struct elk_codegen *p, const struct part *part, unsigned direction)
{
   const unsigned number = part->vector * 2 + direction;
   const struct elk_reg vector = stride(at(MACROBLOCK, MB_VECTORS + number * 4, W), 2, 2, 1);
   const struct elk_reg luma = at(POSITION, LUMA_VECTOR, W), chroma = at(POSITION, CHROMA_VECTOR, W);
   const struct elk_reg xy = at(POSITION, LUMA_XY, D), chroma_xy = at(POSITION, CHROMA_XY, D);
   const struct elk_reg pair = at(LINE, 0, W);

   /* The vectors count in half samples. Those of the colors are half as long, rounded towards zero, and still count
    * in half samples: a negative one is made larger by one before the shift. */
   move(p, 2, luma, vector);
   emit(p, ELK_OPCODE_SHR, 2, retype(pair, UW), retype(vector, UW), elk_imm_uw(15));
   emit(p, ELK_OPCODE_ADD, 2, pair, vector, stride(pair, 2, 2, 1));
   emit(p, ELK_OPCODE_ASR, 2, chroma, stride(pair, 2, 2, 1), elk_imm_uw(1));

   move(p, 2, xy, stride(at(MACROBLOCK, MB_X, UW), 2, 2, 1));
   const struct elk_reg y = one(POSITION, LUMA_XY + 4, D);
   if (part->halve) emit(p, ELK_OPCODE_ASR, 1, y, y, elk_imm_uw(1));
   if (part->start && !part->halve) emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_d(part->start));
   emit(p, ELK_OPCODE_ASR, 2, chroma_xy, stride(xy, 2, 2, 1), elk_imm_uw(1));
   emit(p, ELK_OPCODE_ASR, 2, pair, stride(luma, 2, 2, 1), elk_imm_uw(1));
   emit(p, ELK_OPCODE_ADD, 2, xy, stride(xy, 2, 2, 1), stride(pair, 2, 2, 1));
   emit(p, ELK_OPCODE_ASR, 2, pair, stride(chroma, 2, 2, 1), elk_imm_uw(1));
   emit(p, ELK_OPCODE_ADD, 2, chroma_xy, stride(chroma_xy, 2, 2, 1), stride(pair, 2, 2, 1));

   if (part->dual && part->halve) {
      read_samples(p, MEDIA_FIELDS + (part->vector ^ direction) * 3, part->lines);
   } else if (part->fields) {
      const unsigned top = MEDIA_FIELDS + (part->dual ? 0 : direction * 6);
      /* The unit does not say which fields dual prime refers to. */
      if (part->dual) if_bits(p, one(MACROBLOCK, MB_STRUCTURE, UW), direction ? MB_IN_TOP : MB_IN_BOTTOM);
      else if_bits(p, one(MACROBLOCK, MB_FLAGS, UW), MB_BOTTOM << number);
      read_samples(p, top + 3, part->lines);
      elk_ELSE(p);
      read_samples(p, top, part->lines);
      elk_ENDIF(p);
   } else {
      read_samples(p, MEDIA_FRAMES + direction * 3, part->lines);
   }
   interpolate_all(p, part, LUMA_VECTOR, false);
   interpolate_all(p, part, CHROMA_VECTOR, true);
}

/* ---- Coefficients ---- */

/* The inverse quantization of one block in WORDS (7.4.2 to 7.4.4) */
static void dequantize(struct elk_codegen *p, bool intra)
{
   const struct elk_reg levels = at(LEVELS, 0, W), wide = at(WIDE, 0, D);
   if (intra) emit(p, ELK_OPCODE_SHL, 1, one(VALUES, DC, W), one(WORDS, 0, W), one(VALUES, DC_SHIFT, UW));
   for (unsigned i = 0; i < 4; i++) {
      const struct elk_reg words = at(WORDS + i, 0, W);
      /* The division rounds towards zero, so it works with the absolute value. Intra macroblocks use
       * level * matrix * scale / 16, and all others (2 * level + 1) * matrix * scale / 32. */
      if (intra) {
         move(p, 16, levels, elk_abs(words));
      } else {
         emit(p, ELK_OPCODE_ADD, 16, levels, elk_abs(words), elk_abs(words));
         compare(p, 16, words, ELK_CONDITIONAL_NZ, elk_imm_w(0));
         predicate(p, emit(p, ELK_OPCODE_ADD, 16, levels, levels, elk_imm_w(1)));
      }
      /* A compressed instruction does not take packed words for its second source. */
      for (unsigned half = 0; half < 2; half++)
         emit(p, ELK_OPCODE_MUL, 8, at(WIDE + half, 0, D), at(LEVELS, half * 16, W), at(QUANTIZER + i, half * 16, UW));
      emit(p, ELK_OPCODE_ASR, 16, wide, wide, elk_imm_ud(intra ? 4 : 5));
      compare(p, 16, words, ELK_CONDITIONAL_L, elk_imm_w(0));
      predicate(p, move(p, 16, wide, negate(wide)));
      /* The range is -2048 to 2047. That is the range of 16 bits if there are four more bits on the right. */
      emit(p, ELK_OPCODE_SHL, 16, wide, wide, elk_imm_ud(4));
      saturate(p, move(p, 16, loose(CLAMPED, 0, W), wide));
      emit(p, ELK_OPCODE_ASR, 16, words, loose(CLAMPED, 0, W), elk_imm_uw(4));
   }
   /* The unit starts to predict DC at 0. The standard starts in the middle of the range (7.2.1), which is 1024 here. */
   if (intra) emit(p, ELK_OPCODE_ADD, 1, one(WORDS, 0, W), one(VALUES, DC, W), elk_imm_w(1024));

   /* If the sum of all coefficients is even, the lowest bit of the last one changes. */
   const struct elk_reg parity = at(LINE, 0, UW);
   emit(p, ELK_OPCODE_XOR, 16, parity, at(WORDS, 0, UW), at(WORDS + 1, 0, UW));
   emit(p, ELK_OPCODE_XOR, 16, parity, parity, at(WORDS + 2, 0, UW));
   emit(p, ELK_OPCODE_XOR, 16, parity, parity, at(WORDS + 3, 0, UW));
   for (unsigned n = 8; n; n /= 2)
      emit(p, ELK_OPCODE_XOR, n, parity, stride(parity, n, n, n > 1), stride(at(LINE, n * 2, UW), n, n, n > 1));
   emit(p, ELK_OPCODE_AND, 1, one(LINE, 0, UW), one(LINE, 0, UW), elk_imm_uw(1));
   emit(p, ELK_OPCODE_XOR, 1, one(LINE, 0, UW), one(LINE, 0, UW), elk_imm_uw(1));
   emit(p, ELK_OPCODE_XOR, 1, one(WORDS + 3, 30, UW), one(WORDS + 3, 30, UW), one(LINE, 0, UW));
}

/* One dimension of the inverse DCT for eight lines. The result has rows and columns exchanged, so that doing it
 * twice gives the original order again. */
static void transform(struct elk_codegen *p)
{
   for (unsigned i = 0; i < 4; i++) {
      /* Two lines at once. Each product covers four coefficients, so two of them belong together. */
      for (unsigned k = 0; k < 8; k++)
         emit(p, ELK_OPCODE_DP4, 16, at(PRODUCTS + k * 2, 0, D), at(WORDS + i, 0, W), at(COSINES + k * 2, 0, D));
      for (unsigned k = 0; k < 8; k++)
         emit(p, ELK_OPCODE_ADD, 2, at(RESULTS + k, i * 8, D), stride(at(PRODUCTS + k * 2, 0, D), 8, 1, 0),
              stride(at(PRODUCTS + k * 2, 16, D), 8, 1, 0));
   }
   for (unsigned i = 0; i < 4; i++) {
      const struct elk_reg results = at(RESULTS + i * 2, 0, D);
      emit(p, ELK_OPCODE_ADD, 16, results, results, one(VALUES, HALF, D));
      emit(p, ELK_OPCODE_ASR, 16, results, results, one(VALUES, SHIFT, UD));
      move(p, 16, at(WORDS + i, 0, W), loose(RESULTS + i * 2, 0, W));
   }
}

/* Replaces the coefficients of all six blocks by differences of samples. */
static void transform_blocks(struct elk_codegen *p, bool intra)
{
   const struct elk_reg about = one(MACROBLOCK, MB_QUANTIZER, UW), scale = one(VALUES, SCALE, UW);
   const struct elk_reg to = elk_address_reg(0), from = elk_address_reg(1);

   emit(p, ELK_OPCODE_AND, 1, scale, about, elk_imm_uw(MB_SCALE));
   emit(p, ELK_OPCODE_ADD, 1, from, scale, elk_imm_uw(SCALES * 32));
   move(p, 1, scale, stride(indirect(1, 0, UB), 0, 1, 0));
   for (unsigned i = 0; i < 4; i++)
      emit(p, ELK_OPCODE_MUL, 16, at(QUANTIZER + i, 0, UW), at(MATRICES + (intra ? 0 : 2), i * 16, UB), scale);
   if (intra) {
      /* DC only has a factor of 8, 4, 2, or 1. */
      const struct elk_reg shift = one(VALUES, DC_SHIFT, W);
      emit(p, ELK_OPCODE_SHR, 1, retype(shift, UW), about, elk_imm_uw(MB_PRECISION_SHIFT));
      emit(p, ELK_OPCODE_AND, 1, retype(shift, UW), retype(shift, UW), elk_imm_uw(3));
      emit(p, ELK_OPCODE_ADD, 1, shift, negate(shift), elk_imm_w(3));
   }

   const struct elk_reg coded = one(VALUES, CODED, UW), left = one(VALUES, LEFT, W);
   move(p, 1, coded, about);
   move(p, 1, left, elk_imm_w(6));
   move(p, 1, to, elk_imm_uw(LAST_BLOCK));
   move(p, 1, from, elk_imm_uw(LAST_BLOCK));
   if (!intra) {
      /* The unit leaves no gaps for blocks without coefficients, so each of them moves the last one forward. Going
       * from the last block to the first keeps the coefficients until they have been read. */
      for (unsigned i = 0; i < 6; i++) {
         emit(p, ELK_OPCODE_AND, 1, retype(elk_null_reg(), UW), coded, elk_imm_uw(MB_LAST_CODED << i));
         elk_inst_set_cond_modifier(p->devinfo, elk_last_inst, ELK_CONDITIONAL_Z);
         predicate(p, emit(p, ELK_OPCODE_ADD, 1, from, from, elk_imm_w(-BLOCK_BYTES)));
      }
   }
   elk_DO(p, ELK_EXECUTE_1);
   if (!intra) if_bits(p, coded, MB_LAST_CODED);
   for (unsigned i = 0; i < 4; i++) move(p, 16, at(WORDS + i, 0, W), indirect(1, i * 32, W));
   dequantize(p, intra);
   /* The factors have 14 more bits than their values, and both dimensions together need a division by 8. The
    * first one keeps three of the additional bits. */
   move(p, 1, one(VALUES, SHIFT, UD), elk_imm_ud(11));
   move(p, 1, one(VALUES, HALF, D), elk_imm_d(1 << 10));
   /* One copy of the instructions for both dimensions, as the chip has to load all programs */
   elk_DO(p, ELK_EXECUTE_1);
   transform(p);
   emit(p, ELK_OPCODE_ADD, 1, one(VALUES, SHIFT, D), one(VALUES, SHIFT, D), elk_imm_d(9));
   move(p, 1, one(VALUES, HALF, D), elk_imm_d(1 << 19));
   compare(p, 1, one(VALUES, SHIFT, D), ELK_CONDITIONAL_LE, elk_imm_d(20));
   elk_set_default_predicate_control(p, ELK_PREDICATE_NORMAL);
   elk_WHILE(p);
   elk_set_default_predicate_control(p, ELK_PREDICATE_NONE);
   for (unsigned i = 0; i < 4; i++) move(p, 16, indirect(0, i * 32, W), at(WORDS + i, 0, W));
   emit(p, ELK_OPCODE_ADD, 1, from, from, elk_imm_w(-BLOCK_BYTES));
   if (!intra) {
      elk_ELSE(p);
      for (unsigned i = 0; i < 4; i++) move(p, 16, indirect(0, i * 32, W), elk_imm_w(0));
      elk_ENDIF(p);
      emit(p, ELK_OPCODE_SHR, 1, coded, coded, elk_imm_uw(1));
   }
   emit(p, ELK_OPCODE_ADD, 1, to, to, elk_imm_w(-BLOCK_BYTES));
   elk_inst_set_cond_modifier(p->devinfo, emit(p, ELK_OPCODE_ADD, 1, left, left, elk_imm_w(-1)), ELK_CONDITIONAL_NZ);
   elk_set_default_predicate_control(p, ELK_PREDICATE_NORMAL);
   elk_WHILE(p);
   elk_set_default_predicate_control(p, ELK_PREDICATE_NONE);
}

/* ---- Output ---- */

/* Adds differences to the prediction. The result has 8 bits in the low half of each word. */
static void add_line(struct elk_codegen *p, unsigned channels, unsigned line, struct elk_reg difference, bool intra)
{
   const struct elk_reg to = stride(at(PICTURE, line, UB), 16, 8, 2);
   saturate(p, intra ? move(p, channels, to, difference) :
                       emit(p, ELK_OPCODE_ADD, channels, to, at(PICTURE, line, UW), difference));
}

/* The four blocks of Y are either the quarters of the macroblock, or the first two have the lines of its top field. */
static void add_luma(struct elk_codegen *p, bool field_dct, bool intra)
{
   for (unsigned y = 0; y < 16; y++) {
      const unsigned block = field_dct ? (y & 1) * 2 : y / 8 * 2, line = field_dct ? y / 2 : y % 8;
      for (unsigned x = 0; x < 2; x++)
         add_line(p, 8, y * 32 + x * 16, at(BLOCKS + (block + x) * 4, line * 16, W), intra);
   }
}

static void add_differences(struct elk_codegen *p, bool frame, bool intra)
{
   if (frame) {
      if_bits(p, one(MACROBLOCK, MB_FLAGS, UW), MB_FIELD_DCT);
      add_luma(p, true, intra);
      elk_ELSE(p);
   }
   add_luma(p, false, intra);
   if (frame) elk_ENDIF(p);
   for (unsigned i = 0; i < 8; i++) add_line(p, 16, (16 + i) * 32, at(BLOCKS + 16 + i, 0, W), intra);
}

static void write_block(struct elk_codegen *p, unsigned surface, unsigned from, unsigned width)
{
   const unsigned registers = width * width / 32;
   size(p, width, width);
   for (unsigned i = 0; i < registers * 2; i++) {
      struct elk_reg to = retype(elk_message_reg(1 + i / 2), UB);
      to.subnr = i % 2 * 16;
      move(p, 16, to, loose(from + i, 0, UB));
   }
   send(p, ELK_SFID_DATAPORT_WRITE, elk_null_reg(), REQUEST, 1 + registers, 0,
        elk_dp_write_desc(p->devinfo, surface, 0, ELK_DATAPORT_WRITE_MESSAGE_MEDIA_BLOCK_WRITE, 0), false);
}

static void write_picture(struct elk_codegen *p)
{
   const struct elk_reg xy = at(REQUEST, 0, UD);
   move(p, 2, xy, stride(at(MACROBLOCK, MB_X, UW), 2, 2, 1));
   write_block(p, MEDIA_TARGET, PICTURE, 16);
   emit(p, ELK_OPCODE_SHR, 2, xy, stride(xy, 2, 2, 1), elk_imm_ud(1));
   write_block(p, MEDIA_TARGET + 1, PICTURE + 16, 8);
   write_block(p, MEDIA_TARGET + 2, PICTURE + 20, 8);
   send(p, ELK_SFID_THREAD_SPAWNER, elk_null_reg(), THREAD, 1, 0, 0, true);
}

/* ---- Programs ---- */

/* The unit counts the ways like this:
 *
 *       In a frame                In a field
 *    0  Intra                     Intra
 *    1  Forward, one vector       Forward, one vector
 *    2  Forward, two fields       Forward, two halves of 16x8
 *    3  Dual prime                Dual prime
 *    4  Backward, one vector      Backward, one vector
 *    5  Backward, two fields      Backward, two halves of 16x8
 *    6  Both, one vector each     Both, one vector each
 *    7  Both, two fields          Both, two halves of 16x8
 *
 * For dual prime, it finds out the vectors to the other field by itself and gives them as the backward ones. */
static void program(struct elk_codegen *p, bool frame, unsigned way)
{
   const bool intra = !way, dual = way == 3;
   const bool forward = way != 4 && way != 5, backward = way >= 3;
   const bool two = way == 2 || way == 5 || way == 7 || (dual && frame);

   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   for (unsigned i = 0; !intra && i < (two ? 2 : 1); i++) {
      struct part part = {
         .lines = two ? 8 : 16, .step = two && frame ? 2 : 1, .start = two && frame ? i : i * 8, .vector = i,
         .fields = two || !frame, .halve = two && frame, .dual = dual,
      };
      if (forward) predict(p, &part, 0);
      part.average = forward;
      if (backward) predict(p, &part, 1);
   }
   if (!intra) if_bits(p, one(MACROBLOCK, MB_QUANTIZER, UW), MB_CODED);
   transform_blocks(p, intra);
   add_differences(p, frame, intra);
   if (!intra) elk_ENDIF(p);
   write_picture(p);
}

static void fill_tables(uint8_t tables[MEDIA_TABLES])
{
   /* cos(k * pi / 16) * sqrt(2) * 2^14, and one for the first */
   static const int16_t cosines[8] = {16384, 22725, 21407, 19266, 16384, 12873, 8867, 4520};
   int32_t factors[8][2][8];
   for (unsigned x = 0; x < 8; x++) {
      for (unsigned u = 0; u < 8; u++) {
         /* cos((2x + 1) * u * pi / 16), which repeats after 32 steps */
         unsigned angle = (2 * x + 1) * u % 32;
         if (angle > 16) angle = 32 - angle;
         factors[x][0][u] = factors[x][1][u] = angle > 8 ? -cosines[16 - angle] : cosines[angle];
      }
   }
   memcpy(tables, factors, sizeof(factors));

   uint8_t *scales = tables + sizeof(factors);
   for (unsigned code = 0; code < 32; code++) {
      /* Table 7-6 of the standard */
      scales[code] = code * 2;
      scales[32 + code] = code <= 8 ? code : code <= 16 ? code * 2 - 8 : code <= 24 ? code * 4 - 40 : code * 8 - 136;
   }
   _Static_assert(sizeof(factors) + 64 == MEDIA_TABLES, "size of the tables");
}

bool media_programs_create(struct media_programs *programs, unsigned pci_id)
{
   struct intel_device_info info;
   struct elk_isa_info isa;
   struct elk_codegen p;
   if (!intel_get_device_info_from_pci_id(pci_id, &info)) return false;
   elk_init_isa_info(&isa, &info);
   void *memory = ralloc_context(NULL);
   elk_init_codegen(&isa, &p, memory);
   p.automatic_exec_sizes = false;
   p.single_program_flow = true; /* Jumps are for the whole thread, not for single channels. */
   elk_set_default_exec_size(&p, ELK_EXECUTE_1); /* For the jumps, which do not set it themselves */
   elk_set_default_mask_control(&p, ELK_MASK_DISABLE);

   for (unsigned i = 0; i < MEDIA_PROGRAMS; i++) {
      elk_realign(&p, 64);
      programs->start[i] = p.next_insn_offset;
      program(&p, i < MEDIA_WAYS, i % MEDIA_WAYS);
   }
   unsigned bytes;
   const unsigned *words = elk_get_program(&p, &bytes);
   programs->bytes = bytes + 128; /* The chip reads instructions ahead of the last one. */
   programs->words = calloc(1, programs->bytes);
   if (programs->words) memcpy(programs->words, words, bytes);
   ralloc_free(memory);
   fill_tables(programs->tables);
   return programs->words != NULL;
}
