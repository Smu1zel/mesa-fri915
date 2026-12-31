/* SPDX-License-Identifier: MIT */
#pragma once
#include "memory.h"
#include "i915/wddm/transport.h"

/* What the video decoders of the 4 series have in common, whatever the codec is: command streams that they write by
 * themselves, without the help of a Gallium driver, and the memory that goes with them. Needs ddi.h, like runtime.h.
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

/* Commands that all of them use. The layouts of the others belong to the decoder that needs them. */
enum {
   UMD_FLUSH = 0x02000000,        /* MI_FLUSH. What follows needs the results of what is before. */
   UMD_END = 0x05000000,          /* MI_BATCH_BUFFER_END */
   UMD_SELECT_3D = 0x69040000,    /* PIPELINE_SELECT. The kernel driver wants streams to end with this pipeline. */
   UMD_MEDIA_OBJECT = 0x71000000, /* Starts a thread. The length is missing. */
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

/* Goes on with the commands in a buffer, from a place in bytes on. They do not return, so this ends the commands of the
 * stream. Returns the next word. */
unsigned umd_stream_jump(struct umd_stream *, unsigned word, unsigned slot, unsigned offset);

/* A program, and what every thread of it gets at its start */
struct umd_program {
   unsigned start;                /* Its place in the buffer with the programs, in bytes */
   unsigned registers;            /* 64 or 128. With fewer of them, more threads fit. */
   unsigned first, count;         /* Its part of the constants, in units of 32 bytes */
   unsigned table;                /* The place of the table with its surfaces */
};
/* Writes the descriptor of a program, which has four words. The rest of the words has to be zero already. */
void umd_stream_program(struct umd_stream *, unsigned word, unsigned slot, const struct umd_program *);

/* One plane of a picture, as the programs see it */
enum umd_plane_format { UMD_BYTES = 0x142 /* R8_SINT */, UMD_PAIRS = 0x108 /* R8G8_SINT */ };
struct umd_plane {
   struct umd_memory *memory;
   unsigned offset, pitch;
   enum umd_plane_format format;
   unsigned width, rows;          /* The width counts what the messages of the programs do. The rows are those of a whole frame. */
   unsigned structure;            /* IGFX_VIDEO_FRAME, or the field to which the programs have access */
   bool write;
};
/* Writes the state of its surface, which has five words. The last one has to be zero already. */
void umd_stream_surface(struct umd_stream *, unsigned word, const struct umd_plane *);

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

/* Data for one picture that may arrive in several parts. Setting the count to zero starts the next picture. */
struct umd_bytes {
   uint8_t *data;
   unsigned count, max;
};

/* Nothing changes if this fails, which also happens if a picture would get more than 64 MB. */
bool umd_bytes_add(struct umd_bytes *, const void *data, unsigned bytes);

/* What the chip writes in one stream and reads in the next ones. The bitstream engine can work on one picture while the
 * programs still draw the one before, so there are several of them. */
struct umd_work {
   struct umd_memory *commands; /* For the macroblocks */
   struct umd_memory *data;     /* Whatever else the engine writes */
};

enum { UMD_WORKS = 3 };
struct umd_works {
   struct umd_work list[UMD_WORKS];
   unsigned next;
};

/* The next pair of buffers. The engine does not wait for the programs by itself, so this waits until the last streams that use
 * the old contents of either buffer are done. The sizes must not change before umd_works_drop. */
struct umd_work *umd_works_next(struct umd_works *, struct umd_runtime *, struct pipe_screen *, unsigned command_bytes,
                                unsigned data_bytes);
void umd_works_drop(struct umd_works *);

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
