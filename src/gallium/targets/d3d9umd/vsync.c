/* SPDX-License-Identifier: MIT */
/* VSync for programs that do not ask for it.
 *
 * Direct3D 9 does not tell the driver whether a program in a window has asked for VSync, because
 * it waits for the vertical blank by itself then. Another wait in the driver would halve the frame
 * rate. So the driver asks where the display is: if a vertical blank has just begun, and there was
 * no other picture since, Direct3D has most likely waited already. */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "runtime.h"
#include "vsync.h"

struct umd_vsync {
   HMONITOR monitor; /* NULL if there is no adapter */
   D3DKMT_HANDLE adapter;
   D3DDDI_VIDEO_PRESENT_SOURCE_ID source;
   unsigned rate, height; /* Of its mode */
   int64_t shown, second; /* Time of the last picture, and a second in the same unit */
};

static int64_t ticks(void)
{
   LARGE_INTEGER t;
   QueryPerformanceCounter(&t);
   return t.QuadPart;
}

struct umd_vsync *umd_vsync_create(void)
{
   struct umd_vsync *v = calloc(1, sizeof(*v));
   LARGE_INTEGER f;
   if (!v) return NULL;
   QueryPerformanceFrequency(&f);
   v->second = f.QuadPart;
   return v;
}

static void close_monitor(struct umd_vsync *v)
{
   const D3DKMT_CLOSEADAPTER c = {v->adapter};
   if (v->monitor && D3DKMTCloseAdapter(&c) < 0) umd_log("An adapter was not closed");
   v->monitor = NULL;
}

/* A DC of the whole screen would not do, because Windows refuses it with two monitors. */
static void open_monitor(struct umd_vsync *v, HMONITOR monitor)
{
   MONITORINFOEXA info = {0};
   DEVMODEA mode = {.dmSize = sizeof(mode)};
   D3DKMT_OPENADAPTERFROMHDC a = {0};
   info.cbSize = sizeof(info);
   close_monitor(v);
   if (!GetMonitorInfoA(monitor, (MONITORINFO *)&info) ||
       !EnumDisplaySettingsA(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) return;
   a.hDc = CreateDCA(info.szDevice, info.szDevice, NULL, NULL);
   if (!a.hDc) return;
   if (D3DKMTOpenAdapterFromHdc(&a) >= 0) {
      v->monitor = monitor;
      v->adapter = a.hAdapter;
      v->source = a.VidPnSourceId;
      v->rate = mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 60; /* 0 and 1 mean unknown */
      v->height = mode.dmPelsHeight;
   }
   DeleteDC(a.hDc);
}

/* The driver does not get to know the window. It is most likely the one that the user works with. */
static HMONITOR find_monitor(void)
{
   HWND window = GetForegroundWindow();
   DWORD process = 0;
   if (window) GetWindowThreadProcessId(window, &process);
   return MonitorFromWindow(process == GetCurrentProcessId() ? window : NULL, MONITOR_DEFAULTTOPRIMARY);
}

static bool waited_already(struct umd_vsync *v)
{
   D3DKMT_GETSCANLINE at = {.hAdapter = v->adapter, .VidPnSourceId = v->source};
   const int64_t since = ticks() - v->shown, frame = v->second / v->rate;
   if (since >= 2 * frame || D3DKMTGetScanLine(&at) < 0) return false;
   /* The vertical blank comes after the last line, and the next frame may already have begun. */
   return since > frame / 2 && (at.InVerticalBlank || at.ScanLine < v->height / 8);
}

void umd_vsync_wait(struct umd_vsync *v)
{
   if (!v) return;
   const HMONITOR monitor = find_monitor();
   if (monitor != v->monitor) open_monitor(v, monitor);
   if (v->monitor && !waited_already(v)) {
      D3DKMT_WAITFORVERTICALBLANKEVENT w = {.hAdapter = v->adapter, .VidPnSourceId = v->source};
      /* This fails if the display is off or if the monitors have changed. */
      if (D3DKMTWaitForVerticalBlankEvent(&w) < 0) close_monitor(v);
   }
   v->shown = ticks();
}

void umd_vsync_destroy(struct umd_vsync *v)
{
   if (!v) return;
   close_monitor(v);
   free(v);
}