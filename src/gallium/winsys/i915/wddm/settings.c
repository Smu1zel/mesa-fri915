// SPDX-License-Identifier: MIT
// Reads the settings of the control panel from HKEY_LOCAL_MACHINE\SOFTWARE\Fri915:
//
//   Video                       Brightness, Contrast, Hue, Saturation, Noise, Sharpness, Film
//   3D                          VSync, Anisotropy, for all programs
//   3D\Programs\<name>.exe      The same for one program. A missing value is that for all programs.
//
// All values are of the type REG_DWORD. They are for the whole computer and not for a user, because
// the panel runs as an administrator, who may be another user than the one who watches the video.
#include <wchar.h>
#include <windows.h>
#include "settings.h"

#define SETTINGS_KEY L"SOFTWARE\\Fri915"

// A 32-bit program would otherwise look for the settings in a place of its own.
static LONG open_key(const WCHAR *path, HKEY *key)
{
   return RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, key);
}

// Returns "otherwise" if there is no such value or if it is out of range.
static int read_number(HKEY key, const WCHAR *name, int low, int high, int otherwise)
{
   DWORD value, type, size = sizeof(value);
   if (RegQueryValueExW(key, name, NULL, &type, (BYTE *)&value, &size) || type != REG_DWORD ||
       size != sizeof(value) || (int)value < low || (int)value > high)
      return otherwise;
   return (int)value;
}

struct video_settings {
   struct fri915_video_colors colors;
   struct fri915_video_filters filters;
};

static struct video_settings video_settings(void)
{
   enum { INTERVAL = 500 }; // Milliseconds. Often enough for a slider that somebody moves
   static const struct video_settings plain = {{.contrast = 1, .saturation = 1}, {.film = true}};
   static SRWLOCK guard = SRWLOCK_INIT;
   static struct video_settings settings;
   static DWORD last;
   static bool known;
   AcquireSRWLockExclusive(&guard);
   const DWORD now = GetTickCount();
   if (!known) settings = plain;
   if (!known || now - last >= INTERVAL) {
      HKEY key;
      const LONG error = open_key(SETTINGS_KEY L"\\Video", &key);
      if (!error) {
         settings.colors.brightness = read_number(key, L"Brightness", -100, 100, 0);
         settings.colors.contrast = read_number(key, L"Contrast", 0, 200, 100) / 100.0f;
         settings.colors.hue = read_number(key, L"Hue", -90, 90, 0);
         settings.colors.saturation = read_number(key, L"Saturation", 0, 200, 100) / 100.0f;
         settings.filters.noise = read_number(key, L"Noise", 0, 100, 0) / 100.0f;
         settings.filters.sharpness = read_number(key, L"Sharpness", 0, 100, 0) / 100.0f;
         settings.filters.film = read_number(key, L"Film", 0, 1, 1);
         RegCloseKey(key);
      } else if (error == ERROR_FILE_NOT_FOUND) {
         settings = plain;
      }
      // Any other error is most likely a web browser that has given up its rights by now. It
      // keeps what it could read before.
      last = now;
      known = true;
   }
   const struct video_settings result = settings;
   ReleaseSRWLockExclusive(&guard);
   return result;
}

struct fri915_video_colors fri915_video_colors(void) { return video_settings().colors; }
struct fri915_video_filters fri915_video_filters(void) { return video_settings().filters; }

static void read_3d(const WCHAR *path, struct fri915_3d_settings *s)
{
   HKEY key;
   if (open_key(path, &key)) return;
   s->vsync = read_number(key, L"VSync", 0, FRI915_VSYNC_COUNT - 1, s->vsync);
   s->anisotropy = read_number(key, L"Anisotropy", 0, 16, s->anisotropy);
   RegCloseKey(key);
}

struct fri915_3d_settings fri915_3d_settings(void)
{
   static SRWLOCK guard = SRWLOCK_INIT;
   static struct fri915_3d_settings settings;
   static bool known;
   AcquireSRWLockExclusive(&guard);
   if (!known) {
      static const WCHAR programs[] = SETTINGS_KEY L"\\3D\\Programs\\";
      WCHAR file[MAX_PATH], path[ARRAYSIZE(programs) + MAX_PATH];
      const DWORD length = GetModuleFileNameW(NULL, file, MAX_PATH);
      const WCHAR *name = length && length < MAX_PATH ? wcsrchr(file, L'\\') : NULL;
      // The compositor of Windows also draws with Direct3D, and waits for the display by itself.
      if (!name || _wcsicmp(name + 1, L"dwm.exe")) {
         read_3d(SETTINGS_KEY L"\\3D", &settings);
         if (name) {
            wcscpy(path, programs);
            wcscat(path, name + 1);
            read_3d(path, &settings);
         }
      }
      known = true;
   }
   const struct fri915_3d_settings result = settings;
   ReleaseSRWLockExclusive(&guard);
   return result;
}