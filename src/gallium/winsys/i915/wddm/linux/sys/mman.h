/* SPDX-License-Identifier: MIT */
/* The winsys maps a buffer once and until it is freed. There is nothing else to map. */
#pragma once

#include <errno.h>
#include <stddef.h>

#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FAILED ((void *)-1)

static inline void *
mmap(void *addr, size_t size, int prot, int flags, int fd, long long offset)
{
   errno = ENODEV;
   return MAP_FAILED;
}

static inline int
munmap(void *addr, size_t size)
{
   return 0;
}
