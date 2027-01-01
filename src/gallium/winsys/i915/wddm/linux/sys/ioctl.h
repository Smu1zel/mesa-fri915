/* SPDX-License-Identifier: MIT */
/* The WDDM winsys answers the calls that crocus makes to the i915 kernel driver of Linux. */
#pragma once

#include <sys/ioccom.h>

#ifdef __cplusplus
extern "C" {
#endif

/* See crocus_wddm.c */
int i915_wddm_ioctl(int fd, unsigned long request, void *arg);
void i915_wddm_close(int fd);

#ifdef __cplusplus
}
#endif

// How a processor finds its way in tiles: 0 without changes to bit 6 of an address, 1 with the usual ones
// (9 and 10 for X, 9 for Y), and -1 if that is not known. Then only the GPU can.
int i915_wddm_swizzle(int fd);
// Windows will copy this new buffer with X tiles to a window, so its memory has to be made for that. Nothing may have
// used the buffer yet. Only if crocus_screen.tiled_windows is set.
void i915_wddm_show(int fd, unsigned handle);
#define ioctl i915_wddm_ioctl

// No buffer or fence becomes a file here.
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
