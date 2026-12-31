/* SPDX-License-Identifier: MIT */
/* The syntax, the codes, and the names in the comments are those of SMPTE 421M, section 7.1 for progressive frames,
 * section 9.1 for interlaced ones, and section 8.7 for the bitplanes. */
#include <string.h>
#include "vc1_header.h"

struct reader {
   const uint8_t *data;
   unsigned bytes;
   unsigned at, bit;  /* The byte that comes next, and how many of its bits are gone */
   unsigned zeros;    /* Bytes of zeros in front of it */
   bool failed;
};

/* Two zeros are followed by an additional 3 in the stream if the data could look like a start code otherwise. */
static void skip_escape(struct reader *r)
{
   if (r->zeros >= 2 && r->at < r->bytes && r->data[r->at] == 3) {
      r->at++;
      r->zeros = 0;
   }
}

static unsigned bit(struct reader *r)
{
   if (!r->bit) skip_escape(r);
   if (r->at >= r->bytes) {
      r->failed = true;
      return 0;
   }
   const unsigned value = r->data[r->at] >> (7 - r->bit) & 1;
   if (++r->bit == 8) {
      r->zeros = r->data[r->at] ? 0 : r->zeros + 1;
      r->bit = 0;
      r->at++;
   }
   return value;
}

static unsigned bits(struct reader *r, unsigned count)
{
   unsigned value = 0;
   while (count--) value = value << 1 | bit(r);
   return value;
}

/* How often the bit repeats before another one, up to a limit */
static unsigned repeated(struct reader *r, unsigned value, unsigned limit)
{
   unsigned n = 0;
   while (n < limit && bit(r) == value) n++;
   return n;
}

/* The codes 0, 10, and 11 */
static unsigned one_of_three(struct reader *r) { return repeated(r, 1, 2); }

/* ---- Bitplanes ---- */

/* Two macroblocks in one code. The lower bit is for the first one. */
static unsigned pair(struct reader *r)
{
   if (!bit(r)) return 0;
   return bit(r) ? 3 : 1 + bit(r);
}

/* Six macroblocks in one code (table 81). The code tells how many of them have their bit set, and then which ones. Up to
 * three, the numbers go up. Above that, they go down. */
static unsigned six(struct reader *r)
{
   static const uint8_t twos[16] = {3, 5, 6, 9, 10, 12, 17, 18, 20, 24, 33, 34, 36, 40, 48};
   static const uint8_t fours[16] = {60, 58, 57, 54, 53, 51, 46, 45, 43, 39, 30, 29, 27, 23, 15};
   static const uint8_t fives[8] = {0, 0, 62, 61, 59, 55, 47, 31};
   if (bit(r)) return 0;
   const unsigned first = bits(r, 3);
   if (first >= 2) return 1u << (first - 2);
   unsigned value;
   if (!first) {
      value = twos[bits(r, 4)];
   } else if (!bit(r)) {
      /* Five of the bits are here. The sixth one is set if there would be only two without it. */
      value = bits(r, 5);
      const unsigned set = __builtin_popcount(value);
      value = set == 3 ? value : set == 2 ? value | 32 : 0;
   } else if (bit(r)) {
      return 63;
   } else {
      const unsigned which = bits(r, 3);
      value = which ? fives[which] : fours[bits(r, 4)];
   }
   if (!value) r->failed = true;
   return value;
}

struct plane {
   uint8_t *to;
   unsigned width, height;
   uint8_t mask;
};

static void set(const struct plane *p, unsigned x, unsigned y, unsigned value)
{
   uint8_t *to = &p->to[y * p->width + x];
   *to = value ? *to | p->mask : *to & ~p->mask;
}

static unsigned get(const struct plane *p, unsigned x, unsigned y) { return !!(p->to[y * p->width + x] & p->mask); }

/* Rows or columns, each with a bit that tells whether any other ones follow for it */
static void read_rows(struct reader *r, const struct plane *p, unsigned x0, unsigned rows)
{
   for (unsigned y = 0; y < rows; y++) {
      const bool any = bit(r);
      for (unsigned x = x0; x < p->width; x++) set(p, x, y, any && bit(r));
   }
}

static void read_columns(struct reader *r, const struct plane *p, unsigned columns)
{
   for (unsigned x = 0; x < columns; x++) {
      const bool any = bit(r);
      for (unsigned y = 0; y < p->height; y++) set(p, x, y, any && bit(r));
   }
}

static void read_sixes(struct reader *r, const struct plane *p)
{
   const bool upright = p->height % 3 == 0 && p->width % 3;
   const unsigned w = upright ? 2 : 3, h = upright ? 3 : 2, x0 = p->width % w, y0 = p->height % h;
   for (unsigned y = y0; y < p->height; y += h)
      for (unsigned x = x0; x < p->width; x += w) {
         const unsigned value = six(r);
         for (unsigned i = 0; i < 6; i++) set(p, x + i % w, y + i / w, value >> i & 1);
      }
   /* The rest of the plane: the first columns, and then the first row */
   read_columns(r, p, x0);
   read_rows(r, p, x0, y0);
}

static void read_pairs(struct reader *r, const struct plane *p)
{
   const unsigned count = p->width * p->height;
   unsigned i = count & 1;
   if (i) set(p, 0, 0, bit(r));
   for (; i < count; i += 2) {
      const unsigned value = pair(r);
      set(p, i % p->width, i / p->width, value & 1);
      set(p, (i + 1) % p->width, (i + 1) / p->width, value >> 1);
   }
}

/* IMODE: 0000, 0001, 001, 010, 011, 10, and 11 */
enum mode { RAW, SIXES_DIFFERENCES, PAIRS_DIFFERENCES, ROWS, COLUMNS, PAIRS, SIXES };

static enum mode read_mode(struct reader *r)
{
   if (bit(r)) return PAIRS + bit(r);
   if (bit(r)) return ROWS + bit(r);
   return bit(r) ? PAIRS_DIFFERENCES : bit(r) ? SIXES_DIFFERENCES : RAW;
}

static void read_plane(struct reader *r, struct vc1_header *h, uint8_t mask, unsigned width, unsigned height, uint8_t *planes)
{
   const struct plane p = {planes, width, height, mask};
   const unsigned invert = bit(r);
   const enum mode mode = read_mode(r);
   const bool differences = mode == PAIRS_DIFFERENCES || mode == SIXES_DIFFERENCES;
   if (mode == RAW) {
      h->raw |= mask;
      return;
   }
   if (mode == ROWS) read_rows(r, &p, 0, height);
   else if (mode == COLUMNS) read_columns(r, &p, width);
   else if (mode == PAIRS || mode == PAIRS_DIFFERENCES) read_pairs(r, &p);
   else read_sixes(r, &p);
   h->coded |= mask;

   /* Each value is relative to the one on its left. If that differs from the one above, or if there is none, it is relative to
    * the inversion bit. The first column looks up instead. */
   for (unsigned y = 0; y < height; y++)
      for (unsigned x = 0; x < width; x++) {
         unsigned from = invert;
         if (differences && (x || y)) {
            const unsigned left = x ? get(&p, x - 1, y) : get(&p, x, y - 1), above = y ? get(&p, x, y - 1) : left;
            from = left == above ? left : invert;
         }
         set(&p, x, y, get(&p, x, y) ^ from);
      }
}

/* ---- Pictures ---- */

/* BFRACTION (table 40). The engine wants the fractions in units of 1/256, as volume 2, part 2 of Intel's manual of February
 * 2010 (IHD-OS-022810-R1V2PT2) lists them. Zero stands for a BI picture. */
static unsigned read_fraction(struct reader *r)
{
   static const uint8_t first[7] = {128, 85, 170, 64, 192, 51, 102};
   static const uint8_t second[16] = {153, 204, 43, 215, 37, 74, 111, 148, 185, 222, 32, 96, 160, 224};
   const unsigned code = bits(r, 3);
   if (code < 7) return first[code];
   const unsigned more = bits(r, 4);
   if (more == 14) r->failed = true;
   return second[more];
}

/* VOPDQUANT, in the form that the engine takes: a kind, and a mask of the edges whose macroblocks use the other quantizer */
static void read_dquant(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s)
{
   enum { NONE, EDGES, EVERY, SWITCHED };
   h->alternative_kind = EDGES;
   h->alternative_edges = 15;
   if (s->dquant != 2) {
      if (!bit(r)) {
         h->alternative_kind = NONE;
         h->alternative_edges = 0;
         return;
      }
      const unsigned profile = bits(r, 2);
      if (profile == 1) {
         static const uint8_t two[4] = {3, 6, 12, 9};
         h->alternative_edges = two[bits(r, 2)];
      } else if (profile == 2) {
         h->alternative_edges = 1u << bits(r, 2);
      } else if (profile == 3) {
         h->alternative_edges = 0;
         h->alternative_kind = bit(r) ? SWITCHED : EVERY;
         if (h->alternative_kind == EVERY) {
            h->half_step = false;
            return;
         }
      }
   }
   const unsigned more = bits(r, 3);
   h->alternative_quantizer = more == 7 ? bits(r, 5) : h->quantizer + more + 1;
}

/* MVMODE and MVMODE2 (tables 45 to 48). The most likely modes depend on the quantizer. */
static enum vc1_motion read_motion(struct reader *r, const struct vc1_header *h, bool intensity, bool *has_intensity)
{
   static const uint8_t modes[2][4] = {
      {VC1_ONE_VECTOR, VC1_MIXED, VC1_HALF_SAMPLES, VC1_HALF_SAMPLES_BILINEAR},
      {VC1_HALF_SAMPLES_BILINEAR, VC1_ONE_VECTOR, VC1_HALF_SAMPLES, VC1_MIXED},
   };
   unsigned code = repeated(r, 0, intensity ? 4 : 3);
   if (intensity && code == 3) {
      *has_intensity = true;
      code = repeated(r, 0, 3);
   }
   return modes[h->quantizer > 12][code > 3 ? 3 : code];
}

static struct vc1_intensity read_intensity(struct reader *r)
{
   struct vc1_intensity i = {.used = true};
   i.scale = bits(r, 6);
   i.shift = bits(r, 6);
   return i;
}

static void read_transform(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s)
{
   h->one_transform = !s->variable_transform || bit(r);
   h->transform = s->variable_transform && h->one_transform ? bits(r, 2) : 0;
}

static void read_ranges(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s)
{
   h->vector_range = s->extended_vectors ? repeated(r, 1, 3) : 0;
   h->difference_range = s->interlaced && s->extended_differences ? repeated(r, 1, 3) : 0;
}

/* The part that both kinds of fields and frames have in front */
static void read_quantizer(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s)
{
   enum { IMPLICIT, EXPLICIT, NOT_UNIFORM, UNIFORM }; /* QUANTIZER */
   const unsigned i = bits(r, 5);
   h->quantizer_index = i;
   h->quantizer = s->quantizer != IMPLICIT || i < 9 ? i : i < 29 ? i - 3 : i * 2 - 31;
   h->half_step = i < 9 && bit(r);
   h->uniform = s->quantizer == IMPLICIT ? i < 9 : s->quantizer == EXPLICIT ? bit(r) : s->quantizer == UNIFORM;
   if (s->postprocessing) bits(r, 2); /* POSTPROC */
   if (!i) r->failed = true;
}

static void read_intra(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s, unsigned width, unsigned height,
                       uint8_t *planes)
{
   if (h->coding == VC1_INTERLACED_FRAME) read_plane(r, h, VC1_FIELD_TRANSFORM, width, height, planes);
   read_plane(r, h, VC1_AC_PREDICTION, width, height, planes);
   if (s->overlap && h->quantizer <= 8 && bit(r)) h->overlap = 2 + bit(r);
   if (h->overlap == 3) read_plane(r, h, VC1_OVERLAP, width, height, planes);
}

static void read_inter(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s, unsigned width, unsigned height,
                       uint8_t *planes)
{
   const bool b = h->type == VC1_B, fields = h->coding == VC1_FIELDS;
   if (fields && !b) {
      h->two_references = bit(r);
      if (!h->two_references) h->same_parity = bit(r);
   }
   if (b && h->coding == VC1_INTERLACED_FRAME) {
      h->scale = read_fraction(r);
      if (!h->scale) r->failed = true;
   }
   read_ranges(r, h, s);
   if (h->coding == VC1_INTERLACED_FRAME) {
      h->motion = VC1_ONE_VECTOR;
      h->four_vectors = !b && bit(r);
      if (bit(r)) h->intensity[0] = h->intensity[1] = read_intensity(r);
      if (b) read_plane(r, h, VC1_DIRECT, width, height, planes);
      read_plane(r, h, VC1_SKIP, width, height, planes);
      h->mode_table = bits(r, 2);
      h->vector_table = bits(r, 2);
      h->coded_table = bits(r, 3);
      h->two_vector_table = bits(r, 2);
      if (b || h->four_vectors) h->four_vector_table = bits(r, 2);
   } else if (fields) {
      bool intensity = false;
      h->motion = read_motion(r, h, !b, &intensity);
      if (intensity) {
         /* INTCOMPFIELD: 1 is for both fields, 00 for the top one, and 01 for the bottom one. */
         const unsigned which = bit(r) ? 3 : 1 + bit(r);
         for (unsigned i = 0; i < 2; i++)
            if (which >> i & 1) h->intensity[i] = read_intensity(r);
      }
      if (b) {
         h->two_references = true;
         read_plane(r, h, VC1_FORWARD, width, height, planes);
      }
      h->mode_table = bits(r, 3);
      h->vector_table = bits(r, h->two_references ? 3 : 2);
      h->coded_table = bits(r, 3);
      if (h->motion == VC1_MIXED) h->four_vector_table = bits(r, 2);
   } else {
      bool intensity = false;
      if (b) h->motion = bit(r) ? VC1_ONE_VECTOR : VC1_HALF_SAMPLES_BILINEAR;
      else h->motion = read_motion(r, h, true, &intensity);
      if (intensity) h->intensity[0] = h->intensity[1] = read_intensity(r);
      if (b) read_plane(r, h, VC1_DIRECT, width, height, planes);
      else if (h->motion == VC1_MIXED) read_plane(r, h, VC1_FOUR_VECTORS, width, height, planes);
      read_plane(r, h, VC1_SKIP, width, height, planes);
      h->vector_table = bits(r, 2);
      h->coded_table = bits(r, 2);
   }
   if (s->dquant) read_dquant(r, h, s);
   read_transform(r, h, s);
}

/* From the start of a frame to where the header of its first field begins */
static void read_frame(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s)
{
   static const uint8_t types[5] = {VC1_P, VC1_B, VC1_I, VC1_BI, VC1_SKIPPED};
   h->coding = s->interlaced ? one_of_three(r) : VC1_PROGRESSIVE;
   if (h->coding == VC1_FIELDS) h->field_types = bits(r, 3);
   else h->type = types[repeated(r, 1, 4)];
   if (s->frame_counter) bits(r, 8);
   h->top_first = true;
   if (s->pulldown) {
      if (!s->interlaced || s->progressive_segmented) bits(r, 2); /* RPTFRM */
      else {
         h->top_first = bit(r);
         bit(r); /* RFF */
      }
   }
   if (s->pan_scan && bit(r)) r->failed = true; /* The number of windows depends on headers that the program does not pass on. */
   if (h->coding != VC1_FIELDS && h->type == VC1_SKIPPED) return;
   h->rounding = bit(r);
   if (s->interlaced) bit(r); /* UVSAMP */
   if (h->coding == VC1_FIELDS) {
      const bool b = h->field_types >> 2;
      if (!b) {
         h->reference_distance = s->reference_distance ? bits(r, 2) : 0;
         if (h->reference_distance == 3) h->reference_distance += repeated(r, 1, 13);
      } else {
         h->scale = read_fraction(r);
         if (!h->scale) r->failed = true;
      }
   } else if (h->coding == VC1_PROGRESSIVE) {
      if (s->interpolation) bit(r); /* INTERPFRM */
      if (h->type == VC1_B) {
         h->scale = read_fraction(r);
         if (!h->scale) h->type = VC1_BI;
      }
   }
}

static void read_header(struct reader *r, struct vc1_header *h, const struct vc1_sequence *s, bool second_field, unsigned width,
                        unsigned height, uint8_t *planes)
{
   if (second_field) {
      /* Only what belongs to both fields stays. */
      *h = (struct vc1_header){.coding = h->coding, .field_types = h->field_types, .top_first = h->top_first,
                               .rounding = h->rounding, .reference_distance = h->reference_distance, .scale = h->scale};
   } else {
      /* A B picture needs the distance from the picture after it, which comes earlier in the stream. */
      *h = (struct vc1_header){.reference_distance = h->reference_distance};
      read_frame(r, h, s);
   }
   if (h->coding == VC1_FIELDS) {
      /* The lowest bit is for the second field, and the one above it for the first one. */
      const unsigned type = h->field_types >> !second_field & 1;
      h->type = h->field_types >> 2 ? (type ? VC1_BI : VC1_B) : type ? VC1_P : VC1_I;
   }
   if (h->type == VC1_SKIPPED) return;
   memset(planes, 0, width * height);
   read_quantizer(r, h, s);
   const bool intra = h->type == VC1_I || h->type == VC1_BI;
   if (intra) read_intra(r, h, s, width, height, planes);
   else read_inter(r, h, s, width, height, planes);
   h->chroma_table = one_of_three(r);
   h->luma_table = intra ? one_of_three(r) : h->chroma_table;
   h->dc_table = bit(r);
   if (intra && s->dquant) read_dquant(r, h, s);
}

/* Where the reader is, in the bytes as they are in the stream */
static unsigned place(struct reader *r)
{
   if (!r->bit) skip_escape(r);
   return r->at * 8 + r->bit;
}

bool vc1_read_picture(struct vc1_header *h, const struct vc1_sequence *s, bool second_field, unsigned width, unsigned height,
                      uint8_t *planes, const uint8_t *data, unsigned bytes)
{
   struct reader r = {data, bytes};
   read_header(&r, h, s, second_field, width, height, planes);
   h->bits = place(&r);
   return !r.failed;
}

unsigned vc1_read_slice(const struct vc1_header *h, const struct vc1_sequence *s, bool second_field, unsigned width,
                        unsigned height, uint8_t *planes, const uint8_t *data, unsigned bytes, unsigned *row)
{
   struct reader r = {data, bytes};
   *row = bits(&r, 9);
   if (bit(&r)) {
      struct vc1_header again = *h;
      read_header(&r, &again, s, second_field, width, height, planes);
   }
   return r.failed ? 0 : place(&r);
}
