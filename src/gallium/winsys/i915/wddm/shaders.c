// SPDX-License-Identifier: MIT
// Keeps compiled vertex shaders in %LOCALAPPDATA%\Fri915, one file per program.
// LLVM needs about 50 ms for one on the processors of that time, and a game asks
// for it in the middle of a frame. Loading it again takes a few milliseconds.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <cpuid.h>
#include "util/crc32.h"
#include "util/macros.h"
#include "util/mesa-blake3.h"
#include "shaders.h"

enum {
   FILE_LIMIT = 8 << 20,    // The program holds all of it in memory
   FOLDER_LIMIT = 64 << 20, // The oldest files go first
   RECORD_LIMIT = 1 << 20,
};

static const char magic[8] = "FRI915S2";

struct header { char magic[8]; uint8_t driver[32]; };
struct record { uint8_t key[32]; uint32_t size, crc; };

static SRWLOCK guard = SRWLOCK_INIT;
static unsigned users;
static bool opened;
static uint8_t driver[32];
static HANDLE file = INVALID_HANDLE_VALUE;
static uint8_t *content;
static struct record **records; // From the file, then from this run
static unsigned nr_records, max_records, nr_loaded;
static size_t total;

static bool add(struct record *r)
{
   if (nr_records == max_records) {
      const unsigned max = max_records ? 2 * max_records : 64;
      struct record **list = realloc(records, max * sizeof(*list));
      if (!list) return false;
      records = list;
      max_records = max;
   }
   records[nr_records++] = r;
   total += sizeof(*r) + r->size;
   return true;
}

// The files hold machine code that every program of the user can change. Do not
// run it with more rights than those programs have.
static bool allowed(void)
{
   HANDLE token;
   TOKEN_ELEVATION_TYPE type = TokenElevationTypeFull;
   union { TOKEN_MANDATORY_LABEL label; uint8_t bytes[64]; } u;
   DWORD size, level = 0;
   if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
   if (GetTokenInformation(token, TokenElevationType, &type, sizeof(type), &size) &&
       GetTokenInformation(token, TokenIntegrityLevel, &u, sizeof(u), &size))
      level = *GetSidSubAuthority(u.label.Label.Sid, *GetSidSubAuthorityCount(u.label.Label.Sid) - 1);
   CloseHandle(token);
   // Without user account control, all programs of an administrator are at high.
   return level >= SECURITY_MANDATORY_MEDIUM_RID && level < SECURITY_MANDATORY_SYSTEM_RID &&
          (level < SECURITY_MANDATORY_HIGH_RID || type == TokenElevationTypeDefault) &&
          type != TokenElevationTypeFull;
}

// Code from another driver file or for another processor must not match.
static bool identify(const WCHAR *path)
{
   WIN32_FILE_ATTRIBUTE_DATA info;
   struct mesa_blake3 ctx;
   unsigned a, b, c, d;
   if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info)) return false;
   _mesa_blake3_init(&ctx);
   _mesa_blake3_update(&ctx, &info.ftLastWriteTime, sizeof(info.ftLastWriteTime));
   _mesa_blake3_update(&ctx, &info.nFileSizeLow, sizeof(info.nFileSizeLow));
   if (__get_cpuid(1, &a, &b, &c, &d)) { // The second word differs between cores
      const unsigned cpu[3] = {a, c, d};
      _mesa_blake3_update(&ctx, cpu, sizeof(cpu));
   }
   if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) _mesa_blake3_update(&ctx, &b, sizeof(b));
   _mesa_blake3_final(&ctx, driver);
   return true;
}

static void shrink_folder(const WCHAR *folder)
{
   FILETIME kept = {0}; // Files up to this time are in use
   for (unsigned tries = 0; tries < 256; tries++) {
      WCHAR path[2 * MAX_PATH], oldest[MAX_PATH] = L"";
      WIN32_FIND_DATAW f;
      FILETIME first = {~0u, ~0u};
      uint64_t bytes = 0;
      swprintf(path, ARRAY_SIZE(path), L"%ls\\*.shaders", folder);
      HANDLE find = FindFirstFileW(path, &f);
      if (find == INVALID_HANDLE_VALUE) return;
      do {
         bytes += f.nFileSizeLow;
         if (CompareFileTime(&f.ftLastWriteTime, &kept) > 0 &&
             CompareFileTime(&f.ftLastWriteTime, &first) < 0) {
            first = f.ftLastWriteTime;
            wcscpy(oldest, f.cFileName);
         }
      } while (FindNextFileW(find, &f));
      FindClose(find);
      if (bytes <= FOLDER_LIMIT || !*oldest) return;
      swprintf(path, ARRAY_SIZE(path), L"%ls\\%ls", folder, oldest);
      if (!DeleteFileW(path)) kept = first;
   }
}

static HANDLE open_file(void)
{
   WCHAR module[MAX_PATH], program[MAX_PATH], folder[MAX_PATH], path[2 * MAX_PATH + 64];
   HMODULE self;
   uint8_t sum[32];
   DWORD n;
   if (!allowed()) return INVALID_HANDLE_VALUE;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&guard, &self)) return INVALID_HANDLE_VALUE;
   n = GetModuleFileNameW(self, module, MAX_PATH);
   if (!n || n == MAX_PATH || !identify(module)) return INVALID_HANDLE_VALUE;
   n = GetModuleFileNameW(NULL, program, MAX_PATH);
   if (!n || n == MAX_PATH) return INVALID_HANDLE_VALUE;
   n = GetEnvironmentVariableW(L"LOCALAPPDATA", folder, MAX_PATH - 8);
   if (!n || n >= MAX_PATH - 8) return INVALID_HANDLE_VALUE;
   wcscat(folder, L"\\Fri915");
   CreateDirectoryW(folder, NULL);

   // Two programs may share a name, and OpenGL and Direct3D have their own files.
   CharLowerW(program);
   struct mesa_blake3 ctx;
   _mesa_blake3_init(&ctx);
   _mesa_blake3_update(&ctx, program, wcslen(program) * sizeof(*program));
   _mesa_blake3_final(&ctx, sum);
   const WCHAR *name = wcsrchr(program, L'\\'), *dll = wcsrchr(module, L'\\');
   swprintf(path, ARRAY_SIZE(path), L"%ls\\%.64ls-%02x%02x%02x%02x-%.32ls.shaders", folder,
            name ? name + 1 : program, sum[0], sum[1], sum[2], sum[3], dll ? dll + 1 : module);
   HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
   if (h != INVALID_HANDLE_VALUE && GetLastError() != ERROR_ALREADY_EXISTS) shrink_folder(folder);
   return h;
}

// Returns how much of the file is good.
static size_t read_records(void)
{
   LARGE_INTEGER size;
   DWORD got;
   struct header h;
   if (!GetFileSizeEx(file, &size) || size.QuadPart < sizeof(h) || size.QuadPart > FILE_LIMIT) return 0;
   content = malloc(size.LowPart);
   if (!content || !ReadFile(file, content, size.LowPart, &got, NULL) || got != size.LowPart) return 0;
   memcpy(&h, content, sizeof(h));
   if (memcmp(h.magic, magic, sizeof(magic)) || memcmp(h.driver, driver, sizeof(driver))) return 0;
   size_t at = sizeof(h);
   while (got - at >= sizeof(struct record)) {
      struct record *r = (struct record *)(content + at); // Sizes are multiples of four
      const size_t left = got - at - sizeof(*r);
      if (!r->size || r->size % 4 || r->size > RECORD_LIMIT || r->size > left ||
          util_hash_crc32(r + 1, r->size) != r->crc || !add(r)) break;
      at += sizeof(*r) + r->size;
   }
   nr_loaded = nr_records;
   return at;
}

static void open_store(void)
{
   char text[8];
   opened = true;
   if (GetEnvironmentVariableA("FRI915_SHADER_CACHE", text, sizeof(text)) && !strcmp(text, "0")) return;
   file = open_file();
   if (file == INVALID_HANDLE_VALUE) return;
   const size_t good = read_records();
   LARGE_INTEGER size, to = {.QuadPart = good};
   if (good && GetFileSizeEx(file, &size) && size.QuadPart == good) return;
   // New, from another driver, too large, or cut off by a crash
   DWORD wrote;
   SetFilePointerEx(file, to, NULL, FILE_BEGIN);
   SetEndOfFile(file);
   if (!good) {
      struct header h;
      memcpy(h.magic, magic, sizeof(magic));
      memcpy(h.driver, driver, sizeof(driver));
      WriteFile(file, &h, sizeof(h), &wrote, NULL);
   }
}

// A program with an older driver file may still write, so each key has the driver in it.
static void full_key(uint8_t out[32], const uint8_t key[32])
{
   struct mesa_blake3 ctx;
   _mesa_blake3_init(&ctx);
   _mesa_blake3_update(&ctx, driver, sizeof(driver));
   _mesa_blake3_update(&ctx, key, 32);
   _mesa_blake3_final(&ctx, out);
}

static struct record *find(const uint8_t key[32])
{
   for (unsigned i = 0; i < nr_records; i++)
      if (!memcmp(records[i]->key, key, 32)) return records[i];
   return NULL;
}

void *i915_wddm_load_shader(struct i915_winsys *ws, const uint8_t key[32], size_t *size)
{
   uint8_t full[32];
   void *data = NULL;
   AcquireSRWLockExclusive(&guard);
   if (!opened) open_store();
   full_key(full, key);
   const struct record *r = find(full);
   if (r && (data = malloc(r->size))) {
      memcpy(data, r + 1, r->size);
      *size = r->size;
   }
   ReleaseSRWLockExclusive(&guard);
   return data;
}

void i915_wddm_store_shader(struct i915_winsys *ws, const uint8_t key[32], const void *data, size_t size)
{
   const size_t padded = (size + 3) & ~(size_t)3;
   if (!size || size > RECORD_LIMIT - 3) return;
   AcquireSRWLockExclusive(&guard);
   if (file != INVALID_HANDLE_VALUE && total + sizeof(struct record) + padded < FILE_LIMIT - sizeof(struct header)) {
      struct record *r = calloc(1, sizeof(*r) + padded);
      if (r) {
         OVERLAPPED end = {.Offset = ~0u, .OffsetHigh = ~0u}; // Appends, also next to another program
         DWORD wrote;
         full_key(r->key, key);
         r->size = padded;
         memcpy(r + 1, data, size);
         r->crc = util_hash_crc32(r + 1, padded);
         if (find(r->key) || !add(r)) free(r);
         else WriteFile(file, r, sizeof(*r) + padded, &wrote, &end);
      }
   }
   ReleaseSRWLockExclusive(&guard);
}

void i915_wddm_open_shaders(void)
{
   AcquireSRWLockExclusive(&guard);
   users++;
   ReleaseSRWLockExclusive(&guard);
}

void i915_wddm_close_shaders(void)
{
   AcquireSRWLockExclusive(&guard);
   if (!--users) {
      for (unsigned i = nr_loaded; i < nr_records; i++) free(records[i]);
      free(records);
      free(content);
      if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
      records = NULL;
      content = NULL;
      file = INVALID_HANDLE_VALUE;
      nr_records = max_records = nr_loaded = total = 0;
      opened = false;
   }
   ReleaseSRWLockExclusive(&guard);
}
