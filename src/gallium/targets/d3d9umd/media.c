/* SPDX-License-Identifier: MIT */
/* The media pipeline of the 4 series. Its setup follows src/i965_media.c and src/i965_media_mpeg2.c of Intel's
 * VA-API driver (https://github.com/intel/intel-vaapi-driver, commit fd727a4e), which has this notice:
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
 *    Xiang Haihao <haihao.xiang@intel.com>
 *    Zou Nan hai <nanhai.zou@intel.com>
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "media.h"
#include "media_programs.h"
#include "stream.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "i915/wddm/driver.h"

/* Where the tables are, in bytes. The addresses of most of them have no room for the lowest five bits. */
enum {
   PICTURE_STATE = 0, UNIT_STATE = 32, DESCRIPTORS = 64, BINDING_TABLE = DESCRIPTORS + MEDIA_PROGRAMS * 16,
   SURFACE_STATES = BINDING_TABLE + 128, SURFACE_STRIDE = 32,
   CONSTANTS = ALIGN_POT(SURFACE_STATES + MEDIA_SURFACES * SURFACE_STRIDE, 64), STATE_BYTES = CONSTANTS + MEDIA_CONSTANTS,
};

/* The chip has one buffer of 384 lines for what the unit gives to the programs, and for the constants. A program
 * gets the coefficients of a macroblock and a header, which are 13 lines. */
enum { BUFFER_LINES = 384, ENTRIES = 28, ENTRY_LINES = 13 };

enum { SETUP_WORDS = 28, SLICE_WORDS = 6, LAST_WORDS = 2, MAX_RELOCS = 64 };
enum { MAX_SLICES = MIN2((I915_MAX_STATE_PART - SETUP_WORDS - LAST_WORDS) / SLICE_WORDS, I915_MAX_STATE_RELOCS - MAX_RELOCS) };

struct umd_media {
   struct umd_runtime *rt;
   struct pipe_screen *screen;
   struct umd_programs programs;
   struct umd_uploads slices;
   struct media_programs info;
   uint8_t matrices[2][64]; /* By row and column */
   struct umd_stream stream; /* Names the programs, the slices, and up to three pictures */
};

/* From the zigzag scan to rows and columns */
static const uint8_t zigzag[64] = {
   0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

void umd_media_matrices(struct umd_media *m, const uint16_t intra[64], const uint16_t inter[64])
{
   for (unsigned i = 0; intra && i < 64; i++) m->matrices[0][zigzag[i]] = intra[i];
   for (unsigned i = 0; inter && i < 64; i++) m->matrices[1][zigzag[i]] = inter[i];
}

static bool write_programs(struct umd_media *m)
{
   return umd_programs_write(&m->programs, m->rt, m->screen, m->info.words, m->info.bytes);
}

struct umd_media *umd_media_create(struct umd_runtime *rt, struct pipe_screen *screen)
{
   struct umd_media *m = calloc(1, sizeof(*m));
   if (!m) return NULL;
   m->rt = rt;
   m->screen = screen;
   m->stream.io = fri915_screen_transport(screen);
   memset(m->matrices, 16, sizeof(m->matrices));
   if (media_programs_create(&m->info, m->stream.io->pci_id) && write_programs(m)) return m;
   umd_media_destroy(m);
   return NULL;
}

void umd_media_destroy(struct umd_media *m)
{
   if (!m) return;
   umd_memory_destroy(m->programs.memory);
   umd_uploads_destroy(&m->slices);
   free(m->info.words);
   free(m);
}

/* The three planes of a picture as surfaces of single bytes. A field of the picture has every other row. */
static void surfaces(struct umd_media *m, unsigned base, unsigned index, struct umd_yuv *yuv, unsigned rows, bool write,
                     unsigned structure)
{
   const struct umd_yuv_planes p = umd_yuv_planes(yuv);
   const unsigned slot = umd_stream_slot(&m->stream, umd_yuv_memory(yuv), write);
   const uint32_t field = structure == IGFX_VIDEO_FRAME ? 0 : 1 << 12 | (structure == IGFX_VIDEO_BOTTOM) << 11;
   for (unsigned i = 0; i < 3; i++) {
      uint32_t *w = m->stream.words + base + (SURFACE_STATES + (index + i) * SURFACE_STRIDE) / 4;
      const unsigned width = p.pitch >> !!i, height = rows >> !!i >> (structure != IGFX_VIDEO_FRAME);
      m->stream.words[base + BINDING_TABLE / 4 + index + i] = SURFACE_STATES + (index + i) * SURFACE_STRIDE;
      w[0] = 1u << 29 /* 2D */ | 0x142 << 18 /* R8_SINT */ | field;
      w[2] = (height - 1) << 19 | (width - 1) << 6;
      w[3] = (p.pitch - 1) << 3;
      umd_stream_reloc(&m->stream, w + 1 - m->stream.words, slot, p.offset[i], write);
   }
}

static void tables(struct umd_media *m, unsigned base, const struct umd_media_picture *p)
{
   uint32_t *w = m->stream.words + base;
   memset(w, 0, STATE_BYTES);

   w[PICTURE_STATE / 4] = (p->elements & 0xffc0) | (p->codes >> 12) << 16 | (p->codes >> 8 & 15) << 20 |
                          (p->codes >> 4 & 15) << 24 | (uint32_t)(p->codes & 15) << 28;
   w[PICTURE_STATE / 4 + 1] = p->type << 9;
   /* Which descriptor each way of prediction uses. There are places for 16 ways, and the last eight are the first again. */
   w[PICTURE_STATE / 4 + 2] = w[PICTURE_STATE / 4 + 3] = p->structure == IGFX_VIDEO_FRAME ? 0x76543210 : 0xfedcba98;

   w[UNIT_STATE / 4] = 1 << 7; /* There is a state for the picture. */
   w[UNIT_STATE / 4 + 1] = 1 << 3 /* Variable-length codes */ | ENTRIES << 9 | (ENTRY_LINES - 1) << 16 | (ENTRIES - 1) << 25;
   umd_stream_reloc(&m->stream, base + UNIT_STATE / 4 + 2, I915_BUFFER_STATE, DESCRIPTORS, false);

   const unsigned programs = umd_stream_slot(&m->stream, m->programs.memory, false);
   for (unsigned i = 0; i < MEDIA_PROGRAMS; i++) {
      const unsigned at = DESCRIPTORS / 4 + i * 4;
      umd_stream_reloc(&m->stream, base + at, programs, m->info.start[i] | 15 /* 256 registers */, false);
      w[at + 1] = (MEDIA_CONSTANTS / 32) << 26;
      w[at + 3] = BINDING_TABLE;
   }

   /* The kernel driver wants the relocations in the order of the words that they change. */
   surfaces(m, base, MEDIA_TARGET, p->target, p->height * 16, true, p->structure);
   surfaces(m, base, MEDIA_FRAMES, p->forward[0], p->height * 16, false, IGFX_VIDEO_FRAME);
   surfaces(m, base, MEDIA_FRAMES + 3, p->backward[0], p->height * 16, false, IGFX_VIDEO_FRAME);
   for (unsigned i = 0; i < 4; i++)
      surfaces(m, base, MEDIA_FIELDS + i * 3, i < 2 ? p->forward[i] : p->backward[i - 2], p->height * 16, false,
               IGFX_VIDEO_TOP + i % 2);

   memcpy(w + CONSTANTS / 4, m->matrices, sizeof(m->matrices));
   memcpy(w + (CONSTANTS + MEDIA_MATRICES) / 4, m->info.tables, MEDIA_TABLES);
}

/* Slices of one picture. The kernel driver only takes a stream that sets up everything by itself and leaves the
 * 3D pipeline selected. */
static bool submit(struct umd_media *m, const struct umd_media_picture *p, struct umd_memory *stream,
                   const struct umd_media_slice *slices, unsigned count)
{
   const uint32_t setup[] = {
      0x79050004, 0xe0040000, 0, 0, 0, 0, /* 3DSTATE_DEPTH_BUFFER without one */
      0x02000000, /* MI_FLUSH */
      0x69040001, /* PIPELINE_SELECT */
      0x61010004, 1, 0, 1, 0, 0, /* STATE_BASE_ADDRESS */
      0, 0, /* The next command must not cross a boundary of 16 words. */
      0x60003001, 0, (BUFFER_LINES - MEDIA_CONSTANTS / 64) << 10 | (uint32_t)BUFFER_LINES << 20, /* URB_FENCE */
      0x70000001, 0, 0, /* MEDIA_STATE_POINTERS */
      0x60010000, (MEDIA_CONSTANTS / 64 - 1) << 4 | 1, /* CS_URB_STATE */
      0x60020100, 0, /* CONSTANT_BUFFER */
   };
   _Static_assert(ARRAY_SIZE(setup) <= SETUP_WORDS, "room for the setup");
   _Static_assert(ENTRIES * ENTRY_LINES <= BUFFER_LINES - MEDIA_CONSTANTS / 64, "room in the buffer of the chip");
   umd_stream_start(&m->stream);
   memcpy(m->stream.words, setup, sizeof(setup));
   umd_stream_reloc(&m->stream, 10, I915_BUFFER_STATE, 1, false);
   umd_stream_reloc(&m->stream, 20, I915_BUFFER_STATE, PICTURE_STATE | 1, false);
   umd_stream_reloc(&m->stream, 21, I915_BUFFER_STATE, UNIT_STATE, false);
   umd_stream_reloc(&m->stream, 25, I915_BUFFER_STATE, CONSTANTS | (MEDIA_CONSTANTS / 64 - 1), false);

   unsigned n = ARRAY_SIZE(setup);
   const unsigned data = umd_stream_slot(&m->stream, stream, false);
   for (unsigned i = 0; i < count; i++) {
      const struct umd_media_slice *s = &slices[i];
      const unsigned skip = s->macroblock_bit / 8;
      umd_stream_reloc(&m->stream, n + 3, data, s->location + skip, false);
      m->stream.words[n++] = 0x71000004; /* MEDIA_OBJECT */
      m->stream.words[n++] = 0;
      m->stream.words[n++] = s->bits / 8 - skip;
      m->stream.words[n++] = 0;
      m->stream.words[n++] = (uint32_t)s->x << 24 | (uint32_t)s->y << 16 | 127 << 8 | (s->macroblock_bit & 7);
      m->stream.words[n++] = (uint32_t)s->scale << 24;
   }
   m->stream.words[n++] = 0x02000000; /* MI_FLUSH */
   m->stream.words[n++] = 0x69040000; /* PIPELINE_SELECT */
   tables(m, n, p);
   return umd_stream_submit(&m->stream, n, STATE_BYTES / 4);
}

bool umd_media_decode(struct umd_media *m, const struct umd_media_picture *p, const struct umd_media_slice *slices,
                      unsigned count, const uint8_t *data, unsigned bytes)
{
   const unsigned rows = p->height >> (p->structure != IGFX_VIDEO_FRAME);
   if (!count) return true;
   for (unsigned i = 0; i < count; i++) {
      const struct umd_media_slice *s = &slices[i];
      if (s->x >= p->width || s->y >= rows || s->scale > 31 || s->bits / 8 <= s->macroblock_bit / 8u ||
          s->location > bytes || s->bits / 8 > bytes - s->location) {
         umd_log("Slice %u at %u,%u with %u bits at %u of %u bytes", i, s->x, s->y, s->bits, s->location, bytes);
         return false;
      }
   }
   struct umd_memory *stream = write_programs(m) ? umd_upload(&m->slices, m->rt, m->screen, data, bytes) : NULL;
   if (!stream) return false;
   for (unsigned i = 0; i < count; i += MAX_SLICES)
      if (!submit(m, p, stream, slices + i, MIN2(count - i, MAX_SLICES))) return false;
   return true;
}
