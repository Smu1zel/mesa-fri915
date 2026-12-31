/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "stream.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "i915/wddm/driver.h"

void umd_stream_start(struct umd_stream *s) { s->nr_relocs = s->nr_handles = 0; }

unsigned umd_stream_slot(struct umd_stream *s, struct umd_memory *memory, bool write)
{
   const i915_handle handle = umd_memory_handle(memory);
   unsigned i = 0;
   while (i < s->nr_handles && s->handles[i] != handle) i++;
   if (i == s->nr_handles) {
      assert(i < UMD_STREAM_BUFFERS);
      s->handles[s->nr_handles++] = handle;
      s->written[i] = 0;
   }
   s->written[i] |= write;
   return i;
}

void umd_stream_reloc(struct umd_stream *s, unsigned word, unsigned slot, unsigned offset, bool write)
{
   assert(s->nr_relocs < I915_MAX_STATE_RELOCS && (!s->nr_relocs || s->relocs[s->nr_relocs - 1].word < word));
   s->words[word] = 0;
   s->relocs[s->nr_relocs++] = (struct i915_reloc){word, slot, offset, write};
}

bool umd_stream_submit(struct umd_stream *s, unsigned commands, unsigned state_words)
{
   return s->io->submit_state(s->io->device, s->words, commands, state_words, s->relocs, s->nr_relocs, s->handles,
                              s->written, s->nr_handles) != 0;
}

bool umd_stream_submit_bitstream(struct umd_stream *s, unsigned commands)
{
   return s->io->submit_bitstream &&
          s->io->submit_bitstream(s->io->device, s->words, commands, s->relocs, s->nr_relocs, s->handles, s->written,
                                  s->nr_handles) != 0;
}

unsigned umd_stream_set_up(struct umd_stream *s, bool picture, unsigned unit, unsigned lines, unsigned constants,
                           unsigned constant_lines, int data)
{
   const uint32_t setup[] = {
      0x79050004, 0xe0040000, 0, 0, 0, 0, /* 3DSTATE_DEPTH_BUFFER without one */
      0x02000000, /* MI_FLUSH */
      0x69040001, /* PIPELINE_SELECT */
      0x61010004, 1, 0, 1, 0, 0, /* STATE_BASE_ADDRESS */
      0, 0, /* The next command must not cross a boundary of 16 words. */
      0x60003001, 0, lines << 10 | (uint32_t)(lines + constant_lines) << 20, /* URB_FENCE */
      0x70000001, 0, 0, /* MEDIA_STATE_POINTERS */
      0x60010000, (constant_lines - 1) << 4 | 1, /* CS_URB_STATE */
      0x60020100, 0, /* CONSTANT_BUFFER */
   };
   memcpy(s->words, setup, sizeof(setup));
   umd_stream_reloc(s, 10, I915_BUFFER_STATE, 1, false);
   if (data >= 0) umd_stream_reloc(s, 11, data, 1, false);
   if (picture) umd_stream_reloc(s, 20, I915_BUFFER_STATE, 1, false);
   umd_stream_reloc(s, 21, I915_BUFFER_STATE, unit, false);
   umd_stream_reloc(s, 25, I915_BUFFER_STATE, constants | (constant_lines - 1), false);
   return ARRAY_SIZE(setup);
}

unsigned umd_stream_jump(struct umd_stream *s, unsigned word, unsigned slot, unsigned offset)
{
   s->words[word] = 0x18800180; /* MI_BATCH_BUFFER_START */
   umd_stream_reloc(s, word + 1, slot, offset, false);
   return word + 2;
}

void umd_stream_program(struct umd_stream *s, unsigned word, unsigned slot, const struct umd_program *p)
{
   umd_stream_reloc(s, word, slot, p->start | (p->registers / 8 - 1), false);
   s->words[word + 1] = p->count << 26 | p->first << 20;
   s->words[word + 3] = p->table;
}

void umd_stream_surface(struct umd_stream *s, unsigned word, const struct umd_plane *p)
{
   const bool field = p->structure != IGFX_VIDEO_FRAME;
   s->words[word] = 1u << 29 /* 2D */ | (uint32_t)p->format << 18 |
                    (field ? 1 << 12 /* Every other row */ | (p->structure == IGFX_VIDEO_BOTTOM) << 11 : 0);
   umd_stream_reloc(s, word + 1, umd_stream_slot(s, p->memory, p->write), p->offset, p->write);
   s->words[word + 2] = ((p->rows >> field) - 1) << 19 | (p->width - 1) << 6;
   s->words[word + 3] = (p->pitch - 1) << 3;
}

struct umd_memory *umd_upload(struct umd_uploads *u, struct umd_runtime *rt, struct pipe_screen *screen, const void *data,
                              unsigned bytes)
{
   const unsigned i = u->next;
   u->next = (i + 1) % UMD_UPLOADS;
   if (u->sizes[i] < bytes) {
      umd_memory_destroy(u->memory[i]);
      u->sizes[i] = align(bytes + bytes / 2, 65536);
      u->memory[i] = umd_memory_create(screen, u->sizes[i], 4096, rt, NULL);
      if (!u->memory[i]) u->sizes[i] = 0;
   }
   void *to = u->memory[i] ? umd_memory_map(u->memory[i], true) : NULL;
   if (!to) return NULL;
   memcpy(to, data, bytes);
   umd_memory_unmap(u->memory[i]);
   return u->memory[i];
}

void umd_uploads_destroy(struct umd_uploads *u)
{
   for (unsigned i = 0; i < UMD_UPLOADS; i++) umd_memory_destroy(u->memory[i]);
}

bool umd_programs_write(struct umd_programs *p, struct umd_runtime *rt, struct pipe_screen *screen, const void *words,
                        unsigned bytes)
{
   const struct i915_transport *io = fri915_screen_transport(screen);
   const unsigned resets = io->resets ? *io->resets : 0;
   if (p->memory && p->resets == resets) return true;
   if (!p->memory) p->memory = umd_memory_create(screen, bytes, 4096, rt, NULL);
   void *to = p->memory ? umd_memory_map(p->memory, true) : NULL;
   if (!to) return false;
   memcpy(to, words, bytes);
   umd_memory_unmap(p->memory);
   p->resets = resets;
   return true;
}

bool umd_grow(void **array, unsigned *max, unsigned count, size_t size)
{
   if (count <= *max) return true;
   const unsigned room = count + count / 2;
   void *p = realloc(*array, room * size);
   if (!p) return false;
   *array = p;
   *max = room;
   return true;
}

bool umd_bytes_add(struct umd_bytes *b, const void *data, unsigned bytes)
{
   if (bytes > (64u << 20) - b->count || !umd_grow((void **)&b->data, &b->max, b->count + bytes, 1)) return false;
   if (bytes) memcpy(b->data + b->count, data, bytes);
   b->count += bytes;
   return true;
}

struct umd_work *umd_works_next(struct umd_works *all, struct umd_runtime *rt, struct pipe_screen *screen, unsigned command_bytes,
                                unsigned data_bytes)
{
   struct umd_work *w = &all->list[all->next];
   all->next = (all->next + 1) % UMD_WORKS;
   if (!w->commands) w->commands = umd_memory_create(screen, command_bytes, 4096, rt, NULL);
   if (!w->data) w->data = umd_memory_create(screen, data_bytes, 4096, rt, NULL);
   if (!w->commands || !w->data) return NULL;
   struct umd_memory *const both[] = {w->commands, w->data};
   for (unsigned i = 0; i < ARRAY_SIZE(both); i++) {
      if (!umd_memory_map(both[i], true)) return NULL; /* Mapping waits. */
      umd_memory_unmap(both[i]);
   }
   return w;
}

void umd_works_drop(struct umd_works *all)
{
   for (unsigned i = 0; i < UMD_WORKS; i++) {
      umd_memory_destroy(all->list[i].commands);
      umd_memory_destroy(all->list[i].data);
   }
   memset(all, 0, sizeof(*all));
}

void umd_reports_add(struct umd_reports *r, struct umd_runtime *rt, const void *status)
{
   if (r->last - r->first == UMD_REPORTS) r->first++;
   memcpy(r->list[r->last % UMD_REPORTS].status, status, UMD_REPORT_BYTES);
   r->list[r->last++ % UMD_REPORTS].sequence = umd_runtime_sequence(rt);
}

void umd_reports_read(struct umd_reports *r, struct umd_runtime *rt, void *list, unsigned count)
{
   memset(list, 0, count * UMD_REPORT_BYTES);
   for (unsigned i = 0; i < count && r->first != r->last; i++, r->first++) {
      if (!umd_runtime_passed(rt, r->list[r->first % UMD_REPORTS].sequence)) break;
      memcpy((uint8_t *)list + i * UMD_REPORT_BYTES, r->list[r->first % UMD_REPORTS].status, UMD_REPORT_BYTES);
   }
}
