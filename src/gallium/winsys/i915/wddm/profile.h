// SPDX-License-Identifier: MIT
#pragma once
#include <windows.h>
#include <stdint.h>

// Private, optional probe interface shared by the x86 SDK and MinGW builds.
// All samples are QPC ticks on the calling thread. No changes to the KMD ABI.
struct fri915_lock_stats {
   int64_t total, longest, sleep;
   unsigned calls, retries;
};

struct fri915_stats {
   struct fri915_lock_stats clear, draw, map;
   int64_t render, guards, unlock, gdi;
   unsigned active, skip_scan, scans, presents, submissions, errors;
};

static __inline int64_t fri915_now(void)
{
   LARGE_INTEGER counter;
   QueryPerformanceCounter(&counter);
   return counter.QuadPart;
}

typedef struct fri915_stats *(__cdecl *fri915_stats_fn)(unsigned bytes);

#ifdef FRI915_PROFILE_PROVIDER
#ifdef _MSC_VER
static __declspec(thread) struct fri915_stats stats;
#else
static __thread struct fri915_stats stats;
#endif

__declspec(dllexport) struct fri915_stats *__cdecl fri915_profile(unsigned bytes)
{
   return bytes == sizeof(stats) ? &stats : NULL;
}
#endif
