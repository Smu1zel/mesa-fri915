/* SPDX-License-Identifier: MIT */
/* MPEG-2, in the two ways that DXVA 2 has for it:
 *
 * On Gen 3, the decoder takes what DXVA 2 calls ModeMPEG2_MoComp. The program reads the bitstream and transforms the
 * coefficients, and the chip does the rest. The kernel driver knows the hardware state, so a stream consists of macroblock
 * commands and one IGFX_EXEC_VIDEO.
 *
 * The 4 series takes the slices as they are (ModeMPEG2_VLD), see media.c.
 *
 * The parameters of a picture are the same for both, and so are the rules for its references. */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "decoder.h"
#include "media.h"
#include "memory.h"

#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_math.h"

#include "i915/i915_screen.h"
#include "i915/i915_winsys.h"
#include "i915/wddm/driver.h"

/* As in dxva.h, which wants other headers */
#pragma pack(push, 1)
struct picture {
   uint16_t decoded, deblocked, forward, backward, width_minus1, height_minus1;
   uint8_t macroblock[2], block[2], bpp, structure, second, intra, backward_prediction;
   uint8_t averaging, precision, chroma, scan_fixed, scan, readback, rounding, residual8, overflow, extrapolation;
   uint8_t deblocked_too, confined, vectors4, overlapped, binary, resampling, reserved;
   uint16_t codes, elements; /* Of the bits, if the chip reads them */
   uint8_t concealment[2];
};
struct matrices {
   uint8_t new[4]; /* Of the intra and other macroblocks for Y, and then for the colors, which 4:2:0 does not have */
   uint16_t values[4][64];
};
struct macroblock {
   uint16_t address, type;
   uint32_t skips_and_data; /* Skipped ones that follow in the upper 8 bits */
   uint16_t pattern, overflow;
   uint32_t reserved;
   int16_t vectors[4][2]; /* Missing in I pictures */
};
#pragma pack(pop)
_Static_assert(offsetof(struct picture, structure) == 17 && offsetof(struct picture, codes) == 38 &&
               sizeof(struct picture) == 44 && sizeof(struct macroblock) == 32 && sizeof(struct matrices) == 516 &&
               sizeof(struct umd_media_slice) == 22, "DXVA structures");

enum { MB_INTRA = 1, MB_FORWARD = 2, MB_BACKWARD = 4, MB_FIELD_DCT = 32 };
enum { MOTION_FIELD = 1, MOTION_FRAME = 2, MOTION_DUAL = 3 }; /* In a field 2 means 16x8. */
enum { NONE = 0xffff }; /* No surface */

struct mpeg2 {
   struct umd_runtime *rt;
   struct umd_media *media;  /* Reads the slices by itself. The members from "ws" on are only in use without it. */
   struct umd_yuv *references[2]; /* Of the picture */
   struct picture picture;
   bool known;               /* The picture parameters of this frame have arrived */
   unsigned last, before;    /* The last two reference frames */
   struct i915_winsys *ws;
   struct i915_winsys_buffer *residual;
   IGFX_EXEC_VIDEO video;
   D3DKMT_HANDLE handles[4]; /* The target, other references, and the residuals */
   unsigned nr_handles;
   uint32_t words[IGFX_EXEC_MAX_WORDS];
};

static struct mpeg2 *create(struct umd_runtime *rt)
{
   struct mpeg2 *d = calloc(1, sizeof(*d));
   if (!d) return NULL;
   d->rt = rt;
   d->last = d->before = NONE;
   return d;
}

static void *create_motion(struct umd_runtime *rt, struct pipe_screen *screen)
{
   struct mpeg2 *d = create(rt);
   if (d) d->ws = i915_screen(screen)->iws;
   return d;
}

static void *create_slices(struct umd_runtime *rt, struct pipe_screen *screen)
{
   struct mpeg2 *d = create(rt);
   if (d) d->media = umd_media_create(rt, screen);
   if (d && d->media) return d;
   free(d);
   return NULL;
}

static void drop_residual(struct mpeg2 *d)
{
   if (d->residual) d->ws->buffer_destroy(d->ws, d->residual);
   d->residual = NULL;
}

static void destroy(void *state)
{
   struct mpeg2 *d = state;
   drop_residual(d);
   umd_media_destroy(d->media);
   free(d);
}

static void begin(void *state)
{
   struct mpeg2 *d = state;
   d->known = false;
   drop_residual(d);
}

/* A picture that refers to this surface has to start again. */
static void forget(void *state, const struct umd_yuv *s)
{
   struct mpeg2 *d = state;
   if (d->references[0] == s || d->references[1] == s) d->known = false;
}

/* A stream lost its reference if the program seeks. The chip then reads the picture itself. */
static struct umd_yuv *reference(const struct umd_decode_surfaces *surfaces, unsigned index)
{
   struct umd_yuv *s = index < UMD_DECODE_SURFACES ? surfaces->list[index] : NULL;
   if (!s) return surfaces->target;
   const struct umd_yuv_planes a = umd_yuv_planes(s), b = umd_yuv_planes(surfaces->target);
   return a.pitch == b.pitch && a.rows == b.rows ? s : surfaces->target;
}

/* Windows wants every allocation only once. */
static IGFX_EXEC_PLANES planes(struct mpeg2 *d, const struct umd_yuv *s)
{
   const D3DKMT_HANDLE handle = umd_memory_handle(umd_yuv_memory(s));
   const struct umd_yuv_planes p = umd_yuv_planes(s);
   unsigned slot = 0;
   while (slot < d->nr_handles && d->handles[slot] != handle) slot++;
   if (slot == d->nr_handles) d->handles[d->nr_handles++] = handle;
   return (IGFX_EXEC_PLANES){slot, {p.offset[0], p.offset[1], p.offset[2]}};
}

static HRESULT start_picture(struct mpeg2 *d, struct umd_decode_surfaces *surfaces)
{
   const struct picture *p = &d->picture;
   const struct umd_yuv_planes size = umd_yuv_planes(surfaces->target);
   const bool field = p->structure != IGFX_VIDEO_FRAME;
   const unsigned width = p->width_minus1 + 1, height = (p->height_minus1 + 1) << field;
   if (p->structure < IGFX_VIDEO_TOP || p->structure > IGFX_VIDEO_FRAME || p->macroblock[0] != 15 ||
       p->macroblock[1] != 15 || width * 16 > size.pitch || height * 16 > size.rows) {
      umd_log("Picture of %ux%u macroblocks, structure %u, surface with a pitch of %u and %u rows", width, height, p->structure,
              size.pitch, size.rows);
      return E_INVALIDARG;
   }
   if (p->decoded < UMD_DECODE_SURFACES) surfaces->list[p->decoded] = surfaces->target;
   const unsigned type = p->intra ? 1 : p->backward_prediction ? 3 : 2;
   if (type != 3 && !(field && p->second)) {
      d->before = d->last;
      d->last = p->decoded;
   }

   unsigned from[2] = {p->decoded, p->decoded};
   if (type == 2) {
      /* The second field may also refer to the first one, which is in the target. */
      from[0] = p->second && p->forward == p->decoded ? d->before : p->forward;
      if (!(field && p->second)) from[1] = from[0];
   } else if (type == 3) {
      from[0] = p->forward;
      from[1] = p->backward;
   }
   for (unsigned i = 0; i < 2; i++) d->references[i] = reference(surfaces, from[i]);
   if (d->media) return S_OK; /* The rest is for the commands of Gen 3. */
   d->nr_handles = 0;
   d->video = (IGFX_EXEC_VIDEO){
      .Width = width, .Height = height, .Pitch = size.pitch,
      .Flags = p->structure | type << IGFX_VIDEO_TYPE_SHIFT |
               (!field || (p->structure == IGFX_VIDEO_TOP) != (p->second != 0) ? IGFX_VIDEO_TOP_FIRST : 0) |
               (p->intra ? IGFX_VIDEO_INTRA8 : 0),
   };
   d->video.Target = planes(d, surfaces->target);
   d->video.Forward = planes(d, d->references[0]);
   d->video.Backward = planes(d, d->references[1]);
   d->video.Residual = d->nr_handles;
   return S_OK;
}

static HRESULT send(struct mpeg2 *d, unsigned count, unsigned residual)
{
   if (!count) return S_OK;
   d->video.ResidualOffset = residual;
   d->handles[d->nr_handles] = i915_wddm_handle(d->residual);
   return umd_runtime_decode(d->rt, d->words, count, &d->video, d->handles, d->nr_handles + 1) ? S_OK : D3DERR_DRIVERINTERNALERROR;
}

/* Writes one command and returns its length. The residual follows by itself. */
static unsigned encode(const struct picture *p, const struct macroblock *m, unsigned blocks, uint32_t *w)
{
   const bool field = p->structure != IGFX_VIDEO_FRAME;
   const uint32_t dct = m->type & MB_FIELD_DCT && !field ? MB_FIELD_DCT : 0;
   if (p->intra || (m->type & MB_INTRA)) {
      if (blocks == 63) {
         w[0] = GEN3_MPEG_INTRA | (dct ? GEN3_MPEG_FIELD_DCT : 0);
         return 1;
      }
      w[0] = GEN3_MPEG_MACROBLOCK;
      w[1] = MB_INTRA | dct | blocks << 16;
      return 2;
   }
   unsigned type = m->type & (MB_FORWARD | MB_BACKWARD), motion = m->type >> 8 & 3, fields = m->type >> 12;
   int16_t v[4][2];
   memcpy(v, m->vectors, sizeof(v));
   if (!type || !motion) { /* No motion at all */
      memset(v, 0, sizeof(v));
      type = type ? type : MB_FORWARD;
      motion = field ? MOTION_FIELD : MOTION_FRAME;
      fields = p->structure == IGFX_VIDEO_BOTTOM ? 3 : 0;
   }
   if (motion == MOTION_DUAL) {
      type = MB_FORWARD;
      fields = 0;
      if (!field) memcpy(v[2], v[0], sizeof(v[0]));
   }
   const unsigned nr = field ? (motion == MOTION_FRAME ? 4 : 2) : motion == MOTION_FRAME ? 2 : 4;
   if (!field && motion == MOTION_FRAME) fields = 0;
   if (nr == 2) fields &= 3;
   w[0] = GEN3_MPEG_MACROBLOCK | nr;
   w[1] = type | dct | motion << 8 | fields << 12 | blocks << 16;
   for (unsigned i = 0; i < nr; i++) {
      /* DXVA counts rows of the frame, the chip those of the field. */
      const int y = !field && nr == 4 ? v[i][1] >> 1 : v[i][1];
      w[2 + i] = (uint16_t)v[i][0] | (uint32_t)(uint16_t)y << 16;
   }
   return 2 + nr;
}

static HRESULT decode(struct mpeg2 *d, const uint8_t *data, unsigned bytes, unsigned count)
{
   const struct picture *p = &d->picture;
   const unsigned size = p->intra ? 16 : 32, block = p->intra ? 64 : 128;
   const unsigned total = d->video.Width * (p->height_minus1 + 1);
   unsigned n = 0, start = 0, used = 0, next = total;
   HRESULT hr = S_OK;
   if (count > bytes / size) return E_INVALIDARG;
   for (unsigned i = 0; i < count && SUCCEEDED(hr); i++, data += size) {
      struct macroblock m = {0};
      memcpy(&m, data, size);
      unsigned blocks = m.pattern >> 6 & 63, address = m.address;
      const unsigned location = (m.skips_and_data & 0xffffff) * 4;
      unsigned repeat = (m.skips_and_data >> 24) + 1;
      if (address >= total || repeat > total - address) {
         umd_log("Macroblock %u and %u more of %u", address, repeat - 1, total);
         return E_INVALIDARG;
      }
      /* Residuals are read one after another, so a gap needs a new stream. */
      if (blocks && location != used) {
         if (used != start) {
            hr = send(d, n, start);
            n = 0;
         }
         start = used = location;
      }
      for (; repeat && SUCCEEDED(hr); repeat--, address++, blocks = 0) {
         if (n > IGFX_EXEC_MAX_WORDS - 8) {
            hr = send(d, n, start);
            n = 0;
            start = used;
         }
         if (!n || address != next) {
            d->words[n++] = GEN3_MPEG_SET_ORIGIN;
            d->words[n++] = address % d->video.Width << 8 | address / d->video.Width;
         }
         n += encode(p, &m, blocks, d->words + n);
         used += util_bitcount(blocks) * block;
         next = address + 1;
      }
   }
   return SUCCEEDED(hr) ? send(d, n, start) : hr;
}

/* The buffers of the program are in memory that Direct3D may move. The winsys keeps old ones
 * and returns them when the chip has finished. */
static HRESULT upload(struct mpeg2 *d, const void *data, unsigned bytes)
{
   drop_residual(d);
   d->residual = d->ws->buffer_create(d->ws, MAX2(align(bytes, 4096), 4096), I915_NEW_VERTEX);
   void *to = d->residual ? d->ws->buffer_map(d->ws, d->residual, true) : NULL;
   if (!to) return E_OUTOFMEMORY;
   memcpy(to, data, bytes);
   d->ws->buffer_unmap(d->ws, d->residual);
   return S_OK;
}

/* The chip decodes the slices by itself. */
static HRESULT decode_slices(struct mpeg2 *d, struct umd_yuv *target, const struct umd_decode_data *slices, const struct umd_decode_data *bits)
{
   const struct picture *p = &d->picture;
   struct umd_media_picture picture = {
      .width = p->width_minus1 + 1, .height = (p->height_minus1 + 1) << (p->structure != IGFX_VIDEO_FRAME),
      .structure = p->structure, .type = p->intra ? 1 : p->backward_prediction ? 3 : 2, .codes = p->codes,
      .elements = p->elements, .target = target, .forward = {d->references[0], d->references[0]},
      .backward = {d->references[1], d->references[1]},
   };
   if (picture.type == 2) {
      /* The second field finds the first one in the target itself, and dual prime reads both fields of one picture. */
      const unsigned other = p->structure == IGFX_VIDEO_TOP;
      if (p->second) picture.forward[other] = target;
      memcpy(picture.backward, picture.forward, sizeof(picture.backward));
   }
   return umd_media_decode(d->media, &picture, (const struct umd_media_slice *)slices->data,
                           slices->bytes / sizeof(struct umd_media_slice), bits->data, bits->bytes) ? S_OK : D3DERR_DRIVERINTERNALERROR;
}

/* The program sends macroblocks, whose coefficients are optional. */
static HRESULT decode_macroblocks(struct mpeg2 *d, const struct umd_decode_data *control)
{
   const HRESULT hr = d->residual ? S_OK : upload(d, "", 0); /* Only motion */
   return SUCCEEDED(hr) ? decode(d, control->data, control->bytes, control->macroblocks) : hr;
}

static HRESULT execute(void *state, struct umd_decode_surfaces *surfaces, const struct umd_decode_data *data, unsigned count)
{
   struct mpeg2 *d = state;
   const struct umd_decode_data *picture = umd_decode_find(data, count, D3DDDIFMT_PICTUREPARAMSDATA),
                                *matrices = umd_decode_find(data, count, D3DDDIFMT_INVERSEQUANTIZATIONDATA),
                                *residual = umd_decode_find(data, count, D3DDDIFMT_RESIDUALDIFFERENCEDATA),
                                *bits = umd_decode_find(data, count, D3DDDIFMT_BITSTREAMDATA),
                                *control = umd_decode_find(data, count, d->media ? D3DDDIFMT_SLICECONTROLDATA : D3DDDIFMT_MACROBLOCKDATA);
   if (!surfaces->target) return E_INVALIDARG;
   if (picture) {
      if (picture->bytes < sizeof(d->picture)) return E_INVALIDARG;
      memcpy(&d->picture, picture->data, sizeof(d->picture));
      const HRESULT hr = start_picture(d, surfaces);
      d->known = SUCCEEDED(hr);
      if (FAILED(hr)) return hr;
   }
   if (d->media && matrices) {
      struct matrices m;
      if (matrices->bytes < sizeof(m)) return E_INVALIDARG;
      memcpy(&m, matrices->data, sizeof(m));
      umd_media_matrices(d->media, m.new[0] ? m.values[0] : NULL, m.new[1] ? m.values[1] : NULL);
   }
   if (!d->media && residual) {
      const HRESULT hr = upload(d, residual->data, residual->bytes);
      if (FAILED(hr)) return hr;
   }
   if (!control) return S_OK;
   if (!d->known || !d->media != !bits) return E_INVALIDARG;
   return d->media ? decode_slices(d, surfaces->target, control, bits) : decode_macroblocks(d, control);
}

/* The commands have room for 127 macroblocks side by side. */
enum { MAX_COLUMNS = 127, MAX_ROWS = 128 };

const struct umd_codec umd_mpeg2_motion = {
   .id = &DXVADDI_ModeMPEG2_MoComp, .format = UMD_IMC3,
   .max_columns = MAX_COLUMNS, .max_rows = MAX_ROWS, .max_macroblocks = MAX_COLUMNS * MAX_ROWS,
   .buffers = {
      {D3DDDIFMT_PICTUREPARAMSDATA, 256, 1, UMD_PER_PICTURE},
      {D3DDDIFMT_MACROBLOCKDATA, sizeof(struct macroblock), 1, UMD_PER_MACROBLOCK},
      {D3DDDIFMT_RESIDUALDIFFERENCEDATA, 384, 2, UMD_PER_MACROBLOCK},
   },
   .settings = {.ConfigMBcontrolRasterOrder = 1, .ConfigResidDiffHost = 1, .ConfigSpatialHost8or9Clipping = 1},
   .create = create_motion, .destroy = destroy, .begin = begin, .execute = execute, .forget = forget,
};

const struct umd_codec umd_mpeg2_slices = {
   .id = &DXVADDI_ModeMPEG2_VLD, .format = UMD_IMC3,
   .max_columns = MAX_COLUMNS, .max_rows = MAX_ROWS, .max_macroblocks = MAX_COLUMNS * MAX_ROWS,
   .buffers = {
      {D3DDDIFMT_PICTUREPARAMSDATA, 256, 1, UMD_PER_PICTURE},
      {D3DDDIFMT_INVERSEQUANTIZATIONDATA, sizeof(struct matrices), 1, UMD_PER_PICTURE},
      {D3DDDIFMT_SLICECONTROLDATA, sizeof(struct umd_media_slice), 1, UMD_PER_MACROBLOCK}, /* It may be alone in a slice. */
      {D3DDDIFMT_BITSTREAMDATA, 576, 1, UMD_PER_MACROBLOCK}, /* At the highest profile, it has up to 4608 bits. */
   },
   .settings = UMD_RAW_SLICES,
   .create = create_slices, .destroy = destroy, .begin = begin, .execute = execute, .forget = forget,
};
