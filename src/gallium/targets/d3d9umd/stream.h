/* SPDX-License-Identifier: MIT */
#pragma once
#include "memory.h"
#include "i915/wddm/transport.h"

/* Command streams that the video decoders of the 4 series write by themselves, without the help of a Gallium
 * driver. Needs ddi.h, like runtime.h.
 *
 * A stream consists of commands, the tables that they point to, and the relocations of both. The kernel driver
 * wants the relocations in the order of the words that they change, and Windows wants every allocation only
 * once, so the callers write the words in order and get the number of an allocation from umd_stream_slot. */
enum { UMD_STREAM_BUFFERS = 48 };

struct umd_stream {
   const struct i915_transport *io;
   uint32_t words[I915_MAX_STATE_WORDS];
   struct i915_reloc relocs[I915_MAX_STATE_RELOCS];
   unsigned nr_relocs;
   i915_handle handles[UMD_STREAM_BUFFERS];
   uint8_t written[UMD_STREAM_BUFFERS];
   unsigned nr_handles;
};

void umd_stream_start(struct umd_stream *);
unsigned umd_stream_slot(struct umd_stream *, struct umd_memory *, bool write);
/* The slot may also be I915_BUFFER_STATE, for the tables of the stream itself. */
void umd_stream_reloc(struct umd_stream *, unsigned word, unsigned slot, unsigned offset, bool write);
/* Commands for the 3D engine. The tables follow them in the words. */
bool umd_stream_submit(struct umd_stream *, unsigned commands, unsigned state_words);
/* Commands for the bitstream engine */
bool umd_stream_submit_bitstream(struct umd_stream *, unsigned commands);

/* The first commands of a stream for the 3D engine that runs programs in its media pipeline. Returns how many words they take. The
 * kernel driver only takes a stream that sets up everything by itself. The places in the tables are in bytes, and the state of
 * the picture is at their start if there is one. The lines are those of the chip's buffer for what the programs get: first the
 * entries, and then the constants. The data that the commands name may be in a buffer with this slot, or it is -1. */
unsigned umd_stream_set_up(struct umd_stream *, bool picture, unsigned unit, unsigned lines, unsigned constants,
                           unsigned constant_lines, int data);

/* The last buffers with compressed data. The chip still reads them while the next picture is prepared. */
enum { UMD_UPLOADS = 6 };

struct umd_uploads {
   struct umd_memory *memory[UMD_UPLOADS];
   unsigned sizes[UMD_UPLOADS], next;
};

/* Copies the data to memory that the chip can read. */
struct umd_memory *umd_upload(struct umd_uploads *, struct umd_runtime *, struct pipe_screen *, const void *data,
                              unsigned bytes);
void umd_uploads_destroy(struct umd_uploads *);

/* Programs in memory of the chip */
struct umd_programs {
   struct umd_memory *memory;
   unsigned resets; /* The number of resets of the chip when the programs were written */
};

/* Does nothing if they are still there. A reset empties all buffers, so they have to be written again after one. */
bool umd_programs_write(struct umd_programs *, struct umd_runtime *, struct pipe_screen *, const void *words,
                        unsigned bytes);

/* Makes room for more in an array. */
bool umd_grow(void **array, unsigned *max, unsigned count, size_t size);

/* What the driver remembers of finished pictures for a program that asks late. The oldest ones are lost first. All the structures
 * for them in DXVA 2 have the same size, and one that begins with a zero means that there is no report. */
enum { UMD_REPORTS = 512, UMD_REPORT_BYTES = 12 };

struct umd_reports {
   struct { uint8_t status[UMD_REPORT_BYTES]; unsigned sequence; } list[UMD_REPORTS];
   unsigned first, last; /* Both only grow. */
};

/* Adds one for the picture that was just sent to the chip. */
void umd_reports_add(struct umd_reports *, struct umd_runtime *, const void *status);
/* Fills the list with the pictures that the chip has finished since the last call, the oldest first. */
void umd_reports_read(struct umd_reports *, struct umd_runtime *, void *list, unsigned count);
