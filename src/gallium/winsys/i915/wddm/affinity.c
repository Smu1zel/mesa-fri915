/* SPDX-License-Identifier: MIT
 *
 * The 64-bit thread library of MinGW imports two functions that Windows Vista does not have, and
 * Vista then refuses the whole DLL. The linker finds these pointers before the import library. */
#include <windows.h>

typedef BOOL (WINAPI *process_groups)(HANDLE, USHORT *, USHORT *);
typedef BOOL (WINAPI *thread_group)(HANDLE, GROUP_AFFINITY *);

static void *find(const char *name)
{
   return (void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
}

static BOOL WINAPI get_process_groups(HANDLE process, USHORT *count, USHORT *groups)
{
   const process_groups real = (process_groups)find("GetProcessGroupAffinity");
   if (real) return real(process, count, groups);
   /* Without groups there is one, with up to 64 processors. */
   const USHORT room = *count;
   *count = 1;
   if (!room) {
      SetLastError(ERROR_INSUFFICIENT_BUFFER);
      return FALSE;
   }
   groups[0] = 0;
   return TRUE;
}

static BOOL WINAPI get_thread_group(HANDLE thread, GROUP_AFFINITY *affinity)
{
   const thread_group real = (thread_group)find("GetThreadGroupAffinity");
   if (real) return real(thread, affinity);
   DWORD_PTR process, system;
   *affinity = (GROUP_AFFINITY){0};
   if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system)) return FALSE;
   affinity->Mask = process;
   return TRUE;
}

extern const process_groups __imp_GetProcessGroupAffinity;
extern const thread_group __imp_GetThreadGroupAffinity;
const process_groups __imp_GetProcessGroupAffinity = get_process_groups;
const thread_group __imp_GetThreadGroupAffinity = get_thread_group;
