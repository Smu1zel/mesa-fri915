// SPDX-License-Identifier: MIT
// Offline substitute for the SDK bridge. Stage only in the host test directory.
#include <stdio.h>
#include <stdlib.h>
#include "transport.h"
#include "capture.h"

// Mark two rows before GL runs. Capturing never changes these bytes.
// This checks readback orientation and GDI presentation independently of GPU work.
static unsigned marked_alloc(void *device, unsigned bytes)
{
   unsigned h = alloc_mem(device, bytes);
   if (h && bytes == 64 * 64 * 4) {
      uint32_t *p = memory[h];
      p[0] = 0xff123456;
      p[63*64] = 0xffabcdef;
   }
   return h;
}

__declspec(dllexport) int fri915_open(struct i915_transport *io)
{
   *io = (struct i915_transport){NULL, 0x2582, 247, marked_alloc, free_mem,
                                 lock_mem, unlock_mem, capture, close_mem};
   return 1;
}
