/* SPDX-License-Identifier: MIT */

#include <math.h>
#include <stdalign.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "draw/draw_context.h"
#include "draw/draw_vs.h"
#include "tgsi/tgsi_exec.h"
#include "util/format/u_format.h"
#include "util/simple_mtx.h"
#include "util/streaming-load-memcpy.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "i915_context.h"
#include "i915_resource.h"
#include "i915_vs_texture.h"

struct vs_texture {
   const struct i915_texture *tex;
   const struct pipe_sampler_view *view;
   const struct pipe_sampler_state *state;
   util_format_fetch_rgba_func_ptr fetch;
   unsigned block_width, block_height, block_size;
   unsigned first, last;
   uint8_t swizzle[4];
   bool depth;
   bool simple;

   bool fast;
   bool one_level;
   const uint8_t *texels;
   int width, height, stride;
};

struct vs_sampler {
   struct tgsi_sampler base;
   struct vs_texture unit[PIPE_MAX_SAMPLERS];
};

static simple_mtx_t copy_mutex = SIMPLE_MTX_INITIALIZER;

static bool
fill_copy(struct pipe_context *pipe, struct i915_texture *tex)
{
   struct pipe_resource *res = &tex->b;
   const unsigned size = tex->stride * tex->total_nblocksy;

   if (!tex->copy)
      tex->copy = align_malloc(size, 64);
   if (!tex->copy)
      return false;
   for (unsigned level = 0; level <= res->last_level; level++) {
      const unsigned width = u_minify(res->width0, level);
      const unsigned height = u_minify(res->height0, level);
      const unsigned layers = res->target == PIPE_TEXTURE_CUBE ? 6 : u_minify(res->depth0, level);
      const unsigned bytes = util_format_get_stride(res->format, width);

      for (unsigned layer = 0; layer < layers; layer++) {
         struct pipe_transfer *transfer;
         uint8_t *to = tex->copy + i915_texture_offset(tex, level, layer);
         uint8_t *from = pipe_texture_map(pipe, res, level, layer, PIPE_MAP_READ, 0, 0, width,
                                          height, &transfer);
         if (!from)
            return false;
         for (unsigned y = 0; y < util_format_get_nblocksy(res->format, height); y++)
            util_streaming_load_memcpy(to + y * tex->stride, from + y * transfer->stride, bytes);
         pipe_texture_unmap(pipe, transfer);
      }
   }
   return true;
}

void
i915_vs_texture_written(struct i915_texture *tex, const struct pipe_transfer *transfer,
                        const void *map)
{
   const enum pipe_format format = tex->b.format;
   const struct pipe_box *box = &transfer->box;
   uint8_t *to = tex->copy + i915_texture_offset(tex, transfer->level, box->z) +
                 box->y / util_format_get_blockheight(format) * tex->stride +
                 box->x / util_format_get_blockwidth(format) * util_format_get_blocksize(format);

   for (unsigned y = 0; y < util_format_get_nblocksy(format, box->height); y++)
      util_streaming_load_memcpy(to + y * tex->stride, (uint8_t *)map + y * transfer->stride,
                                 util_format_get_stride(format, box->width));
}

static bool
fast_wrap(unsigned mode, unsigned size)
{
   return mode == PIPE_TEX_WRAP_CLAMP_TO_EDGE ||
          (mode == PIPE_TEX_WRAP_REPEAT && util_is_power_of_two_nonzero(size));
}

static void
prepare_fast(struct vs_texture *t)
{
   const struct pipe_sampler_state *state = t->state;

#if defined(__SSE2__)
   t->width = u_minify(t->tex->b.width0, t->first);
   t->height = u_minify(t->tex->b.height0, t->first);
   t->stride = t->tex->stride;
   t->texels = t->tex->copy + i915_texture_offset(t->tex, t->first, 0);
   t->one_level = t->first == t->last || state->min_mip_filter == PIPE_TEX_MIPFILTER_NONE;
   t->fast = t->simple && t->view->target == PIPE_TEXTURE_2D &&
             state->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
             state->mag_img_filter == PIPE_TEX_FILTER_LINEAR &&
             state->compare_mode != PIPE_TEX_COMPARE_R_TO_TEXTURE && !state->unnormalized_coords &&
             fast_wrap(state->wrap_s, t->width) && fast_wrap(state->wrap_t, t->height);
#endif
}

void
i915_vs_textures_prepare(struct i915_context *i915)
{
   struct vs_sampler *sampler = (struct vs_sampler *)i915->vs_sampler;
   unsigned mask = ((const struct draw_vertex_shader *)i915->vs)->info.file_mask[TGSI_FILE_SAMPLER];

   if (!sampler)
      return;
   u_foreach_bit (i, mask) {
      struct vs_texture *t = &sampler->unit[i];
      const struct pipe_sampler_view *view = i915->vertex_sampler_views[i];

      memset(t, 0, sizeof(*t));
      if (!view || !view->texture || view->texture->target == PIPE_BUFFER || !i915->vertex_samplers[i])
         continue;

      struct i915_texture *tex = i915_texture(view->texture);
      const struct util_format_description *desc = util_format_description(view->format);

      simple_mtx_lock(&copy_mutex);
      if (!tex->copied || tex->shared)
         tex->copied = fill_copy(&i915->base, tex);
      const bool good = tex->copied;
      simple_mtx_unlock(&copy_mutex);

      t->depth = util_format_has_depth(desc);
      t->fetch = t->depth ? NULL : util_format_fetch_rgba_func(view->format);
      if (!good || (!t->depth && !t->fetch))
         continue;
      t->tex = tex;
      t->view = view;
      t->state = &i915->vertex_samplers[i]->templ;
      t->block_width = desc->block.width;
      t->block_height = desc->block.height;
      t->block_size = desc->block.bits / 8;
      t->first = view->u.tex.first_level;
      t->last = MIN2(view->u.tex.last_level, tex->b.last_level);
      t->swizzle[0] = view->swizzle_r;
      t->swizzle[1] = view->swizzle_g;
      t->swizzle[2] = view->swizzle_b;
      t->swizzle[3] = view->swizzle_a;
      t->simple = desc->is_array && desc->is_unorm && desc->nr_channels == 4 &&
                  desc->channel[0].size == 8 && desc->colorspace == UTIL_FORMAT_COLORSPACE_RGB;
      for (unsigned c = 0; t->simple && c < 4; c++)
         if (t->swizzle[c] <= PIPE_SWIZZLE_W)
            t->swizzle[c] = desc->swizzle[t->swizzle[c]];
      prepare_fast(t);
   }
}

static void
fetch_at(const struct vs_texture *t, unsigned level, unsigned layer, unsigned x, unsigned y,
         float texel[4])
{
   const uint8_t *p = t->tex->copy + i915_texture_offset(t->tex, level, layer) +
                      y / t->block_height * t->tex->stride + x / t->block_width * t->block_size;

   if (t->simple) {
      for (unsigned c = 0; c < 4; c++)
         texel[c] = t->swizzle[c] <= PIPE_SWIZZLE_W ? p[t->swizzle[c]] * (1.0f / 255.0f) :
                    t->swizzle[c] == PIPE_SWIZZLE_1 ? 1.0f : 0.0f;
   } else if (t->depth) {
      float z;
      util_format_unpack_z_float(t->view->format, &z, p, 1);
      texel[0] = texel[1] = texel[2] = texel[3] = z;
   } else {
      t->fetch(texel, p, x % t->block_width, y % t->block_height);
   }
}

static void
write_texel(const struct vs_texture *t, const float texel[4],
            float rgba[TGSI_NUM_CHANNELS][TGSI_QUAD_SIZE], unsigned lane)
{
   for (unsigned c = 0; c < 4; c++) {
      const unsigned s = t->simple ? c : t->swizzle[c];
      rgba[c][lane] = s <= PIPE_SWIZZLE_W ? texel[s] : s == PIPE_SWIZZLE_1 ? 1.0f : 0.0f;
   }
}

static int
to_int(float x)
{
   return x > -1073741824.0f && x < 1073741824.0f ? (int)x : -1073741824;
}

static void
get_texel(struct tgsi_sampler *sampler, const unsigned view, const int i[TGSI_QUAD_SIZE],
          const int j[TGSI_QUAD_SIZE], const int k[TGSI_QUAD_SIZE], const int lod[TGSI_QUAD_SIZE],
          const int8_t offset[3], float rgba[TGSI_NUM_CHANNELS][TGSI_QUAD_SIZE])
{
   const struct vs_texture *t = &((struct vs_sampler *)sampler)->unit[view];
   const enum pipe_texture_target target = t->tex ? t->view->target : PIPE_TEXTURE_2D;

   for (unsigned n = 0; n < TGSI_QUAD_SIZE; n++) {
      float texel[4];
      rgba[0][n] = rgba[1][n] = rgba[2][n] = rgba[3][n] = 0.0f;
      if (!t->tex)
         continue;
      const struct pipe_resource *res = &t->tex->b;
      const int level = to_int(uif(lod[n])) + (int)t->first;
      if (level < (int)t->first || level > (int)t->last)
         continue;
      const int x = to_int(uif(i[n])) + offset[0];
      const int y = target == PIPE_TEXTURE_1D ? 0 : to_int(uif(j[n])) + offset[1];
      const int z = target == PIPE_TEXTURE_3D ? to_int(uif(k[n])) + offset[2] : 0;
      if (x < 0 || x >= (int)u_minify(res->width0, level) || y < 0 ||
          y >= (int)u_minify(res->height0, level) || z < 0 || z >= (int)u_minify(res->depth0, level))
         continue;
      fetch_at(t, level, z, x, y, texel);
      write_texel(t, texel, rgba, n);
   }
}

static void
get_dims(struct tgsi_sampler *sampler, const unsigned view, int level, int dims[4])
{
   const struct vs_texture *t = &((struct vs_sampler *)sampler)->unit[view];

   dims[0] = dims[1] = dims[2] = dims[3] = 0;
   if (!t->tex)
      return;
   level = to_int(uif(level)) + (int)t->first;
   dims[3] = fui(t->last - t->first + 1);
   if (level < (int)t->first || level > (int)t->last)
      return;
   dims[0] = fui(u_minify(t->tex->b.width0, level));
   dims[1] = fui(u_minify(t->tex->b.height0, level));
   dims[2] = fui(u_minify(t->tex->b.depth0, level));
}

static int
wrap(unsigned mode, int i, int size)
{
   switch (mode) {
   case PIPE_TEX_WRAP_REPEAT:
      i %= size;
      return i < 0 ? i + size : i;
   case PIPE_TEX_WRAP_MIRROR_REPEAT:
      i %= 2 * size;
      i = i < 0 ? i + 2 * size : i;
      return i < size ? i : 2 * size - 1 - i;
   case PIPE_TEX_WRAP_MIRROR_CLAMP:
   case PIPE_TEX_WRAP_MIRROR_CLAMP_TO_BORDER:
      i = i < 0 ? -1 - i : i;
      return i < size ? i : -1;
   case PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE:
      i = i < 0 ? -1 - i : i;
      return MIN2(i, size - 1);
   case PIPE_TEX_WRAP_CLAMP:
   case PIPE_TEX_WRAP_CLAMP_TO_BORDER:
      return i >= 0 && i < size ? i : -1;
   default:
      return CLAMP(i, 0, size - 1);
   }
}

struct axis {
   int texel[2];
   float weight;
};

static struct axis
find_texels(const struct vs_texture *t, unsigned mode, float s, int size, int offset, bool linear)
{
   struct axis a = {.weight = 0.0f};
   float u = t->state->unnormalized_coords ? s : s * size;

   if (!(u > -1.0e9f && u < 1.0e9f))
      u = 0.0f;
   if (mode == PIPE_TEX_WRAP_CLAMP) {
      u = CLAMP(u, 0.0f, (float)size);
      if (!linear)
         mode = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   }
   if (linear)
      u -= 0.5f;
   const int first = (int)floorf(u);
   a.texel[0] = wrap(mode, first + offset, size);
   if (linear) {
      a.texel[1] = wrap(mode, first + offset + 1, size);
      a.weight = u - first;
   }
   return a;
}

static float
compare(unsigned func, float reference, float z)
{
   switch (func) {
   case PIPE_FUNC_NEVER: return 0.0f;
   case PIPE_FUNC_LESS: return reference < z;
   case PIPE_FUNC_EQUAL: return reference == z;
   case PIPE_FUNC_LEQUAL: return reference <= z;
   case PIPE_FUNC_GREATER: return reference > z;
   case PIPE_FUNC_NOTEQUAL: return reference != z;
   case PIPE_FUNC_GEQUAL: return reference >= z;
   default: return 1.0f;
   }
}

static void
filter_level(const struct vs_texture *t, unsigned level, const float str[3], int face,
             float reference, const int8_t offset[3], bool linear, float out[4])
{
   const struct pipe_resource *res = &t->tex->b;
   const struct pipe_sampler_state *state = t->state;
   const enum pipe_texture_target target = t->view->target;
   const bool cube = face >= 0;
   const unsigned edge = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   struct axis x, y = {{0}}, z = {{0}};

   x = find_texels(t, cube ? edge : state->wrap_s, str[0], u_minify(res->width0, level), offset[0], linear);
   if (target != PIPE_TEXTURE_1D)
      y = find_texels(t, cube ? edge : state->wrap_t, str[1], u_minify(res->height0, level), offset[1], linear);
   if (target == PIPE_TEXTURE_3D)
      z = find_texels(t, state->wrap_r, str[2], u_minify(res->depth0, level), offset[2], linear);

   out[0] = out[1] = out[2] = out[3] = 0.0f;
   for (unsigned n = 0; n < 8; n++) {
      const int i = x.texel[n & 1], j = y.texel[n >> 1 & 1], k = z.texel[n >> 2];
      const float w = (n & 1 ? x.weight : 1.0f - x.weight) * (n & 2 ? y.weight : 1.0f - y.weight) *
                      (n & 4 ? z.weight : 1.0f - z.weight);
      float texel[4];
      if (w == 0.0f)
         continue;
      if (i < 0 || j < 0 || k < 0) {
         const float *border = state->border_color.f;
         for (unsigned c = 0; c < 4; c++)
            texel[c] = border[c];
         if (t->simple) {
            const uint8_t s[4] = {t->view->swizzle_r, t->view->swizzle_g, t->view->swizzle_b, t->view->swizzle_a};
            for (unsigned c = 0; c < 4; c++)
               texel[c] = s[c] <= PIPE_SWIZZLE_W ? border[s[c]] : s[c] == PIPE_SWIZZLE_1 ? 1.0f : 0.0f;
         }
      } else {
         fetch_at(t, level, cube ? face : k, i, j, texel);
      }
      if (state->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE)
         texel[0] = texel[1] = texel[2] = texel[3] = compare(state->compare_func, reference, texel[0]);
      for (unsigned c = 0; c < 4; c++)
         out[c] += texel[c] * w;
   }
}

static int
cube_face(float str[3])
{
   const float x = str[0], y = str[1], z = str[2];
   const float ax = fabsf(x), ay = fabsf(y), az = fabsf(z);
   float s, t, m;
   int face;

   if (ax >= ay && ax >= az) {
      face = x < 0.0f ? PIPE_TEX_FACE_NEG_X : PIPE_TEX_FACE_POS_X;
      s = x < 0.0f ? z : -z;
      t = -y;
      m = ax;
   } else if (ay >= az) {
      face = y < 0.0f ? PIPE_TEX_FACE_NEG_Y : PIPE_TEX_FACE_POS_Y;
      s = x;
      t = y < 0.0f ? -z : z;
      m = ay;
   } else {
      face = z < 0.0f ? PIPE_TEX_FACE_NEG_Z : PIPE_TEX_FACE_POS_Z;
      s = z < 0.0f ? -x : x;
      t = -y;
      m = az;
   }
   str[0] = m > 0.0f ? (s / m + 1.0f) * 0.5f : 0.5f;
   str[1] = m > 0.0f ? (t / m + 1.0f) * 0.5f : 0.5f;
   return face;
}

#if defined(__SSE2__)
static inline void
fast_axis(const float *s, int size, unsigned mode, int first[4], int second[4], __m128 *weight)
{
   const __m128 limit = _mm_set1_ps(1.0e6f);
   __m128 u = _mm_sub_ps(_mm_mul_ps(_mm_loadu_ps(s), _mm_set1_ps(size)), _mm_set1_ps(0.5f));
   u = _mm_max_ps(_mm_min_ps(u, limit), _mm_sub_ps(_mm_setzero_ps(), limit));
   __m128i i = _mm_cvttps_epi32(u);
   i = _mm_add_epi32(i, _mm_castps_si128(_mm_cmplt_ps(u, _mm_cvtepi32_ps(i))));
   *weight = _mm_sub_ps(u, _mm_cvtepi32_ps(i));
   __m128i j = _mm_sub_epi32(i, _mm_set1_epi32(-1));
   const __m128i last = _mm_set1_epi32(size - 1);
   if (mode == PIPE_TEX_WRAP_REPEAT) {
      i = _mm_and_si128(i, last);
      j = _mm_and_si128(j, last);
   } else {
      __m128i above = _mm_cmpgt_epi32(i, last);
      i = _mm_andnot_si128(_mm_srai_epi32(i, 31), i);
      i = _mm_or_si128(_mm_and_si128(above, last), _mm_andnot_si128(above, i));
      above = _mm_cmpgt_epi32(j, last);
      j = _mm_andnot_si128(_mm_srai_epi32(j, 31), j);
      j = _mm_or_si128(_mm_and_si128(above, last), _mm_andnot_si128(above, j));
   }
   _mm_storeu_si128((__m128i *)first, i);
   _mm_storeu_si128((__m128i *)second, j);
}

static inline __m128i
fast_texels(const uint32_t *row, int i, int j)
{
   return _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_cvtsi32_si128(row[i]), _mm_cvtsi32_si128(row[j])),
                            _mm_setzero_si128());
}

static inline __m128
fast_row(__m128i pair, __m128 weight)
{
   const __m128i zero = _mm_setzero_si128();
   const __m128 a = _mm_cvtepi32_ps(_mm_unpacklo_epi16(pair, zero));
   const __m128 b = _mm_cvtepi32_ps(_mm_unpackhi_epi16(pair, zero));
   return _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), weight));
}

static void
fast_samples(const struct vs_texture *v, const float *s, const float *t,
             float rgba[TGSI_NUM_CHANNELS][TGSI_QUAD_SIZE])
{
   int x0[4], x1[4], y0[4], y1[4];
   __m128 wx, wy, c[4];
   alignas(16) float weight_x[4], weight_y[4];

   fast_axis(s, v->width, v->state->wrap_s, x0, x1, &wx);
   fast_axis(t, v->height, v->state->wrap_t, y0, y1, &wy);
   _mm_store_ps(weight_x, wx);
   _mm_store_ps(weight_y, wy);
   for (unsigned n = 0; n < 4; n++) {
      const uint32_t *top = (const uint32_t *)(v->texels + y0[n] * v->stride);
      const uint32_t *bottom = (const uint32_t *)(v->texels + y1[n] * v->stride);
      const __m128 w = _mm_set1_ps(weight_x[n]);
      const __m128 a = fast_row(fast_texels(top, x0[n], x1[n]), w);
      const __m128 b = fast_row(fast_texels(bottom, x0[n], x1[n]), w);
      c[n] = _mm_mul_ps(_mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), _mm_set1_ps(weight_y[n]))),
                        _mm_set1_ps(1.0f / 255.0f));
   }
   _MM_TRANSPOSE4_PS(c[0], c[1], c[2], c[3]);
   for (unsigned n = 0; n < 4; n++) {
      const unsigned from = v->swizzle[n];
      _mm_storeu_ps(rgba[n], from <= PIPE_SWIZZLE_W ? c[from] :
                             _mm_set1_ps(from == PIPE_SWIZZLE_1 ? 1.0f : 0.0f));
   }
}
#endif

static void
get_samples(struct tgsi_sampler *sampler, const unsigned view, const unsigned unit,
            const float s[TGSI_QUAD_SIZE], const float t[TGSI_QUAD_SIZE],
            const float p[TGSI_QUAD_SIZE], const float c0[TGSI_QUAD_SIZE],
            const float c1[TGSI_QUAD_SIZE], float derivs[3][2][TGSI_QUAD_SIZE],
            const int8_t offset[3], enum tgsi_sampler_control control,
            float rgba[TGSI_NUM_CHANNELS][TGSI_QUAD_SIZE])
{
   const struct vs_texture *v = &((struct vs_sampler *)sampler)->unit[view];

#if defined(__SSE2__)
   if (v->fast && !(offset[0] | offset[1]) &&
       (v->one_level || (control == TGSI_SAMPLER_LOD_NONE && v->state->lod_bias <= 0.0f &&
                         v->state->min_lod <= 0.0f))) {
      fast_samples(v, s, t, rgba);
      return;
   }
#endif

   for (unsigned n = 0; n < TGSI_QUAD_SIZE; n++) {
      rgba[0][n] = rgba[1][n] = rgba[2][n] = rgba[3][n] = 0.0f;
      if (!v->tex)
         continue;

      const struct pipe_sampler_state *state = v->state;
      const bool cube = v->view->target == PIPE_TEXTURE_CUBE;
      float str[3] = {s[n], t[n], p[n]};
      float lod = control == TGSI_SAMPLER_LOD_EXPLICIT || control == TGSI_SAMPLER_LOD_BIAS ? c1[n] : 0.0f;
      if (control == TGSI_SAMPLER_DERIVS_EXPLICIT && !cube) {
         const struct pipe_resource *res = &v->tex->b;
         const unsigned size[3] = {res->width0, res->height0, res->depth0};
         float rho[2] = {0.0f, 0.0f};
         for (unsigned d = 0; d < 2; d++)
            for (unsigned c = 0; c < (v->view->target == PIPE_TEXTURE_1D ? 1 : v->view->target == PIPE_TEXTURE_3D ? 3 : 2); c++) {
               const float move = derivs[c][d][n] * (state->unnormalized_coords ? 1 : u_minify(size[c], v->first));
               rho[d] += move * move;
            }
         lod = 0.5f * log2f(MAX3(rho[0], rho[1], 1.0e-20f));
      }
      if (control != TGSI_SAMPLER_LOD_EXPLICIT)
         lod += state->lod_bias;
      lod = lod > state->min_lod ? lod : state->min_lod;
      lod = lod < state->max_lod ? lod : state->max_lod;

      const int face = cube ? cube_face(str) : -1;
      const float reference = cube ? c0[n] : p[n];
      const bool linear = (lod > 0.0f ? state->min_img_filter : state->mag_img_filter) == PIPE_TEX_FILTER_LINEAR;
      const float levels = v->last - v->first;
      float texel[4];
      if (lod <= 0.0f || state->min_mip_filter == PIPE_TEX_MIPFILTER_NONE || levels == 0.0f) {
         filter_level(v, v->first, str, face, reference, offset, linear, texel);
      } else if (state->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST) {
         filter_level(v, v->first + (unsigned)MIN2(lod + 0.5f, levels), str, face, reference, offset, linear, texel);
      } else {
         const float level = MIN2(lod, levels);
         const unsigned base = (unsigned)level;
         filter_level(v, v->first + base, str, face, reference, offset, linear, texel);
         if (level > base) {
            float next[4];
            filter_level(v, v->first + base + 1, str, face, reference, offset, linear, next);
            for (unsigned c = 0; c < 4; c++)
               texel[c] += (next[c] - texel[c]) * (level - base);
         }
      }
      write_texel(v, texel, rgba, n);
   }
}

static void
query_lod(const struct tgsi_sampler *sampler, const unsigned view, const unsigned unit,
          const float s[TGSI_QUAD_SIZE], const float t[TGSI_QUAD_SIZE], const float p[TGSI_QUAD_SIZE],
          const float c0[TGSI_QUAD_SIZE], const enum tgsi_sampler_control control,
          float mipmap[TGSI_QUAD_SIZE], float lod[TGSI_QUAD_SIZE])
{
   memset(mipmap, 0, TGSI_QUAD_SIZE * sizeof(float));
   memset(lod, 0, TGSI_QUAD_SIZE * sizeof(float));
}

void
i915_vs_textures_init(struct i915_context *i915)
{
   struct vs_sampler *sampler = CALLOC_STRUCT(vs_sampler);

   if (!sampler)
      return;
   sampler->base.get_samples = get_samples;
   sampler->base.get_dims = get_dims;
   sampler->base.get_texel = get_texel;
   sampler->base.query_lod = query_lod;
   i915->vs_sampler = &sampler->base;
   draw_texture_sampler(i915->draw, MESA_SHADER_VERTEX, i915->vs_sampler);
}

void
i915_vs_textures_destroy(struct i915_context *i915)
{
   for (unsigned i = 0; i < ARRAY_SIZE(i915->vertex_sampler_views); i++)
      pipe_sampler_view_reference(&i915->vertex_sampler_views[i], NULL);
   FREE(i915->vs_sampler);
   i915->vs_sampler = NULL;
}
