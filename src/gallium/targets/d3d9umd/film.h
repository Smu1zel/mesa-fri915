/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>

/* Finds film in interlaced video. Film has 24 pictures per second, which 60 fields can only show if they repeat some of them (3:2 pulldown), or
 * 25, which are two fields each. The two fields that come from the same picture of the film make a whole frame again, without calculating any
 * rows. This file only knows how many samples differ, which video.c lets the GPU count. */

/* How many samples of a frame of the video differ. "First" is the field that comes first on the screen. */
struct umd_film_counts {
   unsigned changed[2];  /* Between the first fields of this frame and the one before, and between the second ones */
   unsigned own;         /* Samples that look like the teeth of a comb if both fields of this frame are put together */
   unsigned crossed;     /* The same for the first field of this frame and the second one of the frame before */
};

enum umd_film_pattern {
   UMD_FILM_NONE,
   UMD_FILM_32,          /* Every fifth field is a repeated one. The phase tells where the five frames of this pattern begin. */
   UMD_FILM_22,          /* Both fields of a frame belong together. */
   UMD_FILM_22_CROSSED,  /* The first field belongs to the second one of the frame before. */
};

enum { UMD_FILM_HISTORY = 10 }; /* In frames. That is two turns of the longer pattern. */

struct umd_film {
   enum umd_film_pattern pattern;
   unsigned phase, small; /* Fewer changes than this are none. */
   unsigned last, count;
   struct umd_film_counts list[UMD_FILM_HISTORY]; /* By the number of the frame */
};

/* Takes the counts for the frame with this number, out of so many samples. Numbers may be left out, but only go up. */
void umd_film_add(struct umd_film *, unsigned number, const struct umd_film_counts *, unsigned samples);

/* Where the two fields of a picture are */
enum umd_film_source {
   UMD_FILM_UNKNOWN,     /* This is no film. */
   UMD_FILM_THIS,        /* Both are in this frame. */
   UMD_FILM_BEFORE,      /* Both are in the frame before. */
   UMD_FILM_CROSSED,     /* The first field of this frame, and the second one of the frame before */
};

/* What to show during the time of the first or the second field of this frame */
enum umd_film_source umd_film_source(const struct umd_film *, unsigned number, bool second);
