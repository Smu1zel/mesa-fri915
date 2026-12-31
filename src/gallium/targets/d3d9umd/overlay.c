/* SPDX-License-Identifier: MIT */
/* The hardware overlay for Direct3D 9 (D3DSWAPEFFECT_OVERLAY) and DirectDraw. The kernel driver
 * knows the registers. This part says what to show, and works out the colors. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "overlay.h"
#include "util/macros.h"
#include "i915/wddm/settings.h"

struct umd_overlay {
   struct umd_runtime *rt;
   D3DKMT_HANDLE kernel;
   struct umd_overlay_surface shown;
   RECT to, from;
   D3DDDI_OVERLAYCOLORCONTROLS colors;
};

#define FOURCC(a, b, c, d) ((D3DDDIFORMAT)((a) | (b) << 8 | (c) << 16 | (UINT)(d) << 24))

enum { MAX_WIDTH = 2048, MAX_HEIGHT = 2046 };
/* D3DOVERLAYCAPS_, which not every d3d9caps.h has */
enum { FULLRANGE_RGB = 1, BT601 = 4, STRETCH = 0x40 | 0x80 };

/* The chip knows no format with both colors in one plane, such as NV12, and only the colors of
 * BT.601. Direct3D wants RGB from 16 to 235, so only DirectDraw can use that. */
bool umd_overlay_format(D3DDDIFORMAT f)
{
   return f == FOURCC('Y', 'U', 'Y', '2') || f == FOURCC('U', 'Y', 'V', 'Y') || f == FOURCC('Y', 'V', '1', '2') ||
          f == FOURCC('I', 'M', 'C', '3') || f == D3DDDIFMT_X8R8G8B8;
}

bool umd_overlay_caps(const D3DDDIARG_GETCAPS *arg, HRESULT *hr)
{
   *hr = S_OK;
   if (arg->Type == D3DDDICAPS_CHECKOVERLAYSUPPORT) {
      const DDICHECKOVERLAYSUPPORTINPUT *in = arg->pInfo;
      const bool rgb = in->OverlayFormat == D3DDDIFMT_X8R8G8B8;
      const D3DOVERLAYCAPS caps = {
         .Caps = STRETCH | (rgb ? FULLRANGE_RGB : BT601),
         .MaxOverlayDisplayWidth = in->DisplayWidth, .MaxOverlayDisplayHeight = in->DisplayHeight,
      };
      memset(arg->pData, 0, arg->DataSize);
      if (!umd_overlay_format(in->OverlayFormat)) *hr = D3DDDIERR_UNSUPPORTEDOVERLAYFORMAT;
      else if (in->OverlayWidth > MAX_WIDTH || in->OverlayHeight > MAX_HEIGHT || in->DisplayRotation > D3DDDI_ROTATION_IDENTITY)
         *hr = D3DDDIERR_UNSUPPORTEDOVERLAY;
      else memcpy(arg->pData, &caps, MIN2(arg->DataSize, sizeof(caps)));
      return true;
   }
   if (arg->Type == D3DDDICAPS_DDRAW_MODE_SPECIFIC && arg->DataSize >= sizeof(DDRAW_MODE_SPECIFIC_CAPS)) {
      DDRAW_MODE_SPECIFIC_CAPS *c = arg->pData;
      *c = (DDRAW_MODE_SPECIFIC_CAPS){
         .Head = c->Head,
         .Caps = MODE_CAPS_OVERLAY | MODE_CAPS_OVERLAYSTRETCH | MODE_CAPS_CANBOBINTERLEAVED | MODE_CAPS_CANFLIPODDEVEN |
                 MODE_CAPS_COLORCONTROLOVERLAY,
         .CKeyCaps = MODE_CKEYCAPS_DESTOVERLAY | MODE_CKEYCAPS_DESTOVERLAYYUV,
         .FxCaps = MODE_FXCAPS_OVERLAYSHRINKX | MODE_FXCAPS_OVERLAYSHRINKY | MODE_FXCAPS_OVERLAYSTRETCHX |
                   MODE_FXCAPS_OVERLAYSTRETCHY,
         .MaxVisibleOverlays = 1, .MinOverlayStretch = 500, .MaxOverlayStretch = 32000, /* In 1/1000 */
      };
      return true;
   }
   return false;
}

/* Units of DirectDraw: 0.01 IRE from black to white, 1/10000 and degrees */
const D3DDDI_OVERLAYCOLORCONTROLS umd_overlay_colors = {
   .BrightnessSetting = 750, .ContrastSetting = 10000, .HueSetting = 0, .SaturationSetting = 10000,
   .ColorEnableSetting = 1,
   .Flags = {{.Brightness = 1, .Contrast = 1, .Hue = 1, .Saturation = 1, .ColorEnable = 1}},
};

static int whole(double v, int low, int high) { return v < low ? low : v > high ? high : (int)floor(v + 0.5); }

/* Video has black at 16 and white at 235. Luma becomes Y * contrast / 64 + brightness, and the
 * colors are turned and multiplied by sine and cosine in 1/128. The cosine has no sign, so they
 * turn by a quarter at most. */
static void set_colors(struct umd_overlay *o)
{
   IGFX_OVERLAY *l = &o->shown.layout;
   if (l->Format == IGFX_OVERLAY_RGB32) {
      l->Luma = 64 << 18;
      l->Chroma = 128;
      return;
   }
   const D3DDDI_OVERLAYCOLORCONTROLS *c = &o->colors;
   const struct fri915_video_colors user = fri915_video_colors(); /* These come after those of the program. */
   const double contrast = c->ContrastSetting / 10000.0 * user.contrast;
   const double turn = CLAMP(c->HueSetting + user.hue, -90, 90) * 3.14159265358979 / 180;
   const double strength = c->ColorEnableSetting ? 128 * 255 / 224.0 * contrast * c->SaturationSetting / 10000 * user.saturation : 0;
   const double light = (c->BrightnessSetting - umd_overlay_colors.BrightnessSetting) * 255 / 10000.0 * user.contrast +
                        user.brightness * 255 / 219;
   l->Luma = whole(64 * 255 / 219.0 * contrast, 0, 511) << 18 |
             (whole(light - 16 * 255 / 219.0 * contrast, -128, 127) & 0xff);
   l->Chroma = (whole(sin(turn) * strength, -1024, 1023) & 0x7ff) << 16 | (whole(cos(turn) * strength, 0, 1023));
}

static void take_surface(struct umd_overlay *o, const struct umd_overlay_surface *s, unsigned flags, unsigned key)
{
   o->shown = *s;
   o->shown.layout.Magic = IGFX_OVERLAY_MAGIC;
   o->shown.layout.Flags = flags;
   o->shown.layout.Key = key;
   set_colors(o);
}

static void take_info(struct umd_overlay *o, const struct umd_overlay_surface *s, const D3DDDI_OVERLAYINFO *info)
{
   /* A program that flips fields says which one it shows. */
   const unsigned fields = IGFX_OVERLAY_TOP | IGFX_OVERLAY_BOTTOM, old = o->shown.layout.Flags & fields;
   take_surface(o, s, (info->Flags.DstColorKey ? IGFX_OVERLAY_KEY : 0) |
                         (!info->Flags.Bob || !info->Flags.Interleaved ? 0 : old ? old : IGFX_OVERLAY_TOP),
                info->DstColorKeyLow);
   o->to = info->DstRect;
   o->from = info->SrcRect;
}

HRESULT umd_overlay_create(struct umd_runtime *rt, unsigned source, const struct umd_overlay_surface *s,
                           const D3DDDI_OVERLAYINFO *info, const D3DDDI_OVERLAYCOLORCONTROLS *colors,
                           struct umd_overlay **out)
{
   struct umd_overlay *o = calloc(1, sizeof(*o));
   if (!o) return E_OUTOFMEMORY;
   o->rt = rt;
   o->colors = *colors;
   take_info(o, s, info);
   const HRESULT hr = umd_runtime_create_overlay(rt, source, s->handle, &o->to, &o->from, &o->shown.layout, &o->kernel);
   if (FAILED(hr)) free(o);
   else *out = o;
   return hr;
}

static HRESULT update(struct umd_overlay *o)
{
   return umd_runtime_update_overlay(o->rt, o->kernel, o->shown.handle, &o->to, &o->from, &o->shown.layout);
}

HRESULT umd_overlay_update(struct umd_overlay *o, const struct umd_overlay_surface *s, const D3DDDI_OVERLAYINFO *info)
{
   take_info(o, s, info);
   return update(o);
}

HRESULT umd_overlay_flip(struct umd_overlay *o, const struct umd_overlay_surface *s, D3DDDI_FLIPOVERLAYFLAGS flags)
{
   unsigned f = o->shown.layout.Flags;
   if (flags.Even || flags.Odd)
      f = (f & ~(IGFX_OVERLAY_TOP | IGFX_OVERLAY_BOTTOM)) | (flags.Even ? IGFX_OVERLAY_TOP : IGFX_OVERLAY_BOTTOM);
   take_surface(o, s, f, o->shown.layout.Key);
   return umd_runtime_flip_overlay(o->rt, o->kernel, s->handle, &o->shown.layout);
}

void umd_overlay_change_colors(D3DDDI_OVERLAYCOLORCONTROLS *o, const D3DDDI_OVERLAYCOLORCONTROLS *c)
{
   if (c->Flags.Brightness) o->BrightnessSetting = CLAMP(c->BrightnessSetting, 0, 10000);
   if (c->Flags.Contrast) o->ContrastSetting = CLAMP(c->ContrastSetting, 0, 20000);
   if (c->Flags.Hue) o->HueSetting = CLAMP(c->HueSetting, -180, 180);
   if (c->Flags.Saturation) o->SaturationSetting = CLAMP(c->SaturationSetting, 0, 20000);
   if (c->Flags.ColorEnable) o->ColorEnableSetting = c->ColorEnableSetting != 0;
}

HRESULT umd_overlay_set_colors(struct umd_overlay *o, const D3DDDI_OVERLAYCOLORCONTROLS *c)
{
   o->colors = *c;
   set_colors(o);
   return update(o);
}

HRESULT umd_overlay_destroy(struct umd_overlay *o)
{
   const HRESULT hr = umd_runtime_destroy_overlay(o->rt, o->kernel);
   free(o);
   return hr;
}
