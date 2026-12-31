/* SPDX-License-Identifier: MIT */
/* With 3:2 pulldown, four pictures of a film, A to D, become five frames of video. The fields are in the order of the screen here:
 *
 *    position    0     1     2     3     4
 *    fields     A A   B B   B C   C D   D D
 *
 * The first field at position 2 repeats the one at position 1, and the second field at position 4 repeats the one at position 3. Nothing else
 * repeats, so this shows where the pattern is. */
#include <string.h>
#include "film.h"

enum { FRAMES = 5 };

/* Differences in fewer samples than one of this many can be noise. */
enum { NOISE = 200 };

static const struct umd_film_counts *counts_of(const struct umd_film *f, unsigned number) { return &f->list[number % UMD_FILM_HISTORY]; }

static unsigned position(unsigned number, unsigned phase) { return (number + FRAMES - phase) % FRAMES; }

static bool is_repeated(unsigned position, unsigned field) { return position == (field ? 4 : 2); }

/* Whether the first field of a frame belongs to the frame before */
static bool is_crossed(enum umd_film_pattern pattern, unsigned position)
{
   return pattern == UMD_FILM_22_CROSSED || (pattern == UMD_FILM_32 && (position == 2 || position == 3));
}

/* Whether a frame contradicts the pattern. After a cut in the video, another one may begin. */
static bool contradicts(const struct umd_film *f, unsigned number, unsigned samples)
{
   const struct umd_film_counts *c = counts_of(f, number);
   const unsigned at = position(number, f->phase);
   for (unsigned field = 0; f->pattern == UMD_FILM_32 && field < 2; field++)
      if (is_repeated(at, field) && c->changed[field] > f->small) return true;
   const bool crossed = is_crossed(f->pattern, at);
   return (crossed ? c->crossed : c->own) > (crossed ? c->own : c->crossed) * 2 + samples / NOISE;
}

static bool find_32(struct umd_film *f, unsigned samples)
{
   for (unsigned phase = 0; phase < FRAMES; phase++) {
      unsigned most = 0, sum = 0, n = 0;
      for (unsigned i = 0; i < UMD_FILM_HISTORY; i++)
         for (unsigned field = 0; field < 2; field++) {
            const unsigned changed = counts_of(f, f->last - i)->changed[field];
            if (is_repeated(position(f->last - i, phase), field)) {
               if (changed > most) most = changed;
            } else {
               sum += changed;
               n++;
            }
         }
      if (sum / n <= samples / NOISE || most * 4 > sum / n) continue;
      f->pattern = UMD_FILM_32;
      f->phase = phase;
      f->small = sum / n / 4;
      return true;
   }
   return false;
}

static bool find_22(struct umd_film *f, unsigned samples)
{
   for (unsigned crossed = 0; crossed < 2; crossed++) {
      unsigned right = 0, wrong = 0;
      bool every = true;
      for (unsigned i = 0; i < UMD_FILM_HISTORY; i++) {
         const struct umd_film_counts *c = counts_of(f, f->last - i);
         const unsigned a = crossed ? c->crossed : c->own, b = crossed ? c->own : c->crossed;
         right += a;
         wrong += b;
         every &= a <= b + samples / NOISE;
      }
      if (!every || wrong <= right * 3 || wrong / UMD_FILM_HISTORY <= samples / NOISE) continue;
      f->pattern = crossed ? UMD_FILM_22_CROSSED : UMD_FILM_22;
      return true;
   }
   return false;
}

void umd_film_add(struct umd_film *f, unsigned number, const struct umd_film_counts *c, unsigned samples)
{
   if (f->count && number != f->last + 1) f->count = 0;
   f->list[number % UMD_FILM_HISTORY] = *c;
   f->last = number;
   if (f->pattern && contradicts(f, number, samples)) {
      f->pattern = UMD_FILM_NONE;
      f->count = 0; /* The frames before belong to something else. */
   }
   if (f->count < UMD_FILM_HISTORY) f->count++;
   if (!f->pattern && f->count == UMD_FILM_HISTORY && !find_32(f, samples)) find_22(f, samples);
}

enum umd_film_source umd_film_source(const struct umd_film *f, unsigned number, bool second)
{
   if (!f->pattern) return UMD_FILM_UNKNOWN;
   const unsigned at = position(number, f->phase);
   if (is_crossed(f->pattern, at)) return UMD_FILM_CROSSED;
   /* The second field at position 2 has a picture that is only complete with the next frame. So the picture before it stays longer, and those at
    * positions 0 and 1 start one field later, which gives every picture two or three fields again. */
   return f->pattern == UMD_FILM_32 && at < 2 && !second ? UMD_FILM_BEFORE : UMD_FILM_THIS;
}
