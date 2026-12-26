/*
 * SPDX-License-Identifier: MIT
 */

/**
 * \file palette.c
 * GL_EXT_paletted_texture
 *
 * No driver samples from palettes. The indices of an image stay in system memory, and the
 * texture gets the colors that belong to them. A new palette fills it again.
 */

#include "util/glheader.h"
#include "context.h"
#include "enums.h"
#include "format_utils.h"
#include "glformats.h"
#include "image.h"
#include "mtypes.h"
#include "pack.h"
#include "palette.h"
#include "pbo.h"
#include "pixel.h"
#include "pixeltransfer.h"
#include "teximage.h"
#include "texobj.h"
#include "texstore.h"
#include "api_exec_decl.h"

#define MAX_PALETTE 65536

static unsigned
index_bits(GLint internalFormat)
{
   switch (internalFormat) {
   case GL_COLOR_INDEX1_EXT:
      return 1;
   case GL_COLOR_INDEX2_EXT:
      return 2;
   case GL_COLOR_INDEX4_EXT:
      return 4;
   case GL_COLOR_INDEX:
   case GL_COLOR_INDEX8_EXT:
      return 8;
   case GL_COLOR_INDEX12_EXT:
      return 12;
   case GL_COLOR_INDEX16_EXT:
      return 16;
   default:
      return 0;
   }
}

GLint
_mesa_texture_index_size(const struct gl_texture_image *img)
{
   return index_bits(img->IndexFormat);
}

static bool
legal_index_type(GLenum type)
{
   switch (type) {
   case GL_BYTE:
   case GL_UNSIGNED_BYTE:
   case GL_SHORT:
   case GL_UNSIGNED_SHORT:
   case GL_INT:
   case GL_UNSIGNED_INT:
      return true;
   default:
      return false;
   }
}

/** The format of a texture with the components of this palette */
static GLenum
color_format(const struct gl_palette *p)
{
   switch (p->Size ? p->BaseFormat : GL_RGBA) {
   case GL_RGB:
      return GL_RGB8;
   case GL_ALPHA:
      return GL_ALPHA8;
   case GL_LUMINANCE:
      return GL_LUMINANCE8;
   case GL_LUMINANCE_ALPHA:
      return GL_LUMINANCE8_ALPHA8;
   case GL_INTENSITY:
      return GL_INTENSITY8;
   default:
      return GL_RGBA8;
   }
}

/** The colors of these indices as RGBA bytes, or NULL without memory */
static uint32_t *
look_up(const struct gl_palette *p, const GLushort *indices, size_t count)
{
   uint32_t *colors = malloc(MAX2(count, 1) * sizeof(*colors));

   if (!colors)
      return NULL;
   if (p->Size) {
      const uint32_t mask = p->Size - 1;
      for (size_t i = 0; i < count; i++)
         colors[i] = p->Colors[indices[i] & mask];
   } else {
      memset(colors, 0xff, count * sizeof(*colors)); /* One white entry */
   }
   return colors;
}

/** Read indices the way glDrawPixels does. The pitch of the destination counts indices. */
static void
unpack_indices(struct gl_context *ctx, GLuint dims, unsigned bits,
               GLsizei width, GLsizei height, GLsizei depth, GLenum type,
               const GLvoid *pixels, const struct gl_pixelstore_attrib *unpack,
               GLushort *dst, size_t row_pitch, size_t image_pitch, GLuint *row)
{
   for (GLsizei z = 0; z < depth; z++) {
      for (GLsizei y = 0; y < height; y++) {
         const GLubyte *src = _mesa_image_address(dims, unpack, pixels, width, height,
                                                  GL_COLOR_INDEX, type, z, y, 0);
         GLushort *d = dst + z * image_pitch + y * row_pitch;

         _mesa_extract_uint_indexes(width, row, GL_COLOR_INDEX, type, src, unpack);
         if (ctx->_ImageTransferState & IMAGE_SHIFT_OFFSET_BIT)
            _mesa_shift_and_offset_ci(ctx, width, row);
         for (GLsizei x = 0; x < width; x++)
            d[x] = row[x] & BITFIELD_MASK(bits);
      }
   }
}

/**
 * glTexImage with an internal format of indices.
 * \return false if this is some other texture
 */
bool
_mesa_paletted_teximage(struct gl_context *ctx, GLuint dims,
                        struct gl_texture_object *texObj, GLenum target, GLint level,
                        GLint internalFormat, GLsizei width, GLsizei height, GLsizei depth,
                        GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
   const bool proxy = _mesa_is_proxy_texture(target);
   struct gl_pixelstore_attrib unpack = ctx->Unpack;
   struct gl_texture_image *img;
   GLushort *indices = NULL;
   uint32_t *colors = NULL;
   GLuint *row = NULL;
   size_t count;

   if (!index_bits(internalFormat) || !_mesa_is_desktop_gl_compat(ctx))
      return false;

   switch (target) {
   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
   case GL_TEXTURE_3D:
   case GL_TEXTURE_CUBE_MAP_POSITIVE_X:
   case GL_TEXTURE_CUBE_MAP_NEGATIVE_X:
   case GL_TEXTURE_CUBE_MAP_POSITIVE_Y:
   case GL_TEXTURE_CUBE_MAP_NEGATIVE_Y:
   case GL_TEXTURE_CUBE_MAP_POSITIVE_Z:
   case GL_TEXTURE_CUBE_MAP_NEGATIVE_Z:
   case GL_PROXY_TEXTURE_1D:
   case GL_PROXY_TEXTURE_2D:
   case GL_PROXY_TEXTURE_3D:
   case GL_PROXY_TEXTURE_CUBE_MAP:
      break;
   default:
      _mesa_error(ctx, GL_INVALID_ENUM, "glTexImage%uD(paletted, target=%s)", dims,
                  _mesa_enum_to_string(target));
      return true;
   }
   if (internalFormat == GL_COLOR_INDEX) {
      /* Only a question which format to take */
      if (!proxy) {
         _mesa_error(ctx, GL_INVALID_VALUE, "glTexImage%uD(internalFormat)", dims);
         return true;
      }
      internalFormat = GL_COLOR_INDEX8_EXT;
   }
   if (format != GL_COLOR_INDEX) {
      _mesa_error(ctx, GL_INVALID_OPERATION, "glTexImage%uD(paletted, format=%s)", dims,
                  _mesa_enum_to_string(format));
      return true;
   }
   if (!legal_index_type(type)) {
      _mesa_error(ctx, GL_INVALID_ENUM, "glTexImage%uD(paletted, type=%s)", dims,
                  _mesa_enum_to_string(type));
      return true;
   }

   if (proxy || level < 0 || level >= _mesa_max_texture_levels(ctx, target) ||
       (border != 0 && border != 1) ||
       !_mesa_legal_texture_dimensions(ctx, target, level, width, height, depth, border)) {
      /* No image, or an error that the usual path reports */
      _mesa_teximage_rgba(ctx, dims, texObj, target, level, GL_RGBA8, width, height, depth,
                          border, NULL);
      if (proxy && level >= 0 && level < _mesa_max_texture_levels(ctx, target)) {
         img = _mesa_select_tex_image(texObj, target, level);
         if (img && img->TexFormat != MESA_FORMAT_NONE)
            img->IndexFormat = internalFormat;
      }
      return true;
   }

   if (border)
      _mesa_strip_texture_border(target, &width, &height, &depth, &ctx->Unpack, &unpack);

   count = (size_t)width * height * depth;
   indices = calloc(MAX2(count, 1), sizeof(*indices));
   row = malloc(MAX2(width, 1) * sizeof(*row));
   if (!indices || !row)
      goto no_memory;

   if (count && (pixels || ctx->Unpack.BufferObj)) {
      const GLvoid *src = _mesa_validate_pbo_teximage(ctx, dims, width, height, depth, format,
                                                      type, pixels, &unpack, "glTexImage");
      if (!src)
         goto out;
      _mesa_update_pixel(ctx);
      unpack_indices(ctx, dims, index_bits(internalFormat), width, height, depth, type, src,
                     &unpack, indices, width, (size_t)width * height, row);
      _mesa_unmap_teximage_pbo(ctx, &unpack);
   }

   colors = look_up(&texObj->Palette, indices, count);
   if (!colors)
      goto no_memory;

   _mesa_teximage_rgba(ctx, dims, texObj, target, level, color_format(&texObj->Palette),
                       width, height, depth, 0, colors);
   img = _mesa_select_tex_image(texObj, target, level);
   if (img && img->Width == width && img->Height == height && img->Depth == depth) {
      free(img->Indices);
      img->Indices = indices;
      img->IndexFormat = internalFormat;
      indices = NULL;
   }
   goto out;

no_memory:
   _mesa_error(ctx, GL_OUT_OF_MEMORY, "glTexImage%uD", dims);
out:
   free(indices);
   free(colors);
   free(row);
   return true;
}

/** glTexSubImage on an image with indices. Everything has been checked. */
void
_mesa_paletted_texsubimage(struct gl_context *ctx, GLuint dims,
                           struct gl_texture_object *texObj, struct gl_texture_image *img,
                           GLenum target, GLint level,
                           GLint xoffset, GLint yoffset, GLint zoffset,
                           GLsizei width, GLsizei height, GLsizei depth,
                           GLenum type, const GLvoid *pixels)
{
   const size_t image_pitch = (size_t)img->Width * img->Height;
   GLushort *part = img->Indices + zoffset * image_pitch + (size_t)yoffset * img->Width + xoffset;
   GLushort *packed;
   uint32_t *colors = NULL;
   GLuint *row;
   const GLvoid *src;

   if (width <= 0 || height <= 0 || depth <= 0)
      return;
   src = _mesa_validate_pbo_teximage(ctx, dims, width, height, depth, GL_COLOR_INDEX, type,
                                     pixels, &ctx->Unpack, "glTexSubImage");
   if (!src)
      return;

   row = malloc(width * sizeof(*row));
   packed = malloc((size_t)width * height * depth * sizeof(*packed));
   if (row && packed) {
      _mesa_update_pixel(ctx);
      unpack_indices(ctx, dims, index_bits(img->IndexFormat), width, height, depth, type, src,
                     &ctx->Unpack, part, img->Width, image_pitch, row);
      for (GLsizei z = 0; z < depth; z++)
         for (GLsizei y = 0; y < height; y++)
            memcpy(packed + ((size_t)z * height + y) * width,
                   part + z * image_pitch + (size_t)y * img->Width, width * sizeof(*packed));
      colors = look_up(&texObj->Palette, packed, (size_t)width * height * depth);
   }
   _mesa_unmap_teximage_pbo(ctx, &ctx->Unpack);

   if (colors)
      _mesa_texsubimage_rgba(ctx, dims, texObj, img, target, level, xoffset, yoffset, zoffset,
                             width, height, depth, colors);
   else
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "glTexSubImage%uD", dims);
   free(row);
   free(packed);
   free(colors);
}

/** glGetTexImage with GL_COLOR_INDEX. The destination is mapped. */
void
_mesa_get_teximage_indices(struct gl_context *ctx, const struct gl_texture_image *img,
                           GLint xoffset, GLint yoffset, GLint zoffset,
                           GLsizei width, GLsizei height, GLsizei depth,
                           GLenum type, GLvoid *pixels)
{
   const GLuint dims = _mesa_get_texture_dimensions(img->TexObject->Target);

   for (GLsizei z = 0; z < depth; z++) {
      for (GLsizei y = 0; y < height; y++) {
         const GLushort *src = img->Indices + xoffset + (size_t)img->Width *
                               (yoffset + y + (size_t)img->Height * (zoffset + z));
         GLvoid *dst = _mesa_image_address(dims, &ctx->Pack, pixels, width, height,
                                           GL_COLOR_INDEX, type, z, y, 0);
         for (GLsizei x = 0; x < width; x++) {
            switch (type) {
            case GL_BYTE:
            case GL_UNSIGNED_BYTE:
               ((GLubyte *)dst)[x] = src[x];
               break;
            case GL_SHORT:
            case GL_UNSIGNED_SHORT:
               ((GLushort *)dst)[x] = ctx->Pack.SwapBytes ? util_bswap16(src[x]) : src[x];
               break;
            case GL_FLOAT:
               ((GLfloat *)dst)[x] = src[x];
               break;
            default:
               ((GLuint *)dst)[x] = ctx->Pack.SwapBytes ? util_bswap32(src[x]) : src[x];
               break;
            }
         }
      }
   }
}

/** Give all images with indices the colors of the new palette. */
static void
update_images(struct gl_context *ctx, struct gl_texture_object *texObj)
{
   const GLuint dims = _mesa_get_texture_dimensions(texObj->Target);
   const GLenum format = color_format(&texObj->Palette);

   for (unsigned face = 0; face < _mesa_num_tex_faces(texObj->Target); face++) {
      const GLenum target = texObj->Target == GL_TEXTURE_CUBE_MAP ?
                            GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : texObj->Target;

      for (unsigned level = 0; level < MAX_TEXTURE_LEVELS; level++) {
         struct gl_texture_image *img = texObj->Image[face][level];
         uint32_t *colors;

         if (!img || !img->Indices || !img->Width || !img->Height || !img->Depth)
            continue;
         colors = look_up(&texObj->Palette, img->Indices,
                          (size_t)img->Width * img->Height * img->Depth);
         if (!colors) {
            _mesa_error(ctx, GL_OUT_OF_MEMORY, "glColorTable");
            return;
         }
         if (img->InternalFormat == format) {
            _mesa_texsubimage_rgba(ctx, dims, texObj, img, target, level, 0, 0, 0,
                                   img->Width, img->Height, img->Depth, colors);
         } else {
            /* Other components, so another texture */
            GLushort *indices = img->Indices;
            const GLenum16 index_format = img->IndexFormat;

            img->Indices = NULL;
            _mesa_teximage_rgba(ctx, dims, texObj, target, level, format,
                                img->Width, img->Height, img->Depth, 0, colors);
            img->Indices = indices;
            img->IndexFormat = index_format;
         }
         free(colors);
      }
   }
}

static struct gl_texture_object *
palette_owner(struct gl_context *ctx, GLenum target, bool proxies, const char *func)
{
   switch (target) {
   case GL_PROXY_TEXTURE_1D:
   case GL_PROXY_TEXTURE_2D:
   case GL_PROXY_TEXTURE_3D:
   case GL_PROXY_TEXTURE_CUBE_MAP:
      if (!proxies)
         break;
      FALLTHROUGH;
   case GL_TEXTURE_1D:
   case GL_TEXTURE_2D:
   case GL_TEXTURE_3D:
   case GL_TEXTURE_CUBE_MAP:
      return _mesa_get_current_tex_object(ctx, target);
   }
   _mesa_error(ctx, GL_INVALID_ENUM, "%s(target=%s)", func, _mesa_enum_to_string(target));
   return NULL;
}

static bool
legal_data(struct gl_context *ctx, GLenum format, GLenum type, const char *func)
{
   GLenum err = _mesa_error_check_format_and_type(ctx, format, type);

   if (err == GL_NO_ERROR &&
       ((!_mesa_is_color_format(format) && format != GL_COLOR_INDEX) ||
        _mesa_is_enum_format_integer(format)))
      err = GL_INVALID_OPERATION;
   if (err == GL_NO_ERROR && type == GL_BITMAP)
      err = GL_INVALID_ENUM;
   if (err != GL_NO_ERROR) {
      _mesa_error(ctx, err, "%s(format=%s, type=%s)", func, _mesa_enum_to_string(format),
                  _mesa_enum_to_string(type));
      return false;
   }
   return true;
}

/** Convert the data of a program to RGBA bytes. */
static bool
unpack_colors(struct gl_context *ctx, GLenum base, GLsizei count, GLenum format, GLenum type,
              const GLvoid *data, uint32_t *colors, const char *func)
{
   GLubyte *dst = (GLubyte *)colors;
   bool ok;

   data = _mesa_validate_pbo_teximage(ctx, 1, count, 1, 1, format, type, data, &ctx->Unpack,
                                      func);
   if (!data)
      return false;
   _mesa_update_pixel(ctx);
   ok = _mesa_texstore(ctx, 1, base, MESA_FORMAT_R8G8B8A8_UNORM, count * 4, &dst, count, 1, 1,
                       format, type, data, &ctx->Unpack);
   _mesa_unmap_teximage_pbo(ctx, &ctx->Unpack);
   if (!ok)
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", func);
   return ok;
}

void GLAPIENTRY
_mesa_ColorTable(GLenum target, GLenum internalFormat, GLsizei width, GLenum format,
                 GLenum type, const GLvoid *data)
{
   GET_CURRENT_CONTEXT(ctx);
   static const char *func = "glColorTable";
   struct gl_texture_object *texObj = palette_owner(ctx, target, true, func);
   const bool proxy = _mesa_is_proxy_texture(target);
   struct gl_palette *p;
   uint32_t *colors = NULL;
   GLint base;

   if (!texObj)
      return;
   p = &texObj->Palette;

   base = _mesa_base_tex_format(ctx, internalFormat);
   if (base != GL_RGBA && base != GL_RGB && base != GL_ALPHA && base != GL_LUMINANCE &&
       base != GL_LUMINANCE_ALPHA && base != GL_INTENSITY) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(internalFormat=%s)", func,
                  _mesa_enum_to_string(internalFormat));
      return;
   }
   if (!legal_data(ctx, format, type, func))
      return;
   if (width < 1 || !util_is_power_of_two_nonzero(width)) {
      _mesa_error(ctx, GL_INVALID_VALUE, "%s(width=%d)", func, width);
      return;
   }
   if (width > MAX_PALETTE) {
      if (proxy)
         memset(p, 0, sizeof(*p));
      else
         _mesa_error(ctx, GL_TABLE_TOO_LARGE, "%s(width=%d)", func, width);
      return;
   }

   if (!proxy) {
      colors = calloc(width, sizeof(*colors));
      if (!colors) {
         _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", func);
         return;
      }
      if ((data || ctx->Unpack.BufferObj) &&
          !unpack_colors(ctx, base, width, format, type, data, colors, func)) {
         free(colors);
         return;
      }
      if (p->Size == width && p->BaseFormat == base &&
          !memcmp(p->Colors, colors, width * sizeof(*colors))) {
         /* Games send the same one again and again. */
         p->InternalFormat = internalFormat;
         free(colors);
         return;
      }
   }

   FLUSH_VERTICES(ctx, 0, 0);
   free(p->Colors);
   p->Colors = colors;
   p->Size = width;
   p->BaseFormat = base;
   p->InternalFormat = internalFormat;
   if (!proxy)
      update_images(ctx, texObj);
}

void GLAPIENTRY
_mesa_ColorSubTable(GLenum target, GLsizei start, GLsizei count, GLenum format, GLenum type,
                    const GLvoid *data)
{
   GET_CURRENT_CONTEXT(ctx);
   static const char *func = "glColorSubTable";
   struct gl_texture_object *texObj = palette_owner(ctx, target, false, func);
   struct gl_palette *p;
   uint32_t *colors;

   if (!texObj || !legal_data(ctx, format, type, func))
      return;
   if (start < 0 || count < 0) {
      _mesa_error(ctx, GL_INVALID_VALUE, "%s(start=%d, count=%d)", func, start, count);
      return;
   }
   p = &texObj->Palette;
   if (start >= p->Size)
      return;
   count = MIN2(count, p->Size - start);
   if (!count || (!data && !ctx->Unpack.BufferObj))
      return;

   colors = malloc(count * sizeof(*colors));
   if (!colors) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", func);
      return;
   }
   if (unpack_colors(ctx, p->BaseFormat, count, format, type, data, colors, func) &&
       memcmp(p->Colors + start, colors, count * sizeof(*colors))) {
      FLUSH_VERTICES(ctx, 0, 0);
      memcpy(p->Colors + start, colors, count * sizeof(*colors));
      update_images(ctx, texObj);
   }
   free(colors);
}

void GLAPIENTRY
_mesa_GetColorTable(GLenum target, GLenum format, GLenum type, GLvoid *table)
{
   GET_CURRENT_CONTEXT(ctx);
   static const char *func = "glGetColorTable";
   struct gl_texture_object *texObj = palette_owner(ctx, target, false, func);
   const struct gl_palette *p;
   uint32_t white = ~0u, *colors;
   GLsizei size;
   GLvoid *dst;

   if (!texObj || !legal_data(ctx, format, type, func))
      return;
   if (format == GL_COLOR_INDEX) {
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(format)", func);
      return;
   }
   p = &texObj->Palette;
   size = MAX2(p->Size, 1);

   colors = malloc(size * sizeof(*colors));
   if (!colors) {
      _mesa_error(ctx, GL_OUT_OF_MEMORY, "%s", func);
      return;
   }
   memcpy(colors, p->Size ? p->Colors : &white, size * sizeof(*colors));
   if (p->Size && (p->BaseFormat == GL_LUMINANCE || p->BaseFormat == GL_LUMINANCE_ALPHA ||
                   p->BaseFormat == GL_INTENSITY)) {
      /* Only the red component of these comes back */
      GLubyte *c = (GLubyte *)colors;
      for (GLsizei i = 0; i < size; i++, c += 4)
         c[1] = c[2] = 0;
   }

   dst = _mesa_map_validate_pbo_dest(ctx, 1, &ctx->Pack, size, 1, 1, format, type, INT_MAX,
                                     table, func);
   if (dst) {
      GLvoid *first = _mesa_image_address1d(&ctx->Pack, dst, size, format, type, 0);

      _mesa_format_convert(first, _mesa_format_from_format_and_type(format, type), 0, colors,
                           MESA_FORMAT_R8G8B8A8_UNORM, 0, size, 1, NULL);
      if (ctx->Pack.SwapBytes)
         _mesa_swap_bytes_2d_image(format, type, &ctx->Pack, size, 1, first, first);
      _mesa_unmap_pbo_dest(ctx, &ctx->Pack);
   }
   free(colors);
}

static bool
palette_parameter(struct gl_context *ctx, GLenum target, GLenum pname, GLint *value,
                  const char *func)
{
   struct gl_texture_object *texObj = palette_owner(ctx, target, true, func);
   const struct gl_palette *p;
   GLenum base;
   bool has;

   if (!texObj)
      return false;
   p = &texObj->Palette;
   base = p->BaseFormat;

   switch (pname) {
   case GL_COLOR_TABLE_FORMAT:
      *value = p->InternalFormat ? p->InternalFormat : GL_RGBA;
      return true;
   case GL_COLOR_TABLE_WIDTH:
      *value = p->Size;
      return true;
   case GL_COLOR_TABLE_RED_SIZE:
   case GL_COLOR_TABLE_GREEN_SIZE:
   case GL_COLOR_TABLE_BLUE_SIZE:
      has = base == GL_RGB || base == GL_RGBA;
      break;
   case GL_COLOR_TABLE_ALPHA_SIZE:
      has = base == GL_RGBA || base == GL_ALPHA || base == GL_LUMINANCE_ALPHA;
      break;
   case GL_COLOR_TABLE_LUMINANCE_SIZE:
      has = base == GL_LUMINANCE || base == GL_LUMINANCE_ALPHA;
      break;
   case GL_COLOR_TABLE_INTENSITY_SIZE:
      has = base == GL_INTENSITY;
      break;
   default:
      _mesa_error(ctx, GL_INVALID_ENUM, "%s(pname=%s)", func, _mesa_enum_to_string(pname));
      return false;
   }
   *value = has && p->Size ? 8 : 0;
   return true;
}

void GLAPIENTRY
_mesa_GetColorTableParameteriv(GLenum target, GLenum pname, GLint *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLint value;

   if (palette_parameter(ctx, target, pname, &value, "glGetColorTableParameteriv"))
      *params = value;
}

void GLAPIENTRY
_mesa_GetColorTableParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
   GET_CURRENT_CONTEXT(ctx);
   GLint value;

   if (palette_parameter(ctx, target, pname, &value, "glGetColorTableParameterfv"))
      *params = (GLfloat)value;
}
