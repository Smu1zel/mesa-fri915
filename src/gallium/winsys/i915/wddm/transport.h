// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

// Plain C boundary between MinGW Gallium and the SDK-built D3DKMT bridge.
// No cross-runtime allocation ownership. Submit returns after synchronized readback.
struct i915_transport {
   void *device;
   unsigned pci_id, aperture_mb;
   unsigned (*alloc)(void *, unsigned bytes);
   void (*release)(void *, unsigned handle);
   void *(*lock)(void *, unsigned handle, int write);
   int (*unlock)(void *, unsigned handle);
   int (*submit)(void *, unsigned handle, const uint32_t *words,
                 unsigned count, unsigned reloc, unsigned usage);
   void (*close)(void *);
};

typedef int (*i915_open_fn)(struct i915_transport *);
struct i915_winsys *i915_wddm_create(const struct i915_transport *);
int i915_wddm_ok(struct i915_winsys *);
