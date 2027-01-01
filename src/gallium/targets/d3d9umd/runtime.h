/* SPDX-License-Identifier: MIT */
#pragma once
#include <windows.h>
#include <stdbool.h>
#include "igfx_shared.h"
#include "i915/wddm/transport.h"

/* Needs d3dumddi.h, which has to come after whichever d3d9types.h is in use. */

struct umd_runtime;

/* A surface that Windows may read by itself. Only the shared and the shown ones
 * carry the runtime's resource handle, and then umd_runtime_destroy frees them. */
struct umd_surface {
   HANDLE resource;
   unsigned width, height, pitch, bpp, format;
   unsigned bytes; /* At least height * pitch */
   bool primary, overlay;
   bool tiled; /* X tiles, with a pitch that is a multiple of 512. Needs IGFX_FEATURE_TILED_WINDOWS. */
   unsigned source;
   unsigned refresh[2]; /* Of a primary, as a fraction that has to stay as it is */
};

struct umd_runtime *
umd_runtime_open(HANDLE device, const D3DDDI_DEVICECALLBACKS *cb,
                 const IGFX_ADAPTER_INFO *info, struct i915_transport *io);
D3DKMT_HANDLE umd_runtime_create(struct umd_runtime *, const struct umd_surface *);
/* For surfaces from umd_runtime_create without a resource handle */
void umd_runtime_release(struct umd_runtime *, D3DKMT_HANDLE);
/* An allocation that came from OpenResource */
bool umd_runtime_adopt(struct umd_runtime *, D3DKMT_HANDLE allocation, HANDLE resource);
/* Frees every allocation of a resource at once */
HRESULT umd_runtime_destroy(struct umd_runtime *, HANDLE resource);
HANDLE umd_runtime_context(struct umd_runtime *);
/* The next submission only copies a finished picture into a surface that Windows is about to
 * flip to. The kernel driver may leave that out, see IGFX_EXEC_PICTURE. */
void umd_runtime_picture(struct umd_runtime *, D3DKMT_HANDLE original, unsigned pitch, bool tiled,
                         D3DKMT_HANDLE primary);
/* MPEG-2 motion compensation. The buffers in the record are indices into the handles: the target
 * comes first. */
bool umd_runtime_decode(struct umd_runtime *, const uint32_t *words, unsigned count, const IGFX_EXEC_VIDEO *,
                        const D3DKMT_HANDLE *handles, unsigned nr_handles);
/* The kernel driver keeps an overlay until it is destroyed. */
HRESULT umd_runtime_create_overlay(struct umd_runtime *, unsigned source, D3DKMT_HANDLE surface, const RECT *to,
                                   const RECT *from, IGFX_OVERLAY *, D3DKMT_HANDLE *overlay);
HRESULT umd_runtime_update_overlay(struct umd_runtime *, D3DKMT_HANDLE overlay, D3DKMT_HANDLE surface,
                                   const RECT *to, const RECT *from, IGFX_OVERLAY *);
HRESULT umd_runtime_flip_overlay(struct umd_runtime *, D3DKMT_HANDLE overlay, D3DKMT_HANDLE surface, IGFX_OVERLAY *);
HRESULT umd_runtime_destroy_overlay(struct umd_runtime *, D3DKMT_HANDLE overlay);
/* Only one thread at a time may call back into Direct3D for a device. */
void umd_runtime_enter(struct umd_runtime *);
void umd_runtime_leave(struct umd_runtime *);
/* Number of the last submission, and whether the GPU has finished one.
 * The question may come from any thread and is answered with no while another one calls. */
unsigned umd_runtime_sequence(struct umd_runtime *);
bool umd_runtime_passed(struct umd_runtime *, unsigned sequence);

/* Failures go to the debugger. FRI915_UMD_LOG names a file for them instead,
 * and FRI915_UMD_TRACE adds every call, or only the shaders if it is "shaders". */
void umd_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
extern bool umd_trace, umd_shaders;

/* Where the time goes, reported once per second when FRI915_UMD_STATS is set */
enum umd_step { UMD_DRAW, UMD_UPLOAD, UMD_LOCK, UMD_SUBMIT, UMD_ALLOC, UMD_COPY, UMD_PRESENT, UMD_STEPS };
extern bool umd_stats;
int64_t umd_begin(void);
void umd_end(enum umd_step step, int64_t begin);
void umd_frame(void);
#define TRACE(...) do { if (umd_trace) umd_log(__VA_ARGS__); } while (0)