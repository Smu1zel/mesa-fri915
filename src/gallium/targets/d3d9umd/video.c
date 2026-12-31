/* SPDX-License-Identifier: MIT */
/* Video for Direct3D 9: surfaces with YUV samples, decoders, and video processors that scale,
 * deinterlace and convert to RGB in a shader.
 *
 * On Gen 3, the decoder takes what DXVA 2 calls ModeMPEG2_MoComp. The program reads the bitstream
 * and transforms the coefficients, the chip does the rest. The kernel driver knows the hardware
 * state, so a stream consists of macroblock commands and one IGFX_EXEC_VIDEO. Later chips read
 * the bits by themselves, see media.c for MPEG-2, h264.c for H.264, and vc1.c for VC-1.
 *
 * The adaptive deinterlacer compares two pictures. Where nothing moved, it puts both fields
 * together (weave). Elsewhere it calculates the missing rows from the ones next to them. */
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
#include "h264.h"
#include "media.h"
#include "memory.h"
#include "vc1.h"
#include "video.h"

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_shader_tokens.h"
#include "tgsi/tgsi_text.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_sampler.h"
#include "util/u_simple_shaders.h"
#include "util/u_upload_mgr.h"

#include "i915/i915_resource.h"
#include "i915/i915_screen.h"
#include "i915/i915_winsys.h"
#include "i915/wddm/driver.h"
#include "i915/wddm/settings.h"

/* The processor that looks at the picture before to deinterlace */
static const GUID adaptive_device = {0xbb120ffa, 0xd36b, 0x4a3c, {0x8f, 0xe7, 0x7b, 0xc5, 0xb7, 0x63, 0x44, 0x20}};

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
   struct umd_memory *memory;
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

/* Rows of different planes that a shader reads together push each other out of the texture cache
 * if they have the same place in a page. This is how far apart the planes are in that respect. */
static unsigned distance(const struct format *f, unsigned pitch, unsigned height)
{
   unsigned sum = 0;
   for (unsigned i = 1; i < f->nr_views; i++)
      for (unsigned k = 0; k < i; k++) {
         const unsigned gap = (plane_at(f, i, pitch, height).offset - plane_at(f, k, pitch, height).offset) % 4096;
         sum += MIN2(gap, 4096 - gap);
      }
   return sum;
}

struct umd_yuv *umd_yuv_create(struct umd_runtime *rt, struct pipe_screen *screen, D3DDDIFORMAT format, unsigned width,
                               unsigned height, bool overlay)
{
   const struct format *f = find_format(format);
   if (!f || !width || !height || width > 2048 || height > 2048) return NULL;
   struct umd_yuv *s = calloc(1, sizeof(*s));
   if (!s) return NULL;
   s->f = f;
   s->screen = screen;
   s->width = width;
   s->height = height;
   /* Whole macroblocks, and an even number of rows of them for pictures of two fields */
   s->rows = f->format == IMC3 ? align(height, 32) : align(height, 2);
   s->pitch = IgfxPitch(align(width, f->format == IMC3 ? 16 : 2) * f->bytes);
   if (f->format == YV12) s->pitch = align(s->pitch, 128);
   for (unsigned i = 1, first = s->pitch; f->sy && i < 8; i++) {
      const unsigned pitch = IgfxPitch(first + i * (f->format == YV12 ? 128 : 64));
      if (distance(f, pitch, height) > distance(f, s->pitch, height)) s->pitch = pitch;
   }
   unsigned bytes = s->pitch * s->rows;
   for (unsigned i = 0; f->sy && i < 3; i++) {
      const struct plane p = plane_at(f, i, s->pitch, s->height);
      bytes = MAX2(bytes, p.offset + p.pitch * (i ? s->rows / 2 : s->rows));
   }
   /* The display reads an overlay by itself, so the kernel driver has to know it as a surface. */
   const struct umd_surface desc = {
      .width = width, .height = height, .pitch = s->pitch, .bpp = f->bytes * 8, .format = format,
      .bytes = bytes, .overlay = true,
   };
   s->memory = umd_memory_create(screen, bytes, s->pitch, rt, overlay ? &desc : NULL);
   if (s->memory) return s;
   free(s);
   return NULL;
}

struct umd_memory *umd_yuv_memory(const struct umd_yuv *s) { return s->memory; }

struct umd_yuv_planes umd_yuv_planes(const struct umd_yuv *s)
{
   return (struct umd_yuv_planes){
      .offset = {0, plane_at(s->f, 2, s->pitch, s->height).offset, plane_at(s->f, 1, s->pitch, s->height).offset}, .pitch = s->pitch,
   };
}

void umd_yuv_describe(const struct umd_yuv *s, IGFX_OVERLAY *o)
{
   o->Format = s->f->format == YUY2 ? IGFX_OVERLAY_YUY2 : s->f->format == UYVY ? IGFX_OVERLAY_UYVY : IGFX_OVERLAY_PLANAR;
   o->Width = s->width;
   o->Height = s->height;
   o->Pitch = s->pitch;
   if (o->Format != IGFX_OVERLAY_PLANAR) return;
   const struct plane v = plane_at(s->f, 1, s->pitch, s->height), u = plane_at(s->f, 2, s->pitch, s->height);
   o->OffsetU = u.offset;
   o->OffsetV = v.offset;
   o->ColorPitch = v.pitch;
}

void umd_yuv_destroy(struct umd_yuv *s)
{
   if (!s) return;
   for (unsigned i = 0; i < 9; i++) pipe_resource_reference(&s->views[i / 3][i % 3], NULL);
   umd_memory_destroy(s->memory);
   free(s);
}

uint8_t *umd_yuv_map(struct umd_yuv *s, bool write, unsigned *pitch)
{
   *pitch = s->pitch;
   return umd_memory_map(s->memory, write);
}

void umd_yuv_unmap(struct umd_yuv *s) { umd_memory_unmap(s->memory); }
bool umd_yuv_busy(struct umd_yuv *s) { return umd_memory_busy(s->memory); }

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
   *v = umd_memory_texture(s->memory, &t, p.offset + (part == BOTTOM ? p.pitch : 0),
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
enum { SURFACES = 64, NONE = 0xffff };

struct umd_decoder {
   struct umd_runtime *rt;
   struct i915_winsys *ws;
   struct umd_media *media; /* Reads the slices by itself. Only the members up to "before" are in use then. */
   struct umd_h264 *h264;   /* Only the target and the surfaces are in use with one of these two. */
   struct umd_vc1 *vc1;
   bool macroblocks;        /* The older mode of VC-1 */
   struct umd_yuv *target, *references[2];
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
   const bool h264 = IsEqualGUID(id, &DXVADDI_ModeH264_VLD_NoFGT), macroblocks = IsEqualGUID(id, &DXVADDI_ModeVC1_IDCT),
              vc1 = macroblocks || IsEqualGUID(id, &DXVADDI_ModeVC1_VLD), slices = IsEqualGUID(id, &DXVADDI_ModeMPEG2_VLD);
   struct umd_decoder *d = calloc(1, sizeof(*d));
   if (!d) return NULL;
   d->rt = rt;
   d->last = d->before = NONE;
   d->macroblocks = macroblocks;
   if (h264) d->h264 = umd_h264_create(rt, screen);
   else if (vc1) d->vc1 = umd_vc1_create(rt, screen, macroblocks);
   else if (slices) d->media = umd_media_create(rt, screen);
   else d->ws = i915_screen(screen)->iws;
   if (!d->h264 && !d->vc1 && !d->media && !d->ws) {
      free(d);
      return NULL;
   }
   return d;
}

void umd_decoder_destroy(struct umd_decoder *d)
{
   drop_residual(d);
   umd_media_destroy(d->media);
   umd_h264_destroy(d->h264);
   umd_vc1_destroy(d->vc1);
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
   if (d->h264) umd_h264_begin(d->h264);
   if (d->vc1) umd_vc1_begin(d->vc1);
}

void umd_decoder_forget(struct umd_decoder *d, const struct umd_yuv *s)
{
   if (d->target == s) d->target = NULL;
   for (unsigned i = 0; i < SURFACES; i++)
      if (d->surfaces[i] == s) d->surfaces[i] = NULL;
   if (d->h264) umd_h264_forget(d->h264, s);
   if (d->vc1) umd_vc1_forget(d->vc1, s);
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
   const D3DKMT_HANDLE handle = umd_memory_handle(s->memory);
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
   for (unsigned i = 0; i < 2; i++) d->references[i] = reference(d, from[i]);
   if (d->media) return S_OK;
   d->nr_handles = 0;
   d->video = (IGFX_EXEC_VIDEO){
      .Width = width, .Height = height, .Pitch = d->target->pitch,
      .Flags = p->structure | type << IGFX_VIDEO_TYPE_SHIFT |
               (!field || (p->structure == IGFX_VIDEO_TOP) != (p->second != 0) ? IGFX_VIDEO_TOP_FIRST : 0) |
               (p->intra ? IGFX_VIDEO_INTRA8 : 0),
   };
   d->video.Target = planes(d, d->target);
   d->video.Forward = planes(d, d->references[0]);
   d->video.Backward = planes(d, d->references[1]);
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

/* The chip decodes the slices by itself. */
static HRESULT decode_slices(struct umd_decoder *d, const struct umd_decode_data *slices, const struct umd_decode_data *bits)
{
   const struct picture *p = &d->picture;
   struct umd_media_picture picture = {
      .width = p->width_minus1 + 1, .height = (p->height_minus1 + 1) << (p->structure != IGFX_VIDEO_FRAME),
      .structure = p->structure, .type = p->intra ? 1 : p->backward_prediction ? 3 : 2, .codes = p->codes,
      .elements = p->elements, .target = d->target, .forward = {d->references[0], d->references[0]},
      .backward = {d->references[1], d->references[1]},
   };
   if (picture.type == 2) {
      /* The second field finds the first one in the target itself, and dual prime reads both fields of one picture. */
      const unsigned other = p->structure == IGFX_VIDEO_TOP;
      if (p->second) picture.forward[other] = d->target;
      memcpy(picture.backward, picture.forward, sizeof(picture.backward));
   }
   return umd_media_decode(d->media, &picture, (const struct umd_media_slice *)slices->data,
                           slices->bytes / sizeof(struct umd_media_slice), bits->data, bits->bytes) ? S_OK : D3DERR_DRIVERINTERNALERROR;
}

/* The slices may arrive in several parts, and only the end of the picture tells that these are all. */
static HRESULT collect_h264(struct umd_decoder *d, const struct umd_decode_data *data, unsigned count)
{
   const struct umd_decode_data *control = NULL, *bits = NULL;
   for (unsigned i = 0; i < count; i++) {
      const struct umd_decode_data *b = &data[i];
      if (b->type == D3DDDIFMT_PICTUREPARAMSDATA) {
         if (b->bytes < sizeof(struct umd_h264_picture)) return E_INVALIDARG;
         umd_h264_picture(d->h264, (const struct umd_h264_picture *)b->data);
      } else if (b->type == D3DDDIFMT_INVERSEQUANTIZATIONDATA) {
         if (b->bytes < sizeof(struct umd_h264_matrices)) return E_INVALIDARG;
         umd_h264_matrices(d->h264, (const struct umd_h264_matrices *)b->data);
      } else if (b->type == D3DDDIFMT_SLICECONTROLDATA) control = b;
      else if (b->type == D3DDDIFMT_BITSTREAMDATA) bits = b;
   }
   if (!control && !bits) return S_OK;
   if (!control || !bits) return E_INVALIDARG;
   return umd_h264_slices(d->h264, (const struct umd_h264_slice *)control->data, control->bytes / sizeof(struct umd_h264_slice),
                          bits->data, bits->bytes) ? S_OK : E_INVALIDARG;
}

/* The same for VC-1 */
static HRESULT collect_vc1(struct umd_decoder *d, const struct umd_decode_data *data, unsigned count)
{
   const struct umd_decode_data *control = NULL, *bits = NULL;
   for (unsigned i = 0; i < count; i++) {
      const struct umd_decode_data *b = &data[i];
      if (b->type == D3DDDIFMT_PICTUREPARAMSDATA) {
         if (b->bytes < sizeof(struct umd_vc1_picture)) return E_INVALIDARG;
         umd_vc1_picture(d->vc1, (const struct umd_vc1_picture *)b->data);
      } else if (b->type == D3DDDIFMT_SLICECONTROLDATA) control = b;
      else if (b->type == D3DDDIFMT_BITSTREAMDATA) bits = b;
   }
   if (!control && !bits) return S_OK;
   if (!control || !bits) return E_INVALIDARG;
   return umd_vc1_slices(d->vc1, (const struct umd_vc1_slice *)control->data, control->bytes / sizeof(struct umd_vc1_slice),
                         bits->data, bits->bytes) ? S_OK : E_INVALIDARG;
}

static HRESULT collect_macroblocks(struct umd_decoder *d, const struct umd_decode_data *data, unsigned count)
{
   struct umd_vc1_macroblocks m = {0};
   for (unsigned i = 0; i < count; i++) {
      const struct umd_decode_data *b = &data[i];
      if (b->type == D3DDDIFMT_PICTUREPARAMSDATA) {
         if (b->bytes < sizeof(struct umd_vc1_picture)) return E_INVALIDARG;
         umd_vc1_picture(d->vc1, (const struct umd_vc1_picture *)b->data);
      } else if (b->type == D3DDDIFMT_MACROBLOCKDATA) {
         m.macroblocks = b->data;
         m.macroblock_bytes = b->bytes;
         m.count = b->macroblocks;
      } else if (b->type == D3DDDIFMT_RESIDUALDIFFERENCEDATA) {
         m.coefficients = b->data;
         m.coefficient_bytes = b->bytes;
      } else if (b->type == D3DDDIFMT_DEBLOCKINGDATA) {
         m.edges = b->data;
         m.edge_bytes = b->bytes;
      }
   }
   return !m.macroblocks && !m.edges ? S_OK : umd_vc1_macroblocks(d->vc1, &m) ? S_OK : E_INVALIDARG;
}

HRESULT umd_decoder_end(struct umd_decoder *d)
{
   bool done;
   if (!d->h264 && !d->vc1) return S_OK;
   if (!d->target || d->target->f->format != NV12) return E_INVALIDARG;
   if (d->h264) {
      done = umd_h264_end(d->h264, d->target, d->surfaces, SURFACES);
      umd_h264_begin(d->h264);
   } else {
      done = umd_vc1_end(d->vc1, d->target, d->surfaces, SURFACES);
      umd_vc1_begin(d->vc1);
   }
   return done ? S_OK : D3DERR_DRIVERINTERNALERROR;
}

HRESULT umd_decoder_extension(struct umd_decoder *d, unsigned function, void *out, unsigned bytes)
{
   enum { REPORT_STATUS = 7 }; /* DXVA_STATUS_REPORTING_FUNCTION in dxva.h */
   if ((!d->h264 && !d->vc1) || d->macroblocks || function != REPORT_STATUS || !out) return E_INVALIDARG;
   if (d->h264) umd_h264_report(d->h264, out, bytes / sizeof(struct umd_h264_status));
   else umd_vc1_report(d->vc1, out, bytes / sizeof(struct umd_vc1_status));
   return S_OK;
}

HRESULT umd_decoder_execute(struct umd_decoder *d, const struct umd_decode_data *data, unsigned count)
{
   if (d->h264) return collect_h264(d, data, count);
   if (d->macroblocks) return collect_macroblocks(d, data, count);
   if (d->vc1) return collect_vc1(d, data, count);
   const struct umd_decode_data *control = NULL, *bits = NULL;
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
         if (d->ws) hr = upload(d, b->data, b->bytes);
         break;
      case D3DDDIFMT_INVERSEQUANTIZATIONDATA: {
         struct matrices matrices;
         if (!d->media) break;
         if (b->bytes < sizeof(matrices)) return E_INVALIDARG;
         memcpy(&matrices, b->data, sizeof(matrices));
         umd_media_matrices(d->media, matrices.new[0] ? matrices.values[0] : NULL, matrices.new[1] ? matrices.values[1] : NULL);
         break;
      }
      case D3DDDIFMT_SLICECONTROLDATA:
         control = b;
         break;
      case D3DDDIFMT_BITSTREAMDATA:
         bits = b;
         break;
      default:
         break;
      }
   }
   if (FAILED(hr) || !control) return hr;
   if (!d->known || !d->media != !bits) return E_INVALIDARG;
   if (d->media) return decode_slices(d, control, bits);
   if (!d->residual && FAILED(hr = upload(d, "", 0))) return hr; /* Only motion */
   return decode(d, control->data, control->bytes, control->macroblocks);
}
/* ---- Drawing ------------------------------------------------------------ */

/* How the first shader instructions put Y, U, V and alpha into the first register */
enum source { PLANAR, SEMI_PLANAR, PACKED_YUYV, PACKED_UYVY, WHOLE, PALETTE, SOURCES };

struct umd_blender {
   struct pipe_screen *screen;
   struct pipe_context *pipe;
   void *vs, *fs[SOURCES], *field_fs[SOURCES], *elements, *raster, *depth, *opaque, *blend, *nearest, *linear;
   struct umd_yuv *frame; /* The last one of the adaptive deinterlacer */
   void *pack_fs;
   struct pipe_resource *sheet; /* A picture on its way to YUY2, as Y, U, V in red, green and blue */
};

enum { COORDS = 5, VIEWS = 12, CONSTANTS = 5 };
struct vertex { float position[4], coords[COORDS][4]; };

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

static void *compile(struct pipe_context *pipe, const char *text)
{
   struct tgsi_token tokens[2000];
   if (!tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens))) {
      umd_log("Video shader: %s", text);
      return NULL;
   }
   struct pipe_shader_state state;
   pipe_shader_state_from_tgsi(&state, tokens);
   return pipe->create_fs_state(pipe, &state);
}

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
   snprintf(text, sizeof(text), "%s%s%s", head, fetch[source], tail);
   return compile(pipe, text);
}

/* A pixel of the target is a pair of YUY2: Y, U, Y, V from the lowest byte up. Its color sample
 * belongs to the left one, as in MPEG-2. */
static void *pack_shader(struct pipe_context *pipe)
{
   return compile(pipe,
      "FRAG\n"
      "DCL IN[0], GENERIC[0], LINEAR\n"
      "DCL IN[1], GENERIC[1], LINEAR\n"
      "DCL OUT[0], COLOR\n"
      "DCL SAMP[0]\n"
      "DCL TEMP[0..2]\n"
      "TEX TEMP[0], IN[0], SAMP[0], 2D\n"
      "TEX TEMP[1], IN[1], SAMP[0], 2D\n"
      "MOV TEMP[2].x, TEMP[1].xxxx\n"
      "MOV TEMP[2].y, TEMP[0].yyyy\n"
      "MOV TEMP[2].z, TEMP[0].xxxx\n"
      "MOV TEMP[2].w, TEMP[0].zzzz\n"
      "MOV OUT[0], TEMP[2]\n"
      "END\n");
}

/* Calculates the rows between those of a field. Where neither field has changed since the
 * picture before, the other field has them. Elsewhere they are the mean of the rows above and
 * below. The textures are this field and the other one of this picture, then of the one before. */
static void *field_shader(struct pipe_context *pipe, enum source source)
{
   const unsigned nr = source == PLANAR ? 3 : source == WHOLE ? 1 : 2;
   const char *const y = source == PACKED_UYVY ? "wwww" : "xxxx";
   static const char *const uv[] = {
      [SEMI_PLANAR] = "xwww", [PACKED_YUYV] = "ywww", [PACKED_UYVY] = "zxxx", [WHOLE] = "yzzz",
   };
   static const struct { unsigned to, place, field; } luma[] = {{0, 0, 0}, {1, 1, 0}, {2, 0, 2}, {3, 1, 2}, {4, 2, 1}, {5, 2, 3}},
                                                      chroma[] = {{6, 3, 0}, {8, 4, 1}, {10, 4, 3}, {12, 3, 2}};
   char text[4000];
   unsigned n = 0;
#define ADD(...) n += snprintf(text + n, sizeof(text) - n, __VA_ARGS__)
   ADD("FRAG\n");
   for (unsigned i = 0; i < COORDS; i++) ADD("DCL IN[%u], GENERIC[%u], LINEAR\n", i, i);
   ADD("DCL OUT[0], COLOR\nDCL SAMP[0..%u]\nDCL CONST[0][0]\nDCL TEMP[0..15]\nIMM[0] FLT32 {1.0, 0.5, 0.0, 0.0}\n", 4 * nr - 1);
   for (unsigned i = 0; i < ARRAY_SIZE(luma); i++)
      ADD("TEX TEMP[%u], IN[%u], SAMP[%u], 2D\n", luma[i].to, luma[i].place, luma[i].field * nr);
   for (unsigned i = 0; i < ARRAY_SIZE(chroma); i++)
      for (unsigned plane = 0; plane < (source == PLANAR ? 2 : 1); plane++)
         ADD("TEX TEMP[%u], IN[%u], SAMP[%u], 2D\n", chroma[i].to + plane, chroma[i].place,
             chroma[i].field * nr + (source == WHOLE ? 0 : 1 + plane));
   for (unsigned i = 0; i < ARRAY_SIZE(chroma); i++) {
      if (source == PLANAR) ADD("MOV TEMP[%u].y, TEMP[%u].xxxx\n", chroma[i].to, chroma[i].to + 1);
      else ADD("MOV TEMP[%u].xy, TEMP[%u].%s\n", chroma[i].to, chroma[i].to, uv[source]);
   }
   /* The largest change */
   ADD("ADD TEMP[14].x, TEMP[0].%s, -TEMP[2].%s\n", y, y);
   ADD("ADD TEMP[14].y, TEMP[1].%s, -TEMP[3].%s\n", y, y);
   ADD("ADD TEMP[14].zw, TEMP[8].xxxy, -TEMP[10].xxxy\n");
   ADD("ADD TEMP[15].x, TEMP[4].%s, -TEMP[5].%s\n", y, y);
   ADD("ADD TEMP[15].zw, TEMP[6].xxxy, -TEMP[12].xxxy\n"
       "MOV TEMP[15].y, IMM[0].zzzz\n"
       "MAX TEMP[14], TEMP[14], -TEMP[14]\n"
       "MAX TEMP[15], TEMP[15], -TEMP[15]\n"
       "MAX TEMP[14], TEMP[14], TEMP[15]\n"
       "MAX TEMP[14].xy, TEMP[14].xyyy, TEMP[14].zwww\n"
       "MAX TEMP[14].x, TEMP[14].xxxx, TEMP[14].yyyy\n"
       "MAD_SAT TEMP[14].w, TEMP[14].xxxx, CONST[0][0].xxxx, CONST[0][0].yyyy\n");
   ADD("ADD TEMP[0].x, TEMP[0].%s, TEMP[1].%s\n", y, y);
   ADD("MUL TEMP[0].x, TEMP[0].xxxx, IMM[0].yyyy\n"
       "MOV TEMP[0].yz, TEMP[6].xxyy\n");
   ADD("MOV TEMP[1].x, TEMP[4].%s\n", y);
   ADD("MOV TEMP[1].yz, TEMP[8].xxyy\n");
   ADD("MOV TEMP[2].x, TEMP[5].%s\n", y);
   ADD("MOV TEMP[2].yz, TEMP[10].xxyy\n"
       "LRP TEMP[1].xyz, CONST[0][0].zzzz, TEMP[1], TEMP[2]\n"
       "LRP TEMP[0].xyz, TEMP[14].wwww, TEMP[0], TEMP[1]\n"
       "MOV TEMP[0].w, IMM[0].xxxx\n"
       "MOV OUT[0], TEMP[0]\n"
       "END\n");
#undef ADD
   return compile(pipe, text);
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
   enum tgsi_semantic names[1 + COORDS] = {TGSI_SEMANTIC_POSITION};
   unsigned indices[1 + COORDS] = {0};
   struct pipe_vertex_element e[1 + COORDS] = {{0}};
   for (unsigned i = 0; i < ARRAY_SIZE(e); i++) {
      if (i) names[i] = TGSI_SEMANTIC_GENERIC, indices[i] = i - 1;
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
   b->vs = util_make_vertex_passthrough_shader(pipe, ARRAY_SIZE(e), names, indices, false);
   b->elements = pipe->create_vertex_elements_state(pipe, ARRAY_SIZE(e), e);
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
   for (unsigned i = 0; i < SOURCES; i++) {
      if (b->fs[i]) pipe->delete_fs_state(pipe, b->fs[i]);
      if (b->field_fs[i]) pipe->delete_fs_state(pipe, b->field_fs[i]);
   }
   if (b->pack_fs) pipe->delete_fs_state(pipe, b->pack_fs);
   pipe_resource_reference(&b->sheet, NULL);
   umd_yuv_destroy(b->frame);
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

/* What a matrix weighs red and blue with. Unknown colors are those of television, which differ
 * between standard and high definition. */
static unsigned known_matrix(unsigned matrix, unsigned height)
{
   if (matrix && matrix <= DXVADDI_VideoTransferMatrix_SMPTE240M) return matrix;
   return height > 576 ? DXVADDI_VideoTransferMatrix_BT709 : DXVADDI_VideoTransferMatrix_BT601;
}

static float weight_red(unsigned matrix)
{
   return matrix == DXVADDI_VideoTransferMatrix_BT709 ? 0.2126f :
          matrix == DXVADDI_VideoTransferMatrix_BT601 ? 0.299f : 0.212f;
}

static float weight_blue(unsigned matrix)
{
   return matrix == DXVADDI_VideoTransferMatrix_BT709 ? 0.0722f :
          matrix == DXVADDI_VideoTransferMatrix_BT601 ? 0.114f : 0.087f;
}

/* What a program asks for, or NULL, followed by what the user has chosen */
static struct fri915_video_colors chosen_colors(const DXVADDI_PROCAMPVALUES *program)
{
   struct fri915_video_colors c = fri915_video_colors();
   if (!program) return c;
   c.brightness += fixed(program->Brightness) * c.contrast;
   c.contrast *= fixed(program->Contrast);
   c.saturation *= fixed(program->Saturation);
   c.hue += fixed(program->Hue);
   return c;
}

/* From samples between 0 and 1 to RGB. Without colors, they stay as they are. */
static void color_matrix(float out[3][4], DXVADDI_EXTENDEDFORMAT from, DXVADDI_EXTENDEDFORMAT to,
                         unsigned height, bool rgb, const struct fri915_video_colors *colors)
{
   static const struct fri915_video_colors neutral = {.contrast = 1, .saturation = 1};
   const struct fri915_video_colors *amp = colors ? colors : &neutral;
   memset(out, 0, 12 * sizeof(float));
   if (rgb) {
      for (unsigned i = 0; i < 3; i++) out[i][i] = 1;
      return;
   }
   const unsigned matrix = known_matrix(from.VideoTransferMatrix, height);
   const float kr = weight_red(matrix), kb = weight_blue(matrix);
   const float kg = 1 - kr - kb;
   const struct levels in = levels(from.NominalRange, false), end = levels(to.NominalRange, true);
   const float scale = (end.high - end.low) / (in.high - in.low);
   /* The color samples of 16 to 235 reach from 16 to 240. */
   const float chroma = (end.high - end.low) / (in.low ? (in.high - in.low) * 224 / 219 : 255);
   const float brightness = amp->brightness, contrast = amp->contrast, hue = amp->hue * (float)M_PI / 180;
   const float c = cosf(hue) * contrast * amp->saturation, s = sinf(hue) * contrast * amp->saturation;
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

/* Goes on from full range RGB to YUV with the matrix and the range of the target */
static void to_yuv(float m[3][4], DXVADDI_EXTENDEDFORMAT to)
{
   const float kr = weight_red(to.VideoTransferMatrix), kb = weight_blue(to.VideoTransferMatrix), kg = 1 - kr - kb;
   const struct levels end = levels(to.NominalRange, false);
   const float luma = (end.high - end.low) / 255, chroma = end.low ? luma * 224 / 219 : 1;
   const float u = chroma / 2 / (1 - kb), v = chroma / 2 / (1 - kr);
   const float t[3][4] = {
      {luma * kr, luma * kg, luma * kb, end.low / 255},
      {-u * kr, -u * kg, u * (1 - kb), 128 / 255.0f},
      {v * (1 - kr), -v * kg, -v * kb, 128 / 255.0f},
   };
   for (unsigned k = 0; k < 4; k++) {
      const float rgb[3] = {m[0][k], m[1][k], m[2][k]};
      for (unsigned i = 0; i < 3; i++)
         m[i][k] = t[i][0] * rgb[0] + t[i][1] * rgb[1] + t[i][2] * rgb[2] + (k == 3 ? t[i][3] : 0);
   }
}

struct draw {
   struct umd_picture source;
   unsigned part;    /* FRAME, TOP or BOTTOM */
   RECT from, to;
   unsigned turn;    /* Quarter turns counterclockwise. "to" and the clip rectangle have not been turned. */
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

/* A rectangle with everything that its shader needs */
struct job {
   struct umd_picture target;
   struct vertex v[4];
   void *fs, *blend, *samplers[2]; /* For views of luma and of chroma */
   float constants[CONSTANTS][4];
   struct pipe_resource *views[VIEWS];
   unsigned nr, group;    /* Every group of views begins with a luma one. */
   unsigned level, layer; /* Of the first view. The others only have one. */
};

static void run(struct umd_blender *b, const struct job *j)
{
   struct pipe_context *pipe = b->pipe;
   const unsigned tw = u_minify(j->target.rgb->width0, j->target.level);
   const unsigned th = u_minify(j->target.rgb->height0, j->target.level);
   struct pipe_framebuffer_state fb = {.width = tw, .height = th, .nr_cbufs = 1};
   fb.cbufs[0].texture = j->target.rgb;
   fb.cbufs[0].format = j->target.rgb->format;
   fb.cbufs[0].level = j->target.level;
   fb.cbufs[0].first_layer = fb.cbufs[0].last_layer = j->target.layer;
   pipe->set_framebuffer_state(pipe, &fb);
   const struct pipe_viewport_state view = {
      .scale = {tw / 2.0f, th / 2.0f, 0.5f}, .translate = {tw / 2.0f, th / 2.0f, 0.5f},
      .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X, .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z, .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W,
   };
   pipe->set_viewport_states(pipe, 0, 1, &view);
   pipe->bind_blend_state(pipe, j->blend);
   pipe->bind_depth_stencil_alpha_state(pipe, b->depth);
   pipe->bind_rasterizer_state(pipe, b->raster);
   pipe->bind_vertex_elements_state(pipe, b->elements);
   pipe->bind_vs_state(pipe, b->vs);
   pipe->bind_fs_state(pipe, j->fs);
   const struct pipe_constant_buffer cb = {.buffer_size = sizeof(j->constants), .user_buffer = j->constants};
   pipe->set_constant_buffer(pipe, MESA_SHADER_FRAGMENT, 0, &cb);

   struct pipe_sampler_view *sv[VIEWS] = {NULL};
   void *samplers[VIEWS];
   for (unsigned i = 0; i < j->nr; i++) {
      struct pipe_sampler_view t;
      u_sampler_view_default_template(&t, j->views[i], j->views[i]->format);
      if (!i) {
         t.u.tex.first_level = t.u.tex.last_level = j->level;
         t.u.tex.first_layer = t.u.tex.last_layer = j->layer;
      }
      sv[i] = pipe->create_sampler_view(pipe, j->views[i], &t);
      samplers[i] = j->samplers[i % j->group > 0];
   }
   pipe->bind_sampler_states(pipe, MESA_SHADER_FRAGMENT, 0, j->nr, samplers);
   pipe->set_sampler_views(pipe, MESA_SHADER_FRAGMENT, 0, j->nr, 0, sv);

   struct pipe_vertex_buffer vb = {.is_user_buffer = true, .buffer.user = j->v};
   struct pipe_resource *corners = NULL;
   if (!pipe->screen->caps.user_vertex_buffers) {
      vb.is_user_buffer = false;
      u_upload_data(pipe->stream_uploader, 0, sizeof(j->v), 16, j->v, &vb.buffer_offset, &vb.buffer.resource, &corners);
   }
   pipe->set_vertex_buffers(pipe, 1, &vb);
   const struct pipe_draw_info info = {
      .mode = MESA_PRIM_TRIANGLE_STRIP, .instance_count = 1, .index_bounds_valid = true, .max_index = 3,
   };
   const struct pipe_draw_start_count_bias all = {.count = 4};
   pipe->draw_vbo(pipe, &info, 0, NULL, &all, 1);

   pipe->set_vertex_buffers(pipe, 0, NULL);
   pipe_resource_reference(&corners, NULL);
   pipe->set_sampler_views(pipe, MESA_SHADER_FRAGMENT, 0, 0, j->nr, NULL);
   for (unsigned i = 0; i < j->nr; i++) pipe_sampler_view_reference(&sv[i], NULL);
}

static enum source source_of(const struct umd_yuv *s)
{
   const D3DDDIFORMAT f = s->f->format;
   return f == NV12 ? SEMI_PLANAR : f == YUY2 ? PACKED_YUYV : f == UYVY ? PACKED_UYVY : f == AYUV ? WHOLE :
          f == AI44 ? PALETTE : PLANAR;
}

/* From a row of the frame, or of its color samples, to one of the field */
static float in_field(unsigned part, float y) { return part == FRAME ? y : y / 2 + (part == TOP ? 0.25f : -0.25f); }

static void *plain_shader(struct umd_blender *b, enum source source)
{
   if (!b->fs[source]) b->fs[source] = shader(b->pipe, source);
   return b->fs[source];
}

/* Larger pictures take longer than a field is on the screen, which would drop frames. On Gen 4, a
 * field of 1920x1080 took 16 to 20 ms on a Q45, and only 16.7 ms are available at 60 Hz. On Gen 3,
 * a field of the result also needs twice the pitch of the picture, which is too much for wide
 * ones. Programs use the simple processor for these instead. */
static bool can_weave(unsigned width, unsigned height) { return width <= 768 && height <= 576; }

/* A frame for the time of one field of a picture, as Y, U, V. It has the rows of this field and
 * calculates the others. Then it can be scaled like any other picture. */
static struct umd_yuv *weave(struct umd_blender *b, struct umd_yuv *now, struct umd_yuv *before, unsigned part,
                             const RECT *from, bool second)
{
   const enum source source = source_of(now);
   const unsigned other = part == TOP ? BOTTOM : TOP, nr = now->f->nr_views, sx = now->f->sx, sy = now->f->sy;
   if (!can_weave(now->width, now->height)) return NULL;
   if (!b->field_fs[source] && !(b->field_fs[source] = field_shader(b->pipe, source))) return NULL;
   if (!b->frame || b->frame->width != now->width || b->frame->height != now->height) {
      umd_yuv_destroy(b->frame);
      if (!(b->frame = umd_yuv_create(NULL, b->screen, AYUV, now->width, now->height, false))) return NULL;
   }

   /* Changes up to 4 of 255 are noise, and from 20 on the rows are all interpolated. Before
    * its second field is on the screen, a picture is between two others of that field.
    * Color has rows between those of its samples, brightness only if both share a texture. */
   struct job j[2] = {
      {.fs = b->field_fs[source], .nr = 4 * nr, .constants = {{255 / 16.0f, -4 / 16.0f, second ? 1 : 0.5f}}},
      {.fs = plain_shader(b, source), .nr = nr, .constants = {{1}, {0, 1}, {0, 0, 1}, {0, 1}}},
   };
   if (!j[1].fs) return NULL;
   for (unsigned n = 0; n < 2; n++) {
      j[n].group = nr;
      j[n].blend = b->opaque;
      j[n].samplers[0] = nr > 1 ? b->nearest : b->linear;
      j[n].samplers[1] = b->linear;
      if (!(j[n].target.rgb = view_of(b->frame, n ? part : other, 0))) return NULL;
      for (unsigned i = 0; i < j[n].nr; i++)
         if (!(j[n].views[i] = view_of(i / nr < 2 ? now : before, i / nr & 1 ? other : part, i % nr))) return NULL;
   }
   const struct pipe_resource *luma[2] = {j[0].views[0], j[0].views[nr]};
   const struct pipe_resource *chroma[2] = {nr > 1 ? j[0].views[1] : luma[0], nr > 1 ? j[0].views[nr + 1] : luma[1]};

   for (unsigned n = 0; n < 2; n++) {
      const float width = now->width, height = j[n].target.rgb->height0;
      /* The filter of the last step reads one more pixel on every side. */
      const float edges[2][2] = {{MAX2(from->left - 2, 0), MIN2(from->right + 2, width)},
                                 {MAX2(from->top / 2 - 2, 0), MIN2(from->bottom / 2 + 2, height)}};
      for (unsigned i = 0; i < 4; i++) {
         const float x = edges[0][i & 1], y = edges[1][i >> 1], row = 2 * y + ((n ? part : other) == BOTTOM) - 0.5f;
         const float u = x / width, c = (sx ? x / 2 + 0.25f : x) / chroma[0]->width0, cy = sy ? row / 2 : row;
         const float middle = in_field(part, row), color = in_field(part, cy) / chroma[0]->height0;
         struct vertex *v = &j[n].v[i];
         *v = (struct vertex){{2 * x / width - 1, 2 * y / height - 1, 0.5f, 1}};
         const float places[2][COORDS][2] = {
            {{u, (middle - 0.5f) / luma[0]->height0}, {u, (middle + 0.5f) / luma[0]->height0}, {u, y / luma[1]->height0},
             {c, color}, {c, in_field(other, cy) / chroma[1]->height0}},
            {{u, middle / luma[0]->height0}, {c, color}},
         };
         for (unsigned k = 0; k < COORDS; k++) {
            memcpy(v->coords[k], places[n][k], sizeof(places[n][k]));
            v->coords[k][3] = 1;
         }
      }
      run(b, &j[n]);
   }
   return b->frame;
}
/* Everything that the rectangle inside of clip shows */
static HRESULT draw(struct umd_blender *b, const struct umd_picture *target, const RECT *clip, const struct draw *q)
{
   struct pipe_resource *palette = NULL;
   struct umd_yuv *yuv = q->source.yuv;
   const float sw = q->from.right - q->from.left, sh = q->from.bottom - q->from.top;
   const float dw = q->to.right - q->to.left, dh = q->to.bottom - q->to.top;
   const float x0 = MAX2(q->to.left, clip->left), x1 = MIN2(q->to.right, clip->right);
   const float y0 = MAX2(q->to.top, clip->top), y1 = MIN2(q->to.bottom, clip->bottom);
   if (x0 >= x1 || y0 >= y1 || sw <= 0 || sh <= 0) return S_OK;

   struct job j = {.target = *target, .blend = q->blend ? b->blend : b->opaque, .nr = 1, .group = 1};
   const enum source source = yuv ? source_of(yuv) : WHOLE;
   const unsigned sx = yuv ? yuv->f->sx : 0, sy = yuv ? yuv->f->sy : 0;
   j.samplers[0] = j.samplers[1] = q->linear && source != PALETTE ? b->linear : b->nearest;
   if (!yuv) {
      j.views[0] = q->source.rgb;
      j.level = q->source.level;
      j.layer = q->source.layer;
   } else {
      j.nr = yuv->f->nr_views;
      for (unsigned i = 0; i < j.nr; i++)
         if (!(j.views[i] = view_of(yuv, q->part, i))) return E_OUTOFMEMORY;
      if (source == PALETTE) {
         if (!q->palette || !(palette = new_palette(b, q->palette))) return E_INVALIDARG;
         j.views[j.nr++] = palette;
      }
   }
   if (!(j.fs = plain_shader(b, source))) {
      pipe_resource_reference(&palette, NULL);
      return E_FAIL;
   }
   const struct pipe_resource *luma = j.views[0], *chroma = yuv && yuv->f->nr_views > 1 ? j.views[1] : luma;

   const unsigned tw = u_minify(target->rgb->width0, target->level), th = u_minify(target->rgb->height0, target->level);
   const float edges[2][2] = {{x0, x1}, {y0, y1}};
   for (unsigned i = 0; i < 4; i++) {
      const float x = edges[0][i & 1], y = edges[1][i >> 1];
      const float places[4][2] = {{x, y}, {y, th - x}, {tw - x, th - y}, {tw - y, x}}, *at = places[q->turn];
      const float px = q->from.left + (x - q->to.left) * sw / dw, py = q->from.top + (y - q->to.top) * sh / dh;
      /* MPEG-2 puts the color samples of a row on the first of two pixels. */
      const float cx = sx ? px / 2 + (q->centered ? 0 : 0.25f) : px, cy = in_field(q->part, sy ? py / 2 : py);
      j.v[i] = (struct vertex){
         {2 * at[0] / tw - 1, 2 * at[1] / th - 1, 0.5f, 1},
         {{px / u_minify(luma->width0, j.level), in_field(q->part, py) / u_minify(luma->height0, j.level), 0, 1},
          {cx / u_minify(chroma->width0, j.level), cy / u_minify(chroma->height0, j.level), 0, 1}},
      };
   }

   memcpy(j.constants, q->matrix, sizeof(q->matrix));
   memcpy(j.constants[3], q->alpha, sizeof(q->alpha));
   memcpy(j.constants[4], (const float[]){255 / 16.0f, 0.5f / 16, 1 / 15.0f}, 3 * sizeof(float));
   run(b, &j);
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
   const struct fri915_video_colors colors = chosen_colors(NULL);
   color_matrix(q.matrix, any, any, source->yuv ? source->yuv->height : 0, !source->yuv, &colors);
   const HRESULT hr = draw(b, target, &clip, &q);
   b->pipe->flush(b->pipe, NULL, 0);
   return hr;
}

HRESULT umd_blender_turn(struct umd_blender *b, const struct umd_picture *target, const struct umd_picture *source, unsigned turn)
{
   struct draw q = {.source = *source, .turn = turn, .matrix = {{1}, {0, 1}, {0, 0, 1}}, .alpha = {0, 1}};
   const unsigned width = u_minify(target->rgb->width0, target->level), height = u_minify(target->rgb->height0, target->level);
   q.from = (RECT){0, 0, u_minify(source->rgb->width0, source->level), u_minify(source->rgb->height0, source->level)};
   q.to = turn & 1 ? (RECT){0, 0, height, width} : (RECT){0, 0, width, height};
   const HRESULT hr = draw(b, target, &q.to, &q);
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

/* Fills the pairs of pixels of a YUY2 surface inside of a rectangle from the sheet. */
static HRESULT pack(struct umd_blender *b, struct umd_yuv *target, const RECT *r)
{
   struct job j = {.blend = b->opaque, .samplers = {b->nearest, b->nearest}, .views = {b->sheet}, .nr = 1, .group = 1};
   if (!b->pack_fs && !(b->pack_fs = pack_shader(b->pipe))) return E_FAIL;
   j.fs = b->pack_fs;
   if (!(j.target.rgb = view_of(target, FRAME, 1))) return E_OUTOFMEMORY;
   const float w = b->sheet->width0, h = b->sheet->height0;
   const float edges[2][2] = {{r->left, r->right}, {r->top, r->bottom}};
   for (unsigned i = 0; i < 4; i++) {
      const float x = edges[0][i & 1], y = edges[1][i >> 1];
      /* The middle of a pair is the edge between its two pixels. */
      j.v[i] = (struct vertex){{x / j.target.rgb->width0 - 1, 2 * y / j.target.rgb->height0 - 1, 0.5f, 1},
                               {{(x - 0.5f) / w, y / h, 0, 1}, {(x + 0.5f) / w, y / h, 0, 1}}};
   }
   run(b, &j);
   return S_OK;
}

static bool make_sheet(struct umd_blender *b, unsigned width, unsigned height)
{
   if (b->sheet && b->sheet->width0 == width && b->sheet->height0 == height) return true;
   const struct pipe_resource t = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width0 = width, .height0 = height,
      .depth0 = 1, .array_size = 1, .usage = PIPE_USAGE_DEFAULT, .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET,
   };
   pipe_resource_reference(&b->sheet, NULL);
   b->sheet = b->screen->resource_create(b->screen, &t);
   return b->sheet != NULL;
}

HRESULT umd_blender_run(struct umd_blender *b, const GUID *device, const struct umd_picture *output,
                        const D3DDDIARG_VIDEOPROCESSBLT *arg, const struct umd_picture *samples)
{
   /* What goes to a YUY2 surface is put together in full first, because its pixels share colors. */
   struct umd_yuv *yuy2 = output->yuv;
   struct umd_picture inner = *output;
   const struct umd_picture *target = &inner;
   if (yuy2) {
      if (yuy2->f->format != YUY2) return E_INVALIDARG;
      if (!make_sheet(b, align(yuy2->width, 2), yuy2->height)) return E_OUTOFMEMORY;
      inner = (struct umd_picture){.rgb = b->sheet};
   }
   const bool adaptive = IsEqualGUID(device, &adaptive_device);
   const bool bob = adaptive || IsEqualGUID(device, &DXVADDI_VideoProcBobDevice);
   const float whole = fixed(arg->Alpha);
   HRESULT hr = S_OK;
   RECT clip = arg->TargetRect;
   clip_to(&clip, target);
   if (yuy2) {
      clip.left &= ~1;
      clip.right = align(clip.right, 2);
   }
   if (clip.left >= clip.right || clip.top >= clip.bottom) return S_OK;

   /* The adaptive processor also gets the picture before, but only shows the one of this time. */
   int shown = -1, before = -1;
   for (unsigned i = 0; adaptive && i < arg->NumSrcSurfaces; i++) {
      const DXVADDI_VIDEOSAMPLE *s = &arg->pSrcSurfaces[i];
      if (s->SampleFormat.SampleFormat == DXVADDI_SampleSubStream || (shown >= 0 && s->Start > arg->TargetFrame)) continue;
      before = shown;
      shown = i;
   }

   /* Without a matrix for the YUY2 surface, its colors stay those of the picture. */
   DXVADDI_EXTENDEDFORMAT dest = arg->DestFormat, end = dest;
   if (yuy2) {
      const int i = MAX2(shown, 0);
      const bool picture = arg->NumSrcSurfaces && samples[i].yuv;
      dest.VideoTransferMatrix =
         known_matrix(dest.VideoTransferMatrix || !picture ? dest.VideoTransferMatrix :
                      arg->pSrcSurfaces[i].SampleFormat.VideoTransferMatrix, picture ? samples[i].yuv->height : yuy2->height);
      end = (DXVADDI_EXTENDEDFORMAT){.NominalRange = DXVADDI_NominalRange_0_255};
   }

   /* The background, unless the first picture hides it */
   const DXVADDI_VIDEOSAMPLE *first = arg->NumSrcSurfaces ? &arg->pSrcSurfaces[MAX2(shown, 0)] : NULL;
   if (!first || first->DstRect.left > clip.left || first->DstRect.top > clip.top || first->DstRect.right < clip.right ||
       first->DstRect.bottom < clip.bottom || fixed(first->PlanarAlpha) < 1 ||
       first->SampleFormat.SampleFormat == DXVADDI_SampleSubStream) {
      const DXVADDI_EXTENDEDFORMAT from = {.VideoTransferMatrix = dest.VideoTransferMatrix};
      const float yuv[4] = {arg->BackgroundColor.Y / 65280.0f, arg->BackgroundColor.Cb / 65280.0f,
                            arg->BackgroundColor.Cr / 65280.0f, 1};
      float m[3][4];
      union pipe_color_union color;
      color_matrix(m, from, end, target->rgb->height0, false, NULL);
      if (yuy2) to_yuv(m, dest);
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

   /* A YUY2 surface becomes RGB later, and gets what the user has chosen only then. */
   struct fri915_video_colors colors = chosen_colors(&arg->ProcAmpValues);
   if (yuy2)
      colors = (struct fri915_video_colors){
         .brightness = fixed(arg->ProcAmpValues.Brightness), .contrast = fixed(arg->ProcAmpValues.Contrast),
         .saturation = fixed(arg->ProcAmpValues.Saturation), .hue = fixed(arg->ProcAmpValues.Hue),
      };

   for (unsigned i = 0; i < arg->NumSrcSurfaces && SUCCEEDED(hr); i++) {
      const DXVADDI_VIDEOSAMPLE *s = &arg->pSrcSurfaces[i];
      const struct umd_picture *p = &samples[i];
      const bool sub = s->SampleFormat.SampleFormat == DXVADDI_SampleSubStream;
      if (adaptive && !sub && (int)i != shown) continue;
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
      color_matrix(q.matrix, s->SampleFormat, end, p->yuv ? p->yuv->height : 0, !p->yuv,
                   sub ? NULL : &colors);
      if (yuy2) to_yuv(q.matrix, dest);
      /* Without the picture before, the rows are interpolated as in the simple processor. */
      struct umd_yuv *old = q.part != FRAME && before >= 0 ? samples[before].yuv : NULL;
      if (old && old != p->yuv && old->f == p->yuv->f && old->width == p->yuv->width && old->height == p->yuv->height &&
          arg->pSrcSurfaces[before].Start < s->Start) {
         const unsigned early = s->SampleFormat.SampleFormat == DXVADDI_SampleFieldInterleavedEvenFirst ? TOP : BOTTOM;
         struct umd_yuv *frame = weave(b, p->yuv, old, q.part, &s->SrcRect, q.part != early);
         if (frame) {
            q.source.yuv = frame;
            q.part = FRAME;
         }
      }
      hr = draw(b, target, &clip, &q);
   }
   if (yuy2 && SUCCEEDED(hr)) hr = pack(b, yuy2, &clip);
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

static const struct { unsigned decoder; const GUID *id; D3DDDIFORMAT format; } modes[] = {
   {UMD_MPEG2_MOTION, &DXVADDI_ModeMPEG2_MoComp, IMC3},
   {UMD_MPEG2_SLICES, &DXVADDI_ModeMPEG2_VLD, IMC3},
   {UMD_H264, &DXVADDI_ModeH264_VLD_NoFGT, NV12},
   {UMD_VC1, &DXVADDI_ModeVC1_VLD, NV12},
   {UMD_VC1_MACROBLOCKS, &DXVADDI_ModeVC1_IDCT, NV12},
};

/* The one of these decoders with this ID, or 0 */
static unsigned find_decoder(const GUID *id, unsigned decoders)
{
   for (unsigned i = 0; id && i < ARRAY_SIZE(modes); i++)
      if (decoders & modes[i].decoder && IsEqualGUID(id, modes[i].id)) return modes[i].decoder;
   return 0;
}

D3DDDIFORMAT umd_decoder_format(const GUID *id, unsigned decoders)
{
   const unsigned decoder = find_decoder(id, decoders);
   for (unsigned i = 0; i < ARRAY_SIZE(modes); i++)
      if (modes[i].decoder == decoder) return modes[i].format;
   return D3DDDIFMT_UNKNOWN;
}

bool umd_video_caps(const D3DDDIARG_GETCAPS *arg, unsigned decoders)
{
   static const D3DDDIFORMAT outputs[] = {D3DDDIFMT_X8R8G8B8, D3DDDIFMT_A8R8G8B8, YUY2};
   static const D3DDDIFORMAT substreams[] = {AYUV, AI44, D3DDDIFMT_A8R8G8B8};
   /* Programs take the first one that fits. Only YUV surfaces have views of a single field. */
   const GUID processors[] = {adaptive_device, DXVADDI_VideoProcBobDevice, DXVADDI_VideoProcProgressiveDevice};
   const DXVADDI_DECODEINPUT *in = arg->pInfo;
   /* Whole macroblocks. The commands of MPEG-2 have room for 127 of them side by side. */
   const unsigned columns = in && arg->Type >= D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT &&
                            arg->Type <= D3DDDICAPS_GETDECODECONFIGURATIONS ? (in->VideoDesc.SampleWidth + 15) / 16 : 0;
   const unsigned rows = columns ? align(in->VideoDesc.SampleHeight, 32) / 16 : 0;
   const unsigned decoder = !columns || !rows ? 0 : find_decoder(in->pGuid, decoders &
      ((columns <= 127 && rows <= 128 ? UMD_MPEG2_MOTION | UMD_MPEG2_SLICES : 0) |
       (columns <= UMD_H264_MAX_COLUMNS && rows <= UMD_H264_MAX_ROWS && columns * rows <= UMD_H264_MAX_MACROBLOCKS ? UMD_H264 : 0) |
       (columns <= UMD_VC1_MAX_COLUMNS && rows <= UMD_VC1_MAX_ROWS ? UMD_VC1 | UMD_VC1_MACROBLOCKS : 0)));
   const DXVADDI_VIDEOPROCESSORINPUT *process = arg->pInfo;

   switch (arg->Type) {
   case D3DDDICAPS_GETDECODEGUIDCOUNT:
      return count(arg, util_bitcount(decoders));
   case D3DDDICAPS_GETDECODEGUIDS: {
      GUID ids[ARRAY_SIZE(modes)];
      unsigned n = 0;
      for (unsigned i = 0; i < ARRAY_SIZE(modes); i++)
         if (decoders & modes[i].decoder) ids[n++] = *modes[i].id;
      return give(arg, ids, n * sizeof(GUID));
   }
   case D3DDDICAPS_GETDECODERTFORMATCOUNT:
      return count(arg, find_decoder(arg->pInfo, decoders) != 0);
   case D3DDDICAPS_GETDECODERTFORMATS: {
      const D3DDDIFORMAT target = umd_decoder_format(arg->pInfo, decoders);
      return give(arg, &target, sizeof(target));
   }
   case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT:
      return count(arg, !decoder ? 0 : decoder == UMD_MPEG2_MOTION || decoder == UMD_VC1 ? 3 : 4);
   case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFO: {
      /* At the highest profile, a macroblock has up to 4608 bits, and it may be alone in a slice. */
      const DXVADDI_DECODEBUFFERINFO slices[] = {
         {D3DDDIFMT_PICTUREPARAMSDATA, 256, 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_INVERSEQUANTIZATIONDATA, sizeof(struct matrices), 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_SLICECONTROLDATA, columns * sizeof(struct umd_media_slice), rows, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_BITSTREAMDATA, columns * 576, rows, D3DDDIPOOL_SYSTEMMEM},
      };
      if (decoder == UMD_MPEG2_SLICES) return give(arg, slices, sizeof(slices));
      /* Macroblocks without compression have a little more than 384 bytes, but a program can also send a picture in parts. */
      const DXVADDI_DECODEBUFFERINFO h264[] = {
         {D3DDDIFMT_PICTUREPARAMSDATA, sizeof(struct umd_h264_picture), 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_INVERSEQUANTIZATIONDATA, sizeof(struct umd_h264_matrices), 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_SLICECONTROLDATA, sizeof(struct umd_h264_slice), 256, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_BITSTREAMDATA, columns * 400, rows, D3DDDIPOOL_SYSTEMMEM},
      };
      if (decoder == UMD_H264) return give(arg, h264, sizeof(h264));
      const DXVADDI_DECODEBUFFERINFO vc1[] = {
         {D3DDDIFMT_PICTUREPARAMSDATA, sizeof(struct umd_vc1_picture), 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_SLICECONTROLDATA, sizeof(struct umd_vc1_slice), 2 * rows, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_BITSTREAMDATA, columns * 384, rows, D3DDDIPOOL_SYSTEMMEM},
      };
      if (decoder == UMD_VC1) return give(arg, vc1, sizeof(vc1));
      const DXVADDI_DECODEBUFFERINFO macroblocks[] = {
         {D3DDDIFMT_PICTUREPARAMSDATA, sizeof(struct umd_vc1_picture), 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_MACROBLOCKDATA, columns * UMD_VC1_COMMAND_BYTES, rows, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_RESIDUALDIFFERENCEDATA, columns * UMD_VC1_COEFFICIENT_BYTES, rows, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_DEBLOCKINGDATA, columns * UMD_VC1_EDGE_BYTES, rows, D3DDDIPOOL_SYSTEMMEM},
      };
      if (decoder == UMD_VC1_MACROBLOCKS) return give(arg, macroblocks, sizeof(macroblocks));
      const DXVADDI_DECODEBUFFERINFO info[] = {
         {D3DDDIFMT_PICTUREPARAMSDATA, 256, 1, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_MACROBLOCKDATA, columns * 32, rows, D3DDDIPOOL_SYSTEMMEM},
         {D3DDDIFMT_RESIDUALDIFFERENCEDATA, columns * 384, rows * 2, D3DDDIPOOL_SYSTEMMEM},
      };
      return give(arg, info, decoder ? sizeof(info) : 0);
   }
   case D3DDDICAPS_GETDECODECONFIGURATIONCOUNT:
      return count(arg, decoder != 0);
   case D3DDDICAPS_GETDECODECONFIGURATIONS: {
      const DXVADDI_CONFIGPICTUREDECODE config = {
         .guidConfigBitstreamEncryption = DXVADDI_NoEncrypt, .guidConfigMBcontrolEncryption = DXVADDI_NoEncrypt,
         .guidConfigResidDiffEncryption = DXVADDI_NoEncrypt, .ConfigMBcontrolRasterOrder = 1,
         .ConfigResidDiffHost = 1, .ConfigSpatialHost8or9Clipping = 1,
      };
      const DXVADDI_CONFIGPICTUREDECODE slices = {
         .guidConfigBitstreamEncryption = DXVADDI_NoEncrypt, .guidConfigMBcontrolEncryption = DXVADDI_NoEncrypt,
         .guidConfigResidDiffEncryption = DXVADDI_NoEncrypt, .ConfigBitstreamRaw = 1,
      };
      /* The chip transforms coefficients in any order. The last member is a number that the specification for VC-1 asks for. */
      const DXVADDI_CONFIGPICTUREDECODE macroblocks = {
         .guidConfigBitstreamEncryption = DXVADDI_NoEncrypt, .guidConfigMBcontrolEncryption = DXVADDI_NoEncrypt,
         .guidConfigResidDiffEncryption = DXVADDI_NoEncrypt, .ConfigMBcontrolRasterOrder = 1, .ConfigResidDiffAccelerator = 1,
         .ConfigHostInverseScan = 1, .ConfigDecoderSpecific = 3,
      };
      if (decoder == UMD_VC1_MACROBLOCKS) return give(arg, &macroblocks, sizeof(macroblocks));
      return give(arg, decoder == UMD_MPEG2_MOTION ? &config : &slices, decoder ? sizeof(config) : 0);
   }
   case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDCOUNT:
   case D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDS: {
      const DXVADDI_VIDEODESC *video = arg->pInfo;
      const unsigned n = !video || !umd_yuv_format(video->Format) ? 1 :
                         can_weave(video->SampleWidth, video->SampleHeight) ? 3 : 2;
      return arg->Type == D3DDDICAPS_GETVIDEOPROCESSORDEVICEGUIDCOUNT ? count(arg, n) :
                                                                        give(arg, processors + 3 - n, n * sizeof(GUID));
   }
   case D3DDDICAPS_GETVIDEOPROCESSORRTFORMATCOUNT:
      return count(arg, ARRAY_SIZE(outputs));
   case D3DDDICAPS_GETVIDEOPROCESSORRTFORMATS:
      return give(arg, outputs, sizeof(outputs));
   case D3DDDICAPS_GETVIDEOPROCESSORRTSUBSTREAMFORMATCOUNT:
      return count(arg, ARRAY_SIZE(substreams));
   case D3DDDICAPS_GETVIDEOPROCESSORRTSUBSTREAMFORMATS:
      return give(arg, substreams, sizeof(substreams));
   case D3DDDICAPS_GETVIDEOPROCESSORCAPS: {
      const bool yuv = process && umd_yuv_format(process->VideoDesc.Format);
      const bool adaptive = process && IsEqualGUID(process->pVideoProcGuid, &adaptive_device);
      const DXVADDI_VIDEOPROCESSORCAPS caps = {
         .InputPool = D3DDDIPOOL_NONLOCALVIDMEM,
         .OutputFormat = process ? process->RenderTargetFormat : D3DDDIFMT_X8R8G8B8,
         .NumBackwardRefSamples = adaptive,
         .DeinterlaceTechnology = adaptive ? DXVADDI_DEINTERLACETECH_PIXELADAPTIVE : process && IsEqualGUID(process->pVideoProcGuid, &DXVADDI_VideoProcBobDevice) ?
                                  DXVADDI_DEINTERLACETECH_BOBVERTICALSTRETCH : DXVADDI_DEINTERLACETECH_UNKNOWN,
         .ProcAmpControlCaps = yuv ? DXVADDI_PROCAMP_BRIGHTNESS | DXVADDI_PROCAMP_CONTRAST | DXVADDI_PROCAMP_HUE |
                                     DXVADDI_PROCAMP_SATURATION : DXVADDI_PROCAMP_NONE,
         .VideoProcessorOperations =
            (process && process->RenderTargetFormat == YUY2 ? 0 :
             DXVADDI_VIDEOPROCESS_YUV2RGB | DXVADDI_VIDEOPROCESS_YUV2RGBEXTENDED) | DXVADDI_VIDEOPROCESS_STRETCHX | DXVADDI_VIDEOPROCESS_STRETCHY |
            DXVADDI_VIDEOPROCESS_ALPHABLEND | DXVADDI_VIDEOPROCESS_SUBRECTS | DXVADDI_VIDEOPROCESS_SUBSTREAMS |
            DXVADDI_VIDEOPROCESS_SUBSTREAMSEXTENDED |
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
