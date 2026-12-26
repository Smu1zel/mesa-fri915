/*
 * SPDX-License-Identifier: MIT
 */

#ifndef PALETTE_H
#define PALETTE_H

#include "util/glheader.h"

struct gl_context;
struct gl_texture_image;
struct gl_texture_object;

GLint
_mesa_texture_index_size(const struct gl_texture_image *img);

bool
_mesa_paletted_teximage(struct gl_context *ctx, GLuint dims,
                        struct gl_texture_object *texObj, GLenum target, GLint level,
                        GLint internalFormat, GLsizei width, GLsizei height, GLsizei depth,
                        GLint border, GLenum format, GLenum type, const GLvoid *pixels);

void
_mesa_paletted_texsubimage(struct gl_context *ctx, GLuint dims,
                           struct gl_texture_object *texObj, struct gl_texture_image *img,
                           GLenum target, GLint level,
                           GLint xoffset, GLint yoffset, GLint zoffset,
                           GLsizei width, GLsizei height, GLsizei depth,
                           GLenum type, const GLvoid *pixels);

void
_mesa_get_teximage_indices(struct gl_context *ctx, const struct gl_texture_image *img,
                           GLint xoffset, GLint yoffset, GLint zoffset,
                           GLsizei width, GLsizei height, GLsizei depth,
                           GLenum type, GLvoid *pixels);

#endif
