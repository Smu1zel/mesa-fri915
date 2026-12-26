/* SPDX-License-Identifier: MIT */
/* Video for Direct3D 9: surfaces with YUV samples, the MPEG-2 motion compensation of the
 * chip, and video processors that scale, deinterlace and convert to RGB in a shader.
 *
 * The decoder takes what DXVA 2 calls ModeMPEG2_MoComp. The program reads the bitstream and
 * transforms the coefficients, the chip does the rest. The kernel driver knows the hardware
 * state, so a stream consists of macroblock commands and one IGFX_EXEC_VIDEO. */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include <initguid.h>
#include "ddi.h"
#include "video.h"

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_shader_tokens.h"
#include "tgsi/tgsi_text.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_sampler.h"
#include "util/u_simple_shaders.h"

#include "i915/i915_resource.h"
#include "i915/i915_screen.h"
#include "i915/i915_winsys.h"

#define FOURCC(a, b, c, d) ((D3DDDIFORMAT)((a) | (b) << 8 | (c) << 16 | (UINT)(d) << 24))
#define NV12 FOURCC('N', 'V', '1', '2')
#define YV12 FOURCC('Y', 'V', '1', '2')
#define IMC3 FOURCC('I', 'M', 'C', '3')
#define YUY2 FOURCC('Y', 'U', 'Y', '2')
#define UYVY FOURCC('U', 'Y', 'V', 'Y')
#define AYUV FOURCC('A', 'Y', 'U', 'V')
#define AI44 FOURCC('A', 'I', '4', '4')

/* ---- Surfaces ----------------------------------------------------------- */

enum { FRAME, TOP, BOTTOM }; /* What a view shows */

/* Parts of a surface that a sampler can read. The packed formats with half the color
 * samples appear twice: once with every luma sample and once with every pair of them. */
struct view {
   enum pipe_format format;
   unsigned char sx, sy; /* Shifts for the size */
   unsigned char offset; /* 1 and 2 are the first and the second color plane */
};

static const struct format {
   D3DDDIFORMAT format;
   unsigned char bytes, sx, sy; /* Per pixel of the first plane, and the color samples */
   unsigned nr_views;
   struct view views[3]; /* Y, then U and V or both */
} formats[] = {
   {NV12, 1, 1, 1, 2, {{PIPE_FORMAT_L8_UNORM, 0, 0, 0}, {PIPE_FORMAT_L8A8_UNORM, 1, 1, 1}}},
   {YV12, 1, 1, 1, 3, {{PIPE_FORMAT_L8_UNORM, 0, 0, 0}, {PIPE_FORMAT_L8_UNORM, 1, 1, 2}, {PIPE_FORMAT_L8_UNORM, 1, 1, 1}}},
   {IMC3, 1, 1, 1, 3, {{PIPE_FORMAT_L8_UNORM, 0, 0, 0}, {PIPE_FORMAT_L8_UNORM, 1, 1, 2}, {PIPE_FORMAT_L8_UNORM, 1, 1, 1}}},
   {YUY2, 2, 1, 0, 2, {{PIPE_FORMAT_L8A8_UNORM, 0, 0, 0}, {PIPE_FORMAT_B8G8R8A8_UNORM, 1, 0, 0}}},
   {UYVY, 2, 1, 0, 2, {{PIPE_FORMAT_L8A8_UNORM, 0, 0, 0}, {PIPE_FORMAT_B8G8R8A8_UNORM, 1, 0, 0}}},
   {AYUV, 4, 0, 0, 1, {{PIPE_FORMAT_B8G8R8A8_UNORM, 0, 0, 0}}},
   {AI44, 1, 0, 0, 1, {{PIPE_FORMAT_L8_UNORM, 0, 0, 0}}},
};

struct umd_yuv {
   const struct format *f;
   struct pipe_screen *screen;
   struct i915_winsys *ws;
   struct i915_winsys_buffer *buffer;
   unsigned width, height, rows, pitch;
   struct pipe_resource *views[3][3]; /* By FRAME, TOP or BOTTOM. Made when needed. */
};

static const struct format *find_format(D3DDDIFORMAT format)
{
   for (unsigned i = 0; i < ARRAY_SIZE(formats); i++)
      if (formats[i].format == format) return &formats[i];
   return NULL;
}

bool umd_yuv_format(D3DDDIFORMAT format) { return find_format(format) != NULL; }

/* Where the planes are. Programs that lock a surface rely on this. */
struct plane { unsigned offset, pitch; };

static struct plane plane_at(const struct format *f, unsigned i, unsigned pitch, unsigned height)
{
   if (!i) return (struct plane){0, pitch};
   if (f->format == IMC3) { /* Each one begins at a multiple of 16 rows. */
      const unsigned rows = align(height, 16);
      return (struct plane){pitch * (rows + (i - 1) * align(rows / 2, 16)), pitch};
   }
   const unsigned half = f->format == YV12 ? pitch / 2 : pitch;
   return (struct plane){pitch * height + (i - 1) * half * ((height + 1) / 2), half};
}

struct umd_yuv *umd_yuv_create(struct pipe_screen *screen, D3DDDIFORMAT format, unsigned width, unsigned height)
{
   const struct format *f = find_format(format);
   if (!f || !width || !height || width > 2048 || height > 2048) return NULL;
   struct umd_yuv *s = calloc(1, sizeof(*s));
   if (!s) return NULL;
   s->f = f;
   s->screen = screen;
   s->ws = i915_screen(screen)->iws;
   s->width = width;
   s->height = height;
   /* Whole macroblocks, and an even number of rows of them for pictures of two fields */
   s->rows = f->format == IMC3 ? align(height, 32) : align(height, 2);
   s->pitch = IgfxPitch(align(width, f->format == IMC3 ? 16 : 2) * f->bytes);
   if (f->format == YV12) s->pitch = align(s->pitch, 128);
   unsigned bytes = s->pitch * s->rows;
   for (unsigned i = 0; f->sy && i < 3; i++) {
      const struct plane p = plane_at(f, i, s->pitch, s->height);
      bytes = MAX2(bytes, p.offset + p.pitch * (i ? s->rows / 2 : s->rows));
   }
   s->buffer = s->ws->buffer_create(s->ws, bytes, I915_NEW_TEXTURE);
   if (s->buffer) return s;
   free(s);
   return NULL;
}

void umd_yuv_destroy(struct umd_yuv *s)
{
   if (!s) return;
   for (unsigned i = 0; i < 9; i++) pipe_resource_reference(&s->views[i / 3][i % 3], NULL);
   s->ws->buffer_destroy(s->ws, s->buffer);
   free(s);
}

uint8_t *umd_yuv_map(struct umd_yuv *s, bool write, unsigned *pitch)
{
   *pitch = s->pitch;
   return s->ws->buffer_map(s->ws, s->buffer, write);
}

void umd_yuv_unmap(struct umd_yuv *s) { s->ws->buffer_unmap(s->ws, s->buffer); }
bool umd_yuv_busy(struct umd_yuv *s) { return s->ws->buffer_is_busy(s->ws, s->buffer); }

static struct pipe_resource *view_of(struct umd_yuv *s, unsigned part, unsigned i)
{
   struct pipe_resource **v = &s->views[part][i];
   if (*v) return *v;
   const struct view *d = &s->f->views[i];
   const struct plane p = plane_at(s->f, d->offset, s->pitch, s->height);
   const unsigned height = (s->height + d->sy) >> d->sy;
   const struct pipe_resource t = {
      .target = PIPE_TEXTURE_2D, .format = d->format, .width0 = (s->width + d->sx) >> d->sx,
      .height0 = part == FRAME ? height : MAX2((height + (part == TOP)) / 2, 1),
      .depth0 = 1, .array_size = 1, .usage = PIPE_USAGE_DEFAULT, .bind = PIPE_BIND_SAMPLER_VIEW,
   };
   /* A field has every other row. */
   *v = i915_texture_view(s->screen, &t, s->buffer, p.offset + (part == BOTTOM ? p.pitch : 0),
                          part == FRAME ? p.pitch : 2 * p.pitch);
   return *v;
}

void umd_yuv_copy(struct pipe_context *pipe, struct umd_yuv *dst, int x, int y, struct umd_yuv *src, const RECT *from)
{
   const struct format *f = src->f;
   /* The second view of the packed formats repeats the first. */
   for (unsigned i = 0; i < (f->bytes > 1 ? 1 : f->nr_views); i++) {
      const struct view *d = &f->views[i];
      struct pipe_resource *to = view_of(dst, FRAME, i), *res = view_of(src, FRAME, i);
      struct pipe_box box;
      u_box_2d(from->left >> d->sx, from->top >> d->sy, 0, 0, &box);
      box.width = ((from->right + d->sx) >> d->sx) - box.x;
      box.height = ((from->bottom + d->sy) >> d->sy) - box.y;
      if (to && res) pipe->resource_copy_region(pipe, to, 0, x >> d->sx, y >> d->sy, 0, res, 0, &box);
   }
}

static uint8_t *at(const struct format *f, struct umd_pixels m, unsigned i, int x, int y, unsigned *pitch)
{
   const struct view *d = &f->views[i];
   const struct plane p = plane_at(f, d->offset, m.pitch, m.height);
   *pitch = p.pitch;
   return m.data + p.offset + (y >> d->sy) * p.pitch + (x >> d->sx) * util_format_get_blocksize(d->format);
}

void umd_yuv_copy_memory(D3DDDIFORMAT format, struct umd_pixels dst, int x, int y, struct umd_pixels src, const RECT *from)
{
   const struct format *f = find_format(format);
   for (unsigned i = 0; i < (f->bytes > 1 ? 1 : f->nr_views); i++) {
      const struct view *d = &f->views[i];
      unsigned to_pitch, pitch;
      uint8_t *to = at(f, dst, i, x, y, &to_pitch);
      const uint8_t *data = at(f, src, i, from->left, from->top, &pitch);
      const unsigned bytes = (((from->right + d->sx) >> d->sx) - (from->left >> d->sx)) * util_format_get_blocksize(d->format);
      for (int row = from->top >> d->sy; row < (from->bottom + d->sy) >> d->sy; row++, to += to_pitch, data += pitch)
         memcpy(to, data, bytes);
   }
}

void umd_yuv_fill_memory(D3DDDIFORMAT format, struct umd_pixels dst, const RECT *rect, uint32_t color)
{
   const struct format *f = find_format(format);
   const uint8_t y = color >> 16, u = color >> 8, v = color;
   uint32_t pixel = color; /* Repeated over a row */
   if (format == YUY2) pixel = y | u << 8 | y << 16 | (uint32_t)v << 24;
   else if (format == UYVY) pixel = u | y << 8 | v << 16 | (uint32_t)y << 24;
   for (unsigned i = 0; i < (f->bytes > 1 ? 1 : f->nr_views); i++) {
      const struct view *d = &f->views[i];
      const unsigned cpp = util_format_get_blocksize(d->format);
      const unsigned bytes = (((rect->right + d->sx) >> d->sx) - (rect->left >> d->sx)) * cpp;
      if (f->bytes == 1)
         pixel = !i ? y * 0x01010101u : f->nr_views == 2 ? (u | v << 8) * 0x10001u : (i == 1 ? u : v) * 0x01010101u;
      unsigned pitch;
      uint8_t *to = at(f, dst, i, rect->left, rect->top, &pitch);
      const unsigned phase = (rect->left >> d->sx) * cpp;
      for (int row = rect->top >> d->sy; row < (rect->bottom + d->sy) >> d->sy; row++, to += pitch)
         for (unsigned b = 0; b < bytes; b++) to[b] = pixel >> 8 * ((phase + b) & 3);
   }
}

/* ---- Decoding ----------------------------------------------------------- */

/* As in dxva.h, which wants other headers */
#pragma pack(push, 1)
struct picture {
   uint16_t decoded, deblocked, forward, backward, width_minus1, height_minus1;
   uint8_t macroblock[2], block[2], bpp, structure, second, intra, backward_prediction;
};
struct macroblock {
   uint16_t address, type;
   uint32_t skips_and_data; /* Skipped ones that follow in the upper 8 bits */
   uint16_t pattern, overflow;
   uint32_t reserved;
   int16_t vectors[4][2]; /* Missing in I pictures */
};
#pragma pack(pop)
_Static_assert(offsetof(struct picture, structure) == 17 && sizeof(struct macroblock) == 32, "DXVA structures");

enum { MB_INTRA = 1, MB_FORWARD = 2, MB_BACKWARD = 4, MB_FIELD_DCT = 32 };
enum { MOTION_FIELD = 1, MOTION_FRAME = 2, MOTION_DUAL = 3 }; /* In a field 2 means 16x8. */
enum { SURFACES = 64, NONE = 0xffff };

struct umd_decoder {
   struct umd_runtime *rt;
   struct i915_winsys *ws;
   struct umd_yuv *target;
   struct umd_yuv *surfaces[SURFACES]; /* By their number in the picture parameters */
   struct picture picture;
   bool known;               /* The picture parameters of this frame have arrived */
   unsigned last, before;    /* The last two reference frames */
   struct i915_winsys_buffer *residual;
   IGFX_EXEC_VIDEO video;
   D3DKMT_HANDLE handles[4]; /* The target, other references, and the residuals */
   unsigned nr_handles;
   uint32_t words[IGFX_EXEC_MAX_WORDS];
};

static void drop_residual(struct umd_decoder *);

struct umd_decoder *umd_decoder_create(struct umd_runtime *rt, struct pipe_screen *screen, const GUID *id)
{
   if (!IsEqualGUID(id, &DXVADDI_ModeMPEG2_MoComp)) return NULL;
   struct umd_decoder *d = calloc(1, sizeof(*d));
   if (!d) return NULL;
   d->rt = rt;
   d->ws = i915_screen(screen)->iws;
   d->last = d->before = NONE;
   return d;
}

void umd_decoder_destroy(struct umd_decoder *d)
{
   drop_residual(d);
   free(d);
}

void umd_decoder_target(struct umd_decoder *d, struct umd_yuv *s) { d->target = s; }

void umd_decoder_surfaces(struct umd_decoder *d, struct umd_yuv *const *list, unsigned count)
{
   for (unsigned i = 0; i < MIN2(count, SURFACES); i++)
      if (!d->surfaces[i]) d->surfaces[i] = list[i];
}

void umd_decoder_begin(struct umd_decoder *d)
{
   d->known = false;
   drop_residual(d);
}

void umd_decoder_forget(struct umd_decoder *d, const struct umd_yuv *s)
{
   if (d->target == s) d->target = NULL;
   for (unsigned i = 0; i < SURFACES; i++)
      if (d->surfaces[i] == s) d->surfaces[i] = NULL;
}

/* A stream lost its reference if the program seeks. The chip then reads the picture itself. */
static struct umd_yuv *reference(const struct umd_decoder *d, unsigned index)
{
   struct umd_yuv *s = index < SURFACES ? d->surfaces[index] : NULL;
   return s && s->pitch == d->target->pitch && s->rows == d->target->rows ? s : d->target;
}

/* Windows wants every allocation only once. */
static IGFX_EXEC_PLANES planes(struct umd_decoder *d, const struct umd_yuv *s)
{
   const D3DKMT_HANDLE handle = i915_wddm_handle(s->buffer);
   unsigned slot = 0;
   while (slot < d->nr_handles && d->handles[slot] != handle) slot++;
   if (slot == d->nr_handles) d->handles[d->nr_handles++] = handle;
   return (IGFX_EXEC_PLANES){slot, {0, plane_at(s->f, 2, s->pitch, s->height).offset,
                                    plane_at(s->f, 1, s->pitch, s->height).offset}};
}

static HRESULT start_picture(struct umd_decoder *d)
{
   const struct picture *p = &d->picture;
   const bool field = p->structure != IGFX_VIDEO_FRAME;
   const unsigned width = p->width_minus1 + 1, height = (p->height_minus1 + 1) << field;
   if (p->structure < IGFX_VIDEO_TOP || p->structure > IGFX_VIDEO_FRAME || p->macroblock[0] != 15 ||
       p->macroblock[1] != 15 || width * 16 > d->target->pitch || height * 16 > d->target->rows) {
      umd_log("Picture of %ux%u macroblocks, structure %u, surface %ux%u", width, height, p->structure,
              d->target->width, d->target->height);
      return E_INVALIDARG;
   }
   if (p->decoded < SURFACES) d->surfaces[p->decoded] = d->target;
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
   d->nr_handles = 0;
   d->video = (IGFX_EXEC_VIDEO){
      .Width = width, .Height = height, .Pitch = d->target->pitch,
      .Flags = p->structure | type << IGFX_VIDEO_TYPE_SHIFT |
               (!field || (p->structure == IGFX_VIDEO_TOP) != (p->second != 0) ? IGFX_VIDEO_TOP_FIRST : 0) |
               (p->intra ? IGFX_VIDEO_INTRA8 : 0),
   };
   d->video.Target = planes(d, d->target);
   d->video.Forward = planes(d, reference(d, from[0]));
   d->video.Backward = planes(d, reference(d, from[1]));
   d->video.Residual = d->nr_handles;
   return S_OK;
}

static HRESULT send(struct umd_decoder *d, unsigned count, unsigned residual)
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

static HRESULT decode(struct umd_decoder *d, const uint8_t *data, unsigned bytes, unsigned count)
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

static void drop_residual(struct umd_decoder *d)
{
   if (d->residual) d->ws->buffer_destroy(d->ws, d->residual);
   d->residual = NULL;
}

/* The buffers of the program are in memory that Direct3D may move. The winsys keeps old ones
 * and returns them when the chip has finished. */
static HRESULT upload(struct umd_decoder *d, const void *data, unsigned bytes)
{
   drop_residual(d);
   d->residual = d->ws->buffer_create(d->ws, MAX2(align(bytes, 4096), 4096), I915_NEW_VERTEX);
   void *to = d->residual ? d->ws->buffer_map(d->ws, d->residual, true) : NULL;
   if (!to) return E_OUTOFMEMORY;
   memcpy(to, data, bytes);
   d->ws->buffer_unmap(d->ws, d->residual);
   return S_OK;
}

HRESULT umd_decoder_execute(struct umd_decoder *d, const struct umd_decode_data *data, unsigned count)
{
   const struct umd_decode_data *control = NULL;
   HRESULT hr = S_OK;
   if (!d->target || d->target->f->format != IMC3) return E_INVALIDARG;
   for (unsigned i = 0; i < count && SUCCEEDED(hr); i++) {
      const struct umd_decode_data *b = &data[i];
      switch (b->type) {
      case D3DDDIFMT_PICTUREPARAMSDATA:
         if (b->bytes < sizeof(d->picture)) return E_INVALIDARG;
         memcpy(&d->picture, b->data, sizeof(d->picture));
         hr = start_picture(d);
         d->known = SUCCEEDED(hr);
         break;
      case D3DDDIFMT_MACROBLOCKDATA:
         control = b;
         break;
      case D3DDDIFMT_RESIDUALDIFFERENCEDATA:
         hr = upload(d, b->data, b->bytes);
         break;
      default:
         break;
      }
   }
   if (FAILED(hr) || !control) return hr;
   if (!d->known) return E_INVALIDARG;
   if (!d->residual && FAILED(hr = upload(d, "", 0))) return hr; /* Only motion */
   return decode(d, control->data, control->bytes, control->macroblocks);
}
/* ---- Drawing ------------------------------------------------------------ */

/* How the first shader instructions put Y, U, V and alpha into the first register */
enum source { PLANAR, SEMI_PLANAR, PACKED_YUYV, PACKED_UYVY, WHOLE, PALETTE, SOURCES };

struct umd_blender {
   struct pipe_screen *screen;
   struct pipe_context *pipe;
   void *vs, *fs[SOURCES], *elements, *raster, *depth, *opaque, *blend, *nearest, *linear;
};

struct vertex { float position[4], luma[4], chroma[4]; };

static const char *const fetch[SOURCES] = {
   [PLANAR] =
      "TEX TEMP[0], IN[0], SAMP[0], 2D\n"
      "TEX TEMP[1], IN[1], SAMP[1], 2D\n"
      "TEX TEMP[2], IN[1], SAMP[2], 2D\n"
      "MOV TEMP[0].y, TEMP[1].xxxx\n"
      "MOV TEMP[0].z, TEMP[2].xxxx\n",
   [SEMI_PLANAR] =
      "TEX TEMP[0], IN[0], SAMP[0], 2D\n"
      "TEX TEMP[1], IN[1], SAMP[1], 2D\n"
      "MOV TEMP[0].yz, TEMP[1].xxww\n",
   [PACKED_YUYV] =
      "TEX TEMP[0], IN[0], SAMP[0], 2D\n"
      "TEX TEMP[1], IN[1], SAMP[1], 2D\n"
      "MOV TEMP[0].yz, TEMP[1].yyww\n",
   [PACKED_UYVY] =
      "TEX TEMP[0], IN[0], SAMP[0], 2D\n"
      "TEX TEMP[1], IN[1], SAMP[1], 2D\n"
      "MOV TEMP[0].x, TEMP[0].wwww\n"
      "MOV TEMP[0].yz, TEMP[1].zzxx\n",
   [WHOLE] = "TEX TEMP[0], IN[0], SAMP[0], 2D\n",
   /* Alpha in the upper and the index in the lower four bits. The fraction of a sixteenth
    * of the byte, moved by half a step, is the center of the entry. */
   [PALETTE] =
      "TEX TEMP[1], IN[0], SAMP[0], 2D\n"
      "MAD TEMP[1].x, TEMP[1].xxxx, CONST[0][4].xxxx, CONST[0][4].yyyy\n"
      "FRC TEMP[1].y, TEMP[1].xxxx\n"
      "ADD TEMP[1].x, TEMP[1].xxxx, -TEMP[1].yyyy\n"
      "MUL TEMP[2].x, TEMP[1].xxxx, CONST[0][4].zzzz\n"
      "MOV TEMP[1].xy, TEMP[1].yyyy\n"
      "TEX TEMP[0], TEMP[1], SAMP[1], 2D\n"
      "MOV TEMP[0].w, TEMP[2].xxxx\n",
};

static void *shader(struct pipe_context *pipe, enum source source)
{
   static const char head[] =
      "FRAG\n"
      "DCL IN[0], GENERIC[0], LINEAR\n"
      "DCL IN[1], GENERIC[1], LINEAR\n"
      "DCL OUT[0], COLOR\n"
      "DCL SAMP[0..2]\n"
      "DCL CONST[0][0..4]\n"
      "DCL TEMP[0..3]\n"
      "IMM[0] FLT32 {1.0, 0.0, 0.0, 0.0}\n";
   /* Rows of the color matrix. The third one weighs the alpha of the sample and a constant. */
   static const char tail[] =
      "MOV TEMP[3].xyz, TEMP[0].xyzz\n"
      "MOV TEMP[3].w, IMM[0].xxxx\n"
      "DP4 TEMP[1].x, TEMP[3], CONST[0][0]\n"
      "DP4 TEMP[1].y, TEMP[3], CONST[0][1]\n"
      "DP4 TEMP[1].z, TEMP[3], CONST[0][2]\n"
      "MAD TEMP[1].w, TEMP[0].wwww, CONST[0][3].xxxx, CONST[0][3].yyyy\n"
      "MOV_SAT OUT[0], TEMP[1]\n"
      "END\n";
   char text[2000];
   struct tgsi_token tokens[1000];
   snprintf(text, sizeof(text), "%s%s%s", head, fetch[source], tail);
   if (!tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens))) {
      umd_log("Video shader %d", source);
      return NULL;
   }
   struct pipe_shader_state state;
   pipe_shader_state_from_tgsi(&state, tokens);
   return pipe->create_fs_state(pipe, &state);
}

struct umd_blender *umd_blender_create(struct pipe_screen *screen)
{
   struct umd_blender *b = calloc(1, sizeof(*b));
   if (!b) return NULL;
   struct pipe_context *pipe = b->pipe = screen->context_create(screen, NULL, 0);
   b->screen = screen;
   if (!pipe) {
      free(b);
      return NULL;
   }
   static const enum tgsi_semantic names[] = {TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_GENERIC, TGSI_SEMANTIC_GENERIC};
   static const unsigned indices[] = {0, 0, 1};
   struct pipe_vertex_element e[3] = {{0}};
   for (unsigned i = 0; i < 3; i++) {
      e[i].src_offset = i * 16;
      e[i].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
      e[i].src_stride = sizeof(struct vertex);
   }
   const struct pipe_rasterizer_state raster = {
      .half_pixel_center = 1, .bottom_edge_rule = 0, .depth_clip_near = 1, .depth_clip_far = 1,
   };
   const struct pipe_depth_stencil_alpha_state depth = {0};
   struct pipe_blend_state blend = {0};
   struct pipe_sampler_state s = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
      .min_img_filter = PIPE_TEX_FILTER_NEAREST, .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
   };
   b->vs = util_make_vertex_passthrough_shader(pipe, 3, names, indices, false);
   b->elements = pipe->create_vertex_elements_state(pipe, 3, e);
   b->raster = pipe->create_rasterizer_state(pipe, &raster);
   b->depth = pipe->create_depth_stencil_alpha_state(pipe, &depth);
   blend.rt[0].colormask = PIPE_MASK_RGBA;
   b->opaque = pipe->create_blend_state(pipe, &blend);
   blend.rt[0] = (struct pipe_rt_blend_state){
      .blend_enable = 1, .rgb_func = PIPE_BLEND_ADD, .rgb_src_factor = PIPE_BLENDFACTOR_SRC_ALPHA,
      .rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA, .alpha_func = PIPE_BLEND_ADD,
      .alpha_src_factor = PIPE_BLENDFACTOR_ZERO, .alpha_dst_factor = PIPE_BLENDFACTOR_ONE,
      .colormask = PIPE_MASK_RGB,
   };
   b->blend = pipe->create_blend_state(pipe, &blend);
   b->nearest = pipe->create_sampler_state(pipe, &s);
   s.min_img_filter = s.mag_img_filter = PIPE_TEX_FILTER_LINEAR;
   b->linear = pipe->create_sampler_state(pipe, &s);
   return b;
}

void umd_blender_destroy(struct umd_blender *b)
{
   if (!b) return;
   struct pipe_context *pipe = b->pipe;
   const struct pipe_framebuffer_state none = {0};
   pipe->flush(pipe, NULL, 0);
   pipe->set_framebuffer_state(pipe, &none);
   pipe->set_constant_buffer(pipe, MESA_SHADER_FRAGMENT, 0, NULL);
   pipe->set_vertex_buffers(pipe, 0, NULL);
   pipe->bind_fs_state(pipe, NULL);
   pipe->bind_vs_state(pipe, NULL);
   for (unsigned i = 0; i < SOURCES; i++)
      if (b->fs[i]) pipe->delete_fs_state(pipe, b->fs[i]);
   if (b->vs) pipe->delete_vs_state(pipe, b->vs);
   pipe->delete_vertex_elements_state(pipe, b->elements);
   pipe->delete_rasterizer_state(pipe, b->raster);
   pipe->delete_depth_stencil_alpha_state(pipe, b->depth);
   pipe->delete_blend_state(pipe, b->opaque);
   pipe->delete_blend_state(pipe, b->blend);
   pipe->delete_sampler_state(pipe, b->nearest);
   pipe->delete_sampler_state(pipe, b->linear);
   pipe->destroy(pipe);
   free(b);
}

struct pipe_context *umd_blender_context(struct umd_blender *b) { return b->pipe; }

static float fixed(DXVADDI_FIXED32 v) { return v.ll / 65536.0f; }

struct levels { float low, high; };

static struct levels levels(unsigned range, bool rgb)
{
   switch (range) {
   case DXVADDI_NominalRange_0_255: return (struct levels){0, 255};
   case DXVADDI_NominalRange_48_208: return (struct levels){48, 208};
   case DXVADDI_NominalRange_16_235: return (struct levels){16, 235};
   default: return rgb ? (struct levels){0, 255} : (struct levels){16, 235};
   }
}

/* From samples between 0 and 1 to RGB. Unknown colors are those of television, which differ
 * between standard and high definition. */
static void color_matrix(float out[3][4], DXVADDI_EXTENDEDFORMAT from, DXVADDI_EXTENDEDFORMAT to,
                         unsigned height, bool rgb, const DXVADDI_PROCAMPVALUES *amp)
{
   memset(out, 0, 12 * sizeof(float));
   if (rgb) {
      for (unsigned i = 0; i < 3; i++) out[i][i] = 1;
      return;
   }
   unsigned matrix = from.VideoTransferMatrix;
   if (!matrix || matrix > DXVADDI_VideoTransferMatrix_SMPTE240M)
      matrix = height > 576 ? DXVADDI_VideoTransferMatrix_BT709 : DXVADDI_VideoTransferMatrix_BT601;
   const float kr = matrix == DXVADDI_VideoTransferMatrix_BT709 ? 0.2126f :
                    matrix == DXVADDI_VideoTransferMatrix_BT601 ? 0.299f : 0.212f;
   const float kb = matrix == DXVADDI_VideoTransferMatrix_BT709 ? 0.0722f :
                    matrix == DXVADDI_VideoTransferMatrix_BT601 ? 0.114f : 0.087f;
   const float kg = 1 - kr - kb;
   const struct levels in = levels(from.NominalRange, false), end = levels(to.NominalRange, true);
   const float scale = (end.high - end.low) / (in.high - in.low);
   /* The color samples of 16 to 235 reach from 16 to 240. */
   const float chroma = (end.high - end.low) / (in.low ? (in.high - in.low) * 224 / 219 : 255);
   const float brightness = amp ? fixed(amp->Brightness) : 0, contrast = amp ? fixed(amp->Contrast) : 1;
   const float saturation = amp ? fixed(amp->Saturation) : 1, hue = amp ? fixed(amp->Hue) * (float)M_PI / 180 : 0;
   const float c = cosf(hue) * contrast * saturation, s = sinf(hue) * contrast * saturation;
   const float weights[3][2] = { /* Of U and V */
      {0, 2 * (1 - kr)}, {-2 * kb * (1 - kb) / kg, -2 * kr * (1 - kr) / kg}, {2 * (1 - kb), 0},
   };
   for (unsigned i = 0; i < 3; i++) {
      const float u = chroma * weights[i][0], v = chroma * weights[i][1];
      out[i][0] = scale * contrast;
      out[i][1] = u * c - v * s;
      out[i][2] = u * s + v * c;
      out[i][3] = (end.low + scale * (brightness - in.low * contrast) - (out[i][1] + out[i][2]) * 128) / 255;
   }
}

struct draw {
   struct umd_picture source;
   unsigned part;    /* FRAME, TOP or BOTTOM */
   RECT from, to;
   bool linear, blend, centered; /* Color samples between the pixels as in MPEG-1 */
   float matrix[3][4], alpha[2]; /* Factor for the alpha of the sample, and a constant */
   const DXVADDI_AYUVSAMPLE8 *palette;
};

static struct pipe_resource *new_palette(struct umd_blender *b, const DXVADDI_AYUVSAMPLE8 *entries)
{
   const struct pipe_resource t = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = 16, .height0 = 1,
      .depth0 = 1, .array_size = 1, .usage = PIPE_USAGE_STREAM, .bind = PIPE_BIND_SAMPLER_VIEW,
   };
   struct pipe_resource *r = b->screen->resource_create(b->screen, &t);
   struct pipe_box box;
   u_box_2d(0, 0, 16, 1, &box);
   if (r) b->pipe->texture_subdata(b->pipe, r, 0, PIPE_MAP_WRITE, &box, entries, 64, 0);
   return r;
}

/* Everything that the rectangle inside of clip shows */
static HRESULT draw(struct umd_blender *b, const struct umd_picture *target, const RECT *clip, const struct draw *q)
{
   struct pipe_context *pipe = b->pipe;
   struct pipe_resource *views[3] = {NULL}, *palette = NULL;
   struct umd_yuv *yuv = q->source.yuv;
   const float sw = q->from.right - q->from.left, sh = q->from.bottom - q->from.top;
   const float dw = q->to.right - q->to.left, dh = q->to.bottom - q->to.top;
   const float x0 = MAX2(q->to.left, clip->left), x1 = MIN2(q->to.right, clip->right);
   const float y0 = MAX2(q->to.top, clip->top), y1 = MIN2(q->to.bottom, clip->bottom);
   if (x0 >= x1 || y0 >= y1 || sw <= 0 || sh <= 0) return S_OK;

   enum source source = WHOLE;
   unsigned nr = 1, sx = 0, sy = 0;
   if (!yuv) {
      views[0] = q->source.rgb;
   } else {
      const D3DDDIFORMAT f = yuv->f->format;
      source = f == NV12 ? SEMI_PLANAR : f == YUY2 ? PACKED_YUYV : f == UYVY ? PACKED_UYVY : f == AYUV ? WHOLE :
               f == AI44 ? PALETTE : PLANAR;
      nr = yuv->f->nr_views;
      sx = yuv->f->sx;
      sy = yuv->f->sy;
      for (unsigned i = 0; i < nr; i++)
         if (!(views[i] = view_of(yuv, q->part, i))) return E_OUTOFMEMORY;
      if (source == PALETTE) {
         if (!q->palette || !(palette = new_palette(b, q->palette))) return E_INVALIDARG;
         views[nr++] = palette;
      }
   }
   if (!b->fs[source] && !(b->fs[source] = shader(pipe, source))) {
      pipe_resource_reference(&palette, NULL);
      return E_FAIL;
   }

   const unsigned tw = u_minify(target->rgb->width0, target->level), th = u_minify(target->rgb->height0, target->level);
   const float edges[2][2] = {{x0, x1}, {y0, y1}};
   struct vertex v[4];
   for (unsigned i = 0; i < 4; i++) {
      const float x = edges[0][i & 1], y = edges[1][i >> 1];
      const float px = q->from.left + (x - q->to.left) * sw / dw, py = q->from.top + (y - q->to.top) * sh / dh;
      /* MPEG-2 puts the color samples of a row on the first of two pixels. */
      float cx = sx ? px / 2 + (q->centered ? 0 : 0.25f) : px, cy = sy ? py / 2 : py, ly = py;
      if (q->part != FRAME) {
         const float shift = q->part == TOP ? 0.25f : -0.25f;
         ly = ly / 2 + shift;
         cy = cy / 2 + shift;
      }
      const struct pipe_resource *luma = views[0], *chroma = yuv && yuv->f->nr_views > 1 ? views[1] : views[0];
      const unsigned level = yuv ? 0 : q->source.level;
      v[i] = (struct vertex){
         {2 * x / tw - 1, 2 * y / th - 1, 0.5f, 1},
         {px / u_minify(luma->width0, level), ly / u_minify(luma->height0, level), 0, 1},
         {cx / u_minify(chroma->width0, level), cy / u_minify(chroma->height0, level), 0, 1},
      };
   }

   struct pipe_framebuffer_state fb = {.width = tw, .height = th, .nr_cbufs = 1};
   fb.cbufs[0].texture = target->rgb;
   fb.cbufs[0].format = target->rgb->format;
   fb.cbufs[0].level = target->level;
   fb.cbufs[0].first_layer = fb.cbufs[0].last_layer = target->layer;
   pipe->set_framebuffer_state(pipe, &fb);
   const struct pipe_viewport_state view = {
      .scale = {tw / 2.0f, th / 2.0f, 0.5f}, .translate = {tw / 2.0f, th / 2.0f, 0.5f},
      .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X, .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z, .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W,
   };
   pipe->set_viewport_states(pipe, 0, 1, &view);
   pipe->bind_blend_state(pipe, q->blend ? b->blend : b->opaque);
   pipe->bind_depth_stencil_alpha_state(pipe, b->depth);
   pipe->bind_rasterizer_state(pipe, b->raster);
   pipe->bind_vertex_elements_state(pipe, b->elements);
   pipe->bind_vs_state(pipe, b->vs);
   pipe->bind_fs_state(pipe, b->fs[source]);

   float constants[5][4] = {{0}};
   memcpy(constants, q->matrix, sizeof(q->matrix));
   constants[3][0] = q->alpha[0];
   constants[3][1] = q->alpha[1];
   constants[4][0] = 255 / 16.0f;
   constants[4][1] = 0.5f / 16;
   constants[4][2] = 1 / 15.0f;
   const struct pipe_constant_buffer cb = {.buffer_size = sizeof(constants), .user_buffer = constants};
   pipe->set_constant_buffer(pipe, MESA_SHADER_FRAGMENT, 0, &cb);

   struct pipe_sampler_view *sv[3] = {NULL};
   void *samplers[3];
   for (unsigned i = 0; i < nr; i++) {
      struct pipe_sampler_view t;
      u_sampler_view_default_template(&t, views[i], views[i]->format);
      if (!yuv) {
         t.u.tex.first_level = t.u.tex.last_level = q->source.level;
         t.u.tex.first_layer = t.u.tex.last_layer = q->source.layer;
      }
      sv[i] = pipe->create_sampler_view(pipe, views[i], &t);
      samplers[i] = q->linear && source != PALETTE ? b->linear : b->nearest;
   }
   pipe->bind_sampler_states(pipe, MESA_SHADER_FRAGMENT, 0, nr, samplers);
   pipe->set_sampler_views(pipe, MESA_SHADER_FRAGMENT, 0, nr, 0, sv);

   const struct pipe_vertex_buffer vb = {.is_user_buffer = true, .buffer.user = v};
   pipe->set_vertex_buffers(pipe, 1, &vb);
   const struct pipe_draw_info info = {
      .mode = MESA_PRIM_TRIANGLE_STRIP, .instance_count = 1, .index_bounds_valid = true, .max_index = 3,
   };
   const struct pipe_draw_start_count_bias all = {.count = 4};
   pipe->draw_vbo(pipe, &info, 0, NULL, &all, 1);

   pipe->set_vertex_buffers(pipe, 0, NULL);
   pipe->set_sampler_views(pipe, MESA_SHADER_FRAGMENT, 0, 0, nr, NULL);
   for (unsigned i = 0; i < nr; i++) pipe_sampler_view_reference(&sv[i], NULL);
   pipe_resource_reference(&palette, NULL);
   return S_OK;
}

static void clip_to(RECT *r, const struct umd_picture *target)
{
   r->left = MAX2(r->left, 0);
   r->top = MAX2(r->top, 0);
   r->right = MIN2(r->right, (LONG)u_minify(target->rgb->width0, target->level));
   r->bottom = MIN2(r->bottom, (LONG)u_minify(target->rgb->height0, target->level));
}

HRESULT umd_blender_convert(struct umd_blender *b, const struct umd_picture *target, const RECT *to,
                            const struct umd_picture *source, const RECT *from, bool linear)
{
   struct draw q = {.source = *source, .from = *from, .to = *to, .linear = linear, .alpha = {0, 1}};
   const DXVADDI_EXTENDEDFORMAT any = {{{0}}};
   RECT clip = *to;
   clip_to(&clip, target);
   color_matrix(q.matrix, any, any, source->yuv ? source->yuv->height : 0, !source->yuv, NULL);
   const HRESULT hr = draw(b, target, &clip, &q);
   b->pipe->flush(b->pipe, NULL, 0);
   return hr;
}

/* The field that is on the screen at this time. Of interlaced frames both are in one sample. */
static unsigned field_at(const DXVADDI_VIDEOSAMPLE *s, REFERENCE_TIME now)
{
   const bool second = s->End > s->Start && now >= s->Start + (s->End - s->Start) / 2;
   switch (s->SampleFormat.SampleFormat) {
   case DXVADDI_SampleFieldInterleavedEvenFirst: return second ? BOTTOM : TOP;
   case DXVADDI_SampleFieldInterleavedOddFirst: return second ? TOP : BOTTOM;
   default: return FRAME;
   }
}

HRESULT umd_blender_run(struct umd_blender *b, const GUID *device, const struct umd_picture *target,
                        const D3DDDIARG_VIDEOPROCESSBLT *arg, const struct umd_picture *samples)
{
   const bool bob = IsEqualGUID(device, &DXVADDI_VideoProcBobDevice);
   const float whole = fixed(arg->Alpha);
   HRESULT hr = S_OK;
   RECT clip = arg->TargetRect;
   clip_to(&clip, target);
   if (clip.left >= clip.right || clip.top >= clip.bottom) return S_OK;

   /* The background, unless the first picture hides it */
   const DXVADDI_VIDEOSAMPLE *first = arg->NumSrcSurfaces ? arg->pSrcSurfaces : NULL;
   if (!first || first->DstRect.left > clip.left || first->DstRect.top > clip.top || first->DstRect.right < clip.right ||
       first->DstRect.bottom < clip.bottom || fixed(first->PlanarAlpha) < 1 ||
       first->SampleFormat.SampleFormat == DXVADDI_SampleSubStream) {
      const DXVADDI_EXTENDEDFORMAT from = {.VideoTransferMatrix = arg->DestFormat.VideoTransferMatrix};
      const float yuv[4] = {arg->BackgroundColor.Y / 65280.0f, arg->BackgroundColor.Cb / 65280.0f,
                            arg->BackgroundColor.Cr / 65280.0f, 1};
      float m[3][4];
      union pipe_color_union color;
      color_matrix(m, from, arg->DestFormat, target->rgb->height0, false, NULL);
      for (unsigned i = 0; i < 3; i++)
         color.f[i] = SATURATE(m[i][0] * yuv[0] + m[i][1] * yuv[1] + m[i][2] * yuv[2] + m[i][3]);
      color.f[3] = whole;
      struct pipe_surface s = {
         .format = target->rgb->format, .level = target->level, .first_layer = target->layer,
         .last_layer = target->layer, .texture = target->rgb,
      };
      b->pipe->clear_render_target(b->pipe, &s, &color, clip.left, clip.top, clip.right - clip.left,
                                   clip.bottom - clip.top, false);
   }

   for (unsigned i = 0; i < arg->NumSrcSurfaces && SUCCEEDED(hr); i++) {
      const DXVADDI_VIDEOSAMPLE *s = &arg->pSrcSurfaces[i];
      const struct umd_picture *p = &samples[i];
      const bool sub = s->SampleFormat.SampleFormat == DXVADDI_SampleSubStream;
      const bool alpha = sub && (!p->yuv || p->yuv->f->format == AYUV || p->yuv->f->format == AI44);
      const float planar = SATURATE(fixed(s->PlanarAlpha));
      struct draw q = {
         .source = *p, .from = s->SrcRect, .to = s->DstRect, .linear = true, .palette = s->Pal,
         .part = bob && !sub && p->yuv ? field_at(s, arg->TargetFrame) : FRAME,
         .blend = alpha || planar < 1, .centered = s->SampleFormat.VideoChromaSubsampling &&
                  !(s->SampleFormat.VideoChromaSubsampling & DXVADDI_VideoChromaSubsampling_Horizontally_Cosited),
      };
      if (!p->yuv && !p->rgb) return E_INVALIDARG;
      q.alpha[0] = alpha ? planar : 0;
      q.alpha[1] = alpha ? 0 : q.blend ? planar : whole;
      color_matrix(q.matrix, s->SampleFormat, arg->DestFormat, p->yuv ? p->yuv->height : 0, !p->yuv,
                   sub ? NULL : &arg->ProcAmpValues);
      hr = draw(b, target, &clip, &q);
   }
   b->pipe->flush(b->pipe, NULL, 0);
   return hr;
}

/* ---- Capabilities ------------------------------------------------------- */

static DXVADDI_FIXED32 number(double v) { return (DXVADDI_FIXED32){.ll = (LONG)(v * 65536)}; }

static bool give(const D3DDDIARG_GETCAPS *arg, const void *data, size_t bytes)
{
   memset(arg->pData, 0, arg->DataSize);
   memcpy(arg->pData, data, MIN2(arg->DataSize, bytes));
   return true;
}

static bool count(const D3DDDIARG_GETCAPS *arg, UINT n) { return give(arg, &n, sizeof(n)); }

bool umd_video_caps(const D3DDDIARG_GETCAPS *arg, bool decoder)
{
   static const D3DDDIFORMAT rgb[] = {D3DDDIFMT_X8R8G8B8, D3DDDIFMT_A8R8G8B8}, target = IMC3;
   static const D3DDDIFORMAT substreams[] = {AYUV, AI44, D3DDDIFMT_A8R8G8B8};
   /* Only YUV surfaces have views of a single field. */
   const GUID processors[] = {DXVADDI_VideoProcProgressiveDevice, DXVADDI_VideoProcBobDevice};
   const DXVADDI_DECODEINPUT *in = arg->pInfo;
   /* Whole macroblocks. The commands have room for 127 of them side by side. */
   const unsigned columns = in && arg->Type >= D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT &&
                            arg->Type <= D3DDDICAPS_GETDECODECONFIGURATIONS ? (in->VideoDesc.SampleWidth + 15) / 16 : 0;
   const unsigned rows = columns ? align(in->VideoDesc.SampleHeight, 32) / 16 : 0;
   const bool decodes = decoder && columns && columns <= 127 && rows && rows <= 128 &&
                        IsEqualGUID(in->pGuid, &DXVADDI_ModeMPEG2_MoComp);
   const DXVADDI_VIDEOPROCESSORINPUT *process = arg->pInfo;

   switch (arg->Type) {
   case D3DDDICAPS_GETDECODEGUIDCOUNT:
      return count(arg, decoder);
   case D3DDDICAPS_GETDECODEGUIDS:
      return give(arg, &DXVADDI_ModeMPEG2_MoComp, decoder ? sizeof(GUID) : 0);
   case D3DDDICAPS_GETDECODERTFORMATCOUNT:
      return count(arg, decoder && IsEqualGUID(arg->pInfo, &DXVADDI_ModeMPEG2_MoComp));
   case D3DDDICAPS_GETDECODERTFORMATS:
      return give(arg, &target, sizeof(target));
   case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT:
      return count(arg, decodes ? 3 : 0);
   case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFO: {
      const DXVADDI_DECODEBUFFERINFO info[] = {
         {D3DDDIFMT_PICTUREPARAMSDATA, 256, 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_MACROBLOCKDATA, columns * 32, rows, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_RESIDUALDIFFERENCEDATA, columns * 384, rows * 2, D3DDDIPOOL_SYSTEMMEM},
      };
      return give(arg, info, decodes ? sizeof(info) : 0);
   }
   case D3DDDICAPS_GETDECODECONFIGURATIONCOUNT:
      return count(arg, decodes);
   case D3DDDICAPS_GETDECODECONFIGURATIONS: {
      const DXVADDI_CONFIGPICTUREDECODE config = {
         .guidConfigBitstreamEncryption = DXVADDI_NoEncrypt, .guidConfigMBcontrolEncryption = DXVADDI_NoEncrypt,
         .guidConfigResidDiffEncryption = DXVADDI_NoEncrypt, .ConfigMBcontrolRasterOrder = 1,
         .ConfigResidDiffHost = 1, .ConfigSpatialHost8or9Clipping = 1,
      };
      return give(arg, &config, decodes ? sizeof(config) : 0);
   }
   case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDCOUNT:
   case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDS: {
      const DXVADDI_VIDEODESC *video = arg->pInfo;
      const unsigned n = video && umd_yuv_format(video->Format) ? 2 : 1;
      return arg->Type == D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDCOUNT ? count(arg, n) :
                                                                        give(arg, processors, n * sizeof(GUID));
   }
   case D3DDDICAPS_GETVIDEOPROCESSORRTFORMATCOUNT:
      return count(arg, ARRAY_SIZE(rgb));
   case D3DDDICAPS_GETVIDEOPROCESSORRTFORMATS:
      return give(arg, rgb, sizeof(rgb));
   case D3DDDICAPS_GETVIDEOPROCESSORRTSUBSTREAMFORMATCOUNT:
      return count(arg, ARRAY_SIZE(substreams));
   case D3DDDICAPS_GETVIDEOPROCESSORRTSUBSTREAMFORMATS:
      return give(arg, substreams, sizeof(substreams));
   case D3DDDICAPS_GETVIDEOPROCESSORCAPS: {
      const bool yuv = process && umd_yuv_format(process->VideoDesc.Format);
      const DXVADDI_VIDEOPROCESSORCAPS caps = {
         .InputPool = D3DDDIPOOL_NONLOCALVIDMEM,
         .OutputFormat = process ? process->RenderTargetFormat : D3DDDIFMT_X8R8G8B8,
         .DeinterlaceTechnology = process && IsEqualGUID(process->pVideoProcGuid, &DXVADDI_VideoProcBobDevice) ?
                                  DXVADDI_DEINTERLACETECH_BOBVERTICALSTRETCH : DXVADDI_DEINTERLACETECH_UNKNOWN,
         .ProcAmpControlCaps = yuv ? DXVADDI_PROCAMP_BRIGHTNESS | DXVADDI_PROCAMP_CONTRAST | DXVADDI_PROCAMP_HUE |
                                     DXVADDI_PROCAMP_SATURATION : DXVADDI_PROCAMP_NONE,
         .VideoProcessorOperations =
            DXVADDI_VIDEOPROCESS_YUV2RGB | DXVADDI_VIDEOPROCESS_STRETCHX | DXVADDI_VIDEOPROCESS_STRETCHY |
            DXVADDI_VIDEOPROCESS_ALPHABLEND | DXVADDI_VIDEOPROCESS_SUBRECTS | DXVADDI_VIDEOPROCESS_SUBSTREAMS |
            DXVADDI_VIDEOPROCESS_SUBSTREAMSEXTENDED | DXVADDI_VIDEOPROCESS_YUV2RGBEXTENDED |
            DXVADDI_VIDEOPROCESS_PLANARALPHA,
      };
      return give(arg, &caps, sizeof(caps));
   }
   case D3DDDICAPS_GETPROCAMPRANGE: {
      const DXVADDI_QUERYPROCAMPINPUT *amp = arg->pInfo;
      DXVADDI_VALUERANGE range = {number(0), number(10), number(1), number(0.01)};
      if (amp && amp->ProcAmpCap == DXVADDI_PROCAMP_BRIGHTNESS)
         range = (DXVADDI_VALUERANGE){number(-100), number(100), number(0), number(0.1)};
      else if (amp && amp->ProcAmpCap == DXVADDI_PROCAMP_HUE)
         range = (DXVADDI_VALUERANGE){number(-180), number(180), number(0), number(0.1)};
      return give(arg, &range, sizeof(range));
   }
   default:
      return false;
   }
}
