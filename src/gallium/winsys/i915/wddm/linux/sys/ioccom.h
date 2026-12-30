/* SPDX-License-Identifier: MIT */
/* How the drm-uapi headers number their calls. */
#pragma once

#define IOC_VOID 0u
#define IOC_OUT 0x40000000u
#define IOC_IN 0x80000000u
#define _IOC(dir, group, nr, size) \
   ((dir) | ((unsigned)(size) & 0x3fff) << 16 | (unsigned)(group) << 8 | (unsigned)(nr))
#define _IO(g, n) _IOC(IOC_VOID, g, n, 0)
#define _IOR(g, n, t) _IOC(IOC_OUT, g, n, sizeof(t))
#define _IOW(g, n, t) _IOC(IOC_IN, g, n, sizeof(t))
#define _IOWR(g, n, t) _IOC(IOC_IN | IOC_OUT, g, n, sizeof(t))
