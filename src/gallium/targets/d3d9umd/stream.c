/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "stream.h"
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
