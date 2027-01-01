// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

// Plain C boundary between MinGW Gallium and the SDK-built D3DKMT bridge.
// No cross-runtime allocation ownership. Every callback is thread safe.
#define I915_TRANSPORT_VERSION 15u

typedef uintptr_t i915_handle;

enum { I915_MAX_WORDS = 8192, I915_MAX_RELOCS = 512, I915_MAX_BUFFERS = 256 };
// Commands together with the tables that they point to, for Gen 4 and 5
enum {
   I915_MAX_STATE_WORDS = 32768, // Of both
   I915_MAX_STATE_PART = 16384,  // Of either
   I915_MAX_STATE_RELOCS = 4096, I915_MAX_STATE_BUFFERS = 1024,
   I915_BITSTREAM_START = 192    // Where the picture begins, see submit_bitstream
};
#define I915_BUFFER_STATE 0xffffffffu // A relocation to those tables
// The last one does not wait. The lock may stay for as long as the buffer exists.
enum { I915_LOCK_READ, I915_LOCK_WRITE, I915_LOCK_KEEP };

// Matches IGFX_EXEC_RELOC. The command word itself holds zero.
struct i915_reloc {
   uint32_t word, buffer, offset, write;
};

// A surface that the desktop compositor shares with the owner of a window.
struct i915_shared {
   unsigned resource;
   i915_handle handle;
   unsigned pitch, width, height;
   unsigned tiled; // X tiles, otherwise linear
};

// One frame of a window, x and y in the shared surface.
struct i915_frame {
   i915_handle handle;
   unsigned pitch, width, height;
   int x, y;
   unsigned tiled; // X tiles, otherwise linear
   uint64_t token; // The compositor waits until the GPU is done with it
};

struct i915_transport {
   unsigned version; // Set by the caller, checked by the bridge
   void *device;
   unsigned pci_id, aperture_mb;
   unsigned tiles; // Streams may name tiled surfaces
   unsigned generation; // Of the chip, 3 to 5
   unsigned swizzle[2]; // Gen 4 and 5: I915_BIT_6_SWIZZLE_* of X and Y tiles
   uint32_t luid[2];
   // Stride describes the rows of a surface. Presentation relies on it.
   i915_handle (*alloc)(void *, unsigned bytes, unsigned stride);
   void (*release)(void *, i915_handle handle);
   // Waits until the GPU has finished with the buffer. Locks can nest.
   void *(*lock)(void *, i915_handle handle, int mode);
   int (*unlock)(void *, i915_handle handle);
   int (*idle)(void *, i915_handle handle);
   // Queues the stream and returns. Zero if the kernel refused it.
   int (*submit)(void *, const uint32_t *words, unsigned count,
                 const struct i915_reloc *relocs, unsigned nr_relocs,
                 const i915_handle *handles, const uint8_t *written, unsigned nr_handles);
   int (*wait)(void *); // Everything submitted so far
   int (*present)(void *, i915_handle handle, void *window, unsigned width, unsigned height);
   int (*open_shared)(void *, void *share, struct i915_shared *);
   void (*close_shared)(void *, const struct i915_shared *);
   // Zero if the frame was not copied. The token is used up in any case.
   int (*compose)(void *, const struct i915_frame *, const struct i915_shared *);
   int (*vblank)(void *, void *window); // Waits for the display that shows it. Zero if that is off.
   void (*close)(void *);
   // Optional. Marks the end of what has been submitted. Zero if Windows can't, then use wait.
   unsigned (*mark)(void *);
   int (*reached)(void *, unsigned mark, unsigned milliseconds);
   // Optional. Goes up when the GPU was reset: every buffer is empty and has other memory.
   const volatile unsigned *resets;
   // Optional. What was locked before the last reset stays there until the caller is done with all
   // of it and says so here.
   void (*settle)(void *);
   // Gen 4 and 5: like submit. The words are the commands and then the tables.
   int (*submit_state)(void *, const uint32_t *words, unsigned commands, unsigned state_words,
                       const struct i915_reloc *relocs, unsigned nr_relocs,
                       const i915_handle *handles, const uint8_t *written, unsigned nr_handles);
   // Optional. Commands for the engine of the 4 series that reads H.264, up to I915_MAX_STATE_PART words.
   // It works beside the 3D engine, and only what is submitted after this waits for it.
   // The picture begins at I915_BITSTREAM_START. The words before that hold the same picture without slices, in case
   // damaged ones stop the engine (see igfx_shared.h).
   int (*submit_bitstream)(void *, const uint32_t *words, unsigned count,
                           const struct i915_reloc *relocs, unsigned nr_relocs,
                           const i915_handle *handles, const uint8_t *written, unsigned nr_handles);
   // Optional. Like alloc, for a picture with X tiles that present may copy to a window. Windows describes an
   // allocation only once, so the kernel has to learn about the tiles here. Older kernel drivers cannot do this.
   i915_handle (*alloc_tiled)(void *, unsigned bytes, unsigned stride);
};

typedef int (*i915_open_fn)(struct i915_transport *);
struct i915_winsys;
struct i915_winsys_buffer;
struct i915_winsys *i915_wddm_create(const struct i915_transport *);
int i915_wddm_ok(struct i915_winsys *); // No submission has failed so far
i915_handle i915_wddm_handle(const struct i915_winsys_buffer *); // As returned by alloc
int i915_wddm_present(struct i915_winsys *, struct i915_winsys_buffer *, void *window,
                      unsigned width, unsigned height);
const struct i915_transport *i915_wddm_transport(struct i915_winsys *);
