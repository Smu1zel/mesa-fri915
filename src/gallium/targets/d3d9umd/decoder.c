/* SPDX-License-Identifier: MIT */
/* The part of video decoding that does not depend on the codec. */
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "decoder.h"
#include "stream.h"

#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_math.h"

struct umd_decoder {
   const struct umd_codec *codec;
   void *state; /* Of the codec */
   struct umd_decode_surfaces surfaces;
};

/* Programs take the first one that they know. */
static const struct { unsigned decoder; const struct umd_codec *codec; } codecs[] = {
   {UMD_MPEG2_MOTION, &umd_mpeg2_motion},
   {UMD_MPEG2_SLICES, &umd_mpeg2_slices},
   {UMD_H264, &umd_h264},
   {UMD_VC1, &umd_vc1},
   {UMD_VC1_MACROBLOCKS, &umd_vc1_macroblocks},
   {UMD_WMV9_MACROBLOCKS, &umd_wmv9_macroblocks},
};

/* The one of these decoders with this ID, or NULL */
static const struct umd_codec *find_codec(const GUID *id, unsigned decoders)
{
   for (unsigned i = 0; id && i < ARRAY_SIZE(codecs); i++)
      if (decoders & codecs[i].decoder && IsEqualGUID(id, codecs[i].codec->id)) return codecs[i].codec;
   return NULL;
}

/* ---- Decoding ---- */

struct umd_decoder *umd_decoder_create(struct umd_runtime *rt, struct pipe_screen *screen, const GUID *id)
{
   const struct umd_codec *codec = find_codec(id, ~0u);
   struct umd_decoder *d = codec ? calloc(1, sizeof(*d)) : NULL;
   if (!d) return NULL;
   d->codec = codec;
   d->state = codec->create(rt, screen);
   if (d->state) return d;
   free(d);
   return NULL;
}

void umd_decoder_destroy(struct umd_decoder *d)
{
   d->codec->destroy(d->state);
   free(d);
}

/* Without a target of the right format, there is none, and the functions below refuse to draw. */
void umd_decoder_target(struct umd_decoder *d, struct umd_yuv *s)
{
   d->surfaces.target = s && umd_yuv_has_format(s, d->codec->format) ? s : NULL;
}

void umd_decoder_surfaces(struct umd_decoder *d, struct umd_yuv *const *list, unsigned count)
{
   for (unsigned i = 0; i < MIN2(count, UMD_DECODE_SURFACES); i++)
      if (!d->surfaces.list[i] && list[i] && umd_yuv_has_format(list[i], d->codec->format)) d->surfaces.list[i] = list[i];
}

void umd_decoder_begin(struct umd_decoder *d) { d->codec->begin(d->state); }

void umd_decoder_forget(struct umd_decoder *d, const struct umd_yuv *s)
{
   if (d->surfaces.target == s) d->surfaces.target = NULL;
   for (unsigned i = 0; i < UMD_DECODE_SURFACES; i++)
      if (d->surfaces.list[i] == s) d->surfaces.list[i] = NULL;
   if (d->codec->forget) d->codec->forget(d->state, s);
}

HRESULT umd_decoder_execute(struct umd_decoder *d, const struct umd_decode_data *data, unsigned count)
{
   return d->codec->execute(d->state, &d->surfaces, data, count);
}

HRESULT umd_decoder_end(struct umd_decoder *d)
{
   if (!d->codec->end) return S_OK;
   if (!d->surfaces.target) return E_INVALIDARG;
   const bool done = d->codec->end(d->state, &d->surfaces);
   /* Some programs end a picture twice, and it must not be drawn again then. */
   d->codec->begin(d->state);
   return done ? S_OK : D3DERR_DRIVERINTERNALERROR;
}

HRESULT umd_decoder_extension(struct umd_decoder *d, unsigned function, void *out, unsigned bytes)
{
   enum { REPORT_STATUS = 7 }; /* DXVA_STATUS_REPORTING_FUNCTION in dxva.h */
   if (!d->codec->report || function != REPORT_STATUS || !out) return E_INVALIDARG;
   d->codec->report(d->state, out, bytes / UMD_REPORT_BYTES);
   return S_OK;
}

const struct umd_decode_data *umd_decode_find(const struct umd_decode_data *data, unsigned count, D3DDDIFORMAT type)
{
   while (count--)
      if (data[count].type == type) return &data[count];
   return NULL;
}

/* ---- Capabilities ---- */

D3DDDIFORMAT umd_decoder_format(const GUID *id, unsigned decoders)
{
   const struct umd_codec *codec = find_codec(id, decoders);
   return codec ? codec->format : D3DDDIFMT_UNKNOWN;
}

/* The size of a video in macroblocks. Interlaced ones need an even number of rows. */
struct size { unsigned columns, rows; };

static struct size size_of(const DXVADDI_VIDEODESC *video)
{
   return (struct size){(video->SampleWidth + 15) / 16, align(video->SampleHeight, 32) / 16};
}

/* The decoder for a video, or NULL if there is none for this size */
static const struct umd_codec *codec_for(const DXVADDI_DECODEINPUT *in, unsigned decoders)
{
   const struct umd_codec *codec = in ? find_codec(in->pGuid, decoders) : NULL;
   if (!codec) return NULL;
   const struct size s = size_of(&in->VideoDesc);
   return s.columns && s.rows && s.columns <= codec->max_columns && s.rows <= codec->max_rows &&
          s.columns * s.rows <= codec->max_macroblocks ? codec : NULL;
}

static unsigned count_buffers(const struct umd_codec *codec)
{
   unsigned n = 0;
   while (codec && n < ARRAY_SIZE(codec->buffers) && codec->buffers[n].bytes) n++;
   return n;
}

bool umd_decoder_caps(const D3DDDIARG_GETCAPS *arg, unsigned decoders)
{
   switch (arg->Type) {
   case D3DDDICAPS_GETDECODEGUIDCOUNT:
      return umd_give_count(arg, util_bitcount(decoders));
   case D3DDDICAPS_GETDECODEGUIDS: {
      GUID ids[ARRAY_SIZE(codecs)];
      unsigned n = 0;
      for (unsigned i = 0; i < ARRAY_SIZE(codecs); i++)
         if (decoders & codecs[i].decoder) ids[n++] = *codecs[i].codec->id;
      return umd_give(arg, ids, n * sizeof(GUID));
   }
   case D3DDDICAPS_GETDECODERTFORMATCOUNT:
      return umd_give_count(arg, find_codec(arg->pInfo, decoders) != NULL);
   case D3DDDICAPS_GETDECODERTFORMATS: {
      const D3DDDIFORMAT target = umd_decoder_format(arg->pInfo, decoders);
      return umd_give(arg, &target, sizeof(target));
   }
   case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT:
      return umd_give_count(arg, count_buffers(codec_for(arg->pInfo, decoders)));
   case D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFO: {
      const DXVADDI_DECODEINPUT *in = arg->pInfo;
      const struct umd_codec *codec = codec_for(in, decoders);
      const struct size s = codec ? size_of(&in->VideoDesc) : (struct size){0};
      const unsigned n = count_buffers(codec);
      DXVADDI_DECODEBUFFERINFO info[ARRAY_SIZE(codec->buffers)] = {0};
      for (unsigned i = 0; i < n; i++) {
         const struct umd_decode_buffer *b = &codec->buffers[i];
         info[i] = (DXVADDI_DECODEBUFFERINFO){
            .CompressedBufferType = b->type, .CreationWidth = b->bytes * (b->unit == UMD_PER_MACROBLOCK ? s.columns : 1),
            .CreationHeight = b->height * (b->unit == UMD_PER_PICTURE ? 1 : s.rows), .CreationPool = D3DDDIPOOL_SYSTEMMEM,
         };
      }
      return umd_give(arg, info, n * sizeof(info[0]));
   }
   case D3DDDICAPS_GETDECODECONFIGURATIONCOUNT:
      return umd_give_count(arg, codec_for(arg->pInfo, decoders) != NULL);
   case D3DDDICAPS_GETDECODECONFIGURATIONS: {
      const struct umd_codec *codec = codec_for(arg->pInfo, decoders);
      DXVADDI_CONFIGPICTUREDECODE settings = {0};
      if (codec) settings = codec->settings;
      settings.guidConfigBitstreamEncryption = settings.guidConfigMBcontrolEncryption = settings.guidConfigResidDiffEncryption =
         DXVADDI_NoEncrypt;
      return umd_give(arg, &settings, codec ? sizeof(settings) : 0);
   }
   default:
      return false;
   }
}
