/* SPDX-License-Identifier: MIT */
/* Commands for macroblocks of VC-1 that the processor has already read. What the program sends follows the "DirectX Video Acceleration
 * Specification for Windows Media Video v8, v9 and vA Decoding" of Microsoft, and the commands follow section 1.7.3.5 in volume 2, part 2 of
 * Intel's manual of February 2010 (IHD-OS-022810-R1V2PT2). */
#include <stddef.h>
#include <string.h>
#include "vc1_macroblocks.h"

_Static_assert(sizeof(struct vc1_macroblock) == VC1_MACROBLOCK_BYTES &&
               offsetof(struct vc1_macroblock, vectors) == VC1_INTRA_MACROBLOCK_BYTES, "DXVA structures");

/* In the type. Most bits are the same in the command. */
enum {
   INTRA = 1 << 0, FORWARD = 1 << 1, BACKWARD = 1 << 2, FOUR_VECTORS = 1 << 3, OVERLAP = 1 << 4, FIELD_TRANSFORM = 1 << 5,
   FIELD_MOTION = 1 << 8, FRAME_MOTION = 1 << 9, SLICE_START = 1 << 11, BOTTOM = 1 << 12 /* For the first vector, and then the others */,
   SAME = INTRA | FORWARD | BACKWARD | FOUR_VECTORS | OVERLAP | FIELD_TRANSFORM | FIELD_MOTION | FRAME_MOTION,
};
/* Only in the command */
enum { SWITCH = 1 << 6, BOTTOM_CHROMA = 1 << 10 };
/* In the pattern, for the first of the four or six blocks. The others follow to the right. The last three are only in the command. */
enum { INTRA_BLOCK = 1 << 15, CODED_BLOCK = 1 << 11, INTRA_CHROMA = 1 << 5, LAST_ROW = 1 << 4, LAST_COLUMN = 1 << 3 };
enum { END_OF_BLOCK = 1 };
/* With the place, for the program that smooths the edges above the two upper blocks */
enum { TOP_EDGES = 3 << 16 };

/* The value in the middle, or the average of two (section 3.2.14.2) */
static int median(const int *v, unsigned count)
{
   int sum = 0, least = v[0], most = v[0];
   for (unsigned i = 0; i < count; i++) {
      sum += v[i];
      if (v[i] < least) least = v[i];
      if (v[i] > most) most = v[i];
   }
   if (count > 2) sum -= least + most;
   return count == 3 ? sum : sum / 2;
}

/* Half of a vector for Y, with three quarters rounded up. It may only have half samples. */
static int halve(int v, bool fast)
{
   v = (v + ((v & 3) == 3)) >> 1;
   return fast ? v / 2 * 2 : v;
}

/* In a field, the program has added the half of a line that the other field of the reference is higher or lower. The vectors for the colors come
 * from the ones without it, and the programs of the chip add it to both. */
static void remove_shift(const struct vc1_macroblocks *p, struct vc1_macroblock *m)
{
   for (unsigned i = 0; i < 4; i++)
      if ((m->type >> (12 + i) & 1) != p->bottom) m->vectors[i][1] -= p->bottom ? 2 : -2;
}

/* The vector for the colors, if there are four for Y. In a field, only those count that refer to the same field as most of them, or to the one
 * with the same parity if there are two of each (section 10.3.5.4.3.4 of SMPTE 421M). */
static uint32_t chroma_vector(const struct vc1_macroblocks *p, const struct vc1_macroblock *m, unsigned *flags, unsigned *pattern)
{
   int v[2][4];
   unsigned n = 0;
   bool bottom = false;
   if (p->coding == VC1_FIELDS) {
      unsigned fields = 0;
      for (unsigned i = 0; i < 4; i++) fields += m->type >> (12 + i) & 1;
      bottom = fields > 2 || (fields == 2 && p->bottom);
      if (bottom) *flags |= BOTTOM_CHROMA;
   }
   for (unsigned i = 0; i < 4; i++) {
      if (p->coding == VC1_FIELDS ? (m->type >> (12 + i) & 1) != bottom : m->pattern & INTRA_BLOCK >> i) continue;
      v[0][n] = m->vectors[i][0];
      v[1][n++] = m->vectors[i][1];
   }
   if (n < 2) {
      *pattern |= INTRA_CHROMA;
      return 0;
   }
   return (uint16_t)halve(median(v[0], n), p->fast_chroma) | (uint32_t)halve(median(v[1], n), p->fast_chroma) << 16;
}

/* The unit wants a vector in every place that it could look at, while the program only fills those that it needs. */
static void write_vectors(const struct vc1_macroblocks *p, const struct vc1_macroblock *m, uint32_t *command, unsigned *flags,
                          unsigned *pattern)
{
   uint32_t v[4], chroma = 0;
   unsigned fields = m->type >> 12;
   memcpy(v, m->vectors, sizeof(v));
   if (m->type & FOUR_VECTORS) {
      if (p->coding != VC1_INTERLACED_FRAME) chroma = chroma_vector(p, m, flags, pattern);
   } else if (p->coding == VC1_INTERLACED_FRAME && m->type & FIELD_MOTION) {
      if (!p->backward) {
         v[1] = v[0];
         v[3] = v[2];
         fields = (fields & 5) * 3;
      } else if (!(m->type & FORWARD) != !(m->type & BACKWARD)) {
         /* The bit for the direction that the first field does not use tells whether the second field uses that one. The chip looks for the
          * vector of the second field in the place for the direction of the first one. */
         const unsigned other = m->type & FORWARD ? 1 : 0;
         if (fields >> other & 1) {
            *flags |= SWITCH;
            v[3 - other] = v[2 + other];
            v[2 + other] = 0;
            fields = (fields & 1 << !other) | (fields >> (2 + other) & 1) << (3 - other);
         }
      }
   } else if (!p->backward || !(m->type & FORWARD) != !(m->type & BACKWARD)) {
      /* The programs for B pictures in fields recognize a single vector by the places that it takes, and by the one for the colors. */
      const unsigned used = p->backward && !(m->type & FORWARD);
      for (unsigned i = 0; i < 4; i++) v[i] = p->backward && i % 2 != used ? 0 : v[used];
      fields = (fields >> used & 1) * (p->backward ? 5 << used : 15);
      if (fields) *flags |= BOTTOM_CHROMA;
      chroma = (uint16_t)halve((int16_t)v[used], p->fast_chroma) | (uint32_t)halve((int16_t)(v[used] >> 16), p->fast_chroma) << 16;
   } else {
      v[2] = v[0];
      v[3] = v[1];
      fields = (fields & 3) * 5;
   }
   if (p->coding == VC1_INTERLACED_FRAME && m->type & FIELD_MOTION) {
      /* From the bottom field to the top one, the unit counts from the line behind the one that the program counts from. */
      for (unsigned i = 2; i < 4; i++)
         if (!(fields >> i & 1) && (!p->backward || m->type & (i == 2 ? FORWARD : BACKWARD))) v[i] += 4u << 16;
   }
   memcpy(command + 6, v, sizeof(v));
   command[10] = chroma;
   *flags |= fields << 12;
}

/* The number of transforms in a block that have coefficients. The code for the chip has their bits in the opposite order. */
static unsigned read_sizes(unsigned size, unsigned *code)
{
   static const uint8_t transforms[4] = {1, 2, 2, 4};
   const unsigned kind = size & 3, count = transforms[kind];
   unsigned n = 0;
   *code = kind;
   for (unsigned i = 0; i < count; i++) {
      if (!(size >> (2 + count - 1 - i) & 1)) continue;
      *code |= 4 << i;
      n++;
   }
   return n;
}

bool vc1_write_macroblock(const struct vc1_macroblocks *p, const struct vc1_macroblock *from, const uint32_t *coefficients, unsigned count,
                          uint32_t command[VC1_COMMAND_WORDS], uint32_t *to, unsigned to_bytes)
{
   static const uint8_t most[4] = {64, 32, 32, 16};
   struct vc1_macroblock copy = *from, *m = &copy;
   if (p->coding == VC1_FIELDS) remove_shift(p, m);
   const bool intra = p->intra || m->type & INTRA;
   unsigned flags = m->type & SAME, pattern = 0, used = 0, written = 0;
   uint8_t codes[8] = {0};
   memset(command, 0, VC1_COMMAND_WORDS * 4);
   if (intra) flags = (flags & (OVERLAP | FIELD_TRANSFORM)) | INTRA;
   else write_vectors(p, m, command, &flags, &pattern);
   if (p->coding == VC1_PROGRESSIVE) {
      if (flags & FOUR_VECTORS) pattern |= m->pattern & 15 * (INTRA_BLOCK >> 3);
      /* The decoder of Windows does not say that single intra blocks are smoothed too. */
      if (p->overlap && pattern & 15 * (INTRA_BLOCK >> 3)) flags |= OVERLAP;
   } else {
      flags &= ~FOUR_VECTORS; /* Only a progressive picture has this flag. */
      /* In a field, motion is always that of fields for the unit. */
      if (p->coding == VC1_FIELDS && !intra) flags = (flags & ~FRAME_MOTION) | FIELD_MOTION;
   }

   for (unsigned i = 0; i < 6; i++) {
      const bool intra_block = intra || (i < 4 ? pattern & INTRA_BLOCK >> i : pattern & INTRA_CHROMA) != 0;
      unsigned code, blocks = 0;
      /* An intra block always has coefficients, even if the pattern does not say so. Only the decision for the colors is not known to the program, so
       * the sizes tell whether they have any. The decoder of Windows leaves the sizes out if the whole macroblock is intra. */
      if (m->pattern & CODED_BLOCK >> i || intra || (intra_block && (i < 4 || m->sizes[i]))) {
         blocks = read_sizes(intra_block ? 4 : m->sizes[i], &code);
         const unsigned start = used, limit = most[code & 3];
         for (unsigned left = blocks; left; used++) {
            if (used >= count || (coefficients[used] & 0xffff) >> 1 >= limit || used - start >= 64) return false;
            to[written++] = coefficients[used];
            if (coefficients[used] & END_OF_BLOCK) left--;
         }
      } else if (intra_block) {
         /* The unit waits for at least one coefficient in each of these. */
         to[written++] = END_OF_BLOCK;
         code = 4;
         blocks = 1;
      }
      if (!blocks) continue;
      pattern |= CODED_BLOCK >> i;
      codes[i] = code;
   }
   const unsigned x = m->address % p->width, y = m->address / p->width;
   if (y + 1 == p->height) pattern |= LAST_ROW;
   if (x + 1 == p->width) pattern |= LAST_COLUMN;
   command[2] = written * 4;
   command[3] = to_bytes;
   command[4] = flags << 16 | pattern;
   command[5] = y << 8 | x;
   if (flags & OVERLAP && y && !(m->type & SLICE_START)) command[5] |= TOP_EDGES;
   memcpy(command + 11, codes, sizeof(codes));
   return true;
}
