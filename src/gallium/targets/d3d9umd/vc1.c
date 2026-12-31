/* SPDX-License-Identifier: MIT */
/* VC-1 for the 4 series. Every picture, which may be a field, takes several streams:
 *
 * 1. The driver reads the header, because the engine wants to know what is in it, and only decodes the macroblocks. If the header changes the
 *    brightness of a picture to predict from, a pass over that one makes a changed copy.
 * 2. The bitstream engine undoes the variable-length codes. It writes one command for each macroblock, the coefficients, the motion
 *    vectors that a B picture may need later, and which edges the loop filter has to change.
 * 3. The 3D engine follows those commands and starts one program for each macroblock, which adds the prediction and the differences. The chip
 *    has already transformed the coefficients when the program starts. Macroblocks do not need each other here, unlike those of H.264.
 * 4. Passes over the whole picture follow: overlap smoothing, the loop filter, and one for a width that is no multiple of four. Each step of
 *    these starts a thread for every macroblock.
 *
 * In an older mode, the program undoes the variable-length codes itself. Then the driver writes the commands instead of the first two steps, and
 * the last ones are the same. This is the only mode for the Simple and the Main Profile, which are the videos called WMV3 or WMV 9, because the
 * engine only reads the Advanced Profile.
 *
 * The commands follow volume 2, part 2 of Intel's manual of February 2010 (IHD-OS-022810-R1V2PT2), which describes the next generation
 * but also applies to the 4 series. Comments tell where the chip works in another way. What the driver has to do with the pictures follows
 * SMPTE 421M. */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "decoder.h"
#include "stream.h"
#include "vc1.h"
#include "vc1_header.h"
#include "vc1_macroblocks.h"
#include "vc1_programs.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "i915/wddm/driver.h"

_Static_assert(offsetof(struct umd_vc1_picture, structure) == 17 && offsetof(struct umd_vc1_picture, luma) == 38 &&
               sizeof(struct umd_vc1_picture) == 44 && sizeof(struct umd_vc1_slice) == 22 &&
               sizeof(struct umd_vc1_status) == UMD_REPORT_BYTES && (int)UMD_VC1_COMMAND_BYTES == (int)VC1_MACROBLOCK_BYTES, "DXVA structures");

/* The commands of the engine have room for 128 macroblocks side by side. */
enum { MAX_COLUMNS = 128, MAX_ROWS = 80 };

/* Bytes for each macroblock, which the engine writes. The kernel driver checks that there is enough room. */
enum { MACROBLOCK_COMMAND = 0x71010000 /* MEDIA_OBJECT_EX */, MACROBLOCK_WORDS = VC1_COMMAND_WORDS };
enum { COMMAND_BYTES = 64, INLINE_DATA = 16, DATA_BYTES = 1536, EDGE_BYTES = 8, VECTOR_BYTES = 8 };
/* And for each column */
enum { ROW_BYTES = 64 };

/* The chip has one buffer of 384 lines for what the programs get. The constants are at its end. A program gets the differences of six
 * blocks and the words about the macroblock. */
enum { BUFFER_LINES = 384, CONSTANT_LINES = sizeof(struct vc1_constants) / 64 };
enum { ENTRY_LINES = 17, ENTRIES = (BUFFER_LINES - CONSTANT_LINES) / ENTRY_LINES };

/* The kernel driver wants this many descriptors in every stream. The commands of the engine only use the first one. */
enum { DESCRIPTORS = 17 };

/* Where the tables are, in bytes. The addresses of most of them have no room for the lowest five bits. */
enum { SURFACE_STRIDE = 32 };
enum {
   DRAW_PICTURE = 0 /* As umd_stream_set_up expects */, DRAW_UNIT = 32, DRAW_DESCRIPTORS = 64,
   DRAW_TABLE = ALIGN_POT(DRAW_DESCRIPTORS + DESCRIPTORS * 16, 32), DRAW_STATES = ALIGN_POT(DRAW_TABLE + VC1_DRAW_SURFACES * 4, 32),
   DRAW_CONSTANTS = ALIGN_POT(DRAW_STATES + VC1_DRAW_SURFACES * SURFACE_STRIDE, 64), DRAW_BYTES = DRAW_CONSTANTS + sizeof(struct vc1_constants),
};

/* The bitplanes for a row of macroblocks */
enum { PLANE_BYTES = 64 };

/* What the driver remembers of a picture that others refer to */
struct reference {
   const struct umd_yuv *surface;
   struct umd_memory *vectors;
   bool has_vectors[2];         /* For the fields. A frame sets both. */
   enum vc1_coding coding;
   struct umd_memory *changed;  /* A copy with another brightness or range, which replaces the surface as a reference */
   bool use_changed;
   bool reduced;                /* The samples have half of their range. */
};

/* The commands for the threads that change a whole picture. They stay the same as long as the size does. */
struct pass {
   struct umd_programs commands;
   uint32_t *words;             /* For writing them again after a reset */
   unsigned count;
};

struct vc1 {
   struct umd_runtime *rt;
   struct pipe_screen *screen;
   struct umd_programs programs;
   struct {
      struct pass filter[3], overlap[3]; /* By enum vc1_coding */
      struct pass column[2], copy[2];    /* For frames and for fields */
      struct pass enlarge[2];            /* For both steps */
   } passes;
   struct umd_memory *differences; /* For overlap smoothing, with 16 bits for each sample */
   struct umd_memory *middle;      /* The result of the first step of an enlargement */
   struct vc1_programs info;
   struct umd_uploads uploads;
   struct umd_stream stream;

   unsigned samples, lines, columns, rows, macroblocks, enlargement;
   struct umd_works works; /* The data are those of the macroblocks, then the edges, and then the row. */
   struct reference references[UMD_DECODE_SURFACES];

   bool known;
   struct umd_vc1_picture picture;
   struct umd_vc1_slice *slices;
   unsigned nr_slices, max_slices;
   struct umd_bytes data;
   struct vc1_header header;

   /* The older mode has these instead of slices. The data are the coefficients then. */
   bool older;
   struct vc1_macroblock *list;
   unsigned nr_list, max_list;
   struct umd_bytes edges;

   struct umd_reports reports;
};

static void drop_buffers(struct vc1 *v)
{
   umd_works_drop(&v->works);
   for (unsigned i = 0; i < UMD_DECODE_SURFACES; i++) {
      umd_memory_destroy(v->references[i].vectors);
      umd_memory_destroy(v->references[i].changed);
   }
   struct pass *passes = (struct pass *)&v->passes;
   for (unsigned i = 0; i < sizeof(v->passes) / sizeof(*passes); i++) {
      umd_memory_destroy(passes[i].commands.memory);
      free(passes[i].words);
   }
   umd_memory_destroy(v->differences);
   umd_memory_destroy(v->middle);
   v->differences = v->middle = NULL;
   memset(&v->passes, 0, sizeof(v->passes));
   memset(v->references, 0, sizeof(v->references));
}

static void destroy(void *state)
{
   struct vc1 *v = state;
   drop_buffers(v);
   umd_memory_destroy(v->programs.memory);
   umd_uploads_destroy(&v->uploads);
   free(v->info.words);
   free(v->slices);
   free(v->list);
   free(v->edges.data);
   free(v->data.data);
   free(v);
}

static void *create(struct umd_runtime *rt, struct pipe_screen *screen)
{
   struct vc1 *v = calloc(1, sizeof(*v));
   if (!v) return NULL;
   v->rt = rt;
   v->screen = screen;
   v->stream.io = fri915_screen_transport(screen);
   if (v->stream.io->submit_bitstream && vc1_programs_create(&v->info, v->stream.io->pci_id) &&
       umd_programs_write(&v->programs, rt, screen, v->info.words, v->info.bytes)) return v;
   destroy(v);
   return NULL;
}

static void *create_older(struct umd_runtime *rt, struct pipe_screen *screen)
{
   struct vc1 *v = create(rt, screen);
   if (v) v->older = true;
   return v;
}

static void begin(void *state)
{
   struct vc1 *v = state;
   v->known = false;
   v->nr_slices = v->data.count = v->nr_list = v->edges.count = 0;
}

static bool add_slices(struct vc1 *v, const struct umd_vc1_slice *slices, unsigned count, const uint8_t *data, unsigned bytes)
{
   if (count > 2 * MAX_ROWS || v->nr_slices + count > 2 * MAX_ROWS ||
       !umd_grow((void **)&v->slices, &v->max_slices, v->nr_slices + count, sizeof(*slices))) return false;
   for (unsigned i = 0; i < count; i++) {
      struct umd_vc1_slice s = slices[i];
      if (s.location > bytes || s.bits / 8 > bytes - s.location) {
         umd_log("Slice of %u bits at %u of %u", s.bits, s.location, bytes);
         return false;
      }
      s.location += v->data.count;
      v->slices[v->nr_slices + i] = s;
   }
   if (!umd_bytes_add(&v->data, data, bytes)) return false;
   v->nr_slices += count;
   return true;
}

/* The same for the older mode. The macroblocks count their coefficients from the start of the ones that come with them. The edges for the loop
 * filter are optional, and belong to the macroblocks of the picture from the first one on. */
static bool add_macroblocks(struct vc1 *v, const struct umd_decode_data *m, const struct umd_decode_data *coefficients,
                            const struct umd_decode_data *edges)
{
   /* Without vectors, they are shorter. */
   const unsigned size = v->picture.intra ? VC1_INTRA_MACROBLOCK_BYTES : VC1_MACROBLOCK_BYTES, most = MAX_COLUMNS * MAX_ROWS;
   const unsigned count = m ? m->macroblocks : 0, bytes = coefficients ? coefficients->bytes & ~3u : 0, before = v->data.count;
   if (!v->known || (m && count > m->bytes / size) || count > most - v->nr_list ||
       !umd_grow((void **)&v->list, &v->max_list, v->nr_list + count, sizeof(*v->list)) ||
       (bytes && !umd_bytes_add(&v->data, coefficients->data, bytes)) || (edges && !umd_bytes_add(&v->edges, edges->data, edges->bytes))) {
      umd_log("%u VC-1 macroblocks in %u bytes, with %u bytes of data", count, m ? m->bytes : 0, bytes);
      return false;
   }
   for (unsigned i = 0; i < count; i++) {
      struct vc1_macroblock *to = &v->list[v->nr_list + i];
      memset(to, 0, sizeof(*to));
      memcpy(to, m->data + i * size, size);
      to->location = (to->location & 0xffffff) + before / 4;
   }
   v->nr_list += count;
   return true;
}

static bool take_picture(struct vc1 *v, const struct umd_decode_data *picture)
{
   if (!picture) return true;
   if (picture->bytes < sizeof(v->picture)) return false;
   memcpy(&v->picture, picture->data, sizeof(v->picture));
   v->known = true;
   return true;
}

/* The slices may arrive in several parts, and only the end of the picture tells that these are all. */
static HRESULT execute(void *state, struct umd_decode_surfaces *surfaces, const struct umd_decode_data *data, unsigned count)
{
   struct vc1 *v = state;
   const struct umd_decode_data *control = umd_decode_find(data, count, D3DDDIFMT_SLICECONTROLDATA),
                                *bits = umd_decode_find(data, count, D3DDDIFMT_BITSTREAMDATA);
   (void)surfaces;
   if (!take_picture(v, umd_decode_find(data, count, D3DDDIFMT_PICTUREPARAMSDATA)) || !control != !bits) return E_INVALIDARG;
   if (!control) return S_OK;
   return add_slices(v, (const struct umd_vc1_slice *)control->data, control->bytes / sizeof(struct umd_vc1_slice),
                     bits->data, bits->bytes) ? S_OK : E_INVALIDARG;
}

static HRESULT execute_older(void *state, struct umd_decode_surfaces *surfaces, const struct umd_decode_data *data, unsigned count)
{
   struct vc1 *v = state;
   const struct umd_decode_data *macroblocks = umd_decode_find(data, count, D3DDDIFMT_MACROBLOCKDATA),
                                *coefficients = umd_decode_find(data, count, D3DDDIFMT_RESIDUALDIFFERENCEDATA),
                                *edges = umd_decode_find(data, count, D3DDDIFMT_DEBLOCKINGDATA);
   (void)surfaces;
   if (!take_picture(v, umd_decode_find(data, count, D3DDDIFMT_PICTUREPARAMSDATA))) return E_INVALIDARG;
   return (!macroblocks && !edges) || add_macroblocks(v, macroblocks, coefficients, edges) ? S_OK : E_INVALIDARG;
}

static void forget(void *state, const struct umd_yuv *s)
{
   struct vc1 *v = state;
   for (unsigned i = 0; i < UMD_DECODE_SURFACES; i++) {
      if (v->references[i].surface != s) continue;
      umd_memory_destroy(v->references[i].vectors);
      umd_memory_destroy(v->references[i].changed);
      memset(&v->references[i], 0, sizeof(v->references[i]));
   }
}

struct slice {
   unsigned row, bytes, start, bit; /* The place is in the upload. */
};

struct layout {
   unsigned samples, lines;       /* The size of the frame */
   unsigned width, height, rows; /* In macroblocks. The height is that of the picture. The rows are those of both fields, even for a frame, so
                                  * that the buffers stay the same if a stream has both. */
   unsigned count;
   unsigned enlargement;         /* UMD_VC1_WIDEN and UMD_VC1_HEIGHTEN */
   bool field, bottom;
   unsigned nr_slices;
   struct slice slices[2 * MAX_ROWS];
   struct umd_memory *upload;
};

static struct reference *reference_of(struct vc1 *v, const struct umd_yuv *s, bool create)
{
   struct reference *free = NULL;
   for (unsigned i = 0; i < UMD_DECODE_SURFACES; i++) {
      struct reference *r = &v->references[i];
      if (r->surface == s) return r;
      if (!r->surface && !free) free = r;
   }
   if (!create || !free) return NULL;
   free->vectors = umd_memory_create(v->screen, v->macroblocks * VECTOR_BYTES + 64, 4096, v->rt, NULL);
   if (!free->vectors) return NULL;
   free->surface = s;
   return free;
}

/* The engine looks for the bytes that prevent false start codes from the first byte on that it gets. If the last zeros of the header
 * count for one of them, it would miss that byte. So this takes it out, and returns the new start. */
static unsigned remove_escape(uint8_t *data, unsigned at, unsigned bytes)
{
   unsigned before = 0, after = 0;
   while (before < 2 && before < at && !data[at - 1 - before]) before++;
   while (after < 2 && at + after < bytes && !data[at + after]) after++;
   if (after == 2 || before + after < 2 || at + after >= bytes || data[at + after] != 3) return at;
   memmove(data + at + 1, data + at, after);
   return at + 1;
}

/* Returns false if this is no picture that the chip can draw. */
static bool lay_out(const struct vc1 *v, struct layout *l)
{
   const struct umd_vc1_picture *p = &v->picture;
   const bool advanced = p->profile & UMD_VC1_ADVANCED;
   const unsigned unit = advanced ? 1 : 16, width = (p->width_minus1 + 1) * unit, height = (p->height_minus1 + 1) * unit;
   *l = (struct layout){.samples = width, .lines = height, .width = (width + 15) / 16,
                        .field = p->structure != IGFX_VIDEO_FRAME, .bottom = p->structure == IGFX_VIDEO_BOTTOM};
   l->height = l->field ? (height + 31) / 32 : (height + 15) / 16;
   l->rows = (height + 31) / 32 * 2;
   l->count = l->width * l->height;
   l->enlargement = advanced ? 0 : p->enlargement & (UMD_VC1_WIDEN | UMD_VC1_HEIGHTEN);
   /* The other profiles only have progressive frames. */
   if ((advanced || (v->older && !l->field && p->interlaced != UMD_VC1_FRAME_OF_FIELDS)) && l->width <= MAX_COLUMNS && l->rows <= MAX_ROWS &&
       p->structure >= IGFX_VIDEO_TOP && p->structure <= IGFX_VIDEO_FRAME) return true;
   umd_log("VC-1 picture of %ux%u samples, structure %u, profile %02x", l->samples, height, p->structure, p->profile);
   return false;
}

static bool start(struct vc1 *v, struct layout *l)
{
   const struct umd_vc1_picture *p = &v->picture;
   const struct vc1_sequence s = {
      .interlaced = p->sequence & UMD_VC1_INTERLACED, .progressive_segmented = p->sequence & UMD_VC1_SEGMENTED,
      .pulldown = p->sequence & UMD_VC1_PULLDOWN, .frame_counter = p->sequence & UMD_VC1_FRAME_COUNTER,
      .interpolation = p->sequence & UMD_VC1_INTERPOLATION, .postprocessing = p->sequence & UMD_VC1_POSTPROCESSING,
      .extended_differences = p->sequence & UMD_VC1_EXTENDED_DIFFERENCES,
      .pan_scan = p->entry & UMD_VC1_PAN_SCAN, .reference_distance = p->entry & UMD_VC1_REFERENCE_DISTANCE,
      .loop_filter = p->entry & UMD_VC1_LOOP_FILTER, .fast_chroma = p->entry & UMD_VC1_FAST_CHROMA,
      .extended_vectors = p->entry & UMD_VC1_EXTENDED_VECTORS, .variable_transform = p->entry & UMD_VC1_TRANSFORMS,
      .dquant = p->entry >> UMD_VC1_DQUANT_SHIFT & 3, .quantizer = p->quantizer >> 6, .overlap = p->filters & UMD_VC1_OVERLAP,
   };
   if (!lay_out(v, l)) return false;
   if (!v->nr_slices) {
      umd_log("VC-1 picture without slices");
      return false;
   }

   uint8_t *planes = malloc(l->count);
   if (!planes) return false;
   bool good = true;
   for (unsigned i = 0; good && i < v->nr_slices; i++) {
      const struct umd_vc1_slice *slice = &v->slices[i];
      uint8_t *data = v->data.data + slice->location;
      const unsigned bytes = slice->bits / 8;
      if (bytes < 5 || data[0] || data[1] || data[2] != 1) {
         good = false;
         break;
      }
      unsigned bits, row = 0;
      if (data[3] == 0x0b) {
         bits = i ? vc1_read_slice(&v->header, &s, p->second_field, l->width, l->height, planes, data + 4, bytes - 4, &row) : 0;
         good = bits;
         /* A damaged one that is not in its order is left out, and the one before goes on. */
         if (good && (row >= l->height || row <= l->slices[l->nr_slices - 1].row)) continue;
      } else {
         good = !i && vc1_read_picture(&v->header, &s, p->second_field, l->width, l->height, planes, data + 4, bytes - 4);
         bits = v->header.bits;
      }
      if (!good || bits / 8 >= bytes - 4) {
         good = good && v->header.type == VC1_SKIPPED;
         break;
      }
      const unsigned at = remove_escape(data, 4 + bits / 8, bytes);
      l->slices[l->nr_slices++] = (struct slice){row, bytes - at, slice->location + at, bits % 8};
   }

   /* The planes with four bits for each macroblock, and then the slices */
   const unsigned before = PLANE_BYTES * l->height;
   uint8_t *all = good ? calloc(1, before + v->data.count) : NULL;
   if (all) {
      for (unsigned y = 0; y < l->height; y++)
         for (unsigned x = 0; x < l->width; x++) all[y * PLANE_BYTES + x / 2] |= (planes[y * l->width + x] & 7) << x % 2 * 4;
      memcpy(all + before, v->data.data, v->data.count);
      l->upload = umd_upload(&v->uploads, v->rt, v->screen, all, before + v->data.count);
      for (unsigned i = 0; i < l->nr_slices; i++) l->slices[i].start += before;
   }
   if (!good) umd_log("Header of a VC-1 picture, slice %u of %u", l->nr_slices, v->nr_slices);
   free(all);
   free(planes);
   return l->upload;
}

/* Outside of the Advanced Profile, the program does not send the edges of I and B pictures, and all of them between blocks count. */
static bool filters_every_edge(const struct umd_vc1_picture *p)
{
   return !(p->profile & UMD_VC1_ADVANCED) && (p->intra || p->bidirectional);
}

/* The same for the older mode. The picture and the header become what they would be with slices, as far as the next steps need them. */
static bool start_macroblocks(struct vc1 *v, struct layout *l)
{
   struct umd_vc1_picture *p = &v->picture;
   if (!lay_out(v, l)) return false;
   v->header = (struct vc1_header){
      .coding = l->field ? VC1_FIELDS : p->interlaced == UMD_VC1_FRAME_OF_FIELDS ? VC1_INTERLACED_FRAME : VC1_PROGRESSIVE,
      .type = p->intra ? VC1_I : p->bidirectional ? VC1_B : VC1_P, .rounding = p->rounding & 1, .quantizer = p->step & UMD_VC1_STRENGTH,
      .motion = p->precision & UMD_VC1_BILINEAR ? VC1_HALF_SAMPLES_BILINEAR : VC1_MIXED, .overlap = 2,
   };
   for (unsigned bottom = 0; bottom < 2; bottom++) {
      /* The upper halves are for the top field. A frame has only the lower ones. */
      const unsigned half = l->field && !bottom ? 8 : 0;
      const struct vc1_intensity change = {true, p->luma >> half & 63, p->chroma_scale >> half & 63};
      if (p->profile & UMD_VC1_INTENSITY && (change.scale != 32 || change.shift)) v->header.intensity[bottom] = change;
   }
   p->entry = (p->filters & UMD_VC1_FILTER_EDGES && (v->edges.count || filters_every_edge(p)) ? UMD_VC1_LOOP_FILTER : 0) |
              (p->precision & UMD_VC1_HALF_CHROMA ? UMD_VC1_FAST_CHROMA : 0);
   return true;
}

/* The next set of buffers, with the end of the commands behind those of the last macroblock */
static struct umd_work *next_work(struct vc1 *v, const struct layout *l)
{
   const unsigned count = l->width * l->rows;
   if (v->samples != l->samples || v->lines != l->lines || v->rows != l->rows || v->enlargement != l->enlargement) {
      drop_buffers(v);
      v->samples = l->samples;
      v->lines = l->lines;
      v->columns = l->width;
      v->rows = l->rows;
      v->enlargement = l->enlargement;
      v->macroblocks = count;
   }
   struct umd_work *w = umd_works_next(&v->works, v->rt, v->screen, count * COMMAND_BYTES + 64,
                                       count * (DATA_BYTES + EDGE_BYTES) + 64 + v->columns * ROW_BYTES);
   uint32_t *to = w ? umd_memory_map(w->commands, true) : NULL;
   if (!to) return NULL;

   /* The engine replaces these commands with its own, unless damaged data stops it. The unit that starts the programs waits for the rest of
    * a row forever then, and Windows would have to reset the chip. So there is a command for every macroblock from the start, which copies
    * the one of the forward picture. */
   memset(to, 0, count * COMMAND_BYTES + 8);
   for (unsigned i = 0; i < l->count; i++) {
      const unsigned x = i % l->width, y = i / l->width;
      uint32_t *c = to + i * COMMAND_BYTES / 4;
      c[0] = MACROBLOCK_COMMAND | (MACROBLOCK_WORDS - 2);
      c[3] = i * DATA_BYTES;
      c[4] = 0x0102 << 16 /* One forward vector, which is zero */ | (y + 1 == l->height) << 4 | (x + 1 == l->width) << 3;
      c[5] = y << 8 | x;
   }
   to[count * COMMAND_BYTES / 4 + 1] = UMD_END;
   umd_memory_unmap(w->commands);
   return w;
}

/* The stream for the bitstream engine */
static bool read_slices(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct umd_yuv *target,
                        const struct reference *backward)
{
   const struct vc1_header *h = &v->header;
   const struct umd_vc1_picture *p = &v->picture;
   struct umd_stream *s = &v->stream;
   uint32_t *w = s->words;
   struct reference *own = reference_of(v, target, true);
   if (!own) return false;
   umd_stream_start(s);
   const unsigned commands = umd_stream_slot(s, work->commands, true), data = umd_stream_slot(s, work->data, true);
   const unsigned upload = umd_stream_slot(s, l->upload, false);
   const unsigned edges = v->macroblocks * DATA_BYTES, rows = edges + align(v->macroblocks * EDGE_BYTES, 64);
   const bool b = h->type == VC1_B, intra = h->type == VC1_I || h->type == VC1_BI, fields = h->coding == VC1_FIELDS;
   const unsigned vectors_of_field = l->bottom ? align(l->count * VECTOR_BYTES, 64) : 0;
   /* Fields and frames have different vectors. B pictures should not take them from a picture of the other kind. FFmpeg cannot do that, and
    * the decoder of Windows takes those of the wrong macroblocks. So there are none then. */
   const bool vectors = b && backward && backward->has_vectors[l->bottom] && (backward->coding == VC1_FIELDS) == fields;

   /* The next stream finds a command for every macroblock even if damaged data stops the engine, see
    * next_work. So the first part has nothing to do. */
   memset(w, 0, I915_BITSTREAM_START * 4);
   w[0] = UMD_FLUSH;
   w[1] = UMD_END;
   unsigned n = I915_BITSTREAM_START;

   unsigned forward = h->reference_distance, back = 0;
   if (b && fields) {
      const unsigned distance = forward;
      forward = h->scale * distance >> 8;
      back = distance > forward ? distance - forward - 1 : 0;
   }
   const uint32_t plane = intra ? VC1_OVERLAP | VC1_AC_PREDICTION | VC1_FIELD_TRANSFORM : 0;
   const uint32_t raw = intra ? (h->raw & plane) << 16 :
      !!(h->raw & VC1_SKIP) << 20 | (b ? !!(h->raw & VC1_DIRECT) << 19 | !!(h->raw & VC1_FORWARD) << 22 : !!(h->raw & VC1_FOUR_VECTORS) << 21);
   const uint32_t picture[] = {
      0x75010006,
      l->height << 16 | l->width,
      1 << 29 /* Conceals errors */ | (uint32_t)h->alternative_quantizer << 24 | !!(p->entry & UMD_VC1_LOOP_FILTER) << 23 |
         !!(p->filters & UMD_VC1_OVERLAP) << 22 | !(p->quantizer >> 6) << 21 | h->quantizer << 16 | h->alternative_edges << 12 |
         h->alternative_kind << 10 | h->half_step << 9 | h->uniform << 8 | h->overlap << 6 | p->second_field << 5 |
         (fields ? h->field_types : h->type) << 2 | (fields ? h->top_first ? 2 : 3 : h->coding),
      !!h->coded << 23 | raw | h->difference_range << 14 | h->vector_range << 12 | h->four_vectors << 11 |
         !!(p->entry & UMD_VC1_FAST_CHROMA) << 10 | h->motion << 8 | (h->same_parity == l->bottom) << 6 | h->two_references << 5 | forward,
      (uint32_t)h->scale << 24 | h->vector_table << 20 | h->four_vector_table << 18 | h->two_vector_table << 16 | h->transform << 12 |
         h->one_transform << 11 | h->mode_table << 8 | h->luma_table << 6 | h->chroma_table << 4 | h->dc_table << 3 | h->coded_table,
      vectors << 13 | back << 8 | PLANE_BYTES, /* The manual says that one is subtracted here, but the engine wants the bytes themselves. */
      MACROBLOCK_COMMAND, /* The engine adds the length. */
      0,
   };
   memcpy(w + n, picture, sizeof(picture));
   n += ARRAY_SIZE(picture);
   w[n++] = 0x75000001;
   umd_stream_reloc(s, n++, upload, 0, false);
   w[n++] = 0;
   w[n++] = 0x75030006;
   if (h->coded) umd_stream_reloc(s, n++, upload, 0, false);
   else w[n++] = 0;
   umd_stream_reloc(s, n++, data, rows, true);
   if (vectors) umd_stream_reloc(s, n++, umd_stream_slot(s, backward->vectors, false), vectors_of_field, false);
   else w[n++] = 0;
   umd_stream_reloc(s, n++, commands, 0, true);
   umd_stream_reloc(s, n++, data, 0, true);
   umd_stream_reloc(s, n++, data, edges, true);
   umd_stream_reloc(s, n++, umd_stream_slot(s, own->vectors, true), vectors_of_field, true);
   for (unsigned i = 0; i < l->nr_slices; i++) {
      const struct slice *slice = &l->slices[i];
      w[n++] = 0x75080004;
      w[n++] = slice->bytes;
      w[n++] = slice->start;
      w[n++] = slice->row << 24 | slice->bit;
      w[n++] = (i + 1 < l->nr_slices ? l->slices[i + 1].row : l->height) << 24;
      w[n++] = 0;
      w[n++] = UMD_FLUSH;
   }
   if (!b) {
      own->has_vectors[l->bottom] = h->type == VC1_P;
      if (!fields) own->has_vectors[!l->bottom] = h->type == VC1_P;
   }
   own->coding = h->coding;
   return umd_stream_submit_bitstream(s, n);
}

/* The edges on the left and above each block, without those at the border of the picture. The blocks are in the order Y0 to Y3, U, and V. */
static void fill_edges(uint8_t edges[UMD_VC1_EDGE_BYTES], bool first_column, bool first_row)
{
   enum { LEFT = 3 << 0, ABOVE = 3 << 2 };
   for (unsigned i = 0; i < UMD_VC1_EDGE_BYTES; i++) {
      const bool color = i >= 4, at_left = color || i % 2 == 0, at_top = color || i < 2;
      edges[i] = (first_column && at_left ? 0 : LEFT) | (first_row && at_top ? 0 : ABOVE);
   }
}

/* What the engine would have written, for the older mode. Macroblocks that are missing or damaged keep the command from next_work. */
static bool write_macroblocks(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct reference *own)
{
   const struct vc1_header *h = &v->header;
   const struct vc1_macroblocks picture = {
      .coding = h->coding, .intra = h->type == VC1_I, .backward = h->type == VC1_B, .bottom = l->bottom,
      .fast_chroma = v->picture.entry & UMD_VC1_FAST_CHROMA && h->coding != VC1_INTERLACED_FRAME,
      .overlap = v->picture.filters & UMD_VC1_OVERLAP, .width = l->width, .height = l->height,
   };
   const uint32_t *coefficients = (const uint32_t *)v->data.data;
   uint32_t *commands = umd_memory_map(work->commands, true);
   if (!commands) return false;
   uint8_t *data = umd_memory_map(work->data, true);
   /* A program may send more than there are in the picture. Those do not belong to it. */
   for (unsigned i = 0; data && i < MIN2(v->nr_list, l->count); i++) {
      const struct vc1_macroblock *m = &v->list[i];
      const unsigned at = m->address * DATA_BYTES;
      uint32_t command[VC1_COMMAND_WORDS];
      if (m->address >= l->count || m->location > v->data.count / 4) continue;
      if (vc1_write_macroblock(&picture, m, coefficients + m->location, v->data.count / 4 - m->location, command, (uint32_t *)(data + at), at))
         memcpy(commands + m->address * COMMAND_BYTES / 4 + 1, command + 1, sizeof(command) - 4);
   }
   for (unsigned i = 0; data && i < l->count; i++) {
      /* As the engine writes them, with the place of the macroblock behind the edges */
      uint8_t edges[EDGE_BYTES] = {[UMD_VC1_EDGE_BYTES] = i % l->width, i / l->width};
      if (filters_every_edge(&v->picture)) fill_edges(edges, i % l->width == 0, i < l->width);
      else if ((i + 1) * UMD_VC1_EDGE_BYTES <= v->edges.count) memcpy(edges, v->edges.data + i * UMD_VC1_EDGE_BYTES, UMD_VC1_EDGE_BYTES);
      memcpy(data + v->macroblocks * DATA_BYTES + i * EDGE_BYTES, edges, EDGE_BYTES);
   }
   if (data) umd_memory_unmap(work->data);
   umd_memory_unmap(work->commands);
   own->coding = h->coding;
   return data;
}

/* A picture, or a field of it, as the programs see it */
struct view {
   struct umd_memory *memory;
   unsigned pitch, colors;       /* Where the plane with the colors starts. That of Y is at 0. */
   unsigned structure;
   bool write, wide;             /* Wide ones have 16 bits for each sample. */
};

static struct view view_of(const struct umd_yuv *yuv, unsigned structure, bool write)
{
   const struct umd_yuv_planes p = umd_yuv_planes(yuv);
   return (struct view){umd_yuv_memory(yuv), p.pitch, p.offset[2], structure, write};
}

/* A picture to predict from, which may have got another brightness since it was decoded */
static struct view view_of_reference(const struct umd_yuv *yuv, const struct reference *r, unsigned structure)
{
   struct view view = view_of(yuv, structure, false);
   if (r && r->use_changed) view.memory = r->changed;
   return view;
}

/* The differences for overlap smoothing. Those of a field are not mixed with the ones of the other field. */
static struct view view_of_differences(struct vc1 *v, const struct layout *l)
{
   const unsigned pitch = align(l->width * 32, 64), lines = l->rows * 16;
   if (!v->differences) v->differences = umd_memory_create(v->screen, pitch * lines * 3 / 2, 4096, v->rt, NULL);
   return (struct view){v->differences, pitch, pitch * lines, IGFX_VIDEO_FRAME, true, true};
}

/* One plane of a view. The surfaces are counted in words, as the messages of the programs do. Outside of a picture, the chip reads the
 * samples at its border. So for the ones to read, the size is not rounded up to whole macroblocks. */
static void surface(struct umd_stream *s, unsigned word, const struct view *view, bool color, const struct layout *l)
{
   const struct umd_plane plane = {
      .memory = view->memory, .offset = color ? view->colors : 0, .pitch = view->pitch, .format = color ? UMD_PAIRS : UMD_BYTES,
      .width = view->wide ? l->width * 8 : view->write ? l->width * 4 : DIV_ROUND_UP(l->samples, 4),
      .rows = MIN2(view->write ? l->rows * 16 : l->lines, view->colors / view->pitch) >> color,
      .structure = view->structure, .write = view->write,
   };
   umd_stream_surface(s, word, &plane);
}

/* The last line at which reading can start without leaving a picture with this many lines of Y */
static uint32_t limit(unsigned lines, bool color) { return color ? lines / 2 - 1 - VC1_CHROMA_LINES : lines - 1 - VC1_LUMA_LINES; }

/* The stream that draws the macroblocks */
static bool draw(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct umd_yuv *target, struct umd_yuv *const *references,
                 bool overlap)
{
   struct umd_stream *s = &v->stream;
   uint32_t *w = s->words;
   const struct vc1_header *h = &v->header;
   const enum vc1_program program = h->coding == VC1_PROGRESSIVE ? VC1_DRAW_PROGRESSIVE :
                                    (h->coding == VC1_FIELDS ? VC1_DRAW_FIELD_P : VC1_DRAW_FRAME_P) + (h->type == VC1_B);
   umd_stream_start(s);
   const unsigned commands = umd_stream_slot(s, work->commands, false), data = umd_stream_slot(s, work->data, false);
   const unsigned programs = umd_stream_slot(s, v->programs.memory, false);
   unsigned n = umd_stream_set_up(s, true, DRAW_UNIT, ENTRIES * ENTRY_LINES, DRAW_CONSTANTS, CONSTANT_LINES, data);
   n = umd_stream_jump(s, n, commands, 0);

   uint32_t *state = w + n;
   memset(state, 0, DRAW_BYTES);
   uint32_t *unit = state + DRAW_UNIT / 4;
   unit[0] = 1 << 7; /* There is a state for the picture. */
   unit[1] = 11 << 3 /* VC-1 */ | ENTRIES << 9 | (ENTRY_LINES - 1) << 16 | (ENTRIES - 1) << 25;
   umd_stream_reloc(s, unit + 2 - w, I915_BUFFER_STATE, DRAW_DESCRIPTORS, false);
   const struct umd_program start = {v->info.start[program], 128, 0, sizeof(struct vc1_constants) / 32, DRAW_TABLE};
   for (unsigned i = 0; i < DESCRIPTORS; i++) umd_stream_program(s, n + DRAW_DESCRIPTORS / 4 + i * 4, programs, &start);
   const struct reference *known[] = {references[0] ? reference_of(v, references[0], false) : NULL,
                                      references[1] ? reference_of(v, references[1], false) : NULL, reference_of(v, target, false)};
   struct vc1_constants *constants = (struct vc1_constants *)(state + DRAW_CONSTANTS / 4);
   for (unsigned i = 0; i < VC1_DRAW_SURFACES; i++) {
      const unsigned at = DRAW_STATES + i * SURFACE_STRIDE;
      struct view view = view_of(target, v->picture.structure, true);
      if (i >= VC1_KEEP_DIFFERENCES) {
         if (overlap) view = view_of_differences(v, l);
         if (!view.memory) return false;
      } else if (i >= VC1_FROM_FRAMES) {
         const bool frame = i < VC1_FROM_FIELDS;
         const unsigned direction = frame ? (i - VC1_FROM_FRAMES) / 2 : (i - VC1_FROM_FIELDS) / 4, bottom = (i - VC1_FROM_FIELDS) / 2 % 2;
         /* The other field of a second field is the first one of the same frame. */
         const bool same = !frame && !direction && v->picture.second_field && bottom != l->bottom;
         const unsigned structure = frame ? IGFX_VIDEO_FRAME : IGFX_VIDEO_TOP + bottom;
         const struct reference *r = same ? known[2] : known[direction];
         view = view_of_reference(same || !references[direction] ? target : references[direction], r, structure);
         if (!frame) constants->field_limits[i - VC1_FROM_FIELDS] = !same && r && r->coding == VC1_PROGRESSIVE ? limit(l->lines / 2, i % 2) : ~0u;
      }
      state[DRAW_TABLE / 4 + i] = at;
      surface(s, n + at / 4, &view, i % 2, l);
   }
   const bool fast = v->picture.entry & UMD_VC1_FAST_CHROMA && h->coding != VC1_INTERLACED_FRAME;
   vc1_fill_filters(constants->filters, h->motion == VC1_HALF_SAMPLES_BILINEAR, h->rounding);
   constants->round_chroma = 8 - h->rounding;
   constants->fast_chroma = fast;
   constants->chroma_mask = fast ? 0xfffe : 0xffff;
   constants->overlap = overlap;
   /* That is the middle of the range. Outside of the Advanced Profile, the coefficients of an I picture include it already, unless overlap
    * smoothing follows. */
   constants->intra = v->picture.profile & UMD_VC1_ADVANCED || h->type != VC1_I || overlap ? 0x80808080 : 0;
   if (l->field) constants->shifts[!l->bottom] = l->bottom ? 2 : -2;
   for (unsigned i = 0; i < 4; i++) {
      const struct reference *r = known[i / 2];
      constants->limits[i] = r && r->coding != VC1_PROGRESSIVE ? limit(l->lines, i % 2) : ~0u;
   }
   return umd_stream_submit(s, n, DRAW_BYTES / 4);
}

/* ---- Passes over the whole picture ---- */

/* A thread for each macroblock gets a word, and its edges or the command that drew it. */
enum { PASS_CONSTANT_BYTES = 128, PASS_CONSTANT_LINES = PASS_CONSTANT_BYTES / 64, PASS_ENTRIES = 50, PASS_COMMAND = 5 };
enum {
   PASS_UNIT = 0, PASS_DESCRIPTORS = 32, PASS_TABLE = PASS_DESCRIPTORS + 16 * 16, PASS_STATES = PASS_TABLE + 128,
   PASS_CONSTANTS = ALIGN_POT(PASS_STATES + VC1_PASS_SURFACES * SURFACE_STRIDE, 64), PASS_BYTES = PASS_CONSTANTS + PASS_CONSTANT_BYTES,
};
_Static_assert(VC1_PASSES <= 16 && sizeof(struct vc1_filter_constants) == PASS_CONSTANT_BYTES &&
               sizeof(struct vc1_overlap_constants) == PASS_CONSTANT_BYTES && sizeof(struct vc1_copy_constants) == PASS_CONSTANT_BYTES,
               "programs of the passes, and what they get");

/* One thread. The buffer has 64 bytes for each: 32 for the word, and 32 for its eight bytes of data. The word is the place in macroblocks, or
 * whatever else the program expects. */
static uint32_t *write_thread(uint32_t *w, enum vc1_program program, unsigned data, uint32_t word)
{
   w[0] = UMD_MEDIA_OBJECT | (PASS_COMMAND - 2);
   w[1] = program - VC1_FILTER_ROWS;
   w[2] = EDGE_BYTES;
   w[3] = data;
   w[4] = word;
   return w + PASS_COMMAND;
}

/* The next programs need the results of the ones before. */
static uint32_t *write_flush(uint32_t *w)
{
   *w = UMD_FLUSH;
   return w + 1;
}

/* Threads that get the edges of their macroblocks */
static uint32_t *write_edges(const struct vc1 *v, uint32_t *w, enum vc1_program program, unsigned first, unsigned count, unsigned step)
{
   for (unsigned i = 0; i < count; i++)
      w = write_thread(w, program, v->macroblocks * DATA_BYTES + (first + i * step) * EDGE_BYTES, 0);
   return write_flush(w);
}

/* Makes room for commands, unless they are there already. */
static uint32_t *new_commands(struct pass *p, unsigned threads, unsigned flushes)
{
   if (p->words) return NULL;
   p->count = threads * PASS_COMMAND + flushes + 2;
   return p->words = malloc(p->count * 4);
}

static bool finish_commands(struct vc1 *v, struct pass *p, uint32_t *w)
{
   if (w) {
      w[0] = UMD_END;
      w[1] = 0;
   }
   return p->words && umd_programs_write(&p->commands, v->rt, v->screen, p->words, p->count * 4);
}

/* Runs a list of commands. There are up to three views, and the threads get their data from this memory. */
static bool run(struct vc1 *v, const struct layout *l, const struct pass *p, struct umd_memory *memory, const struct view *views,
                unsigned count, const void *constants)
{
   struct umd_stream *s = &v->stream;
   uint32_t *w = s->words;
   umd_stream_start(s);
   const unsigned data = umd_stream_slot(s, memory, false), programs = umd_stream_slot(s, v->programs.memory, false);
   unsigned n = umd_stream_set_up(s, false, PASS_UNIT, PASS_ENTRIES, PASS_CONSTANTS, PASS_CONSTANT_LINES, data);
   n = umd_stream_jump(s, n, umd_stream_slot(s, p->commands.memory, false), 0);

   uint32_t *state = w + n;
   memset(state, 0, PASS_BYTES);
   state[PASS_UNIT / 4 + 1] = PASS_ENTRIES << 9 | (uint32_t)(PASS_ENTRIES - 1) << 25;
   umd_stream_reloc(s, n + PASS_UNIT / 4 + 2, I915_BUFFER_STATE, PASS_DESCRIPTORS, false);
   for (unsigned i = 0; i < 16; i++) {
      const struct umd_program program = {v->info.start[VC1_FILTER_ROWS + i % VC1_PASSES], 128, 0, PASS_CONSTANT_BYTES / 32, PASS_TABLE};
      umd_stream_program(s, n + PASS_DESCRIPTORS / 4 + i * 4, programs, &program);
   }
   for (unsigned i = 0; i < count * 2; i++) {
      const unsigned at = PASS_STATES + i * SURFACE_STRIDE;
      state[PASS_TABLE / 4 + i] = at;
      surface(s, n + at / 4, &views[i / 2], i % 2, l);
   }
   memcpy(state + PASS_CONSTANTS / 4, constants, PASS_CONSTANT_BYTES);
   return umd_stream_submit(s, n, PASS_BYTES / 4);
}

static bool filter_edges(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct umd_yuv *target)
{
   const bool frame = v->header.coding == VC1_INTERLACED_FRAME;
   struct pass *p = &v->passes.filter[v->header.coding];
   uint32_t *w = new_commands(p, l->count * 4, MAX2(4, l->width + l->height));
   if (w && frame) {
      for (unsigned y = 0; y < l->height; y++) w = write_edges(v, w, VC1_FILTER_FRAME_ROWS, y * l->width, l->width, 1);
      for (unsigned x = 0; x < l->width; x++) w = write_edges(v, w, VC1_FILTER_FRAME_COLUMNS, x, l->height, l->width);
   } else if (w) {
      for (unsigned i = VC1_FILTER_ROWS; i <= VC1_FILTER_INNER_COLUMNS; i++) w = write_edges(v, w, i, 0, l->count, 1);
   }
   const struct view views[] = {view_of(target, v->picture.structure, true), view_of(target, IGFX_VIDEO_TOP, true),
                                view_of(target, IGFX_VIDEO_BOTTOM, true)};
   struct vc1_filter_constants constants;
   vc1_fill_filter_constants(&constants, v->header.quantizer);
   return finish_commands(v, p, w) && run(v, l, p, work->data, views, 3, &constants);
}

/* The differences of an interlaced frame are only smoothed across the edges between columns. */
static bool smooth_overlap(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct umd_yuv *target)
{
   struct pass *p = &v->passes.overlap[v->header.coding];
   uint32_t *w = new_commands(p, l->count * 3, 3);
   for (unsigned i = VC1_OVERLAP_COLUMNS; w && i <= VC1_OVERLAP_FINISH; i++) {
      if (i == VC1_OVERLAP_ROWS && v->header.coding == VC1_INTERLACED_FRAME) continue;
      for (unsigned j = 0; j < l->count; j++) w = write_thread(w, i, j * COMMAND_BYTES + INLINE_DATA, 0);
      w = write_flush(w);
   }
   const struct view views[] = {view_of(target, v->picture.structure, true), view_of_differences(v, l)};
   struct vc1_overlap_constants constants;
   vc1_fill_overlap_constants(&constants);
   return finish_commands(v, p, w) && views[1].memory && run(v, l, p, work->commands, views, 2, &constants);
}

static bool repeat_column(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct umd_yuv *target)
{
   struct pass *p = &v->passes.column[l->field];
   uint32_t *w = new_commands(p, l->height, 0);
   for (unsigned y = 0; w && y < l->height; y++) w = write_thread(w, VC1_REPEAT_COLUMN, 0, y << 16 | l->samples / 4);
   const struct view view = view_of(target, v->picture.structure, true);
   const struct vc1_filter_constants none = {0};
   return finish_commands(v, p, w) && run(v, l, p, work->data, &view, 1, &none);
}

/* The samples stay the same. */
static const struct vc1_copy_constants no_change = {.scale = {64, 64}, .shift = {32, 32}};

/* The change of the brightness as in section 8.3.8 of the standard */
static struct vc1_copy_constants change_of(const struct vc1_intensity *i)
{
   const int scale = i->scale ? i->scale + 32 : -64, high = i->shift > 31;
   const int shift = i->scale ? (high ? i->shift - 64 : i->shift) * 64 : (255 - i->shift * 2 + high * 128) * 64;
   return (struct vc1_copy_constants){.scale = {scale, scale}, .shift = {shift + 32, (64 - scale) * 128 + 32}};
}

/* A larger range of the samples for the screen, as in section 6.2.15 of the standard. There are four bits for Y and then for the colors, of which
 * the highest one tells whether there is a change. */
enum { RANGE_CHANGES = 0x88 };
static struct vc1_copy_constants expansion_of(uint8_t range)
{
   struct vc1_copy_constants c = no_change;
   for (unsigned i = 0; i < 2; i++) {
      const unsigned bits = range >> (i ? 0 : 4) & 15;
      if (bits & 8) c.scale[i] = ((bits & 7) + 9) * 8;
      c.shift[i] = (64 - c.scale[i]) * 128 + 32;
   }
   return c;
}

/* From half of the range to the whole one, or the other way, as in section 8.3.4.11 of the standard */
static const struct vc1_copy_constants doubled = {.scale = {128, 128}, .shift = {-64 * 128, -64 * 128}},
                                       halved = {.scale = {32, 32}, .shift = {32 * 128, 32 * 128}};

static bool copy(struct vc1 *v, const struct layout *l, const struct umd_work *work, const struct view *to, const struct view *from,
                 const struct vc1_copy_constants *constants)
{
   const bool field = to->structure != IGFX_VIDEO_FRAME;
   const unsigned height = l->rows >> field;
   struct pass *p = &v->passes.copy[field];
   uint32_t *w = new_commands(p, l->width * height, 0);
   for (unsigned i = 0; w && i < l->width * height; i++) w = write_thread(w, VC1_COPY, 0, i / l->width << 16 | i % l->width);
   const struct view views[] = {*to, *from};
   return finish_commands(v, p, w) && run(v, l, p, work->data, views, 2, constants);
}

/* Changes the samples of a field that the picture refers to. This also counts for the pictures after it, so they get the changed copy, too.
 * Such a copy always has both fields. */
static bool change_field(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct umd_yuv *yuv, bool bottom,
                         const struct vc1_copy_constants *change)
{
   struct reference *r = reference_of(v, yuv, true);
   if (!r) return false;
   if (!r->changed) r->changed = umd_memory_create(v->screen, umd_yuv_planes(yuv).offset[2] * 3 / 2, 4096, v->rt, NULL);
   if (!r->changed) return false;
   for (unsigned i = 0; i < 2; i++) {
      const struct view from = view_of_reference(yuv, r, IGFX_VIDEO_TOP + i);
      struct view to = view_of(yuv, IGFX_VIDEO_TOP + i, true);
      to.memory = r->changed;
      if ((i == bottom || !r->use_changed) && !copy(v, l, work, &to, &from, i == bottom ? change : &no_change)) return false;
   }
   r->use_changed = true;
   return true;
}

/* A P picture needs a reference with the range that it has itself. */
static bool match_range(struct vc1 *v, const struct layout *l, const struct umd_work *work, struct umd_yuv *yuv)
{
   const bool reduced = v->picture.filters & UMD_VC1_REDUCED_RANGE;
   struct reference *r = reference_of(v, yuv, true);
   if (!r) return false;
   if (r->reduced == reduced) return true;
   for (unsigned bottom = 0; bottom < 2; bottom++)
      if (!change_field(v, l, work, yuv, bottom, reduced ? &halved : &doubled)) return false;
   r->reduced = reduced;
   return true;
}

/* Copies a picture to a surface for the screen, and makes it larger. There is one step for the width and one for the height, with a picture in
 * between, because the source can be in the same surface. */
static bool enlarge(struct vc1 *v, const struct layout *l, const struct umd_work *work, const struct umd_yuv *shown,
                    const struct umd_yuv *target, const struct vc1_copy_constants *change)
{
   const bool wide = l->enlargement & UMD_VC1_WIDEN, high = l->enlargement & UMD_VC1_HEIGHTEN;
   const unsigned columns = l->width << wide, pitch = align(columns * 16, 64), lines = l->rows * 16;
   if (!v->middle) v->middle = umd_memory_create(v->screen, pitch * lines * 3 / 2, 4096, v->rt, NULL);
   if (!v->middle) return false;
   const struct umd_yuv_planes room = umd_yuv_planes(shown);
   struct view middle = {v->middle, pitch, pitch * lines, IGFX_VIDEO_FRAME, true};
   for (unsigned step = 0; step < 2; step++) {
      /* What the threads read has the samples and the lines of this layout, and what they write has its macroblocks. The whole macroblocks can
       * be more than the surface has room for. */
      struct layout both = *l;
      both.width = step ? MIN2(columns, room.pitch / 16) : columns;
      both.rows = step ? MIN2(l->height << high, room.offset[2] / room.pitch / 16) : l->height;
      if (step) both.samples = columns * 16;
      const enum vc1_program program = step ? (high ? VC1_HEIGHTEN : VC1_COPY) : wide ? VC1_WIDEN : VC1_COPY;
      struct pass *p = &v->passes.enlarge[step];
      uint32_t *w = new_commands(p, both.width * both.rows, 0);
      for (unsigned i = 0; w && i < both.width * both.rows; i++) w = write_thread(w, program, 0, i / both.width << 16 | i % both.width);
      middle.write = !step;
      const struct view views[] = {step ? view_of(shown, IGFX_VIDEO_FRAME, true) : middle,
                                   step ? middle : view_of(target, IGFX_VIDEO_FRAME, false)};
      if (!finish_commands(v, p, w) || !run(v, &both, p, work->data, views, 2, step ? &no_change : change)) return false;
   }
   return true;
}

/* Whether the picture fits into a surface. The programs would write past the end of a smaller one. */
static bool fits(const struct umd_yuv *yuv, const struct layout *l)
{
   const struct umd_yuv_planes p = umd_yuv_planes(yuv);
   return l->width * 16 <= p.pitch && align(l->lines, 16) <= p.offset[2] / p.pitch;
}

/* The surface with this number, or NULL */
static struct umd_yuv *surface_at(const struct umd_decode_surfaces *surfaces, unsigned number)
{
   return number < UMD_DECODE_SURFACES ? surfaces->list[number] : NULL;
}

static bool decode(struct vc1 *v, struct umd_yuv *target, const struct umd_decode_surfaces *surfaces)
{
   const struct vc1_header *h = &v->header;
   struct layout l;
   if (v->older ? !start_macroblocks(v, &l) : !start(v, &l)) return false;
   struct umd_yuv *const references[] = {surface_at(surfaces, v->picture.forward), surface_at(surfaces, v->picture.backward)};
   if (!fits(target, &l) || (references[0] && !fits(references[0], &l)) || (references[1] && !fits(references[1], &l))) return false;
   const struct umd_work *work = next_work(v, &l);
   struct reference *own = reference_of(v, target, true);
   if (!work || !own || !umd_programs_write(&v->programs, v->rt, v->screen, v->info.words, v->info.bytes)) return false;
   if (!v->picture.second_field) own->use_changed = false;
   const bool reduced = v->older && !(v->picture.profile & UMD_VC1_ADVANCED) && v->picture.filters & UMD_VC1_REDUCED_RANGE;
   own->reduced = reduced;

   if (h->type == VC1_SKIPPED) {
      /* The same picture once more, and the macroblocks of a B picture that take their vectors from this one find none. */
      own->has_vectors[0] = own->has_vectors[1] = false;
      own->coding = h->coding;
      if (!references[0] || references[0] == target) return true;
      const struct view to = view_of(target, IGFX_VIDEO_FRAME, true), from = view_of(references[0], IGFX_VIDEO_FRAME, false);
      return copy(v, &l, work, &to, &from, &no_change);
   }

   if (h->type == VC1_P && references[0] && !match_range(v, &l, work, references[0])) return false;
   for (unsigned bottom = 0; bottom < 2; bottom++) {
      struct umd_yuv *from = v->picture.second_field && bottom != l.bottom ? target : references[0];
      if (!h->intensity[bottom].used || !from) continue;
      const struct vc1_copy_constants change = change_of(&h->intensity[bottom]);
      if (!change_field(v, &l, work, from, bottom, &change)) return false;
   }
   const struct reference *backward = references[1] ? reference_of(v, references[1], false) : NULL;
   const bool overlap = v->picture.filters & UMD_VC1_OVERLAP && h->type != VC1_B && (h->quantizer > 8 || h->overlap >= 2);
   const bool filter = v->picture.entry & UMD_VC1_LOOP_FILTER;
   if (v->older ? !write_macroblocks(v, &l, work, own) : !read_slices(v, &l, work, target, backward)) return false;
   if (!draw(v, &l, work, target, references, overlap)) return false;
   if (overlap && !smooth_overlap(v, &l, work, target)) return false;
   if (filter && !filter_edges(v, &l, work, target)) return false;
   if (l.samples % 4 && !repeat_column(v, &l, work, target)) return false;
   if (own->use_changed) {
      /* This field has changed the brightness of the one before, and now it joins the copy. */
      const struct view from = view_of(target, v->picture.structure, false);
      struct view to = view_of(target, v->picture.structure, true);
      to.memory = own->changed;
      if (!copy(v, &l, work, &to, &from, &no_change)) return false;
   }
   /* The picture for the screen has a surface of its own, except if no other picture refers to this one. Then it changes in its place, but
    * only after both fields, because the second one may refer to the first. */
   const bool same = v->picture.smoothed == v->picture.target;
   if (v->older && (!same || l.enlargement || ((reduced || v->picture.range_mapping & RANGE_CHANGES) && (!l.field || v->picture.second_field)))) {
      struct umd_yuv *shown = surface_at(surfaces, v->picture.smoothed);
      if (!shown || !fits(shown, &l)) return false;
      const unsigned structure = same ? IGFX_VIDEO_FRAME : v->picture.structure;
      const struct view to = view_of(shown, structure, true), from = view_of(target, structure, false);
      const struct vc1_copy_constants change = reduced ? doubled : expansion_of(v->picture.range_mapping);
      if (l.enlargement ? !enlarge(v, &l, work, shown, target, &change) : !copy(v, &l, work, &to, &from, &change)) return false;
   }
   return true;
}

static bool end(void *state, struct umd_decode_surfaces *surfaces)
{
   struct vc1 *v = state;
   if (!v->known) return false;
   const bool done = decode(v, surfaces->target, surfaces);
   /* The chip does not tell which macroblocks were damaged, so only a picture that was not decoded at all is reported as bad. */
   const struct umd_vc1_status status = {
      .report = v->picture.report[0] << 8 | v->picture.report[1], .target = v->picture.target, .smoothed = v->picture.smoothed,
      .structure = v->picture.structure, .buffer = 0xff, .status = done ? 0 : 2, .macroblocks = 0xffff,
   };
   umd_reports_add(&v->reports, v->rt, &status);
   return done;
}

/* A program begins and ends a picture once for each surface that changes. The first end comes after all the data, and nothing is left to do
 * at the second one. The picture names its targets itself. */
static bool end_older(void *state, struct umd_decode_surfaces *surfaces)
{
   struct vc1 *v = state;
   if (!v->known) return true;
   struct umd_yuv *target = surface_at(surfaces, v->picture.target);
   return target && decode(v, target, surfaces);
}

static void report(void *state, void *list, unsigned count)
{
   struct vc1 *v = state;
   umd_reports_read(&v->reports, v->rt, list, count);
}

const struct umd_codec umd_vc1 = {
   .id = &DXVADDI_ModeVC1_VLD, .format = UMD_NV12,
   .max_columns = MAX_COLUMNS, .max_rows = MAX_ROWS, .max_macroblocks = MAX_COLUMNS * MAX_ROWS,
   .buffers = {
      {D3DDDIFMT_PICTUREPARAMSDATA, sizeof(struct umd_vc1_picture), 1, UMD_PER_PICTURE},
      {D3DDDIFMT_SLICECONTROLDATA, sizeof(struct umd_vc1_slice), 2, UMD_PER_ROW},
      {D3DDDIFMT_BITSTREAMDATA, 384, 1, UMD_PER_MACROBLOCK},
   },
   .settings = UMD_RAW_SLICES,
   .create = create, .destroy = destroy, .begin = begin, .execute = execute, .end = end, .forget = forget, .report = report,
};

/* Both older modes work in the same way. The chip transforms coefficients in any order. The last member of the settings is a number that the
 * specification for VC-1 asks for. */
#define MACROBLOCK_MODE \
   .format = UMD_NV12, .max_columns = MAX_COLUMNS, .max_rows = MAX_ROWS, .max_macroblocks = MAX_COLUMNS * MAX_ROWS, \
   .buffers = { \
      {D3DDDIFMT_PICTUREPARAMSDATA, sizeof(struct umd_vc1_picture), 1, UMD_PER_PICTURE}, \
      {D3DDDIFMT_MACROBLOCKDATA, UMD_VC1_COMMAND_BYTES, 1, UMD_PER_MACROBLOCK}, \
      {D3DDDIFMT_RESIDUALDIFFERENCEDATA, UMD_VC1_COEFFICIENT_BYTES, 1, UMD_PER_MACROBLOCK}, \
      {D3DDDIFMT_DEBLOCKINGDATA, UMD_VC1_EDGE_BYTES, 1, UMD_PER_MACROBLOCK}, \
   }, \
   .settings = {.ConfigMBcontrolRasterOrder = 1, .ConfigResidDiffAccelerator = 1, .ConfigHostInverseScan = 1, .ConfigDecoderSpecific = 3}, \
   .create = create_older, .destroy = destroy, .begin = begin, .execute = execute_older, .end = end_older, .forget = forget

const struct umd_codec umd_vc1_macroblocks = {.id = &DXVADDI_ModeVC1_IDCT, MACROBLOCK_MODE};
const struct umd_codec umd_wmv9_macroblocks = {.id = &DXVADDI_ModeWMV9_IDCT, MACROBLOCK_MODE};
