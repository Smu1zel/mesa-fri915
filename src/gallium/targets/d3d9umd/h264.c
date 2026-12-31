/* SPDX-License-Identifier: MIT */
/* H.264 for the 4 series. Every picture takes three streams:
 *
 * 1. The bitstream engine undoes CAVLC or CABAC. It writes one command for each macroblock, the coefficients and
 *    motion vectors that belong to it, and the strengths of the edges between the blocks.
 * 2. The 3D engine follows those commands and starts one program for each macroblock, which adds the prediction
 *    and the coefficients. The chip has already transformed them when the program starts.
 * 3. One program starts others that smooth the edges.
 *
 * A macroblock with intra prediction needs its neighbors, which may still be in work. So the second stream begins
 * with a program that directs all others. The engine writes the commands in the order of the diagonals, from the
 * upper right to the lower left, which lets several of them run side by side.
 *
 * The setup follows src/i965_avc_bsd.c, src/i965_media_h264.c, src/i965_avc_ildb.c, and src/i965_decoder_utils.c of
 * Intel's VA-API driver (https://github.com/intel/intel-vaapi-driver, commit fd727a4e), which have this notice:
 *
 * Copyright © 2010 Intel Corporation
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
 *    Xiang Haihao <haihao.xiang@intel.com>
 *
 * What the driver there does not have is the program that directs the others, which it leaves to newer chips. The
 * commands themselves are in volume 2 of the G45 programmer's reference manual and in volume 2, part 2 of Intel's manual
 * of February 2010 (IHD-OS-022810-R1V2PT2). */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "h264.h"
#include "h264_programs.h"
#include "stream.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "i915/wddm/driver.h"

_Static_assert(offsetof(struct umd_h264_picture, reference_order) == 40 && offsetof(struct umd_h264_picture, used_fields) == 208 &&
               sizeof(struct umd_h264_picture) == 1040 && sizeof(struct umd_h264_matrices) == 224 &&
               offsetof(struct umd_h264_slice, lists) == 24 && sizeof(struct umd_h264_slice) == 864 &&
               sizeof(struct umd_h264_status) == 12, "DXVA structures");

enum { SLICE_P, SLICE_B, SLICE_I };        /* As the engine and the lowest numbers of the standard have it */
enum { FRAMES = 16, SURFACES = 64 };
enum { WHOLE, FIELD, MBAFF };              /* Kinds of pictures, in the order of the programs for the edges */

/* Bytes for each macroblock, which the engine writes. The kernel driver checks that there is enough room. */
enum { COMMAND_BYTES = 64, DATA_BYTES = 2048, EDGE_BYTES = 128 };
/* Motion vectors for a row of the picture. The engine always leaves room for 128 macroblocks in a row, however narrow the
 * picture is, and it writes four rows at a time. */
enum { VECTOR_BYTES = 128 * 64, VECTOR_ROWS = 4 };
/* What the engine remembers of the row above */
enum { ROW_BYTES = 96 * UMD_H264_MAX_COLUMNS, VECTOR_ROW_BYTES = 64 * UMD_H264_MAX_COLUMNS };

/* The chip has one buffer of 384 lines for what the programs get. The constants are at its end. */
enum { BUFFER_LINES = 384 };
/* For the macroblocks: the constants of the programs with intra prediction, and those of the others */
enum { ENTRIES = 23, ENTRY_LINES = 16, CONSTANT_LINES = 2 };
/* For the edges: the first program shares its entry with all others, in half lines. They use four of them for each row
 * of macroblocks and keep the ones for the colors behind those for Y. */
enum { EDGE_LINES = (2 * 4 * UMD_H264_MAX_ROWS) / 2 };

/* The programs that the commands of the engine name, and the one that directs them. The numbers below 16 pass
 * through a table in the state of the picture, which cannot lead to one that is not below 16 itself. */
enum { INTRA_KINDS = 4, MOTION = 4, DIRECTOR = 16, BLOCK_PROGRAMS };

/* Places in the binding table, where the programs expect them. The color surfaces have pairs of U and V. */
enum { TARGET_Y, TARGET_UV, REFERENCES_Y, REFERENCES_UV = REFERENCES_Y + FRAMES, BLOCK_SURFACES = REFERENCES_UV + FRAMES };
enum { EDGES, SOURCE_Y, SOURCE_UV, RESULT_Y, RESULT_UV, EDGE_SURFACES };

/* Where the tables are, in bytes. The addresses of most of them have no room for the lowest five bits. */
enum { SURFACE_STRIDE = 32 };
enum {
   BLOCK_PICTURE = 0, BLOCK_UNIT = 32, BLOCK_DESCRIPTORS = 64,
   BLOCK_TABLE = ALIGN_POT(BLOCK_DESCRIPTORS + BLOCK_PROGRAMS * 16, 32), BLOCK_STATES = ALIGN_POT(BLOCK_TABLE + BLOCK_SURFACES * 4, 32),
   BLOCK_CONSTANTS = ALIGN_POT(BLOCK_STATES + BLOCK_SURFACES * SURFACE_STRIDE, 64), BLOCK_BYTES = BLOCK_CONSTANTS + CONSTANT_LINES * 64,
};
enum {
   EDGE_UNIT = 0, EDGE_DESCRIPTORS = 32, EDGE_TABLE = EDGE_DESCRIPTORS + 16 * 16, EDGE_STATES = EDGE_TABLE + 128,
   EDGE_CONSTANTS = ALIGN_POT(EDGE_STATES + EDGE_SURFACES * SURFACE_STRIDE, 64), EDGE_STATE_BYTES = EDGE_CONSTANTS + 64,
};

/* How many pictures the driver remembers for a program that asks late. The oldest ones are lost first. */
enum { REPORTS = 512 };

/* What the chip writes in one stream and reads in the next ones. The engine can work on one picture while the
 * programs still draw the one before, so there are several of them. */
enum { WORKS = 3 };
struct work {
   struct umd_memory *commands; /* With the end of the commands behind those of the last macroblock */
   struct umd_memory *data;     /* Of the macroblocks, then the edges, and then the rows */
};

struct umd_h264 {
   struct umd_runtime *rt;
   struct pipe_screen *screen;
   struct umd_programs programs;
   struct umd_uploads uploads;
   struct umd_stream stream;

   /* These fit pictures of this size in macroblocks. */
   unsigned macroblocks, rows, next;
   struct work works[WORKS];
   struct { const struct umd_yuv *surface; struct umd_memory *memory; } vectors[SURFACES]; /* Motion vectors of old pictures */

   /* The engine knows references by a number of its own. The vectors that it writes contain these numbers, so a
    * surface keeps its number for as long as it is a reference. */
   struct umd_yuv *frames[FRAMES];
   uint8_t entries[FRAMES]; /* Their places in the list of the program */

   /* The picture that arrives */
   bool known;
   struct umd_h264_picture picture;
   struct umd_h264_matrices matrices;
   struct umd_h264_slice *slices;
   uint8_t *data;
   unsigned nr_slices, max_slices, bytes, max_bytes;

   /* The pictures that the program can still ask about. Both numbers only grow. */
   struct { struct umd_h264_status status; unsigned sequence; } reports[REPORTS];
   unsigned first_report, last_report;
};

struct umd_h264 *umd_h264_create(struct umd_runtime *rt, struct pipe_screen *screen)
{
   struct umd_h264 *h = calloc(1, sizeof(*h));
   if (!h) return NULL;
   h->rt = rt;
   h->screen = screen;
   h->stream.io = fri915_screen_transport(screen);
   memset(&h->matrices, 16, sizeof(h->matrices));
   if (h->stream.io->submit_bitstream && umd_programs_write(&h->programs, rt, screen, h264_programs, sizeof(h264_programs))) return h;
   umd_h264_destroy(h);
   return NULL;
}

static void drop_buffers(struct umd_h264 *h)
{
   for (unsigned i = 0; i < WORKS; i++) {
      umd_memory_destroy(h->works[i].commands);
      umd_memory_destroy(h->works[i].data);
   }
   for (unsigned i = 0; i < SURFACES; i++) umd_memory_destroy(h->vectors[i].memory);
   memset(h->works, 0, sizeof(h->works));
   memset(h->vectors, 0, sizeof(h->vectors));
}

void umd_h264_destroy(struct umd_h264 *h)
{
   if (!h) return;
   drop_buffers(h);
   umd_memory_destroy(h->programs.memory);
   umd_uploads_destroy(&h->uploads);
   free(h->slices);
   free(h->data);
   free(h);
}

void umd_h264_begin(struct umd_h264 *h)
{
   h->known = false;
   h->nr_slices = h->bytes = 0;
}

void umd_h264_picture(struct umd_h264 *h, const struct umd_h264_picture *p)
{
   h->picture = *p;
   h->known = true;
}

void umd_h264_matrices(struct umd_h264 *h, const struct umd_h264_matrices *m) { h->matrices = *m; }

/* Makes room for more in an array. */
static bool grow(void **array, unsigned *max, unsigned count, size_t size)
{
   if (count <= *max) return true;
   const unsigned room = count + count / 2;
   void *p = realloc(*array, room * size);
   if (!p) return false;
   *array = p;
   *max = room;
   return true;
}

bool umd_h264_slices(struct umd_h264 *h, const struct umd_h264_slice *slices, unsigned count, const uint8_t *data, unsigned bytes)
{
   if (count > UMD_H264_MAX_MACROBLOCKS || h->nr_slices + count > UMD_H264_MAX_MACROBLOCKS || bytes > (64u << 20) - h->bytes ||
       !grow((void **)&h->slices, &h->max_slices, h->nr_slices + count, sizeof(*slices)) ||
       !grow((void **)&h->data, &h->max_bytes, h->bytes + bytes, 1)) return false;
   unsigned total = h->nr_slices; /* Nothing counts until all of them are known to be good. */
   for (unsigned i = 0; i < count; i++) {
      struct umd_h264_slice s = slices[i];
      if (s.location > bytes || s.bytes > bytes - s.location || s.bad) {
         umd_log("Slice of %u bytes at %u of %u, part %u", s.bytes, s.location, bytes, s.bad);
         return false;
      }
      s.location += h->bytes;
      if (!s.redundant) h->slices[total++] = s;
   }
   h->nr_slices = total;
   memcpy(h->data + h->bytes, data, bytes);
   h->bytes += bytes;
   return true;
}

void umd_h264_forget(struct umd_h264 *h, const struct umd_yuv *s)
{
   for (unsigned i = 0; i < FRAMES; i++)
      if (h->frames[i] == s) h->frames[i] = NULL;
   for (unsigned i = 0; i < SURFACES; i++) {
      if (h->vectors[i].surface != s) continue;
      umd_memory_destroy(h->vectors[i].memory);
      h->vectors[i].memory = NULL;
      h->vectors[i].surface = NULL;
   }
}

/* The size of a picture, and what else all three streams need to know about it */
struct layout {
   unsigned width, rows, height; /* In macroblocks. The height is that of the picture, the rows are those of the frame. */
   unsigned count, kind;
   bool bottom, edges, intra;    /* The last one means that there is no other prediction. */
   uint32_t weight_128;
};

static uint8_t slice_type(const struct umd_h264_slice *s)
{
   const unsigned type = s->type % 5; /* The higher numbers say the same about the whole picture. */
   return type == 0 || type == 3 ? SLICE_P : type == 1 ? SLICE_B : SLICE_I;
}

/* Whether the slice comes with weights */
static bool has_weights(const struct umd_h264_picture *p, unsigned type)
{
   return type == SLICE_P ? p->flags & UMD_H264_WEIGHTED : type == SLICE_B && (p->flags >> UMD_H264_BIPREDICTION_SHIFT & 3) == 1;
}

/* A weight of 128 does not fit into the eight bits that the engine has for it. The programs take one other pair of a
 * weight and an offset for it, which must not occur in the picture. The offset is always zero with this weight. */
static uint32_t choose_weight_128(const struct umd_h264 *h)
{
   bool used[256] = {0}; /* The offsets that occur together with a weight of -128 */
   for (unsigned i = 0; i < h->nr_slices; i++) {
      const struct umd_h264_slice *s = &h->slices[i];
      if (!has_weights(&h->picture, slice_type(s))) continue;
      for (unsigned k = 0; k < 2 * 32 * 3; k++) {
         const int16_t *w = s->weights[k / 96][k / 3 % 32][k % 3];
         if (w[0] == -128) used[w[1] & 255] = true;
      }
   }
   unsigned offset = 0;
   while (offset < 255 && used[offset]) offset++;
   return 0x8000 | offset;
}

static bool start(struct umd_h264 *h, const struct umd_yuv *target, struct layout *l)
{
   const struct umd_h264_picture *p = &h->picture;
   const struct umd_yuv_planes planes = umd_yuv_planes(target);
   const unsigned chroma = p->flags >> UMD_H264_CHROMA_SHIFT & 3;
   const bool field = p->flags & UMD_H264_FIELD;
   *l = (struct layout){
      .width = p->width_minus1 + 1, .rows = p->height_minus1 + 1, .kind = field ? FIELD : p->flags & UMD_H264_MBAFF ? MBAFF : WHOLE,
      .bottom = field && p->current >> 7, .intra = true, .weight_128 = choose_weight_128(h),
   };
   l->height = l->rows >> field;
   l->count = l->width * l->height;
   if (!h->nr_slices || p->luma_depth_minus8 || p->chroma_depth_minus8 || chroma > 1 || (p->flags & UMD_H264_COLOR_TRANSFORM) ||
       p->slice_groups_minus1 || l->width > UMD_H264_MAX_COLUMNS || l->rows > UMD_H264_MAX_ROWS ||
       l->width * l->rows > UMD_H264_MAX_MACROBLOCKS || (l->kind != WHOLE && l->rows % 2) || l->width * 16 > planes.pitch ||
       l->rows * 16 > align(planes.offset[2] / planes.pitch, 16)) {
      umd_log("H.264 picture of %ux%u macroblocks, flags %04x, %u slices, surface with a pitch of %u and %u rows", l->width, l->rows,
              p->flags, h->nr_slices, planes.pitch, planes.offset[2] / planes.pitch);
      return false;
   }
   for (unsigned i = 0; i < h->nr_slices; i++) {
      const struct umd_h264_slice *s = &h->slices[i];
      const unsigned first = s->first << (l->kind == MBAFF);
      if (first >= l->count || s->active_minus1[0] > 31 || s->active_minus1[1] > 31 || s->bytes < 5) {
         umd_log("Slice at %u of %u with %u bytes", first, l->count, s->bytes);
         return false;
      }
      l->edges |= s->deblocking != 1;
      l->intra &= slice_type(s) == SLICE_I;
   }
   return true;
}

/* Gives the references of this picture their numbers. */
static void find_references(struct umd_h264 *h, struct umd_yuv *target, struct umd_yuv *const *surfaces, unsigned count)
{
   const struct umd_h264_picture *p = &h->picture;
   const struct umd_yuv_planes size = umd_yuv_planes(target);
   struct umd_yuv *wanted[FRAMES] = {0};
   for (unsigned i = 0; i < FRAMES; i++) {
      const unsigned index = p->references[i] & 127;
      if (p->references[i] == 0xff || index >= count || !surfaces[index]) continue;
      const struct umd_yuv_planes q = umd_yuv_planes(surfaces[index]);
      if (q.pitch == size.pitch && q.offset[2] == size.offset[2]) wanted[i] = surfaces[index];
   }
   for (unsigned k = 0; k < FRAMES; k++) {
      unsigned i = 0;
      while (i < FRAMES && (!h->frames[k] || wanted[i] != h->frames[k])) i++;
      if (i == FRAMES) h->frames[k] = NULL;
      else {
         h->entries[k] = i;
         wanted[i] = NULL;
      }
   }
   for (unsigned i = 0, k = 0; i < FRAMES; i++) {
      if (!wanted[i]) continue;
      while (h->frames[k]) k++; /* There are as many numbers as places in the list. */
      h->frames[k] = wanted[i];
      h->entries[k] = i;
   }
}

/* The memory for the motion vectors of a surface, or nothing if it was never decoded */
static struct umd_memory *vectors_of(struct umd_h264 *h, const struct umd_yuv *s, bool create)
{
   unsigned free = SURFACES;
   for (unsigned i = 0; i < SURFACES; i++) {
      if (h->vectors[i].surface == s) return h->vectors[i].memory;
      if (!h->vectors[i].surface && free == SURFACES) free = i;
   }
   if (!create || free == SURFACES) return NULL;
   h->vectors[free].memory = umd_memory_create(h->screen, align(h->rows, VECTOR_ROWS) * VECTOR_BYTES, 4096, h->rt, NULL);
   if (h->vectors[free].memory) h->vectors[free].surface = s;
   return h->vectors[free].memory;
}

/* The next set of buffers. Waits until the chip has done what needs its old contents. */
static struct work *next_work(struct umd_h264 *h, const struct layout *l)
{
   const unsigned count = l->width * l->rows;
   if (h->macroblocks != count || h->rows != l->rows) {
      drop_buffers(h);
      h->macroblocks = count;
      h->rows = l->rows;
   }
   struct work *w = &h->works[h->next];
   h->next = (h->next + 1) % WORKS;
   if (!w->commands) w->commands = umd_memory_create(h->screen, count * COMMAND_BYTES + 64, 4096, h->rt, NULL);
   if (!w->data) w->data = umd_memory_create(h->screen, count * (DATA_BYTES + EDGE_BYTES) + ROW_BYTES + VECTOR_ROW_BYTES, 4096, h->rt, NULL);
   if (!w->commands || !w->data) return NULL;
   /* Mapping waits for the last stream that uses the memory. That is the one for the edges, which only uses the data, or the
    * one before it, which runs the commands. */
   if (!umd_memory_map(w->data, true)) return NULL;
   umd_memory_unmap(w->data);
   uint32_t *to = umd_memory_map(w->commands, true);
   if (!to) return NULL;
   to[count * COMMAND_BYTES / 4] = 0;
   to[count * COMMAND_BYTES / 4 + 1] = 0x05000000; /* MI_BATCH_BUFFER_END */
   umd_memory_unmap(w->commands);
   return w;
}

/* The commands of a field are the last ones in their buffer, so that the end is always at the same place. */
static unsigned first_command(const struct umd_h264 *h, const struct layout *l) { return (h->macroblocks - l->count) * COMMAND_BYTES; }

/* From the order of the zigzag scan to rows and columns */
static void matrix(uint8_t *to, const uint8_t *from, unsigned size)
{
   for (unsigned i = 0, x = 0, y = 0; i < size * size; i++) {
      to[y * size + x] = from[i];
      const bool up = (x + y) % 2 == 0;
      unsigned *along = up ? &x : &y, *back = up ? &y : &x;
      if (*along == size - 1) (*back)++;
      else {
         (*along)++;
         if (*back) (*back)--;
      }
   }
}

/* A list of references for one slice, one byte for each of them */
static void references(const struct umd_h264 *h, const uint8_t *list, unsigned count, uint8_t out[32])
{
   const bool field = h->picture.flags & UMD_H264_FIELD;
   memset(out, 0xff, 32);
   for (unsigned i = 0; i < count; i++) {
      const unsigned entry = list[i] & 127;
      if (list[i] == 0xff || entry >= FRAMES) continue;
      unsigned number = 0;
      while (number < FRAMES && (!h->frames[number] || h->entries[number] != entry)) number++;
      /* The highest bit marks one that is missing. */
      out[i] = (h->picture.references[entry] >> 7) << 6 | !field << 5 | (number < FRAMES ? number << 1 : 0x80) | (field && list[i] >> 7);
   }
}

static void weights(const struct umd_h264_slice *s, unsigned list, uint32_t weight_128, uint8_t out[32 * 6])
{
   for (unsigned i = 0; i < 32 * 3; i++) {
      const int16_t *w = s->weights[list][i / 3][i % 3];
      out[i * 2] = w[0] == 128 ? weight_128 & 255 : w[1];
      out[i * 2 + 1] = w[0]; /* 128 and -128 are the same here. */
   }
}

/* Finds where the macroblocks begin, in bits from the first byte of the slice. The program counts without the bytes that
 * only keep the data from looking like a start code. Returns the end of the slice if there are none. */
static unsigned first_bit(const struct umd_h264_picture *p, const struct umd_h264_slice *s, const uint8_t *data, unsigned bytes)
{
   unsigned bit = 8 + s->bit;
   if (p->cabac) bit = align(bit, 8);
   unsigned at = 0, i = 0;
   for (unsigned zeros = 0; i <= bit / 8 && at < bytes; at++) {
      if (zeros >= 2 && data[at] == 3) {
         zeros = 0;
         continue;
      }
      zeros = data[at] ? 0 : zeros + 1;
      i++;
   }
   return i <= bit / 8 ? bytes * 8 : (at - 1) * 8 + bit % 8;
}

/* The stream for the bitstream engine */
static bool read_slices(struct umd_h264 *h, const struct layout *l, const struct work *work, struct umd_yuv *target)
{
   const struct umd_h264_picture *p = &h->picture;
   struct umd_stream *s = &h->stream;
   uint32_t *w = s->words;
   struct umd_memory *source = umd_upload(&h->uploads, h->rt, h->screen, h->data, h->bytes);
   struct umd_memory *own = vectors_of(h, target, true);
   if (!source || !own) return false;
   umd_stream_start(s);
   const unsigned commands = umd_stream_slot(s, work->commands, true), data = umd_stream_slot(s, work->data, true);
   const unsigned edges = h->macroblocks * DATA_BYTES, rows = edges + h->macroblocks * EDGE_BYTES;

   const uint32_t picture[] = {
      0x74000004, l->width * l->rows, l->rows << 16 | l->width,
      (uint32_t)(p->second_chroma_qp_offset & 31) << 24 | (p->chroma_qp_offset & 31) << 16 |
         1 << 14 /* Commands in the order of the diagonals */ | 1 << 12 | 1 << 10 /* The matrices follow. */ |
         (l->kind != FIELD ? 0 : l->bottom ? 3 : 1) << 8 | FRAMES,
      48u << 24 /* Words before the coefficients of a macroblock */ | (p->flags >> UMD_H264_CHROMA_SHIFT & 3) << 10 | l->edges << 8 |
         !!p->cabac << 7 | !(p->flags & UMD_H264_REFERENCE) << 6 | !!(p->flags & UMD_H264_CONSTRAINED_INTRA) << 5 |
         !!p->direct_8x8 << 4 | !!(p->flags & UMD_H264_TRANSFORM_8X8) << 3 | !!(p->flags & UMD_H264_FRAMES_ONLY) << 2 |
         (l->kind == MBAFF) << 1 | (l->kind == FIELD),
      0x7101000a, /* The first word of the commands for the macroblocks: MEDIA_OBJECT_EX */
   };
   memcpy(w, picture, sizeof(picture));
   unsigned n = ARRAY_SIZE(picture);

   const bool large = p->flags & UMD_H264_TRANSFORM_8X8;
   w[n++] = 0x74010000 | (large ? 56 : 24);
   w[n++] = large ? 0xff : 0x3f;
   for (unsigned i = 0; i < 6; i++, n += 4) matrix((uint8_t *)(w + n), h->matrices.small[i], 4);
   for (unsigned i = 0; large && i < 2; i++, n += 16) matrix((uint8_t *)(w + n), h->matrices.large[i], 8);

   w[n++] = 0x74040001;
   umd_stream_reloc(s, n++, umd_stream_slot(s, source, false), 0, false);
   w[n++] = 0;

   /* The buffers. The engine keeps them for all slices. */
   w[n++] = 0x74030048;
   umd_stream_reloc(s, n++, data, rows, true);
   umd_stream_reloc(s, n++, data, rows + ROW_BYTES, true);
   umd_stream_reloc(s, n++, commands, first_command(h, l), true);
   umd_stream_reloc(s, n++, data, 0, true);
   if (l->edges) umd_stream_reloc(s, n++, data, edges, true);
   else w[n++] = 0;
   for (unsigned k = 0; k < FRAMES; k++, n += 2) {
      struct umd_memory *vectors = h->frames[k] ? vectors_of(h, h->frames[k], false) : NULL;
      w[n] = w[n + 1] = 0;
      if (!vectors) continue;
      const unsigned slot = umd_stream_slot(s, vectors, false);
      for (unsigned field = 0; field < 2; field++) umd_stream_reloc(s, n + field, slot, 0, false);
   }
   const unsigned slot = umd_stream_slot(s, own, true);
   for (unsigned field = 0; field < 2; field++) umd_stream_reloc(s, n++, slot, 0, true);
   for (unsigned k = 0; k < FRAMES; k++)
      for (unsigned field = 0; field < 2; field++) w[n++] = h->frames[k] ? p->reference_order[h->entries[k]][field] : 0;
   for (unsigned field = 0; field < 2; field++) w[n++] = p->order[field];

   /* A slice without data completes the picture. The engine then also fills in what was missing. */
   const uint32_t last[] = {0x74080006, 0, 0, 0, 0, 0, l->count, 0, 0x02000000 /* MI_FLUSH */};

   /* So far, this was the first part of the stream, which the kernel driver only runs after damaged slices have stopped
    * the engine. Nothing but the last slice follows there, so the engine makes up the whole picture. The second part
    * begins with the same state. */
   const unsigned state = n, relocs = s->nr_relocs;
   assert(state + ARRAY_SIZE(last) < I915_BITSTREAM_START);
   memcpy(w + I915_BITSTREAM_START, w, state * 4);
   memcpy(w + n, last, sizeof(last));
   n += ARRAY_SIZE(last);
   w[n++] = 0x05000000; /* MI_BATCH_BUFFER_END */
   memset(w + n, 0, (I915_BITSTREAM_START - n) * 4);
   for (unsigned i = 0; i < relocs; i++) {
      const struct i915_reloc r = s->relocs[i];
      umd_stream_reloc(s, I915_BITSTREAM_START + r.word, r.buffer, r.offset, r.write);
   }
   n = I915_BITSTREAM_START + state;

   for (unsigned i = 0; i < h->nr_slices; i++) {
      const struct umd_h264_slice *slice = &h->slices[i];
      const unsigned type = slice_type(slice), lists = type == SLICE_I ? 0 : type == SLICE_P ? 1 : 2;
      const bool weighted = has_weights(p, type);
      /* The state of the slice and the slice itself, with room for the last one, which completes the picture */
      if (n + 2 + 2 * 8 + 2 * 48 + 9 + 9 > I915_MAX_STATE_PART) {
         umd_log("H.264 picture with %u slices", h->nr_slices);
         return false;
      }
      if (lists) {
         w[n] = 0x74020000 | (lists * 8 + (weighted ? lists * 48 : 0));
         w[n + 1] = ((1 << lists) - 1) * (weighted ? 5 : 1);
         n += 2;
         for (unsigned k = 0; k < lists; k++, n += 8) references(h, slice->lists[k], slice->active_minus1[k] + 1, (uint8_t *)(w + n));
         for (unsigned k = 0; weighted && k < lists; k++, n += 48) weights(slice, k, l->weight_128, (uint8_t *)(w + n));
      }

      const uint8_t *from = h->data + slice->location;
      const unsigned code = !from[0] && !from[1] && from[2] == 1 ? 3 : 0; /* The start code */
      unsigned bytes = slice->bytes - code;
      while (bytes > 1 && !from[code + bytes - 1]) bytes--; /* Programs fill their buffers up with zeros. */
      const unsigned bit = first_bit(p, slice, from + code, bytes), skip = bit / 8;
      if (skip >= bytes) {
         umd_log("Slice of %u bytes begins at bit %u", bytes, bit);
         return false;
      }
      const unsigned first = slice->first << (l->kind == MBAFF);
      w[n++] = 0x74080006;
      w[n++] = bytes - skip;
      w[n++] = slice->location + code + skip;
      w[n++] = type;
      w[n++] = lists ? (uint32_t)(lists == 2 ? slice->active_minus1[1] + 1 : 0) << 24 | (slice->active_minus1[0] + 1) << 16 |
                       (slice->chroma_denominator & 7) << 8 | (slice->luma_denominator & 7) : 0;
      w[n++] = (type == SLICE_P ? !!(p->flags & UMD_H264_WEIGHTED) : type == SLICE_B ? p->flags >> UMD_H264_BIPREDICTION_SHIFT & 3u : 0u) << 30 |
               !!slice->spatial_direct << 29 | (slice->deblocking & 3) << 27 | (slice->cabac_init & 3) << 24 |
               ((26 + p->init_qp_minus26 + slice->qp_delta) & 63) << 16 | (slice->beta_offset & 15) << 8 | (slice->alpha_offset & 15);
      w[n++] = first / l->width << 24 | first % l->width << 16 | first;
      w[n++] = 1 << 7 | (7 - bit % 8);
      /* The command for the last macroblock waits in the engine, and would get the type of the next slice. That makes one
       * with intra prediction look like motion, which stops the programs of the 3D engine forever. */
      w[n++] = 0x02000000; /* MI_FLUSH */
   }
   memcpy(w + n, last, sizeof(last));
   return umd_stream_submit_bitstream(s, n + ARRAY_SIZE(last));
}

/* The first commands of both streams for the 3D engine. The kernel driver only takes a stream that sets up everything by
 * itself. The first table may be the state of the picture, or none. */
static unsigned set_up(struct umd_stream *s, bool picture, unsigned unit, unsigned lines, unsigned constants, unsigned constant_lines)
{
   const uint32_t setup[] = {
      0x79050004, 0xe0040000, 0, 0, 0, 0, /* 3DSTATE_DEPTH_BUFFER without one */
      0x02000000, /* MI_FLUSH */
      0x69040001, /* PIPELINE_SELECT */
      0x61010004, 1, 0, 1, 0, 0, /* STATE_BASE_ADDRESS */
      0, 0, /* The next command must not cross a boundary of 16 words. */
      0x60003001, 0, lines << 10 | (uint32_t)(lines + constant_lines) << 20, /* URB_FENCE */
      0x70000001, 0, 0, /* MEDIA_STATE_POINTERS */
      0x60010000, (constant_lines - 1) << 4 | 1, /* CS_URB_STATE */
      0x60020100, 0, /* CONSTANT_BUFFER */
   };
   memcpy(s->words, setup, sizeof(setup));
   umd_stream_reloc(s, 10, I915_BUFFER_STATE, 1, false);
   if (picture) umd_stream_reloc(s, 20, I915_BUFFER_STATE, BLOCK_PICTURE | 1, false);
   umd_stream_reloc(s, 21, I915_BUFFER_STATE, unit, false);
   umd_stream_reloc(s, 25, I915_BUFFER_STATE, constants | (constant_lines - 1), false);
   return ARRAY_SIZE(setup);
}

/* Which program it is and what it gets: a part of the constants, in half lines */
static void descriptor(struct umd_stream *s, unsigned word, unsigned slot, unsigned program, unsigned first, unsigned count, unsigned table)
{
   /* The programs that direct the macroblocks keep a table in registers 4 to 67. All others use 64 registers. Reserving more
    * than that for the edges leaves room for fewer programs than draw_edges expects, and the chip then waits forever. */
   const bool table_inside = program == H264_SCOREBOARD || program == H264_SCOREBOARD_MBAFF;
   umd_stream_reloc(s, word, slot, program | ((table_inside ? 128 : 64) / 8 - 1), false);
   s->words[word + 1] = count << 26 | first << 20;
   s->words[word + 3] = table;
}

/* Both planes of a picture. The surfaces are counted in words, as the messages of the programs do. */
static void surface(struct umd_stream *s, unsigned word, struct umd_yuv *yuv, bool color, const struct layout *l, bool write)
{
   const struct umd_yuv_planes p = umd_yuv_planes(yuv);
   const unsigned rows = MIN2(l->rows * 16, p.offset[2] / p.pitch) >> color >> (l->kind == FIELD && write);
   s->words[word] = 1u << 29 /* 2D */ | (color ? 0x108 /* R8G8_SINT */ : 0x142 /* R8_SINT */) << 18 |
                    (l->kind == FIELD && write ? 1 << 12 | l->bottom << 11 : 0);
   umd_stream_reloc(s, word + 1, umd_stream_slot(s, umd_yuv_memory(yuv), write), color ? p.offset[2] : 0, write);
   s->words[word + 2] = (rows - 1) << 19 | (l->width * 4 - 1) << 6;
   s->words[word + 3] = (p.pitch - 1) << 3;
}

/* The stream that draws the macroblocks */
static bool draw_blocks(struct umd_h264 *h, const struct layout *l, const struct work *work, struct umd_yuv *target)
{
   struct umd_stream *s = &h->stream;
   uint32_t *w = s->words;
   umd_stream_start(s);
   _Static_assert(ENTRIES * ENTRY_LINES + CONSTANT_LINES <= BUFFER_LINES, "room in the buffer of the chip");
   const unsigned commands = umd_stream_slot(s, work->commands, false), data = umd_stream_slot(s, work->data, false);
   const unsigned programs = umd_stream_slot(s, h->programs.memory, false);

   /* The base of the data comes between two addresses of the setup, and they have to be in order. */
   unsigned n = set_up(s, true, BLOCK_UNIT, ENTRIES * ENTRY_LINES, BLOCK_CONSTANTS, CONSTANT_LINES);
   memmove(s->relocs + 2, s->relocs + 1, (s->nr_relocs - 1) * sizeof(*s->relocs));
   s->relocs[1] = (struct i915_reloc){11, data, 1, false};
   s->nr_relocs++;
   w[11] = 0;

   const uint32_t director[] = {
      0x7102000a, 0, DIRECTOR << 24 | 1 << 23 /* No other program starts before this one says so. */, 0,
      (l->width - 1) | ((l->kind == MBAFF ? l->height / 2 : l->height) - 1) << 16, l->count, 0, 0, 0, 0, 0, 0, /* MEDIA_OBJECT_PRT */
   };
   memcpy(w + n, director, sizeof(director));
   n += ARRAY_SIZE(director);
   w[n++] = 0x18800180; /* MI_BATCH_BUFFER_START. The commands do not return, so the stream ends here. */
   umd_stream_reloc(s, n++, commands, first_command(h, l), false);

   uint32_t *state = w + n;
   memset(state, 0, BLOCK_BYTES);
   uint32_t *picture = state + BLOCK_PICTURE / 4, *unit = state + BLOCK_UNIT / 4;
   /* Where the registers of a program begin that get the vectors, the weights, and the coefficients. Intra prediction only has
    * the last ones, and the chip leaves the others out by itself. */
   picture[1] = 1 << 26 | 48 << 16 | (l->intra ? 0 : 3 << 24 | 4 << 8 | 6);
   picture[2] = 0x44443210;
   picture[3] = 0x44444444;
   unit[0] = 1 << 7; /* There is a state for the picture. */
   unit[1] = 2 /* Counts the macroblocks from zero */ | 7 << 3 /* H.264 */ | ENTRIES << 9 | (ENTRY_LINES - 1) << 16 | (ENTRIES - 1) << 25;
   umd_stream_reloc(s, unit + 2 - w, I915_BUFFER_STATE, BLOCK_DESCRIPTORS, false);

   static const unsigned intra[INTRA_KINDS] = {H264_INTRA_16X16, H264_INTRA_8X8, H264_INTRA_4X4, H264_INTRA_PCM};
   static const unsigned motion[] = {H264_FRAME_MB, H264_FIELD_MB, H264_MBAFF_MB};
   for (unsigned i = 0; i < BLOCK_PROGRAMS; i++) {
      const unsigned at = n + BLOCK_DESCRIPTORS / 4 + i * 4;
      if (i == DIRECTOR) descriptor(s, at, programs, l->kind == MBAFF ? H264_SCOREBOARD_MBAFF : H264_SCOREBOARD, 0, 0, BLOCK_TABLE);
      else if (i < INTRA_KINDS) descriptor(s, at, programs, intra[i], 0, 2, BLOCK_TABLE);
      else descriptor(s, at, programs, motion[l->kind], 2, 2, BLOCK_TABLE);
   }

   for (unsigned i = 0; i < BLOCK_SURFACES; i++) {
      const unsigned at = BLOCK_STATES + i * SURFACE_STRIDE;
      const bool result = i < REFERENCES_Y, color = result ? i == TARGET_UV : i >= REFERENCES_UV;
      /* A stream lost its references if the program seeks. The chip then reads the picture itself. */
      struct umd_yuv *from = result ? target : h->frames[(i - REFERENCES_Y) % FRAMES];
      state[BLOCK_TABLE / 4 + i] = at;
      surface(s, n + at / 4, from ? from : target, color, l, result);
   }
   memcpy(state + BLOCK_CONSTANTS / 4, h264_intra_constants, sizeof(h264_intra_constants));
   state[BLOCK_CONSTANTS / 4 + 16] = l->weight_128;
   return umd_stream_submit(s, n, BLOCK_BYTES / 4);
}

/* The stream that smooths the edges */
static bool draw_edges(struct umd_h264 *h, const struct layout *l, const struct work *work, struct umd_yuv *target)
{
   static const unsigned programs[] = {
      H264_EDGES_FRAME_Y_ROOT, H264_EDGES_FRAME_Y_CHILD, H264_EDGES_FRAME_UV_ROOT, H264_EDGES_FRAME_UV_CHILD,
      H264_EDGES_FIELD_Y_ROOT, H264_EDGES_FIELD_Y_CHILD, H264_EDGES_FIELD_UV_ROOT, H264_EDGES_FIELD_UV_CHILD,
      H264_EDGES_MBAFF_Y_ROOT, H264_EDGES_MBAFF_Y_CHILD, H264_EDGES_MBAFF_UV_ROOT, H264_EDGES_MBAFF_UV_CHILD,
   };
   struct umd_stream *s = &h->stream;
   uint32_t *w = s->words;
   umd_stream_start(s);
   _Static_assert(EDGE_LINES + 1 <= BUFFER_LINES, "room in the buffer of the chip");
   unsigned n = set_up(s, false, EDGE_UNIT, EDGE_LINES, EDGE_CONSTANTS, 1);
   const uint32_t object[] = {
      0x71000004, l->kind * 4, 0, 0, 0, 0, /* MEDIA_OBJECT */
      0x02000000, /* MI_FLUSH */
      0x69040000, /* PIPELINE_SELECT */
   };
   memcpy(w + n, object, sizeof(object));
   n += ARRAY_SIZE(object);

   uint32_t *state = w + n;
   memset(state, 0, EDGE_STATE_BYTES);
   state[EDGE_UNIT / 4 + 1] = 1 << 2 /* Programs start others. */ | 1 << 9 | (EDGE_LINES - 1) << 16;
   umd_stream_reloc(s, n + EDGE_UNIT / 4 + 2, I915_BUFFER_STATE, EDGE_DESCRIPTORS, false);
   const unsigned slot = umd_stream_slot(s, h->programs.memory, false);
   for (unsigned i = 0; i < 16; i++) /* The kernel driver wants all of them. */
      descriptor(s, n + EDGE_DESCRIPTORS / 4 + i * 4, slot, programs[i % ARRAY_SIZE(programs)], 0, i % 4 == 0, EDGE_TABLE);

   for (unsigned i = 0; i < EDGE_SURFACES; i++) {
      const unsigned at = EDGE_STATES + i * SURFACE_STRIDE;
      state[EDGE_TABLE / 4 + i] = at;
      if (i != EDGES) {
         surface(s, n + at / 4, target, i == SOURCE_UV || i == RESULT_UV, l, true);
         continue;
      }
      const uint32_t last = h->macroblocks * 16 - 1, pitch = 64;
      state[at / 4] = 4u << 29; /* A buffer */
      umd_stream_reloc(s, n + at / 4 + 1, umd_stream_slot(s, work->data, false), h->macroblocks * DATA_BYTES, false);
      state[at / 4 + 2] = (last >> 7 & 0x1fff) << 19 | (last & 127) << 6;
      state[at / 4 + 3] = (last >> 20) << 21 | (pitch - 1) << 3;
   }

   const bool gray = !(h->picture.flags >> UMD_H264_CHROMA_SHIFT & 3);
   const uint32_t constants[] = {
      l->width | (l->kind == WHOLE ? l->rows : l->rows / 2) << 16,
      l->kind | 54 << 16 /* Programs at the same time: the 50 of the chip, and some that wait to start */,
      (l->kind == MBAFF) << 16 | l->bottom << 17 | 1 << 18 | gray << 19,
      0x03020100, 0x07060504, 0x01fe,
   };
   memcpy(state + EDGE_CONSTANTS / 4, constants, sizeof(constants));
   return umd_stream_submit(s, n, EDGE_STATE_BYTES / 4);
}

/* The programs leave the colors alone if the stream has none. */
static bool clear_colors(struct umd_yuv *target)
{
   const struct umd_yuv_planes p = umd_yuv_planes(target);
   unsigned pitch;
   uint8_t *to = umd_yuv_map(target, true, &pitch);
   if (!to) return false;
   memset(to + p.offset[2], 128, p.offset[2] / 2);
   umd_yuv_unmap(target);
   return true;
}

static bool decode(struct umd_h264 *h, struct umd_yuv *target, struct umd_yuv *const *surfaces, unsigned count)
{
   struct layout l;
   if (!start(h, target, &l)) return false;
   if (!(h->picture.flags >> UMD_H264_CHROMA_SHIFT & 3) && !clear_colors(target)) return false;
   if (!umd_programs_write(&h->programs, h->rt, h->screen, h264_programs, sizeof(h264_programs))) return false;
   const struct work *work = next_work(h, &l);
   if (!work) return false;
   find_references(h, target, surfaces, count);
   return read_slices(h, &l, work, target) && draw_blocks(h, &l, work, target) && (!l.edges || draw_edges(h, &l, work, target));
}

bool umd_h264_end(struct umd_h264 *h, struct umd_yuv *target, struct umd_yuv *const *surfaces, unsigned count)
{
   if (!h->known) return false;
   const bool done = decode(h, target, surfaces, count);
   /* The chip does not tell which macroblocks were damaged, so only a picture that was not decoded at all is reported
    * as bad. */
   if (h->last_report - h->first_report == REPORTS) h->first_report++;
   h->reports[h->last_report % REPORTS].status = (struct umd_h264_status){
      .report = h->picture.report, .current = h->picture.current, .field = h->picture.flags & UMD_H264_FIELD, .function = 1,
      .buffer = 0xff, .status = done ? 0 : 2, .macroblocks = 0xffff,
   };
   h->reports[h->last_report % REPORTS].sequence = umd_runtime_sequence(h->rt);
   h->last_report++;
   return done;
}

void umd_h264_report(struct umd_h264 *h, struct umd_h264_status *list, unsigned count)
{
   memset(list, 0, count * sizeof(*list));
   for (unsigned i = 0; i < count && h->first_report != h->last_report; i++, h->first_report++) {
      if (!umd_runtime_passed(h->rt, h->reports[h->first_report % REPORTS].sequence)) break;
      list[i] = h->reports[h->first_report % REPORTS].status;
   }
}
