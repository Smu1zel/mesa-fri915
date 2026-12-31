/* SPDX-License-Identifier: MIT */
/* The programs that draw the macroblocks of VC-1. The bitstream engine wrote one command for each macroblock, and the fixed unit has
 * already transformed the coefficients when a program starts. What is left is the prediction, which follows section 8.3.6.5 of
 * SMPTE 421M, and the sum of both. */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "emit.h"
#include "vc1_programs.h"
#include "dev/intel_device_info.h"
#include "util/ralloc.h"
#include "util/u_math.h"

/* The registers of 32 bytes. The chip fills the first ones: its own header, the constants, the words about the macroblock, and the
 * differences. */
enum {
   THREAD = 0,
   FILTERS = 1,
   PICTURE = FILTERS + 8,       /* The other constants */
   MACROBLOCK = PICTURE + 2,
   DIFFERENCES = MACROBLOCK + 2, /* 16 lines of Y with 16 bits, and then 8 lines of U and of V, two in each register */

   LUMA = DIFFERENCES + 24,     /* The macroblock with 8 bits: 16 lines of Y, two in each register */
   CHROMA = LUMA + 8,           /* 8 lines with pairs of U and V */
   SECOND = CHROMA + 4,         /* The same for the second one of two predictions */
   SAMPLES = SECOND + 12,       /* What a prediction reads, one line in each register */
   LINE = SAMPLES + 19,         /* The results of the first step for half a line */
   RESULT,
   BYTES,
   REQUEST,                     /* The header of a message */
   FILTER,                      /* The one in use. The factors have 16 bits here. */
   VALUES,
   ARGUMENTS,                   /* For the routines, and what they count with */
   COUNTERS,
   REGISTERS,
};
_Static_assert(REGISTERS <= 128, "a thread has 128 registers");
_Static_assert(sizeof(struct vc1_filter) == 16 && sizeof(struct vc1_constants) == (PICTURE + 2 - FILTERS) * 32 &&
               offsetof(struct vc1_constants, limits) == (PICTURE - FILTERS) * 32 + 8, "size of the constants");

/* The words about the macroblock, in bytes */
enum {
   MB_CODED = 0,                /* From the highest bit down: Y0 to Y3, U, V */
   MB_LAST_CODED = 1 << 6,
   MB_CHROMA_INTRA = 1 << 5,
   MB_INTRA_BLOCKS = 1 << 12,   /* Y3. The others are in the bits above. */
   MB_FLAGS = 2,
   MB_INTRA = 1 << 0, MB_FORWARD = 1 << 1, MB_BACKWARD = 1 << 2, MB_FOUR_VECTORS = 1 << 3, MB_OVERLAP = 1 << 4,
   MB_FIELD_TRANSFORM = 1 << 5, MB_SWITCH = 1 << 6, MB_FIELD_MOTION = 1 << 8, MB_BOTTOM_CHROMA = 1 << 10,
   MB_BOTTOM = 1 << 12,         /* For the first vector. The bits for the others are above. */
   MB_X = 4, MB_Y = 5,          /* In macroblocks */
   MB_EDGES = 6,                /* Those of the blocks of Y that overlap smoothing may change. The first four are above them. */
   MB_VECTORS = 8,              /* Four of them, horizontal and vertical, in quarters of samples */
   MB_CHROMA_VECTOR = 24,
};

/* Registers of FILTER, in bytes */
enum { COLUMNS = 0, ROWS = 8, ROUND_COLUMNS = 16, SHIFT_COLUMNS = 18, ROUND_ROWS = 20, SHIFT_ROWS = 22, EXCESS = 24 };
/* And of VALUES. The weights are for a sample of the colors, and for the one next to it or below. */
enum { VECTOR = 0, CHROMA_VECTOR = 4, SCRATCH = 8, WEIGHTS_X = 16, WEIGHTS_Y = 20 };
/* And of PICTURE */
enum { PICTURE_OVERLAP = 6, PICTURE_LIMITS = 8, PICTURE_SHIFTS = 24, PICTURE_INTRA = 28 };

/* The second step can have results from about -9200 to 41900, which do not fit into 16 bits with a sign. This is added before the
 * shift, and removed after it. It can be divided by all of the divisors. */
enum { BIAS = 72 << 7 };

/* ---- Messages ---- */

/* The position in REQUEST has to be there already. Each line takes a register if it has more than 16 bytes, and half of one if not. */
static void read_lines(struct elk_codegen *p, unsigned to, unsigned surface, unsigned width, unsigned lines)
{
   const unsigned most = width > 16 ? 8 : 16;
   for (unsigned y = 0; y < lines; y += most) {
      const unsigned n = MIN2(lines - y, most), registers = width > 16 ? n : (n + 1) / 2;
      move(p, 1, one(REQUEST, 8, UD), elk_imm_ud((n - 1) << 16 | (width - 1)));
      send(p, ELK_SFID_DATAPORT_READ, at(to + (width > 16 ? y : y / 2), 0, UW), REQUEST, 1, registers,
           elk_dp_read_desc(p->devinfo, surface, 0, G45_DATAPORT_READ_MESSAGE_MEDIA_BLOCK_READ,
                            ELK_DATAPORT_READ_TARGET_SAMPLER_CACHE), false);
      if (y + n < lines) emit(p, ELK_OPCODE_ADD, 1, one(REQUEST, 4, D), one(REQUEST, 4, D), elk_imm_d(n));
   }
}

/* Lines of 16 bytes, two in each register */
static void write_lines(struct elk_codegen *p, unsigned surface, unsigned from, unsigned lines)
{
   move(p, 1, one(REQUEST, 8, UD), elk_imm_ud((lines - 1) << 16 | 15));
   for (unsigned i = 0; i < lines / 2; i++) move(p, 8, retype(elk_message_reg(1 + i), UD), at(from + i, 0, UD));
   send(p, ELK_SFID_DATAPORT_WRITE, elk_null_reg(), REQUEST, 1 + lines / 2, 0,
        elk_dp_write_desc(p->devinfo, surface, 0, ELK_DATAPORT_WRITE_MESSAGE_MEDIA_BLOCK_WRITE, 0), false);
}

/* The same for blocks of any size. A line of 4, 8, 16, or 32 bytes takes just as much room in the registers. */
static void move_block(struct elk_codegen *p, bool write, unsigned nr, unsigned surface, unsigned width, unsigned lines)
{
   const unsigned registers = width * lines / 32;
   move(p, 1, one(REQUEST, 8, UD), elk_imm_ud((lines - 1) << 16 | (width - 1)));
   if (write) {
      for (unsigned i = 0; i < registers; i++) move(p, 8, retype(elk_message_reg(1 + i), UD), at(nr + i, 0, UD));
      send(p, ELK_SFID_DATAPORT_WRITE, elk_null_reg(), REQUEST, 1 + registers, 0,
           elk_dp_write_desc(p->devinfo, surface, 0, ELK_DATAPORT_WRITE_MESSAGE_MEDIA_BLOCK_WRITE, 0), false);
   } else {
      send(p, ELK_SFID_DATAPORT_READ, at(nr, 0, UW), REQUEST, 1, registers,
           elk_dp_read_desc(p->devinfo, surface, 0, G45_DATAPORT_READ_MESSAGE_MEDIA_BLOCK_READ, ELK_DATAPORT_READ_TARGET_SAMPLER_CACHE), false);
   }
}

static void end(struct elk_codegen *p) { send(p, ELK_SFID_THREAD_SPAWNER, elk_null_reg(), THREAD, 1, 0, 0, true); }

/* ---- Prediction ---- */

/* A part of the macroblock with a vector of its own, in samples of Y. In an interlaced frame, it may only have the lines of one field.
 * Then y is 0 or 1, and the part goes on in every other line from there on. */
struct part { unsigned x, y, width, height; bool alternate; };

/* Where the samples come from. Without a bit, that is a frame. With one, it is the bottom field if this bit of the flags is set, and the
 * top field if it is not. */
struct source { unsigned direction /* 0 is forward and 1 backward. */, bit; bool may_switch /* The flags can tell to take the other direction. */; };

/* The programs would be so long with every kind of prediction written out that the chip would spend most of its time on reading them. So
 * all of them share these routines, which are in front of the programs. The numbers are those of their first instructions. */
struct routines { unsigned border, luma, chroma; };

/* What the routines get in ARGUMENTS, in bytes */
enum {
   SURFACE = 0,                 /* The one for Y. The colors are in the next one. */
   LIMITS = 4,                  /* The place of the limits in the registers, if the surface had the number 0 */
   SHIFT_Y = 6,                 /* From macroblocks to lines, with 4 for all lines, and 3 for those of one field */
   OFFSET = 8,                  /* Of the part in the macroblock, horizontal and vertical */
   LINES = 12, HALVES = 14,     /* Lines of Y, and groups of eight samples in each */
   TO = 16, TO_CHROMA = 18,     /* Where the prediction goes, as a place in the registers */
   STEP_FROM = 20, STEP_TO = 22, /* From one line to the next in SAMPLES and in the prediction */
   RETURN = 24, RETURN_BORDER = 28,
};
/* Their own values, in COUNTERS */
enum { FROM = 0, TO_NOW = 2, HALVES_LEFT = 4, LINES_LEFT = 6, BORDER_Y = 8, BORDER_FROM = 12, BORDER_SURFACE = 16, BORDER_BOTTOM = 20,
       SKIP = 24 };
/* The words of the address register */
enum { FROM_ADDRESS = 0, TO_ADDRESS = 1 };

static struct elk_reg address(unsigned word) { return elk_address_reg(word); }

static void jump(struct elk_codegen *p, unsigned to, bool conditional)
{
   const int here = p->nr_insn;
   elk_inst *i = emit(p, ELK_OPCODE_ADD, 1, elk_ip_reg(), elk_ip_reg(), elk_imm_d(((int)to - here) * 16));
   if (conditional) predicate(p, i);
}

static void call(struct elk_codegen *p, unsigned routine, unsigned back)
{
   emit(p, ELK_OPCODE_ADD, 1, one(ARGUMENTS, back, UD), elk_ip_reg(), elk_imm_ud(2 * 16));
   jump(p, routine, false);
}

static void go_back(struct elk_codegen *p, unsigned back) { move(p, 1, elk_ip_reg(), one(ARGUMENTS, back, UD)); }

/* Counts down, and goes back to the start of the loop until nothing is left. */
static void repeat(struct elk_codegen *p, unsigned counter, unsigned start)
{
   const struct elk_reg left = one(COUNTERS, counter, W);
   elk_inst *i = emit(p, ELK_OPCODE_ADD, 1, left, left, elk_imm_w(-1));
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_NZ);
   jump(p, start, true);
}

/* The product of up to 16 words with one factor, and the sum with further ones. The last result goes to a register. */
static void weigh(struct elk_codegen *p, unsigned channels, struct elk_reg to, const struct elk_reg *from, unsigned factor,
                  unsigned factors, unsigned count)
{
   for (unsigned i = 0; i < count; i++) {
      const struct elk_reg out = i + 1 < count ? retype(elk_null_reg(), W) : to;
      emit(p, i ? ELK_OPCODE_MAC : ELK_OPCODE_MUL, channels, out, from[i], one(factor, factors + i * 2, W));
   }
}

/* Reads the block that REQUEST describes. The number of its surface is at this place in COUNTERS, and is one of the VC1_REFERENCES from the
 * first one on, or only every other one of them. The chip takes the surface and the unit for a message from the instruction itself, so there
 * is one instruction for each surface, and a jump to the right one. */
static void read_registers(struct elk_codegen *p, unsigned to, unsigned number, unsigned first, unsigned step, unsigned registers)
{
   const struct elk_reg skip = one(COUNTERS, SKIP, UD);
   emit(p, ELK_OPCODE_SHL, 1, skip, one(COUNTERS, number, UD), elk_imm_ud(step == 1 ? 5 : 4));
   emit(p, ELK_OPCODE_ADD, 1, skip, skip, elk_imm_d(16 - (int)first * (step == 1 ? 32 : 16)));
   emit(p, ELK_OPCODE_ADD, 1, elk_ip_reg(), elk_ip_reg(), skip);
   const unsigned end = p->nr_insn + VC1_REFERENCES / step * 2;
   for (unsigned i = 0; i < VC1_REFERENCES; i += step) {
      send(p, ELK_SFID_DATAPORT_READ, at(to, 0, UW), REQUEST, 1, registers,
           elk_dp_read_desc(p->devinfo, first + i, 0, G45_DATAPORT_READ_MESSAGE_MEDIA_BLOCK_READ, ELK_DATAPORT_READ_TARGET_SAMPLER_CACHE), false);
      jump(p, end, false);
   }
}

/* Reads lines near the border of the picture one after the other. The chip repeats the first and the last line of a surface outside of it, but
 * the standard wants something else if a frame reads from an interlaced picture or a field from a progressive one:
 *
 * - Outside of an interlaced picture, the first and the last lines of both fields take turns. So this reads each line from its field.
 * - Outside of a progressive one, there is only its first or last line, also for the other field. So this reads from the whole frame.
 *
 * The position and the size without the lines are in REQUEST, BORDER_SURFACE has the surface, and LINES_LEFT the number of lines. */
static void border_routine(struct elk_codegen *p)
{
   const struct elk_reg y = one(COUNTERS, BORDER_Y, D), line = one(REQUEST, 4, D), from = one(COUNTERS, BORDER_FROM, UD);
   const struct elk_reg surface = one(COUNTERS, BORDER_SURFACE, UD), bottom = one(COUNTERS, BORDER_BOTTOM, UD);
   move(p, 1, y, line);
   move(p, 1, address(TO_ADDRESS), elk_imm_uw(SAMPLES * 32));
   const unsigned start = p->nr_insn;
   compare(p, 1, surface, ELK_CONDITIONAL_L, elk_imm_ud(VC1_FROM_FIELDS));
   elk_IF(p, ELK_EXECUTE_1);
   /* The surfaces of the fields are at twice the distance of those of the frames. Bit 0 is for the colors. */
   emit(p, ELK_OPCODE_AND, 1, from, surface, elk_imm_ud(~1u));
   emit(p, ELK_OPCODE_ADD, 1, from, from, surface);
   emit(p, ELK_OPCODE_ADD, 1, from, from, elk_imm_ud(VC1_FROM_FIELDS - 2 * VC1_FROM_FRAMES));
   emit(p, ELK_OPCODE_AND, 1, bottom, y, elk_imm_ud(1));
   emit(p, ELK_OPCODE_SHL, 1, bottom, bottom, elk_imm_ud(1));
   emit(p, ELK_OPCODE_ADD, 1, from, from, bottom);
   emit(p, ELK_OPCODE_ASR, 1, line, y, elk_imm_ud(1));
   elk_ELSE(p);
   emit(p, ELK_OPCODE_ADD, 1, from, surface, elk_imm_d(-VC1_FROM_FIELDS));
   emit(p, ELK_OPCODE_SHR, 1, bottom, from, elk_imm_ud(1));
   emit(p, ELK_OPCODE_AND, 1, bottom, bottom, elk_imm_ud(1));
   emit(p, ELK_OPCODE_SHL, 1, line, y, elk_imm_ud(1));
   emit(p, ELK_OPCODE_ADD, 1, line, line, bottom);
   emit(p, ELK_OPCODE_SHR, 1, bottom, from, elk_imm_ud(2));
   emit(p, ELK_OPCODE_SHL, 1, bottom, bottom, elk_imm_ud(1));
   emit(p, ELK_OPCODE_AND, 1, from, from, elk_imm_ud(1));
   emit(p, ELK_OPCODE_ADD, 1, from, from, bottom);
   emit(p, ELK_OPCODE_ADD, 1, from, from, elk_imm_ud(VC1_FROM_FRAMES));
   elk_ENDIF(p);
   read_registers(p, LINE, BORDER_FROM, VC1_FROM_FRAMES, 1, 1);
   move(p, 8, indirect(TO_ADDRESS, 0, UD), at(LINE, 0, UD));
   emit(p, ELK_OPCODE_ADD, 1, address(TO_ADDRESS), address(TO_ADDRESS), elk_imm_uw(32));
   emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_d(1));
   repeat(p, LINES_LEFT, start);
   go_back(p, RETURN_BORDER);
}

/* Reads what a prediction needs to SAMPLES, one line in each register. The position is in REQUEST. */
static void read_reference(struct elk_codegen *p, const struct routines *r, bool chroma)
{
   const struct elk_reg y = one(REQUEST, 4, D), size = one(REQUEST, 8, UD);
   const struct elk_reg lines = one(ARGUMENTS, LINES, UW), surface = one(COUNTERS, BORDER_SURFACE, UD), left = one(COUNTERS, LINES_LEFT, W);
   const unsigned width = chroma ? 20 : 32, first = VC1_FROM_FRAMES + chroma;
   emit(p, ELK_OPCODE_ADD, 1, surface, one(ARGUMENTS, SURFACE, UD), elk_imm_ud(chroma));
   emit(p, ELK_OPCODE_SHL, 1, address(FROM_ADDRESS), one(COUNTERS, BORDER_SURFACE, UW), elk_imm_uw(2));
   emit(p, ELK_OPCODE_ADD, 1, address(FROM_ADDRESS), address(FROM_ADDRESS), one(ARGUMENTS, LIMITS, UW));
   compare(p, 1, stride(indirect(FROM_ADDRESS, 0, UD), 0, 1, 0), ELK_CONDITIONAL_L, retype(y, UD)); /* Only the first one can be indirect. */
   elk_IF(p, ELK_EXECUTE_1);
   move(p, 1, size, elk_imm_ud(width - 1));
   if (chroma) emit(p, ELK_OPCODE_SHR, 1, left, lines, elk_imm_uw(1));
   emit(p, ELK_OPCODE_ADD, 1, left, chroma ? left : lines, elk_imm_w(chroma ? 1 : 3));
   call(p, r->border, RETURN_BORDER);
   elk_ELSE(p);
   /* Small parts of the colors only need five of these lines. */
   move(p, 1, size, elk_imm_ud(7 << 16 | (width - 1)));
   read_registers(p, SAMPLES, BORDER_SURFACE, first, 2, 8);
   emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_d(8));
   const unsigned rest = chroma ? 1 : 3;
   compare(p, 1, lines, ELK_CONDITIONAL_G, elk_imm_uw(8));
   elk_IF(p, ELK_EXECUTE_1);
   if (!chroma) {
      read_registers(p, SAMPLES + 8, BORDER_SURFACE, first, 2, 8);
      emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_d(8));
   }
   move(p, 1, size, elk_imm_ud((rest - 1) << 16 | (width - 1)));
   read_registers(p, SAMPLES + (chroma ? 8 : 16), BORDER_SURFACE, first, 2, rest);
   if (!chroma) {
      elk_ELSE(p);
      move(p, 1, size, elk_imm_ud((rest - 1) << 16 | (width - 1)));
      read_registers(p, SAMPLES + 8, BORDER_SURFACE, first, 2, rest);
   }
   elk_ENDIF(p);

   /* The chip does not wait for the results of a message if a program reads the registers indirectly, but it does for this. */
   for (unsigned i = 0; i < (chroma ? 10 : 20); i += 2) move(p, 16, retype(elk_null_reg(), UD), stride(at(SAMPLES + i, 0, UD), 8, 8, 1));
   elk_ENDIF(p);
}

/* If the picture is a field, the lines of the other one are half a line away. The surfaces of top fields have bit 1 set in their number. */
static void shift_vector(struct elk_codegen *p, unsigned vector)
{
   const struct elk_reg y = one(VALUES, vector + 2, W), shift = one(VALUES, SCRATCH, W);
   elk_inst *i = emit(p, ELK_OPCODE_AND, 1, retype(elk_null_reg(), UD), one(ARGUMENTS, SURFACE, UD), elk_imm_ud(2));
   _Static_assert((VC1_FROM_FIELDS & 2) && !(VC1_FROM_FIELDS & 1), "numbers of the surfaces");
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_NZ);
   predicate(p, emit(p, ELK_OPCODE_SEL, 1, shift, one(PICTURE, PICTURE_SHIFTS, W), one(PICTURE, PICTURE_SHIFTS + 2, W)));
   emit(p, ELK_OPCODE_ADD, 1, y, y, shift);
}

/* The position of a part in the reference, with the whole samples of the vector at this place in VALUES */
static void place_part(struct elk_codegen *p, unsigned vector, bool chroma)
{
   const struct elk_reg xy = at(REQUEST, 0, D), x = one(REQUEST, 0, D), y = one(REQUEST, 4, D), scratch = at(VALUES, SCRATCH, W);
   const struct elk_reg pair = stride(xy, 2, 2, 1), offset = stride(at(ARGUMENTS, OFFSET, W), 2, 2, 1);
   move(p, 2, xy, stride(at(MACROBLOCK, MB_X, UB), 2, 2, 1));
   emit(p, ELK_OPCODE_SHL, 1, x, x, elk_imm_ud(4));
   emit(p, ELK_OPCODE_SHL, 1, y, y, one(ARGUMENTS, SHIFT_Y, UW));
   emit(p, ELK_OPCODE_ADD, 2, xy, pair, offset);
   if (chroma) emit(p, ELK_OPCODE_ASR, 2, xy, pair, elk_imm_ud(1));
   emit(p, ELK_OPCODE_ASR, 2, scratch, stride(at(VALUES, vector, W), 2, 2, 1), elk_imm_uw(2));
   emit(p, ELK_OPCODE_ADD, 2, xy, pair, stride(scratch, 2, 2, 1));
}

/* Calculates eight samples of a line at a time. The first loop is for the groups of eight, and the second one for the lines. The values for one
 * instruction must not go on in the next register, so there cannot be more samples. */
struct loops { unsigned halves, lines; };

static struct loops start_loops(struct elk_codegen *p, bool chroma, unsigned from)
{
   struct loops l;
   move(p, 1, one(COUNTERS, FROM, UW), elk_imm_uw(from));
   move(p, 1, one(COUNTERS, TO_NOW, UW), one(ARGUMENTS, chroma ? TO_CHROMA : TO, UW));
   move(p, 1, one(COUNTERS, HALVES_LEFT, W), one(ARGUMENTS, HALVES, W));
   l.halves = p->nr_insn;
   move(p, 2, address(FROM_ADDRESS), stride(at(COUNTERS, FROM, UW), 2, 2, 1));
   emit(p, ELK_OPCODE_SHR, 1, one(COUNTERS, LINES_LEFT, UW), one(ARGUMENTS, LINES, UW), elk_imm_uw(chroma));
   l.lines = p->nr_insn;
   return l;
}

static void end_loops(struct elk_codegen *p, const struct loops *l)
{
   emit(p, ELK_OPCODE_ADD, 2, address(FROM_ADDRESS), stride(address(FROM_ADDRESS), 2, 2, 1), stride(at(ARGUMENTS, STEP_FROM, UW), 2, 2, 1));
   repeat(p, LINES_LEFT, l->lines);
   emit(p, ELK_OPCODE_ADD, 2, at(COUNTERS, FROM, UW), stride(at(COUNTERS, FROM, UW), 2, 2, 1), elk_imm_uw(8));
   repeat(p, HALVES_LEFT, l->halves);
}

/* Makes bytes of the words in RESULT. */
static void pack(struct elk_codegen *p)
{
   saturate(p, move(p, 8, loose(BYTES, 0, UB), at(RESULT, 0, W)));
   move(p, 8, indirect(TO_ADDRESS, 0, UB), loose(BYTES, 0, UB));
}

/* The vector is in VALUES already. */
static void luma_routine(struct elk_codegen *p, const struct routines *r, bool shifted)
{
   const struct elk_reg vector = stride(at(VALUES, VECTOR, W), 2, 2, 1), scratch = at(VALUES, SCRATCH, W);
   const struct elk_reg line = at(LINE, 0, W), result = at(RESULT, 0, W);

   if (shifted) shift_vector(p, VECTOR);

   /* One sample to the left and above more than the block, and two on the other sides */
   place_part(p, VECTOR, false);
   emit(p, ELK_OPCODE_ADD, 2, at(REQUEST, 0, D), stride(at(REQUEST, 0, D), 2, 2, 1), elk_imm_d(-1));
   read_reference(p, r, false);

   /* Many vectors only have whole samples. */
   emit(p, ELK_OPCODE_OR, 1, one(VALUES, SCRATCH, UW), one(VALUES, VECTOR, UW), one(VALUES, VECTOR + 2, UW));
   elk_inst *i = emit(p, ELK_OPCODE_AND, 1, retype(elk_null_reg(), UW), one(VALUES, SCRATCH, UW), elk_imm_uw(3));
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_Z);
   elk_IF(p, ELK_EXECUTE_1);
   struct loops l = start_loops(p, false, SAMPLES * 32 + 32 + 1);
   move(p, 8, indirect(TO_ADDRESS, 0, UB), indirect(FROM_ADDRESS, 0, UB));
   end_loops(p, &l);
   go_back(p, RETURN);
   elk_ENDIF(p);

   /* The filter */
   emit(p, ELK_OPCODE_AND, 2, scratch, vector, elk_imm_uw(3));
   emit(p, ELK_OPCODE_SHL, 1, one(VALUES, SCRATCH, W), one(VALUES, SCRATCH, W), elk_imm_uw(4));
   emit(p, ELK_OPCODE_SHL, 1, one(VALUES, SCRATCH + 2, W), one(VALUES, SCRATCH + 2, W), elk_imm_uw(6));
   emit(p, ELK_OPCODE_ADD, 1, one(VALUES, SCRATCH, W), one(VALUES, SCRATCH, W), one(VALUES, SCRATCH + 2, W));
   emit(p, ELK_OPCODE_ADD, 1, address(FROM_ADDRESS), one(VALUES, SCRATCH, UW), elk_imm_uw(FILTERS * 32));
   move(p, 8, at(FILTER, COLUMNS, W), indirect(FROM_ADDRESS, 0, ELK_REGISTER_TYPE_B));
   move(p, 4, at(FILTER, ROUND_COLUMNS, W), stride(indirect(FROM_ADDRESS, 8, W), 4, 4, 1));
   move(p, 1, one(FILTER, EXCESS, W), elk_imm_w(BIAS));
   emit(p, ELK_OPCODE_ASR, 1, one(FILTER, EXCESS, W), one(FILTER, EXCESS, W), one(FILTER, SHIFT_ROWS, UW));
   emit(p, ELK_OPCODE_ADD, 1, one(FILTER, ROUND_ROWS, W), one(FILTER, ROUND_ROWS, W), elk_imm_w(BIAS));

   l = start_loops(p, false, SAMPLES * 32);
   struct elk_reg above[4], left[4];
   for (unsigned j = 0; j < 4; j++) {
      above[j] = indirect(FROM_ADDRESS, j * 32, UB);
      left[j] = at(LINE, j * 2, W);
   }
   weigh(p, 16, line, above, FILTER, COLUMNS, 4);
   emit(p, ELK_OPCODE_ADD, 16, line, line, one(FILTER, ROUND_COLUMNS, W));
   emit(p, ELK_OPCODE_ASR, 16, line, line, one(FILTER, SHIFT_COLUMNS, UW));
   weigh(p, 8, result, left, FILTER, ROWS, 4);
   emit(p, ELK_OPCODE_ADD, 8, result, result, one(FILTER, ROUND_ROWS, W));
   emit(p, ELK_OPCODE_SHR, 8, retype(result, UW), retype(result, UW), one(FILTER, SHIFT_ROWS, UW));
   emit(p, ELK_OPCODE_ADD, 8, result, result, negate(one(FILTER, EXCESS, W)));
   pack(p);
   end_loops(p, &l);
   go_back(p, RETURN);
}

/* The same for the colors */
static void chroma_routine(struct elk_codegen *p, const struct routines *r, bool shifted)
{
   const struct elk_reg x = one(REQUEST, 0, D), result = at(RESULT, 0, W);
   if (shifted) shift_vector(p, CHROMA_VECTOR);
   place_part(p, CHROMA_VECTOR, true);
   emit(p, ELK_OPCODE_SHL, 1, x, x, elk_imm_ud(1)); /* Pairs of bytes */
   read_reference(p, r, true);

   for (unsigned i = 0; i < 2; i++) {
      const unsigned weights = i ? WEIGHTS_Y : WEIGHTS_X;
      emit(p, ELK_OPCODE_AND, 1, one(VALUES, weights + 2, W), one(VALUES, CHROMA_VECTOR + i * 2, W), elk_imm_uw(3));
      emit(p, ELK_OPCODE_ADD, 1, one(VALUES, weights, W), negate(one(VALUES, weights + 2, W)), elk_imm_w(4));
   }
   const struct loops l = start_loops(p, true, SAMPLES * 32);
   const struct elk_reg above[2] = {indirect(FROM_ADDRESS, 0, UB), indirect(FROM_ADDRESS, 32, UB)};
   const struct elk_reg left[2] = {at(LINE, 0, W), at(LINE, 4, W)};
   weigh(p, 16, at(LINE, 0, W), above, VALUES, WEIGHTS_Y, 2);
   weigh(p, 8, result, left, VALUES, WEIGHTS_X, 2);
   emit(p, ELK_OPCODE_ADD, 8, result, result, one(PICTURE, 0, W));
   emit(p, ELK_OPCODE_ASR, 8, result, result, elk_imm_uw(4));
   pack(p);
   end_loops(p, &l);
   go_back(p, RETURN);
}

/* The vector for the colors is half of the one for Y, with three quarters rounded up. It may be rounded further, towards zero and to
 * half samples (8.3.5.4.1). */
static void halve_vector(struct elk_codegen *p)
{
   const struct elk_reg from = stride(at(VALUES, VECTOR, W), 2, 2, 1), to = at(VALUES, CHROMA_VECTOR, W), pair = stride(to, 2, 2, 1);
   const struct elk_reg scratch = at(VALUES, SCRATCH, W), other = stride(scratch, 2, 2, 1), fast = one(PICTURE, 2, UW);
   emit(p, ELK_OPCODE_AND, 2, to, from, elk_imm_uw(3));
   emit(p, ELK_OPCODE_ADD, 2, to, pair, elk_imm_w(1));
   emit(p, ELK_OPCODE_ASR, 2, to, pair, elk_imm_uw(2));
   emit(p, ELK_OPCODE_ADD, 2, to, pair, from);
   emit(p, ELK_OPCODE_ASR, 2, to, pair, elk_imm_uw(1));
   emit(p, ELK_OPCODE_ASR, 2, scratch, pair, elk_imm_uw(15));
   emit(p, ELK_OPCODE_AND, 2, scratch, other, fast);
   emit(p, ELK_OPCODE_ADD, 2, to, pair, other);
   emit(p, ELK_OPCODE_AND, 2, to, pair, one(PICTURE, 4, UW));
}

/* The line of the macroblock for one of the part */
static unsigned line_of(const struct part *part, unsigned line, bool chroma)
{
   return part->alternate ? part->y + line * 2 : (part->y >> chroma) + line;
}

static void test_bit(struct elk_codegen *p, unsigned bit, unsigned condition)
{
   elk_inst *i = emit(p, ELK_OPCODE_AND, 1, retype(elk_null_reg(), UW), one(MACROBLOCK, MB_FLAGS, UW), elk_imm_uw(bit));
   elk_inst_set_cond_modifier(p->devinfo, i, condition);
}

/* The surface with the reference */
static void choose_source(struct elk_codegen *p, const struct source *from)
{
   const struct elk_reg surface = one(ARGUMENTS, SURFACE, UD);
   if (!from->bit) {
      move(p, 1, surface, elk_imm_ud(VC1_FROM_FRAMES + from->direction * 2));
      return;
   }
   move(p, 1, surface, elk_imm_ud(VC1_FROM_FIELDS + from->direction * 4));
   test_bit(p, from->bit, ELK_CONDITIONAL_NZ);
   predicate(p, emit(p, ELK_OPCODE_ADD, 1, surface, surface, elk_imm_ud(2)));
   if (from->may_switch) {
      test_bit(p, MB_SWITCH, ELK_CONDITIONAL_NZ);
      predicate(p, emit(p, ELK_OPCODE_ADD, 1, surface, surface, elk_imm_d(from->direction ? -4 : 4)));
   }
}

/* The arguments for a part. The prediction goes to this register, and that of the colors is behind it. */
static void describe(struct elk_codegen *p, const struct part *part, const struct source *from, unsigned to)
{
   const unsigned luma = to * 32 + line_of(part, 0, false) * 16 + part->x;
   const unsigned chroma = (to + CHROMA - LUMA) * 32 + line_of(part, 0, true) * 16 + part->x;
   const unsigned limits = from->bit ? (PICTURE + 1) * 32 - VC1_FROM_FIELDS * 4 : PICTURE * 32 + PICTURE_LIMITS - VC1_FROM_FRAMES * 4;
   choose_source(p, from);
   move(p, 1, one(ARGUMENTS, LIMITS, UD), elk_imm_ud((part->alternate ? 3 : 4) << 16 | limits));
   move(p, 1, one(ARGUMENTS, OFFSET, UD), elk_imm_ud((part->alternate ? 0 : part->y) << 16 | part->x));
   move(p, 1, one(ARGUMENTS, LINES, UD), elk_imm_ud(part->width / 8 << 16 | part->height));
   move(p, 1, one(ARGUMENTS, TO, UD), elk_imm_ud(chroma << 16 | luma));
   move(p, 1, one(ARGUMENTS, STEP_FROM, UD), elk_imm_ud((part->alternate ? 32 : 16) << 16 | 32));
}

static void load_vector(struct elk_codegen *p, unsigned place, unsigned number)
{
   move(p, 2, at(VALUES, place, W), stride(at(MACROBLOCK, MB_VECTORS + number * 4, W), 2, 2, 1));
}

/* Y and the colors with the same vector */
static void predict(struct elk_codegen *p, const struct routines *r, const struct part *part, unsigned vector, const struct source *from,
                    unsigned to)
{
   load_vector(p, VECTOR, vector);

   /* In an interlaced frame, the vector for the colors comes from one that counts from the lines of the bottom field to those of the top
    * field, where the first one is that behind. The engine has already added one line for this, which must not be halved. */
   const bool behind = part->alternate && part->y;
   const struct elk_reg y = one(VALUES, VECTOR + 2, W), chroma_y = one(VALUES, CHROMA_VECTOR + 2, W);
   if (behind) {
      test_bit(p, from->bit, ELK_CONDITIONAL_Z);
      predicate(p, emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_w(-4)));
   }
   halve_vector(p);
   if (behind) {
      predicate(p, emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_w(4)));
      predicate(p, emit(p, ELK_OPCODE_ADD, 1, chroma_y, chroma_y, elk_imm_w(4)));
   }
   describe(p, part, from, to);
   call(p, r->luma, RETURN);
   call(p, r->chroma, RETURN);
}

static void average(struct elk_codegen *p, const struct part *part)
{
   for (unsigned chroma = 0; chroma < 2; chroma++)
      for (unsigned y = 0; y < part->height >> chroma; y++) {
         const unsigned at_line = line_of(part, y, chroma) * 16 + (chroma ? (CHROMA - LUMA) * 32 : 0);
         emit(p, ELK_OPCODE_AVG, 16, loose(BYTES, 0, UB), at(LUMA, at_line, UB), at(SECOND, at_line, UB));
         move(p, 16, at(LUMA, at_line, UB), loose(BYTES, 0, UB));
      }
}

/* The average of both directions. The vectors are next to each other. */
static void predict_both(struct elk_codegen *p, const struct routines *r, const struct part *part, unsigned vector, const struct source sources[2])
{
   predict(p, r, part, vector, &sources[0], LUMA);
   predict(p, r, part, vector + 1, &sources[1], SECOND);
   average(p, part);
}

/* One of them, or both. If one field uses the other direction, there is only one. */
static void predict_directions(struct elk_codegen *p, const struct routines *r, const struct part *part, unsigned vector, const struct source sources[2])
{
   const struct elk_reg flags = one(MACROBLOCK, MB_FLAGS, UW);
   if_bits(p, flags, MB_FORWARD);
   if_bits(p, flags, MB_BACKWARD);
   predict_both(p, r, part, vector, (struct source[]){{0, sources[0].bit}, {1, sources[1].bit}});
   elk_ELSE(p);
   predict(p, r, part, vector, &sources[0], LUMA);
   elk_ENDIF(p);
   elk_ELSE(p);
   predict(p, r, part, vector + 1, &sources[1], LUMA);
   elk_ENDIF(p);
}

/* The prediction of an intra block is the same everywhere. */
static void fill(struct elk_codegen *p, unsigned nr, unsigned registers)
{
   for (unsigned i = 0; i < registers; i++) move(p, 8, at(nr + i, 0, UD), one(PICTURE, PICTURE_INTRA, UD));
}

static const struct part whole = {0, 0, 16, 16};

/* A vector for each block of Y, and one for the colors that the engine made from them. Only progressive pictures have intra blocks here.
 * In a field, each vector comes with a bit for the field that it refers to. */
static void predict_blocks(struct elk_codegen *p, const struct routines *r, unsigned direction, bool field)
{
   const struct elk_reg coded = one(MACROBLOCK, MB_CODED, UW);
   for (unsigned i = 0; i < 4; i++) {
      const struct part part = {i % 2 * 8, i / 2 * 8, 8, 8};
      if_bits(p, coded, MB_INTRA_BLOCKS << (3 - i));
      for (unsigned y = 0; y < 8; y++) move(p, 2, at(LUMA, (part.y + y) * 16 + part.x, UD), elk_imm_ud(0x80808080));
      elk_ELSE(p);
      load_vector(p, VECTOR, i);
      describe(p, &part, &(struct source){direction, field ? MB_BOTTOM << i : 0}, LUMA);
      call(p, r->luma, RETURN);
      elk_ENDIF(p);
   }
   if_bits(p, coded, MB_CHROMA_INTRA);
   fill(p, CHROMA, 4);
   elk_ELSE(p);
   move(p, 2, at(VALUES, CHROMA_VECTOR, W), stride(at(MACROBLOCK, MB_CHROMA_VECTOR, W), 2, 2, 1));
   describe(p, &whole, &(struct source){direction, field ? MB_BOTTOM_CHROMA : 0}, LUMA);
   call(p, r->chroma, RETURN);
   elk_ENDIF(p);
}

static void predict_progressive(struct elk_codegen *p, const struct routines *r)
{
   if_bits(p, one(MACROBLOCK, MB_FLAGS, UW), MB_FOUR_VECTORS);
   predict_blocks(p, r, 0, false);
   elk_ELSE(p);
   predict_directions(p, r, &whole, 0, (struct source[]){{0}, {1}});
   elk_ENDIF(p);
}

/* The engine does not tell whether a macroblock in a field has one vector or four. In a P picture, a single one is there four times. In
 * a B picture, the forward ones are the first and the third, and the backward ones are the others. The unused ones are zero then.
 *
 * Four vectors in a B picture can look the same if every other one is zero. Then the vector for the colors differs in general, because the
 * engine makes it from all four. If not even that helps, as for vectors of a quarter of a sample, this takes them as a single one, which is much
 * more common there. */
static void predict_field_direction(struct elk_codegen *p, const struct routines *r, unsigned direction, bool b)
{
   const struct elk_reg different = one(BYTES, 0, UD), scratch = one(BYTES, 4, UD), fields = one(BYTES, 8, UD);
   struct elk_reg vectors[4];
   for (unsigned i = 0; i < 4; i++) vectors[i] = one(MACROBLOCK, MB_VECTORS + i * 4, UD);
   emit(p, ELK_OPCODE_SHR, 1, fields, one(MACROBLOCK, 0, UD), elk_imm_ud(28));
   if (b) {
      /* The bits of the fields should be the same for the first and the third one, too. Those of the unused vectors are zero. */
      emit(p, ELK_OPCODE_XOR, 1, different, vectors[direction], vectors[direction + 2]);
      emit(p, ELK_OPCODE_OR, 1, different, different, vectors[!direction]);
      emit(p, ELK_OPCODE_OR, 1, different, different, vectors[!direction + 2]);
      emit(p, ELK_OPCODE_SHR, 1, scratch, fields, elk_imm_ud(2));
      emit(p, ELK_OPCODE_XOR, 1, scratch, scratch, fields);
      emit(p, ELK_OPCODE_AND, 1, scratch, scratch, elk_imm_ud(1 << direction));
      emit(p, ELK_OPCODE_OR, 1, different, different, scratch);
      emit(p, ELK_OPCODE_AND, 1, scratch, fields, elk_imm_ud(5 << !direction));
      emit(p, ELK_OPCODE_OR, 1, different, different, scratch);

      /* The vector for the colors, and the field for them, must fit to a single vector as well. */
      load_vector(p, VECTOR, direction);
      halve_vector(p);
      emit(p, ELK_OPCODE_XOR, 1, scratch, one(VALUES, CHROMA_VECTOR, UD), one(MACROBLOCK, MB_CHROMA_VECTOR, UD));
      emit(p, ELK_OPCODE_OR, 1, different, different, scratch);
      emit(p, ELK_OPCODE_SHR, 1, scratch, one(MACROBLOCK, 0, UD), elk_imm_ud(26 - direction));
      emit(p, ELK_OPCODE_XOR, 1, scratch, scratch, fields);
      emit(p, ELK_OPCODE_AND, 1, scratch, scratch, elk_imm_ud(1 << direction));
   } else {
      emit(p, ELK_OPCODE_XOR, 1, different, vectors[0], vectors[1]);
      for (unsigned i = 2; i < 4; i++) {
         emit(p, ELK_OPCODE_XOR, 1, scratch, vectors[0], vectors[i]);
         emit(p, ELK_OPCODE_OR, 1, different, different, scratch);
      }
      /* Only 0 and 15 have four equal bits, and one more than that has none in the middle. */
      emit(p, ELK_OPCODE_ADD, 1, scratch, fields, elk_imm_ud(1));
      emit(p, ELK_OPCODE_AND, 1, scratch, scratch, elk_imm_ud(14));
   }
   emit(p, ELK_OPCODE_OR, 1, different, different, scratch);
   compare(p, 1, different, ELK_CONDITIONAL_Z, elk_imm_ud(0));
   elk_IF(p, ELK_EXECUTE_1);
   predict(p, r, &whole, direction, &(struct source){direction, MB_BOTTOM << direction}, LUMA);
   elk_ELSE(p);
   predict_blocks(p, r, direction, true);
   elk_ENDIF(p);
}

static void predict_field(struct elk_codegen *p, const struct routines *r, bool b)
{
   const struct elk_reg flags = one(MACROBLOCK, MB_FLAGS, UW);
   if (!b) {
      predict_field_direction(p, r, 0, false);
      return;
   }
   if_bits(p, flags, MB_FORWARD);
   if_bits(p, flags, MB_BACKWARD);
   predict_both(p, r, &whole, 0, (struct source[]){{0, MB_BOTTOM}, {1, MB_BOTTOM << 1}});
   elk_ELSE(p);
   predict_field_direction(p, r, 0, true);
   elk_ENDIF(p);
   elk_ELSE(p);
   predict_field_direction(p, r, 1, true);
   elk_ENDIF(p);
}

/* An interlaced frame of type P. There are always four vectors, for the quarters of the macroblock, or for the halves of both fields. Most
 * of the time, they are the same. */
static void predict_quarters(struct elk_codegen *p, const struct routines *r)
{
   const struct elk_reg flags = one(MACROBLOCK, MB_FLAGS, UW), bits = one(BYTES, 0, UD), other = one(BYTES, 4, UD);
   if_bits(p, flags, MB_FIELD_MOTION);
   for (unsigned bottom = 0; bottom < 2; bottom++) {
      /* The same vector can also refer to different fields. */
      emit(p, ELK_OPCODE_SHR, 1, bits, one(MACROBLOCK, 0, UD), elk_imm_ud(1));
      emit(p, ELK_OPCODE_XOR, 1, bits, bits, one(MACROBLOCK, 0, UD));
      emit(p, ELK_OPCODE_AND, 1, bits, bits, elk_imm_ud(MB_BOTTOM << 16 << bottom * 2));
      emit(p, ELK_OPCODE_XOR, 1, other, one(MACROBLOCK, MB_VECTORS + bottom * 8, UD), one(MACROBLOCK, MB_VECTORS + bottom * 8 + 4, UD));
      emit(p, ELK_OPCODE_OR, 1, bits, bits, other);
      compare(p, 1, bits, ELK_CONDITIONAL_Z, elk_imm_ud(0));
      elk_IF(p, ELK_EXECUTE_1);
      predict(p, r, &(struct part){0, bottom, 16, 8, true}, bottom * 2, &(struct source){0, MB_BOTTOM << bottom * 2}, LUMA);
      elk_ELSE(p);
      for (unsigned i = 0; i < 2; i++)
         predict(p, r, &(struct part){i * 8, bottom, 8, 8, true}, bottom * 2 + i, &(struct source){0, MB_BOTTOM << (bottom * 2 + i)}, LUMA);
      elk_ENDIF(p);
   }
   elk_ELSE(p);
   emit(p, ELK_OPCODE_XOR, 4, at(BYTES, 0, UD), stride(at(MACROBLOCK, MB_VECTORS, UD), 4, 4, 1), one(MACROBLOCK, MB_VECTORS, UD));
   for (unsigned i = 1; i < 4; i++) emit(p, ELK_OPCODE_OR, 1, bits, bits, one(BYTES, i * 4, UD));
   compare(p, 1, bits, ELK_CONDITIONAL_Z, elk_imm_ud(0));
   elk_IF(p, ELK_EXECUTE_1);
   predict(p, r, &whole, 0, &(struct source){0}, LUMA);
   elk_ELSE(p);
   for (unsigned i = 0; i < 4; i++) predict(p, r, &(struct part){i % 2 * 8, i / 2 * 8, 8, 8}, i, &(struct source){0}, LUMA);
   elk_ENDIF(p);
   elk_ENDIF(p);
}

/* An interlaced frame of type B. The vectors of each field are next to each other, first the forward one. */
static void predict_both_fields(struct elk_codegen *p, const struct routines *r)
{
   if_bits(p, one(MACROBLOCK, MB_FLAGS, UW), MB_FIELD_MOTION);
   for (unsigned bottom = 0; bottom < 2; bottom++) {
      const unsigned bit = MB_BOTTOM << bottom * 2;
      predict_directions(p, r, &(struct part){0, bottom, 16, 8, true}, bottom * 2, (struct source[]){{0, bit, bottom}, {1, bit << 1, bottom}});
   }
   elk_ELSE(p);
   predict_directions(p, r, &whole, 0, (struct source[]){{0}, {1}});
   elk_ENDIF(p);
}

/* ---- Output ---- */

static void add_block(struct elk_codegen *p, struct elk_reg to, struct elk_reg difference)
{
   const struct elk_reg sum = stride(at(BYTES, 0, UB), 16, 8, 2);
   saturate(p, emit(p, ELK_OPCODE_ADD, 8, sum, to, difference));
   move(p, 8, to, sum);
}

/* In a frame with fields, the upper blocks of Y may have the lines of the top field, and the lower ones those of the bottom field. */
static void add_differences(struct elk_codegen *p, bool interlaced)
{
   const struct elk_reg coded = one(MACROBLOCK, MB_CODED, UW), flags = one(MACROBLOCK, MB_FLAGS, UW);
   for (unsigned i = 0; i < 6; i++) {
      if_bits(p, coded, MB_LAST_CODED << (5 - i));
      if (i < 4) {
         const struct part frame = {i % 2 * 8, i / 2 * 8}, field = {i % 2 * 8, i / 2, .alternate = true};
         if (interlaced) {
            if_bits(p, flags, MB_FIELD_TRANSFORM);
            for (unsigned y = 0; y < 8; y++)
               add_block(p, at(LUMA, line_of(&field, y, false) * 16 + field.x, UB), at(DIFFERENCES + i / 2 * 8 + y, i % 2 * 16, W));
            elk_ELSE(p);
         }
         for (unsigned y = 0; y < 8; y++)
            add_block(p, at(LUMA, line_of(&frame, y, false) * 16 + frame.x, UB), at(DIFFERENCES + i / 2 * 8 + y, i % 2 * 16, W));
         if (interlaced) elk_ENDIF(p);
      } else {
         for (unsigned y = 0; y < 8; y++)
            add_block(p, stride(at(CHROMA, y * 16 + i % 2, UB), 16, 8, 2), at(DIFFERENCES + 16 + (i - 4) * 4, y * 16, W));
      }
      elk_ENDIF(p);
   }
}

static void write_macroblock(struct elk_codegen *p)
{
   const struct elk_reg xy = at(REQUEST, 0, UD);
   move(p, 2, xy, stride(at(MACROBLOCK, MB_X, UB), 2, 2, 1));
   emit(p, ELK_OPCODE_SHL, 2, xy, stride(xy, 2, 2, 1), elk_imm_ud(4));
   write_lines(p, VC1_TARGET, LUMA, 16);
   emit(p, ELK_OPCODE_SHR, 1, one(REQUEST, 4, UD), one(REQUEST, 4, UD), elk_imm_ud(1));
   write_lines(p, VC1_TARGET + 1, CHROMA, 8);
}

/* Overlap smoothing changes the differences of intra blocks, which are the whole samples there, before they are cut to 8 bits. It needs all
 * macroblocks around, so other programs do it, and this one just puts the differences away. According to Intel's manual, the fixed unit
 * smooths the edges between columns, but it does not. */
static void keep_differences(struct elk_codegen *p, bool interlaced)
{
   const struct elk_reg flags = one(MACROBLOCK, MB_FLAGS, UW), blocks = one(VALUES, SCRATCH, UW), xy = at(REQUEST, 0, UD);
   const struct elk_reg none = elk_imm_w(VC1_NO_DIFFERENCE);
   if_bits(p, one(PICTURE, PICTURE_OVERLAP, UW), 1);
   move(p, 1, blocks, one(MACROBLOCK, MB_CODED, UW));
   test_bit(p, MB_INTRA, ELK_CONDITIONAL_NZ);
   predicate(p, move(p, 1, blocks, elk_imm_uw(0xffff)));
   test_bit(p, MB_OVERLAP, ELK_CONDITIONAL_Z);
   predicate(p, move(p, 1, blocks, elk_imm_uw(0)));
   for (unsigned i = 0; i < 6; i++) {
      if_bits(p, blocks, i < 4 ? MB_INTRA_BLOCKS << (3 - i) : MB_CHROMA_INTRA);
      elk_ELSE(p);
      for (unsigned y = 0; y < 8; y++)
         move(p, 8, i < 4 ? at(DIFFERENCES + i / 2 * 8 + y, i % 2 * 16, W) : at(DIFFERENCES + 16 + (i - 4) * 4, y * 16, W), none);
      elk_ENDIF(p);
   }

   for (unsigned part = 0; part < 3; part++) { /* The halves of Y, and the colors */
      move(p, 2, xy, stride(at(MACROBLOCK, MB_X, UB), 2, 2, 1));
      emit(p, ELK_OPCODE_SHL, 1, one(REQUEST, 0, UD), one(REQUEST, 0, UD), elk_imm_ud(5));
      emit(p, ELK_OPCODE_SHL, 1, one(REQUEST, 4, UD), one(REQUEST, 4, UD), elk_imm_ud(part == 2 ? 3 : 4));
      if (part == 1) emit(p, ELK_OPCODE_ADD, 1, one(REQUEST, 4, UD), one(REQUEST, 4, UD), elk_imm_ud(8));
      move(p, 1, one(REQUEST, 8, UD), elk_imm_ud(7 << 16 | 31));
      if (part < 2 && interlaced) {
         if_bits(p, flags, MB_FIELD_TRANSFORM);
         for (unsigned y = 0; y < 8; y++) move(p, 8, retype(elk_message_reg(1 + y), UD), at(DIFFERENCES + part * 4 + y / 2 + y % 2 * 8, 0, UD));
         elk_ELSE(p);
      }
      for (unsigned y = 0; y < 8; y++) {
         if (part < 2) {
            move(p, 8, retype(elk_message_reg(1 + y), UD), at(DIFFERENCES + part * 8 + y, 0, UD));
            continue;
         }
         for (unsigned v = 0; v < 2; v++) {
            struct elk_reg to = stride(retype(elk_message_reg(1 + y), W), 16, 8, 2);
            to.subnr = v * 2;
            move(p, 8, to, at(DIFFERENCES + 16 + v * 4, y * 16, W));
         }
      }
      if (part < 2 && interlaced) elk_ENDIF(p);
      send(p, ELK_SFID_DATAPORT_WRITE, elk_null_reg(), REQUEST, 9, 0,
           elk_dp_write_desc(p->devinfo, VC1_KEEP_DIFFERENCES + part / 2, 0, ELK_DATAPORT_WRITE_MESSAGE_MEDIA_BLOCK_WRITE, 0), false);
   }
   elk_ENDIF(p);
}

/* ---- Loop filter ---- */

/* Registers of these programs. A program gets 16 lines of Y and 8 lines of the colors, with edges behind the fourth line and, for Y,
 * behind the twelfth one. For edges between columns, it exchanges rows and columns first, and once more at the end. */
enum {
   ALONG_LUMA = 1, ALONG_CHROMA, STRENGTH, ALONG_FIELDS, /* The constants */
   PLACE,                       /* The word of the command: the position in units of four samples, and in macroblocks */
   EDGES,                       /* Four bytes for the blocks of Y, one for U, and one for V, and then the position in macroblocks */
   READ_LUMA = 8,               /* Two lines in each register */
   READ_CHROMA = READ_LUMA + 8,
   LINES_LUMA = READ_CHROMA + 4,
   LINES_CHROMA = LINES_LUMA + 8,
   BETWEEN = LINES_CHROMA + 4,  /* For the exchange */
   CHOSEN = BETWEEN + 8,        /* The bits of this program from EDGES, with 16 bits for each block */
   ACROSS,                      /* The strengths of the step at the edge, and of those on both sides */
   BEFORE, BEHIND,
   STEP, CHANGE, SIGN, FACTORS, MARKS, THIRDS, SPREAD,
};
_Static_assert((int)SPREAD < (int)BYTES, "registers of the loop filter");
_Static_assert(sizeof(struct vc1_filter_constants) == 128 && sizeof(struct vc1_overlap_constants) == 128 &&
               sizeof(struct vc1_copy_constants) == 128, "size of the constants");

/* (2 * (a - d) - 5 * (b - c) + 4) >> 3 */
static void measure(struct elk_codegen *p, unsigned to, struct elk_reg a, struct elk_reg b, struct elk_reg c, struct elk_reg d)
{
   const struct elk_reg r = at(to, 0, W), t = at(FACTORS, 0, W);
   emit(p, ELK_OPCODE_ADD, 16, r, a, negate(d));
   emit(p, ELK_OPCODE_ADD, 16, t, b, negate(c));
   emit(p, ELK_OPCODE_SHL, 16, r, r, elk_imm_uw(1));
   emit(p, ELK_OPCODE_MUL, 16, t, t, elk_imm_w(5));
   emit(p, ELK_OPCODE_ADD, 16, r, r, negate(t));
   emit(p, ELK_OPCODE_ADD, 16, r, r, elk_imm_w(4));
   emit(p, ELK_OPCODE_ASR, 16, r, r, elk_imm_uw(3));
}

/* The smaller one goes to the first register. */
static void least(struct elk_codegen *p, struct elk_reg a, struct elk_reg b)
{
   compare(p, 16, b, ELK_CONDITIONAL_L, a);
   predicate(p, move(p, 16, a, b));
}

/* Section 8.6.4 of the standard, for 16 samples along an edge. The first line starts at a byte of the register, and the next
 * one so many bytes behind it. */
static void filter_edge(struct elk_codegen *p, unsigned lines, unsigned first, unsigned step_bytes, struct elk_reg chosen,
                        struct elk_reg along, bool chroma)
{
   struct elk_reg line[8];
   for (unsigned i = 0; i < 8; i++) line[i] = at(lines, first + i * step_bytes, UB);
   const struct elk_reg across = at(ACROSS, 0, W), before = at(BEFORE, 0, W), behind = at(BEHIND, 0, W), step = at(STEP, 0, W);
   const struct elk_reg change = at(CHANGE, 0, W), sign = at(SIGN, 0, W), marks = at(MARKS, 0, W);
   measure(p, ACROSS, line[2], line[3], line[4], line[5]);
   measure(p, BEFORE, line[0], line[1], line[2], line[3]);
   measure(p, BEHIND, line[4], line[5], line[6], line[7]);
   move(p, 16, before, elk_abs(before));
   move(p, 16, behind, elk_abs(behind));
   least(p, before, behind);

   /* The samples move towards each other, but at most to the middle. */
   emit(p, ELK_OPCODE_ADD, 16, step, line[3], negate(line[4]));
   move(p, 16, behind, elk_abs(step));
   emit(p, ELK_OPCODE_ASR, 16, behind, behind, elk_imm_uw(1));
   emit(p, ELK_OPCODE_ADD, 16, change, elk_abs(across), negate(before));
   emit(p, ELK_OPCODE_MUL, 16, change, change, elk_imm_w(5));
   emit(p, ELK_OPCODE_ASR, 16, change, change, elk_imm_uw(3));
   least(p, change, behind);
   emit(p, ELK_OPCODE_ASR, 16, sign, step, elk_imm_uw(15));
   emit(p, ELK_OPCODE_XOR, 16, change, change, sign);
   emit(p, ELK_OPCODE_ADD, 16, change, change, negate(sign));

   /* Which samples need it. The third one of each four also decides for the other three. */
   elk_inst *i = emit(p, ELK_OPCODE_AND, 16, retype(elk_null_reg(), UW), chosen, along);
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_NZ);
   compare_more(p, 16, elk_abs(across), ELK_CONDITIONAL_L, one(STRENGTH, 0, W));
   compare_more(p, 16, before, ELK_CONDITIONAL_L, elk_abs(across));
   compare_more(p, 16, behind, ELK_CONDITIONAL_NZ, elk_imm_w(0));
   move(p, 16, marks, elk_imm_w(0));
   predicate(p, move(p, 16, marks, elk_imm_w(1)));
   struct elk_reg thirds = stride(at(MARKS, 4, W), 4, 4, 0);
   if (chroma) {
      /* U and V take turns. */
      for (unsigned half = 0; half < 2; half++) move(p, 8, at(THIRDS, half * 16, W), stride(at(MARKS, half * 16 + 8, W), 0, 2, 1));
      thirds = at(THIRDS, 0, W);
   }
   i = emit(p, ELK_OPCODE_AND, 16, retype(elk_null_reg(), W), marks, thirds);
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_NZ);
   emit(p, ELK_OPCODE_XOR, 16, marks, across, step);
   compare_more(p, 16, marks, ELK_CONDITIONAL_L, elk_imm_w(0));

   for (unsigned side = 0; side < 2; side++) {
      emit(p, ELK_OPCODE_ADD, 16, loose(BYTES, 0, UB), line[3 + side], side ? change : negate(change));
      predicate(p, move(p, 16, line[3 + side], loose(BYTES, 0, UB)));
   }
}

/* Exchanges the rows and the columns of 16 lines with 16 bytes. Each step takes every fourth byte. */
static void turn_luma(struct elk_codegen *p, unsigned to, unsigned from)
{
   for (unsigned step = 0; step < 2; step++)
      for (unsigned i = 0; i < 16; i++)
         move(p, 16, at(step ? to : BETWEEN, (i % 4 * 4 + i / 4) * 16, UB), stride(at(step ? BETWEEN : from, i / 4 * 64 + i % 4, UB), 32, 8, 4));
}

/* The same for eight lines with eight pairs of U and V */
static void turn_chroma(struct elk_codegen *p, unsigned to, unsigned from)
{
   for (unsigned i = 0; i < 16; i++)
      move(p, 4, at(to, i / 2 * 16 + i % 2 * 8, UW), stride(at(from, i % 2 * 64 + i / 2 * 2, UW), 8, 1, 0));
}

/* The place of a macroblock, or one a few samples to the left or above. In a field, it has half of the lines. */
static void place_filter(struct elk_codegen *p, bool chroma, bool field, unsigned left, unsigned up)
{
   const struct elk_reg x = one(REQUEST, 0, D), y = one(REQUEST, 4, D);
   move(p, 1, x, one(EDGES, 6, UB));
   move(p, 1, y, one(EDGES, 7, UB));
   emit(p, ELK_OPCODE_SHL, 1, x, x, elk_imm_ud(4));
   emit(p, ELK_OPCODE_SHL, 1, y, y, elk_imm_ud((chroma ? 3 : 4) - field));
   if (left) emit(p, ELK_OPCODE_ADD, 1, x, x, elk_imm_d(-(int)left));
   if (up) emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_d(-(int)up));
}

static void exchange_samples(struct elk_codegen *p, bool write, unsigned left, unsigned up)
{
   for (unsigned chroma = 0; chroma < 2; chroma++) {
      place_filter(p, chroma, false, left << chroma, up);
      if (write) write_lines(p, chroma, chroma ? READ_CHROMA : READ_LUMA, 16 >> chroma);
      else read_lines(p, chroma ? READ_CHROMA : READ_LUMA, chroma, 16, 16 >> chroma);
   }
}

/* The bits that this program needs are shifted down in CHOSEN. Everything up to the ENDIF only happens if there are any, which is not
 * so for many macroblocks. */
static void if_edges(struct elk_codegen *p, unsigned mask)
{
   const struct elk_reg bits = one(CHOSEN, 0, UD);
   emit(p, ELK_OPCODE_AND, 1, bits, one(EDGES, 4, UD), elk_imm_ud(0xffff));
   emit(p, ELK_OPCODE_OR, 1, bits, bits, one(EDGES, 0, UD));
   elk_inst *i = emit(p, ELK_OPCODE_AND, 1, retype(elk_null_reg(), UD), bits, elk_imm_ud(0x01010101u * mask));
   elk_inst_set_cond_modifier(p->devinfo, i, ELK_CONDITIONAL_NZ);
   elk_IF(p, ELK_EXECUTE_1);
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   move(p, 8, at(CHOSEN, 0, UW), at(EDGES, 0, UB));
}

static struct elk_reg chosen_rows(unsigned nr, unsigned byte) { return stride(at(nr, byte, UW), 1, 8, 0); }
static struct elk_reg chosen_chroma(unsigned nr, unsigned byte) { return stride(at(nr, byte, UW), 0, 2, 1); }

static void filter_rows(struct elk_codegen *p, bool inner)
{
   const unsigned shift = inner ? 6 : 2, up = inner ? 0 : 4;
   if_edges(p, 3 << shift);
   emit(p, ELK_OPCODE_SHR, 8, at(CHOSEN, 0, UW), at(CHOSEN, 0, UW), elk_imm_uw(shift));
   exchange_samples(p, false, 0, up);
   for (unsigned edge = 0; edge < 2; edge++)
      filter_edge(p, READ_LUMA, edge * 128, 16, chosen_rows(CHOSEN, edge * 4), at(ALONG_LUMA, 0, UW), false);
   filter_edge(p, READ_CHROMA, 0, 16, chosen_chroma(CHOSEN, 8), at(ALONG_CHROMA, 0, UW), true);
   exchange_samples(p, true, 0, up);
   elk_ENDIF(p);
}

static void filter_columns(struct elk_codegen *p, bool inner)
{
   const unsigned shift = inner ? 4 : 0, left = inner ? 0 : 4;
   if_edges(p, 3 << shift);
   emit(p, ELK_OPCODE_SHR, 8, at(CHOSEN, 0, UW), at(CHOSEN, 0, UW), elk_imm_uw(shift));
   exchange_samples(p, false, left, 0);
   turn_luma(p, LINES_LUMA, READ_LUMA);
   turn_chroma(p, LINES_CHROMA, READ_CHROMA);
   for (unsigned edge = 0; edge < 2; edge++)
      filter_edge(p, LINES_LUMA, edge * 128, 16, stride(at(CHOSEN, edge * 2, UW), 2, 8, 0), at(ALONG_LUMA, 0, UW), false);
   filter_edge(p, LINES_CHROMA, 0, 16, chosen_chroma(CHOSEN, 8), at(ALONG_CHROMA, 0, UW), true);
   turn_luma(p, READ_LUMA, LINES_LUMA);
   turn_chroma(p, READ_CHROMA, LINES_CHROMA);
   exchange_samples(p, true, left, 0);
   elk_ENDIF(p);
}

/* In an interlaced frame, each field is filtered as if the other one was not there. The edges are four lines or columns apart, and depend
 * on each other from the top to the bottom, or from the left to the right. So the macroblock in front of this one has to be done. The
 * lower one of two bits is for the top field here, and the upper one for the bottom field. */
enum {
   TALL_LUMA = READ_LUMA,       /* 28 lines from the eighth one above the macroblock on. The last four are from the one below. */
   TALL_CHROMA = TALL_LUMA + 14, /* 20 lines */
   WIDE_LUMA = VALUES + 1,      /* 32 columns from the eighth one to the left on, with the samples of the top field first */
   WIDE_CHROMA = WIDE_LUMA + 16, /* 16 columns from the fourth one to the left on */
};
_Static_assert(TALL_CHROMA + 10 <= CHOSEN && WIDE_CHROMA + 8 <= 128, "registers of the loop filter");

static void filter_frame_rows(struct elk_codegen *p)
{
   if_edges(p, 0xcc);
   place_filter(p, false, false, 0, 8);
   read_lines(p, TALL_LUMA, 0, 16, 28);
   place_filter(p, true, false, 0, 8);
   read_lines(p, TALL_CHROMA, 1, 16, 20);
   for (unsigned edge = 0; edge < 4; edge++)
      for (unsigned bottom = 0; bottom < 2; bottom++)
         filter_edge(p, TALL_LUMA, (edge * 4 + bottom) * 16, 32, chosen_rows(CHOSEN, edge / 2 * 4),
                     elk_imm_uw((edge % 2 ? 0x40 : 4) << bottom), false);
   for (unsigned edge = 0; edge < 2; edge++)
      for (unsigned bottom = 0; bottom < 2; bottom++)
         filter_edge(p, TALL_CHROMA, (edge * 4 + bottom) * 16, 32, chosen_chroma(CHOSEN, 8), elk_imm_uw((edge ? 0x40 : 4) << bottom), true);
   place_filter(p, false, false, 0, 8);
   write_lines(p, 0, TALL_LUMA, 16);
   place_filter(p, false, false, 0, 0);
   emit(p, ELK_OPCODE_ADD, 1, one(REQUEST, 4, D), one(REQUEST, 4, D), elk_imm_d(8));
   write_lines(p, 0, TALL_LUMA + 8, 8);
   place_filter(p, true, false, 0, 8);
   write_lines(p, 1, TALL_CHROMA, 16);
   elk_ENDIF(p);
}

/* Reads or writes 16 columns of both fields, and exchanges them with the rows. */
static void exchange_columns(struct elk_codegen *p, bool write, bool chroma, unsigned part)
{
   const unsigned lines = chroma ? 4 : 8, turned = (chroma ? WIDE_CHROMA : WIDE_LUMA) + part * (chroma ? 4 : 8);
   if (write && chroma) turn_chroma(p, READ_LUMA, turned);
   else if (write) turn_luma(p, READ_LUMA, turned);
   for (unsigned bottom = 0; bottom < 2; bottom++) {
      const unsigned surface = VC1_FILTER_FIELDS + bottom * 2 + chroma, registers = READ_LUMA + bottom * lines / 2;
      place_filter(p, chroma, true, 8, 0);
      if (part) emit(p, ELK_OPCODE_ADD, 1, one(REQUEST, 0, D), one(REQUEST, 0, D), elk_imm_d(16));
      if (write) write_lines(p, surface, registers, lines);
      else read_lines(p, registers, surface, 16, lines);
   }
   if (!write && chroma) turn_chroma(p, turned, READ_LUMA);
   else if (!write) turn_luma(p, turned, READ_LUMA);
}

static void filter_frame_columns(struct elk_codegen *p)
{
   const struct elk_reg spread = at(SPREAD, 0, UW);
   if_edges(p, 0x33);
   for (unsigned i = 0; i < 4; i++) exchange_columns(p, false, i / 2, i % 2);
   for (unsigned edge = 0; edge < 4; edge++) {
      /* Four samples of the upper block, four of the lower one, and the same for the bottom field */
      for (unsigned i = 0; i < 2; i++) move(p, 8, at(SPREAD, i * 16, UW), stride(at(CHOSEN, edge / 2 * 2, UW), 2, 4, 0));
      if (edge % 2) emit(p, ELK_OPCODE_SHR, 16, spread, spread, elk_imm_uw(4));
      filter_edge(p, WIDE_LUMA, (4 + edge * 4) * 16, 16, spread, at(ALONG_FIELDS, 0, UW), false);
   }
   for (unsigned edge = 0; edge < 2; edge++) {
      if (edge) emit(p, ELK_OPCODE_SHR, 8, at(CHOSEN, 0, UW), at(CHOSEN, 0, UW), elk_imm_uw(4));
      filter_edge(p, WIDE_CHROMA, edge * 4 * 16, 16, chosen_chroma(CHOSEN, 8), at(ALONG_FIELDS, 0, UW), true);
   }
   for (unsigned i = 0; i < 4; i++) exchange_columns(p, true, i / 2, i % 2);
   elk_ENDIF(p);
}

/* The chip repeats the border of a picture itself, but it counts its width in units of four samples. If the last one is only half full, this
 * completes it. */
static void repeat_column(struct elk_codegen *p)
{
   const struct elk_reg x = one(REQUEST, 0, D), y = one(REQUEST, 4, D);
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   for (unsigned chroma = 0; chroma < 2; chroma++) {
      move(p, 1, x, one(PLACE, 0, UW));
      move(p, 1, y, one(PLACE, 2, UW));
      emit(p, ELK_OPCODE_SHL, 1, x, x, elk_imm_ud(2));
      emit(p, ELK_OPCODE_SHL, 1, y, y, elk_imm_ud(chroma ? 3 : 4));
      move_block(p, false, READ_LUMA, chroma, 4, 16 >> chroma);
      for (unsigned i = 0; i < 2 >> chroma; i++) {
         /* The colors have a whole pair here. */
         if (chroma) move(p, 8, stride(at(READ_LUMA, 2, UW), 16, 8, 2), stride(at(READ_LUMA, 0, UW), 2, 1, 0));
         else for (unsigned j = 2; j < 4; j++) move(p, 8, stride(at(READ_LUMA + i, j, UB), 16, 4, 4), stride(at(READ_LUMA + i, 1, UB), 4, 1, 0));
      }
      move_block(p, true, READ_LUMA, chroma, 4, 16 >> chroma);
   }
}

/* ---- Overlap smoothing ---- */

/* These programs get the first eight bytes that the command for the macroblock has inline, instead of the edges. */
enum { COMMAND = EDGES };
/* The samples on both sides of an edge */
enum { SAMPLE = LINES_LUMA };

/* Section 8.5 of the standard, for one or two registers of samples next to each other: two in front of the edge, and two behind it */
static void smooth_edge(struct elk_codegen *p, unsigned channels, const struct elk_reg samples[4], struct elk_reg round)
{
   const struct elk_reg outer = at(ACROSS, 0, W), both = at(BEFORE, 0, W), other = at(BEHIND, 0, W), result = at(STEP, 0, W);
   emit(p, ELK_OPCODE_ADD, channels, outer, samples[0], negate(samples[3]));
   emit(p, ELK_OPCODE_ADD, channels, both, samples[1], negate(samples[2]));
   emit(p, ELK_OPCODE_ADD, channels, both, both, outer);
   emit(p, ELK_OPCODE_ADD, channels, other, negate(round), elk_imm_w(7));
   /* A block has differences everywhere or nowhere. */
   compare(p, channels, samples[0], ELK_CONDITIONAL_NZ, elk_imm_w(VC1_NO_DIFFERENCE));
   compare_more(p, channels, samples[3], ELK_CONDITIONAL_NZ, elk_imm_w(VC1_NO_DIFFERENCE));
   for (unsigned i = 0; i < 4; i++) {
      const struct elk_reg change = i % 3 ? both : outer;
      emit(p, ELK_OPCODE_SHL, channels, result, samples[i], elk_imm_uw(3));
      emit(p, ELK_OPCODE_ADD, channels, result, result, i < 2 ? negate(change) : change);
      emit(p, ELK_OPCODE_ADD, channels, result, result, i % 2 ? other : round);
      emit(p, ELK_OPCODE_ASR, channels, result, result, elk_imm_uw(3));
      predicate(p, move(p, channels, samples[i], result));
   }
}

/* The place of the differences for a macroblock. They have two bytes, and there are pairs for the colors. */
static void place_differences(struct elk_codegen *p, bool chroma, int left, int up)
{
   const struct elk_reg x = one(REQUEST, 0, D), y = one(REQUEST, 4, D);
   move(p, 1, x, one(COMMAND, MB_X, UB));
   move(p, 1, y, one(COMMAND, MB_Y, UB));
   emit(p, ELK_OPCODE_SHL, 1, x, x, elk_imm_ud(5));
   emit(p, ELK_OPCODE_SHL, 1, y, y, elk_imm_ud(chroma ? 3 : 4));
   emit(p, ELK_OPCODE_ADD, 1, x, x, elk_imm_d(-left));
   emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_d(-up));
}

/* The edge on the left or above, and for Y the one in the middle. The first one is not there at the border of the picture. The one above is
 * also not there at the start of a slice, so the command says whether to smooth it. */
static void smooth_edges(struct elk_codegen *p, bool rows)
{
   if_bits(p, one(COMMAND, MB_FLAGS, UW), MB_OVERLAP);
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   for (unsigned edge = 0; edge < 3; edge++) {
      const bool chroma = edge == 2, middle = edge == 1;
      const unsigned surface = VC1_DIFFERENCES + chroma, width = rows ? 32 : chroma ? 16 : 8, lines = rows ? 4 : chroma ? 8 : 16;
      const int left = rows ? 0 : middle ? 4 - 16 : chroma ? 8 : 4, up = !rows ? 0 : middle ? 2 - 8 : 2;
      if (!middle) {
         move(p, 1, one(CHANGE, 0, UW), one(COMMAND, rows ? MB_EDGES : MB_X, UB));
         if_bits(p, one(CHANGE, 0, UW), rows ? 3 : 0xffff); /* Those above the two upper blocks */
      }
      place_differences(p, chroma, left, up);
      move_block(p, false, READ_LUMA, surface, width, lines);
      const struct elk_reg round = at(ALONG_LUMA, chroma ? 16 : 0, W);
      struct elk_reg samples[4];
      if (rows) {
         for (unsigned i = 0; i < 4; i++) samples[i] = at(READ_LUMA + i, 0, W);
         smooth_edge(p, 16, samples, stride(round, 0, 8, 1));
      } else {
         /* Each half gives eight values for each place in front of the edge or behind it. */
         for (unsigned half = 0; half < 2; half++) {
            const unsigned from = READ_LUMA + half * 2;
            for (unsigned i = 0; i < 4; i++) {
               samples[i] = at(SAMPLE + i, 0, W);
               move(p, 8, samples[i], chroma ? stride(at(from, i * 4, W), 8, 2, 1) : stride(at(from, i * 2, W), 4, 1, 0));
            }
            smooth_edge(p, 8, samples, round);
            for (unsigned i = 0; i < 4; i++) {
               if (chroma) for (unsigned y = 0; y < 4; y++) move(p, 2, at(from, y * 16 + i * 4, W), stride(at(SAMPLE + i, y * 4, W), 2, 2, 1));
               else for (unsigned j = 0; j < 2; j++) move(p, 4, stride(at(from + j, i * 2, W), 16, 4, 4), stride(at(SAMPLE + i, j * 8, W), 4, 4, 1));
            }
         }
      }
      place_differences(p, chroma, left, up);
      move_block(p, true, READ_LUMA, surface, width, lines);
      if (!middle) elk_ENDIF(p);
   }
   elk_ENDIF(p);
}

static void finish_overlap(struct elk_codegen *p)
{
   if_bits(p, one(COMMAND, MB_FLAGS, UW), MB_OVERLAP);
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   for (unsigned part = 0; part < 3; part++) { /* The halves of Y, and the colors */
      const bool chroma = part == 2;
      const struct elk_reg x = one(REQUEST, 0, D);
      place_differences(p, chroma, 0, part == 1 ? -8 : 0);
      move_block(p, false, READ_LUMA, VC1_DIFFERENCES + chroma, 32, 8);
      emit(p, ELK_OPCODE_ASR, 1, x, x, elk_imm_ud(1));
      move_block(p, false, LINES_LUMA, chroma, 16, 8);
      for (unsigned y = 0; y < 8; y++) {
         const struct elk_reg difference = at(READ_LUMA + y, 0, W);
         compare(p, 16, difference, ELK_CONDITIONAL_NZ, elk_imm_w(VC1_NO_DIFFERENCE));
         saturate(p, emit(p, ELK_OPCODE_ADD, 16, loose(BYTES, 0, UB), difference, elk_imm_w(128)));
         predicate(p, move(p, 16, at(LINES_LUMA, y * 16, UB), loose(BYTES, 0, UB)));
      }
      move_block(p, true, LINES_LUMA, chroma, 16, 8);
   }
   elk_ENDIF(p);
}

/* ---- Copies ---- */

/* The place of the block in PLACE, which has 16 bytes in each line, or less in a source that is smaller. */
static void place_copy(struct elk_codegen *p, unsigned width, unsigned lines, int left, int up)
{
   const struct elk_reg x = one(REQUEST, 0, D), y = one(REQUEST, 4, D);
   move(p, 1, x, one(PLACE, 0, UW));
   move(p, 1, y, one(PLACE, 2, UW));
   emit(p, ELK_OPCODE_SHL, 1, x, x, elk_imm_ud(util_logbase2(width)));
   emit(p, ELK_OPCODE_SHL, 1, y, y, elk_imm_ud(util_logbase2(lines)));
   if (left) emit(p, ELK_OPCODE_ADD, 1, x, x, elk_imm_d(-left));
   if (up) emit(p, ELK_OPCODE_ADD, 1, y, y, elk_imm_d(-up));
}

/* Reads lines of 16 bytes, and changes their range. */
static void read_copy(struct elk_codegen *p, bool chroma, unsigned lines)
{
   const struct elk_reg result = at(STEP, 0, W);
   move_block(p, false, READ_LUMA, VC1_SOURCE + chroma, 16, lines);
   for (unsigned i = 0; i < lines; i++) {
      const struct elk_reg line = at(READ_LUMA, i * 16, UB);
      emit(p, ELK_OPCODE_MUL, 16, result, line, one(ALONG_LUMA, chroma * 2, W));
      emit(p, ELK_OPCODE_ADD, 16, result, result, one(ALONG_LUMA, 4 + chroma * 2, W));
      emit(p, ELK_OPCODE_ASR, 16, result, result, elk_imm_uw(6));
      saturate(p, move(p, 16, loose(BYTES, 0, UB), result));
      move(p, 16, line, loose(BYTES, 0, UB));
   }
}

static void copy(struct elk_codegen *p)
{
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   for (unsigned chroma = 0; chroma < 2; chroma++) {
      place_copy(p, 16, 16 >> chroma, 0, 0);
      read_copy(p, chroma, 16 >> chroma);
      move_block(p, true, READ_LUMA, chroma, 16, 16 >> chroma);
   }
}

/* One of the two samples that take the place of the third one of these. The filter is that of section 3.7 in the "DirectX Video Acceleration
 * Specification for Windows Media Video v8, v9 and vA Decoding", except for the border of a picture, where that mirrors two samples and the
 * chip repeats the last one. The results are every other one of BYTES. */
static void enlarge_samples(struct elk_codegen *p, unsigned channels, const struct elk_reg from[5], bool second, unsigned round)
{
   static const int weights[4] = {28, 6, -3, 1};
   const struct elk_reg result = at(STEP, 0, W);
   const struct elk_reg order[4] = {from[2], from[second ? 3 : 1], from[second ? 1 : 3], from[second ? 0 : 4]};
   for (unsigned i = 0; i < 4; i++)
      emit(p, i ? ELK_OPCODE_MAC : ELK_OPCODE_MUL, channels, i < 3 ? retype(elk_null_reg(), W) : result, order[i], elk_imm_w(weights[i]));
   emit(p, ELK_OPCODE_ADD, channels, result, result, elk_imm_w(round));
   emit(p, ELK_OPCODE_ASR, channels, result, result, elk_imm_uw(5));
   saturate(p, move(p, channels, loose(BYTES, 0, UB), result));
}

/* Copies a picture with twice the width. */
static void widen(struct elk_codegen *p)
{
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   for (unsigned chroma = 0; chroma < 2; chroma++) {
      const unsigned lines = 16 >> chroma, bytes = 1 << chroma;
      place_copy(p, 8, lines, 2 * bytes, 0);
      read_copy(p, chroma, lines);
      for (unsigned i = 0; i < lines * 2; i++) {
         const unsigned line = i / 2 * 16, second = i % 2;
         struct elk_reg from[5];
         for (unsigned j = 0; j < 5; j++) from[j] = at(READ_LUMA, line + j * bytes, UB);
         enlarge_samples(p, 8, from, second, 15);
         if (chroma) {
            move(p, 8, at(CHANGE, 0, UB), loose(BYTES, 0, UB));
            move(p, 4, stride(at(LINES_LUMA, line + second * 2, UW), 8, 4, 2), stride(at(CHANGE, 0, UW), 4, 4, 1));
         } else {
            move(p, 8, loose(LINES_LUMA, line + second, UB), loose(BYTES, 0, UB));
         }
      }
      place_copy(p, 16, lines, 0, 0);
      move_block(p, true, LINES_LUMA, chroma, 16, lines);
   }
}

/* And with twice the height */
static void heighten(struct elk_codegen *p)
{
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   for (unsigned chroma = 0; chroma < 2; chroma++) {
      const unsigned lines = 16 >> chroma;
      place_copy(p, 16, lines / 2, 0, 2);
      read_copy(p, chroma, lines / 2 + 4);
      for (unsigned i = 0; i < lines; i++) {
         struct elk_reg from[5];
         for (unsigned j = 0; j < 5; j++) from[j] = at(READ_LUMA, (i / 2 + j) * 16, UB);
         enlarge_samples(p, 16, from, i % 2, 16);
         move(p, 16, at(LINES_LUMA, i * 16, UB), loose(BYTES, 0, UB));
      }
      place_copy(p, 16, lines, 0, 0);
      move_block(p, true, LINES_LUMA, chroma, 16, lines);
   }
}

void vc1_fill_filter_constants(struct vc1_filter_constants *c, unsigned quantizer)
{
   *c = (struct vc1_filter_constants){.quantizer = quantizer};
   for (unsigned i = 0; i < 16; i++) {
      c->luma[i] = 2 >> i / 4 % 2;
      c->chroma[i] = 2 >> i / 8;
      c->fields[i] = 1 << i / 8;
   }
}

void vc1_fill_overlap_constants(struct vc1_overlap_constants *c)
{
   *c = (struct vc1_overlap_constants){0};
   for (unsigned i = 0; i < 8; i++) {
      c->round[i] = 4 - i % 2;
      c->round_pairs[i] = 4 - i / 2 % 2;
   }
}

/* ---- Programs ---- */

static void draw_macroblock(struct elk_codegen *p, const struct routines *r, enum vc1_program number)
{
   move(p, 8, at(REQUEST, 0, UD), elk_imm_ud(0));
   if_bits(p, one(MACROBLOCK, MB_FLAGS, UW), MB_INTRA);
   fill(p, LUMA, 12);
   elk_ELSE(p);
   if (number == VC1_DRAW_FRAME_P) predict_quarters(p, r);
   else if (number == VC1_DRAW_FRAME_B) predict_both_fields(p, r);
   else if (number == VC1_DRAW_PROGRESSIVE) predict_progressive(p, r);
   else predict_field(p, r, number == VC1_DRAW_FIELD_B);
   elk_ENDIF(p);
   add_differences(p, number == VC1_DRAW_FRAME_P || number == VC1_DRAW_FRAME_B);
   write_macroblock(p);
   if (number != VC1_DRAW_FRAME_B && number != VC1_DRAW_FIELD_B) keep_differences(p, number == VC1_DRAW_FRAME_P);
}

static void program(struct elk_codegen *p, const struct routines *routines, enum vc1_program number)
{
   switch ((int)number) {
   case VC1_FILTER_ROWS: case VC1_FILTER_INNER_ROWS: filter_rows(p, number == VC1_FILTER_INNER_ROWS); break;
   case VC1_FILTER_COLUMNS: case VC1_FILTER_INNER_COLUMNS: filter_columns(p, number == VC1_FILTER_INNER_COLUMNS); break;
   case VC1_FILTER_FRAME_ROWS: filter_frame_rows(p); break;
   case VC1_FILTER_FRAME_COLUMNS: filter_frame_columns(p); break;
   case VC1_REPEAT_COLUMN: repeat_column(p); break;
   case VC1_OVERLAP_COLUMNS: case VC1_OVERLAP_ROWS: smooth_edges(p, number == VC1_OVERLAP_ROWS); break;
   case VC1_OVERLAP_FINISH: finish_overlap(p); break;
   case VC1_COPY: copy(p); break;
   case VC1_WIDEN: widen(p); break;
   case VC1_HEIGHTEN: heighten(p); break;
   default: draw_macroblock(p, &routines[number == VC1_DRAW_FIELD_P || number == VC1_DRAW_FIELD_B], number);
   }
   end(p);
}

void vc1_fill_filters(struct vc1_filter filters[16], bool bilinear, unsigned rounding)
{
   static const int8_t cubic[4][4] = {{0, 1, 0, 0}, {-4, 53, 18, -3}, {-1, 9, 9, -1}, {-3, 18, 53, -4}};
   static const int8_t middle[4][4] = {{0, 1, 0, 0}, {0, 1, 1, 0}, {0, 1, 1, 0}, {0, 1, 1, 0}};
   static const uint8_t halves[4] = {0, 5, 1, 5}, whole[4] = {0, 6, 4, 6};
   for (unsigned i = 0; i < 16; i++) {
      const unsigned x = i % 4, y = i / 4;
      struct vc1_filter *f = &filters[i];
      *f = (struct vc1_filter){0};
      memcpy(f->columns, bilinear ? middle[y] : cubic[y], 4);
      memcpy(f->rows, bilinear ? middle[x] : cubic[x], 4);
      if (bilinear) {
         if (x) f->shift_rows = y ? 2 : 1;
         else f->shift_columns = !!y;
      } else if (x && y) {
         /* The first step leaves some bits, so that both together divide by the sum of the factors. */
         f->shift_columns = (halves[x] + halves[y]) >> 1;
         f->round_columns = (1 << (f->shift_columns - 1)) - 1 + rounding;
         f->shift_rows = 7;
      } else {
         f->shift_rows = whole[x];
         f->shift_columns = whole[y];
         if (y) f->round_columns = (1 << (f->shift_columns - 1)) - 1 + rounding;
      }
      if (f->shift_rows) f->round_rows = (1 << (f->shift_rows - 1)) - rounding;
      if (bilinear && !x && y) f->round_columns = 1 - rounding;
   }
}

bool vc1_programs_create(struct vc1_programs *programs, unsigned pci_id)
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

   struct routines routines[2]; /* For frames and for fields */
   for (unsigned field = 0; field < 2; field++) {
      struct routines *r = &routines[field];
      r->border = p.nr_insn;
      border_routine(&p);
      r->luma = p.nr_insn;
      luma_routine(&p, r, field);
      r->chroma = p.nr_insn;
      chroma_routine(&p, r, field);
   }
   for (unsigned i = 0; i < VC1_PROGRAMS; i++) {
      elk_realign(&p, 64);
      programs->start[i] = p.next_insn_offset;
      program(&p, routines, i);
   }
   unsigned bytes;
   const unsigned *words = elk_get_program(&p, &bytes);
   programs->bytes = bytes + 128; /* The chip reads instructions ahead of the last one. */
   programs->words = calloc(1, programs->bytes);
   if (programs->words) memcpy(programs->words, words, bytes);
   ralloc_free(memory);
   return programs->words != NULL;
}
