// SPDX-License-Identifier: MIT
// Link and screen initialization test only. No adapter access or GPU commands.
#include <stdio.h>
#include <string.h>
#include "pipe/p_screen.h"
#include "i915_public.h"
#include "i915_winsys.h"

static int destroyed;

static int aperture_mb(struct i915_winsys *ws)
{
   return 247;
}

static void destroy(struct i915_winsys *ws)
{
   destroyed++;
}

int main(void)
{
   struct i915_winsys ws = {
      .pci_id = 0x2582,
      .aperture_size = aperture_mb,
      .destroy = destroy,
   };
   struct pipe_screen *screen = i915_screen_create(&ws);
   if (!screen)
      return 1;
   const char *name = screen->get_name(screen);
   printf("Mock winsys: %s, %04x:%04x, %u-bit\n", name,
          screen->caps.vendor_id, screen->caps.device_id, (unsigned)sizeof(void *) * 8);
   bool ok = sizeof(void *) == 4 && strstr(name, "915G") &&
             screen->caps.vendor_id == 0x8086 && screen->caps.device_id == 0x2582;
   screen->destroy(screen);
   if (!ok || destroyed != 1)
      return 2;
   puts("PASS: i915 screen initialization and teardown");
   return 0;
}
