// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>

// What the user has chosen in the control panel of Fri915, for videos and for 3D programs. The
// panel writes it to the registry, and the Direct3D and OpenGL drivers read it here.

// Changes the colors of videos, on top of what the program itself asks for.
struct fri915_video_colors {
   float brightness; // Added to luma that reaches from 16 to 235
   float contrast, saturation; // Factors
   float hue; // In degrees
};

// Filters for videos, from 0 for none to 1
struct fri915_video_filters {
   float noise, sharpness;
   bool film; // Look for film in interlaced videos
};

// These follow changes within half a second, so they have to be called for every picture. A program
// that shows videos may call them from any thread.
struct fri915_video_colors fri915_video_colors(void);
struct fri915_video_filters fri915_video_filters(void);

enum fri915_vsync { FRI915_VSYNC_PROGRAM, FRI915_VSYNC_OFF, FRI915_VSYNC_ON, FRI915_VSYNC_COUNT };

struct fri915_3d_settings {
   enum fri915_vsync vsync;
   unsigned anisotropy; // 0 if the program decides, 1 for none, otherwise 2 to 16
};

// For this program. Read only once, so a change takes effect when the program starts again.
struct fri915_3d_settings fri915_3d_settings(void);