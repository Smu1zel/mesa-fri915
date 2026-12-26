/* SPDX-License-Identifier: MIT */
#pragma once
#include "runtime.h"

/* The hardware overlay: the display shows a surface on top of the picture, with its own scaling
 * and colors. There is only one. Needs ddi.h, like runtime.h. */

struct umd_overlay;

bool umd_overlay_format(D3DDDIFORMAT format);
/* False if the question is about something else, otherwise the answer is in hr. */
bool umd_overlay_caps(const D3DDDIARG_GETCAPS *arg, HRESULT *hr);

/* A surface with its description in Format, Width, Height, Pitch, and what color planes need */
struct umd_overlay_surface {
   D3DKMT_HANDLE handle;
   IGFX_OVERLAY layout;
};

HRESULT umd_overlay_create(struct umd_runtime *, unsigned source, const struct umd_overlay_surface *,
                           const D3DDDI_OVERLAYINFO *, const D3DDDI_OVERLAYCOLORCONTROLS *, struct umd_overlay **);
HRESULT umd_overlay_update(struct umd_overlay *, const struct umd_overlay_surface *, const D3DDDI_OVERLAYINFO *);
HRESULT umd_overlay_flip(struct umd_overlay *, const struct umd_overlay_surface *, D3DDDI_FLIPOVERLAYFLAGS);
HRESULT umd_overlay_set_colors(struct umd_overlay *, const D3DDDI_OVERLAYCOLORCONTROLS *);
HRESULT umd_overlay_destroy(struct umd_overlay *);

/* The colors belong to a surface, because programs set them before they show it. */
extern const D3DDDI_OVERLAYCOLORCONTROLS umd_overlay_colors;
void umd_overlay_change_colors(D3DDDI_OVERLAYCOLORCONTROLS *, const D3DDDI_OVERLAYCOLORCONTROLS *change);
