/* SPDX-License-Identifier: MIT */
#pragma once
#include "video.h"

/* Video decoders (DXVA 2). decoder.c is what the rest of the driver sees. It knows the target and the other surfaces of a
 * video, and tells programs what the chip can do. Everything that depends on the codec is behind struct umd_codec:
 * mpeg2.c, h264.c, and vc1.c each describe one or more of them. Needs ddi.h, like runtime.h. */

/* ---- For the rest of the driver ---- */

/* What the chip can decode. Of MPEG-2, it does either the motion compensation or everything from the slices on. For VC-1, programs can choose.
 * WMV 9 is what VC-1 calls the Simple and the Main Profile. */
enum {
   UMD_MPEG2_MOTION = 1, UMD_MPEG2_SLICES = 2, UMD_H264 = 4, UMD_VC1 = 8, UMD_VC1_MACROBLOCKS = 16, UMD_WMV9_MACROBLOCKS = 32,
};

struct umd_decoder;

/* One of the buffers that a program sends for a picture */
struct umd_decode_data {
   D3DDDIFORMAT type; /* Picture parameters, macroblocks, residuals, matrices, slices, or their bits */
   const uint8_t *data;
   unsigned bytes, macroblocks;
};

struct umd_decoder *umd_decoder_create(struct umd_runtime *, struct pipe_screen *, const GUID *);
void umd_decoder_destroy(struct umd_decoder *);
void umd_decoder_target(struct umd_decoder *, struct umd_yuv *);
/* The surfaces that were created together with the target. A picture may refer to one that was not decoded. */
void umd_decoder_surfaces(struct umd_decoder *, struct umd_yuv *const *, unsigned count);
void umd_decoder_begin(struct umd_decoder *);
void umd_decoder_forget(struct umd_decoder *, const struct umd_yuv *);
HRESULT umd_decoder_execute(struct umd_decoder *, const struct umd_decode_data *, unsigned count);
/* The picture is complete. */
HRESULT umd_decoder_end(struct umd_decoder *);
/* Functions beyond decoding. The only one so far tells which pictures of H.264 and VC-1 are done. */
HRESULT umd_decoder_extension(struct umd_decoder *, unsigned function, void *out, unsigned bytes);

/* The capabilities that concern decoders, of which the chip has these. False if the question is about something else. */
bool umd_decoder_caps(const D3DDDIARG_GETCAPS *arg, unsigned decoders);
/* The format of the surfaces for a decoder, or D3DDDIFMT_UNKNOWN if it is not one of these */
D3DDDIFORMAT umd_decoder_format(const GUID *, unsigned decoders);

/* ---- For the codecs ---- */

enum { UMD_DECODE_SURFACES = 64 };

/* What a picture may be drawn to, or refer to. All of them have the format of the codec, and some may be missing. */
struct umd_decode_surfaces {
   struct umd_yuv *target;
   struct umd_yuv *list[UMD_DECODE_SURFACES]; /* By their number in the picture parameters */
};

/* How large a buffer for a program is: the bytes and the height are for the whole picture, for each row of macroblocks, or for
 * each macroblock */
enum umd_buffer_unit { UMD_PER_PICTURE, UMD_PER_ROW, UMD_PER_MACROBLOCK };
struct umd_decode_buffer {
   D3DDDIFORMAT type;
   unsigned bytes, height;
   enum umd_buffer_unit unit;
};

/* A way to decode videos that programs can choose. The state is whatever create returns. Functions that say so may be missing. */
struct umd_codec {
   const GUID *id;
   D3DDDIFORMAT format;                       /* Of the surfaces */
   unsigned max_columns, max_rows, max_macroblocks;
   struct umd_decode_buffer buffers[4];       /* The rest is zero if there are fewer. */
   DXVADDI_CONFIGPICTUREDECODE settings;      /* Without the members about encryption, which nothing here supports */

   void *(*create)(struct umd_runtime *, struct pipe_screen *);
   void (*destroy)(void *);
   /* Forgets everything that a program has sent for a picture. */
   void (*begin)(void *);
   /* Takes the buffers for a picture, which may arrive in several parts. There may be no target yet. */
   HRESULT (*execute)(void *, struct umd_decode_surfaces *, const struct umd_decode_data *, unsigned count);
   /* Draws the picture after its last part. There is always a target, and everything that was drawn before is on its way to the
    * GPU already. Missing if the parts can be drawn one by one. */
   bool (*end)(void *, struct umd_decode_surfaces *);
   /* The surface is about to go away. May be missing. */
   void (*forget)(void *, const struct umd_yuv *);
   /* Fills the list, which has UMD_REPORT_BYTES for each entry, with the pictures that the chip has finished since the last call,
    * the oldest first. May be missing. */
   void (*report)(void *, void *list, unsigned count);
};

extern const struct umd_codec umd_mpeg2_motion, umd_mpeg2_slices, umd_h264, umd_vc1, umd_vc1_macroblocks, umd_wmv9_macroblocks;

/* The settings for a program that sends the bits of the slices as they are in the stream */
#define UMD_RAW_SLICES {.ConfigBitstreamRaw = 1}

/* The last buffer of this type, or NULL */
const struct umd_decode_data *umd_decode_find(const struct umd_decode_data *, unsigned count, D3DDDIFORMAT type);
