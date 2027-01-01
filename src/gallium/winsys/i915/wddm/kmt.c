// SPDX-License-Identifier: MIT
// SDK side of the Windows winsys. This DLL owns all KMT handles and mappings.
#define _WIN32_WINNT 0x0601
#define NTDDI_VERSION 0x06010000
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include "igfx_shared.h"
#include "transport.h"
#define FRI915_PROFILE_PROVIDER
#include "profile.h"

C_ASSERT(sizeof(struct i915_reloc) == sizeof(IGFX_EXEC_RELOC));
C_ASSERT(I915_MAX_WORDS == IGFX_EXEC_MAX_WORDS && I915_MAX_RELOCS == IGFX_EXEC_MAX_RELOCS &&
         I915_MAX_BUFFERS == IGFX_EXEC_MAX_BUFFERS);
C_ASSERT(I915_MAX_STATE_WORDS == IGFX_EXEC_STATE_MAX_WORDS && I915_BUFFER_STATE == IGFX_EXEC_STATE &&
         I915_MAX_STATE_PART == IGFX_EXEC_STATE_MAX_PART &&
         I915_MAX_STATE_RELOCS == IGFX_EXEC_STATE_MAX_RELOCS &&
         I915_MAX_STATE_BUFFERS == IGFX_EXEC_STATE_MAX_BUFFERS && I915_BITSTREAM_START == IGFX_EXEC_BITSTREAM_START);

#define STATUS_MISSING 0xc000000eu // No such display
#define STATUS_REFUSED 0xc000000du // The kernel did not accept the stream
#define STATUS_BUSY 0xc01e0102u    // STATUS_GRAPHICS_ALLOCATION_BUSY
#define STATUS_REMOVED 0xc00002b6u // Windows has reset the GPU. The device and its memory are gone.
// Milliseconds. Windows stops the PC when the GPU hangs for the sixth time in a minute, and
// this program may be the one that hangs it.
#define RENEW_PAUSE 20000
// What the kernel driver and the blitter take for X tiles and for linear surfaces. A pitch is in bytes.
#define TILED_PITCH 32768u
#define TILED_ROWS 8192u
#define LINEAR_PITCH 32764u

// Windows sets the event when the GPU gets to the mark.
enum { MARKS = 16 };
struct mark {
   HANDLE event;
   D3DKMT_HANDLE object;
   volatile unsigned id;
};

// Callers hold a pointer to this, because the handle changes when the GPU is reset.
struct buffer {
   D3DKMT_HANDLE handle;
   unsigned bytes, stride; // Zero for a surface of somebody else
   int tiled;              // X tiles that the kernel knows about, see alloc_tiled
   volatile LONG locks;    // On this handle
   LONG stale;             // On the one before the reset
   struct buffer *prev, *next;
};
C_ASSERT(sizeof(struct buffer *) == sizeof(i915_handle));

struct device {
   D3DKMT_HANDLE adapter, device;
   SRWLOCK gate; // Exclusive while the device is replaced
   volatile unsigned generation;
   DWORD renewed;
   D3DKMT_HANDLE old[4]; // Lost to resets, but with memory that somebody may still write to
   int guilty; // The last reset was because of this device.
   struct buffer buffers; // Head of the list. Protected by guard.
   volatile D3DDDI_VIDEO_PRESENT_SOURCE_ID source; // Belongs to the monitor. Only for waiting.
   volatile HMONITOR monitor;
   LUID luid;
   D3DKMT_CREATECONTEXT ctx; // Holds the current command buffer
   CRITICAL_SECTION guard;   // Protects ctx
   volatile LONG reports;
   struct mark marks[MARKS]; // Protected by guard, except for waiting
   unsigned marked;
   int no_marks;
};

static struct buffer *from(i915_handle h) { return (struct buffer *)h; }

static int check(struct device *d, const char *step, NTSTATUS status)
{
   if (status >= 0) return 1;
   if (InterlockedIncrement(&d->reports) <= 16)
      fprintf(stderr, "%s failed: NTSTATUS %08lx\n", step, (ULONG)status);
   return 0;
}

static struct buffer *add(struct device *d, D3DKMT_HANDLE handle, unsigned bytes, unsigned stride, int tiled)
{
   struct buffer *b = calloc(1, sizeof(*b));
   if (!b) return NULL;
   b->handle = handle;
   b->bytes = bytes;
   b->stride = stride;
   b->tiled = tiled;
   EnterCriticalSection(&d->guard);
   b->next = d->buffers.next;
   b->prev = &d->buffers;
   if (b->next) b->next->prev = b;
   d->buffers.next = b;
   LeaveCriticalSection(&d->guard);
   return b;
}

static void forget(struct device *d, struct buffer *b)
{
   EnterCriticalSection(&d->guard);
   b->prev->next = b->next;
   if (b->next) b->next->prev = b->prev;
   LeaveCriticalSection(&d->guard);
   free(b);
}

// Without this Windows may not get to the end of the program: the memory is locked, and the GPU
// was reset while it had work for it.
static void settle(void *ptr)
{
   struct device *d = ptr;
   AcquireSRWLockExclusive(&d->gate);
   for (unsigned i = 0; i < ARRAYSIZE(d->old); i++) {
      if (!d->old[i]) continue;
      D3DKMT_DESTROYDEVICE dev = {d->old[i]};
      D3DKMTDestroyDevice(&dev);
      d->old[i] = 0;
   }
   for (struct buffer *b = d->buffers.next; b; b = b->next) b->stale = 0;
   ReleaseSRWLockExclusive(&d->gate);
}

static void close_device(void *ptr)
{
   struct device *d = ptr;
   settle(d);
   for (unsigned i = 0; i < MARKS; i++) {
      if (d->marks[i].object) {
         D3DKMT_DESTROYSYNCHRONIZATIONOBJECT o = {d->marks[i].object};
         check(d, "DestroySynchronizationObject", D3DKMTDestroySynchronizationObject(&o));
      }
      if (d->marks[i].event) CloseHandle(d->marks[i].event);
   }
   if (d->ctx.hContext) {
      D3DKMT_DESTROYCONTEXT c = {d->ctx.hContext};
      check(d, "DestroyContext", D3DKMTDestroyContext(&c));
   }
   if (d->device) {
      D3DKMT_DESTROYDEVICE dev = {d->device};
      check(d, "DestroyDevice", D3DKMTDestroyDevice(&dev));
   }
   if (d->adapter) {
      D3DKMT_CLOSEADAPTER a = {d->adapter};
      check(d, "CloseAdapter", D3DKMTCloseAdapter(&a));
   }
   while (d->buffers.next) forget(d, d->buffers.next);
   DeleteCriticalSection(&d->guard);
   free(d);
}

static NTSTATUS new_allocation(struct device *d, unsigned bytes, unsigned stride, int tiled, D3DKMT_HANDLE *out)
{
   D3DKMT_CREATEALLOCATION ca = {0};
   D3DDDI_ALLOCATIONINFO ai = {0};
   IGFX_ALLOCATION_PRIVDATA meta = {IGFX_ALLOC_PRIVDATA_MAGIC, 0, 0, 0, 32, D3DDDIFMT_A8R8G8B8};
   NTSTATUS status;
   meta.Pitch = stride;
   meta.Width = stride / 4;
   meta.Height = bytes / stride;
   meta.Size = (bytes + 4095u) & ~4095u;
   meta.Tiled = tiled;
   // The memory can be larger than the picture, because crocus rounds its sizes up.
   if (tiled) meta.Height = min(meta.Height, TILED_ROWS);
   ai.pPrivateDriverData = &meta;
   ai.PrivateDriverDataSize = sizeof(meta);
   ca.hDevice = d->device;
   ca.NumAllocations = 1;
   ca.pAllocationInfo = &ai;
   status = D3DKMTCreateAllocation(&ca);
   *out = status >= 0 ? ai.hAllocation : 0;
   return status;
}

static int new_device(struct device *d)
{
   D3DKMT_CREATEDEVICE dev = {0};
   dev.hAdapter = d->adapter;
   if (!check(d, "CreateDevice", D3DKMTCreateDevice(&dev))) return 0;
   d->device = dev.hDevice;
   memset(&d->ctx, 0, sizeof(d->ctx));
   d->ctx.hDevice = dev.hDevice;
   d->ctx.EngineAffinity = 1;
   d->ctx.ClientHint = D3DKMT_CLIENTHINT_OPENGL;
   return check(d, "CreateContext", D3DKMTCreateContext(&d->ctx));
}

// The GPU was reset, maybe because of another program. Goes on with a new device and with empty
// buffers in place of the old ones. True if the caller should try again.
static int renew(struct device *d, NTSTATUS status, unsigned generation)
{
   int again = 0;
   if ((ULONG)status != STATUS_REMOVED) return 0;
   AcquireSRWLockExclusive(&d->gate);
   if (d->generation != generation) {
      again = 1; // Another thread was faster.
   } else if (!d->renewed || GetTickCount() - d->renewed >= RENEW_PAUSE) {
      D3DKMT_DESTROYDEVICE old = {d->device};
      D3DKMT_GETDEVICESTATE s = {d->device, D3DKMT_DEVICESTATE_EXECUTION};
      struct buffer *b;
      int locked = 0;
      d->guilty = D3DKMTGetDeviceState(&s) >= 0 && s.ExecutionState == D3DKMT_DEVICEEXECUTION_HUNG;
      // Windows 10 tells the guilty one before the reset. That would take the new device too.
      if (d->guilty) Sleep(1000);
      d->renewed = GetTickCount() | 1;
      fprintf(stderr, "The GPU was reset. Starting again with empty buffers.\n");
      if (new_device(d)) {
         for (b = d->buffers.next; b; b = b->next) {
            b->stale += b->locks;
            b->locks = 0;
            locked |= b->stale != 0;
            b->handle = 0;
            if (b->bytes)
               check(d, "CreateAllocation", new_allocation(d, b->bytes, b->stride, b->tiled, &b->handle));
         }
         for (unsigned i = 0; i < MARKS; i++) {
            d->marks[i].object = 0; // Went with the old device
            if (d->marks[i].event) SetEvent(d->marks[i].event);
         }
         // Somebody may still write to a locked buffer. Its memory stays until settle.
         unsigned keep = 0;
         while (locked && keep < ARRAYSIZE(d->old) && d->old[keep]) keep++;
         if (!locked) D3DKMTDestroyDevice(&old);
         else if (keep < ARRAYSIZE(d->old)) d->old[keep] = old.hDevice;
         d->generation++;
         again = 1;
      } else {
         D3DKMT_DESTROYDEVICE half = {d->device};
         if (half.hDevice != old.hDevice) D3DKMTDestroyDevice(&half);
         d->device = old.hDevice; // Still removed, so there is another try later.
         memset(&d->ctx, 0, sizeof(d->ctx));
      }
   }
   ReleaseSRWLockExclusive(&d->gate);
   return again;
}

static void release(void *ptr, i915_handle h)
{
   struct device *d = ptr;
   struct buffer *b = from(h);
   D3DKMT_DESTROYALLOCATION a = {0};
   AcquireSRWLockShared(&d->gate);
   if (b->handle) {
      NTSTATUS status;
      a.hDevice = d->device;
      a.AllocationCount = 1;
      a.phAllocationList = &b->handle;
      status = D3DKMTDestroyAllocation(&a);
      if ((ULONG)status != STATUS_REMOVED) check(d, "DestroyAllocation", status);
   }
   forget(d, b);
   ReleaseSRWLockShared(&d->gate);
}

static NTSTATUS unlock_handle(struct device *d, struct buffer *b)
{
   D3DKMT_UNLOCK u = {0};
   u.hDevice = d->device;
   u.NumAllocations = 1;
   u.phAllocations = &b->handle;
   InterlockedDecrement(&b->locks);
   return D3DKMTUnlock(&u);
}

static int unlock(void *ptr, i915_handle h)
{
   struct device *d = ptr;
   struct buffer *b = from(h);
   const int64_t start = stats.active ? fri915_now() : 0;
   int ok = 1;
   AcquireSRWLockShared(&d->gate);
   if (b->stale > 0) InterlockedDecrement(&b->stale);
   else {
      const NTSTATUS status = unlock_handle(d, b);
      ok = (ULONG)status == STATUS_REMOVED || check(d, "Unlock", status); // The next call notices
   }
   ReleaseSRWLockShared(&d->gate);
   if (stats.active) stats.unlock += fri915_now() - start;
   return ok;
}

static void *lock(void *ptr, i915_handle h, int mode)
{
   struct device *d = ptr;
   struct buffer *b = from(h);
   D3DKMT_LOCK l = {0};
   NTSTATUS s;
   unsigned generation;
   const DWORD start = GetTickCount();
   const int64_t begin = stats.active ? fri915_now() : 0;
   l.Flags.LockEntire = 1;
   l.Flags.ReadOnly = mode == I915_LOCK_READ;
   l.Flags.IgnoreSync = mode == I915_LOCK_KEEP;
   do {
      AcquireSRWLockShared(&d->gate);
      generation = d->generation;
      l.hDevice = d->device;
      l.hAllocation = b->handle;
      // The kernel normally waits for the GPU itself.
      while ((ULONG)(s = D3DKMTLock(&l)) == STATUS_BUSY && GetTickCount() - start < 5000) {
         if (stats.active) stats.map.retries++;
         Sleep(1);
      }
      if (s >= 0) InterlockedIncrement(&b->locks);
      ReleaseSRWLockShared(&d->gate);
   } while (renew(d, s, generation));
   if (stats.active) {
      const int64_t cost = fri915_now() - begin;
      stats.map.calls++;
      stats.map.total += cost;
      if (cost > stats.map.longest) stats.map.longest = cost;
   }
   return check(d, "Lock", s) ? l.pData : NULL;
}

static int idle(void *ptr, i915_handle h)
{
   struct device *d = ptr;
   struct buffer *b = from(h);
   D3DKMT_LOCK l = {0};
   NTSTATUS s;
   unsigned generation;
   l.Flags.LockEntire = 1;
   l.Flags.DonotWait = 1;
   do {
      AcquireSRWLockShared(&d->gate);
      generation = d->generation;
      l.hDevice = d->device;
      l.hAllocation = b->handle;
      s = D3DKMTLock(&l);
      if (s >= 0) {
         InterlockedIncrement(&b->locks);
         unlock_handle(d, b);
      }
      ReleaseSRWLockShared(&d->gate);
   } while (renew(d, s, generation));
   return (ULONG)s != STATUS_BUSY && check(d, "Lock", s);
}

static i915_handle make(struct device *d, unsigned bytes, unsigned stride, int tiled)
{
   struct buffer *b = NULL;
   D3DKMT_HANDLE handle;
   NTSTATUS status;
   unsigned generation;
   if (!bytes || bytes > UINT_MAX - 4095 || stride < 4) return 0;
   do {
      AcquireSRWLockShared(&d->gate);
      generation = d->generation;
      status = new_allocation(d, bytes, stride, tiled, &handle);
      if (status >= 0) b = add(d, handle, bytes, stride, tiled);
      ReleaseSRWLockShared(&d->gate);
   } while (renew(d, status, generation));
   check(d, "CreateAllocation", status);
   return (i915_handle)b;
}

static i915_handle alloc(void *ptr, unsigned bytes, unsigned stride)
{
   return make(ptr, bytes, stride, 0);
}

// The kernel takes only whole rows of tiles, and the callers round the size up to reuse the memory.
static i915_handle alloc_tiled(void *ptr, unsigned bytes, unsigned stride)
{
   const unsigned row = stride * 8;
   if (!stride || stride & 511 || stride > TILED_PITCH || bytes > UINT_MAX - row) return 0;
   return make(ptr, (bytes + row - 1) / row * row, stride, 1);
}

// Zero tables is a stream of commands only.
static int render(struct device *d, const uint32_t *words, unsigned commands, unsigned tables,
                  const struct i915_reloc *relocs, unsigned nr_relocs,
                  const i915_handle *handles, const uint8_t *written, unsigned nr_handles,
                  const uint64_t *token)
{
   const unsigned count = commands + tables;
   const IGFX_EXEC_TABLES tail = {commands};
   D3DKMT_CREATECONTEXT *ctx = &d->ctx;
   IGFX_EXEC_COMMAND head = {IGFX_RENDER_MAGIC, tables ? IGFX_EXEC_STATE_VERSION : IGFX_EXEC_VERSION};
   D3DKMT_RENDER r = {0};
   NTSTATUS status = (NTSTATUS)STATUS_REFUSED;
   const int64_t begin = stats.active ? fri915_now() : 0;
   unsigned i, generation;
   head.WordCount = count;
   head.RelocCount = nr_relocs;
   r.CommandLength = sizeof(head) + count * sizeof(*words) + nr_relocs * sizeof(*relocs) +
                     (tables ? sizeof(tail) : 0);
   // The kernel wants at least one entry, even for a stream without buffers.
   r.AllocationCount = nr_handles ? nr_handles : 1;
   if (token) {
      r.Flags.PresentRedirected = 1;
      r.PresentHistoryToken = *token;
   }
again:
   AcquireSRWLockShared(&d->gate);
   generation = d->generation;
   EnterCriticalSection(&d->guard);
   if (!ctx->hContext) status = (NTSTATUS)STATUS_REMOVED;
   else if (count && count <= (unsigned)(tables ? I915_MAX_STATE_WORDS : I915_MAX_WORDS) &&
       nr_relocs <= (unsigned)(tables ? I915_MAX_STATE_RELOCS : I915_MAX_RELOCS) &&
       r.CommandLength <= ctx->CommandBufferSize && r.AllocationCount <= ctx->AllocationListSize) {
      BYTE *out = ctx->pCommandBuffer;
      memcpy(out, &head, sizeof(head));
      out += sizeof(head);
      memcpy(out, words, count * sizeof(*words));
      out += count * sizeof(*words);
      memcpy(out, relocs, nr_relocs * sizeof(*relocs));
      if (tables) memcpy(out + nr_relocs * sizeof(*relocs), &tail, sizeof(tail));
      memset(ctx->pAllocationList, 0, r.AllocationCount * sizeof(*ctx->pAllocationList));
      for (i = 0; i < nr_handles; ++i) {
         ctx->pAllocationList[i].hAllocation = from(handles[i])->handle;
         ctx->pAllocationList[i].WriteOperation = written[i] != 0;
      }
      r.hContext = ctx->hContext;
      status = D3DKMTRender(&r);
      if (status >= 0) {
         ctx->pCommandBuffer = r.pNewCommandBuffer;
         ctx->CommandBufferSize = r.NewCommandBufferSize;
         ctx->pAllocationList = r.pNewAllocationList;
         ctx->AllocationListSize = r.NewAllocationListSize;
      }
   }
   LeaveCriticalSection(&d->guard);
   ReleaseSRWLockShared(&d->gate);
   if (renew(d, status, generation)) {
      if (d->guilty) return 0; // This may be more of the same work.
      // The programs for the GPU are in one of the empty buffers. It would hang again at once, and
      // that is when Windows stops the PC.
      if (tables) return 0;
      // A shared surface is gone for good, and so is the token of its compositor.
      for (i = 0; i < nr_handles; ++i)
         if (!from(handles[i])->handle) return 0;
      goto again;
   }
   if (stats.active) {
      stats.render += fri915_now() - begin;
      stats.submissions++;
   }
   return check(d, "Render", status);
}

static int submit(void *ptr, const uint32_t *words, unsigned count,
                  const struct i915_reloc *relocs, unsigned nr_relocs,
                  const i915_handle *handles, const uint8_t *written, unsigned nr_handles)
{
   return render(ptr, words, count, 0, relocs, nr_relocs, handles, written, nr_handles, NULL);
}

static int submit_state(void *ptr, const uint32_t *words, unsigned commands, unsigned state_words,
                        const struct i915_reloc *relocs, unsigned nr_relocs,
                        const i915_handle *handles, const uint8_t *written, unsigned nr_handles)
{
   return render(ptr, words, commands, state_words, relocs, nr_relocs, handles, written, nr_handles, NULL);
}

static void close_shared(void *ptr, const struct i915_shared *s)
{
   struct device *d = ptr;
   struct buffer *b = from(s->handle);
   D3DKMT_DESTROYALLOCATION a = {0};
   if (!b) return;
   AcquireSRWLockShared(&d->gate);
   if (b->handle) { // Not since a reset
      NTSTATUS status;
      a.hDevice = d->device;
      a.hResource = s->resource;
      status = D3DKMTDestroyAllocation(&a);
      if ((ULONG)status != STATUS_REMOVED) check(d, "DestroyAllocation of a shared surface", status);
   }
   forget(d, b);
   ReleaseSRWLockShared(&d->gate);
}

static int open_gated(struct device *d, void *share, struct i915_shared *out, NTSTATUS *status)
{
   D3DKMT_QUERYRESOURCEINFO q = {0};
   D3DKMT_OPENRESOURCE o = {0};
   D3DDDI_OPENALLOCATIONINFO info = {0};
   BYTE runtime[1024], resource[256], driver[256];
   IGFX_ALLOCATION_PRIVDATA meta = {0};
   memset(out, 0, sizeof(*out));
   q.hDevice = o.hDevice = d->device;
   q.hGlobalShare = o.hGlobalShare = (D3DKMT_HANDLE)(ULONG_PTR)share;
   *status = D3DKMTQueryResourceInfo(&q);
   if (!check(d, "QueryResourceInfo", *status) || q.NumAllocations != 1 ||
       q.PrivateRuntimeDataSize > sizeof(runtime) || q.ResourcePrivateDriverDataSize > sizeof(resource) ||
       q.TotalPrivateDriverDataSize > sizeof(driver))
      return 0;
   o.NumAllocations = 1;
   o.pOpenAllocationInfo = &info;
   o.pPrivateRuntimeData = runtime;
   o.PrivateRuntimeDataSize = q.PrivateRuntimeDataSize;
   o.pResourcePrivateDriverData = resource;
   o.ResourcePrivateDriverDataSize = q.ResourcePrivateDriverDataSize;
   o.pTotalPrivateDriverDataBuffer = driver;
   o.TotalPrivateDriverDataBufferSize = q.TotalPrivateDriverDataSize;
   *status = D3DKMTOpenResource(&o);
   if (!check(d, "OpenResource", *status)) return 0;
   out->resource = o.hResource;
   if (info.pPrivateDriverData && info.PrivateDriverDataSize >= IGFX_ALLOC_PRIVDATA_MIN_SIZE)
      memcpy(&meta, info.pPrivateDriverData, min(info.PrivateDriverDataSize, sizeof(meta)));
   if (meta.Magic != IGFX_ALLOC_PRIVDATA_MAGIC || meta.BitsPerPixel != 32 || !meta.Width || !meta.Height ||
       meta.Pitch < meta.Width * 4 || meta.Height > 32767 || meta.Tiled > 1 ||
       meta.Pitch > (meta.Tiled ? TILED_PITCH : LINEAR_PITCH) || (meta.Tiled && meta.Pitch & 511)) {
      check(d, "Shared surface layout", (NTSTATUS)STATUS_REFUSED);
   } else {
      out->handle = (i915_handle)add(d, info.hAllocation, 0, 0, 0);
   }
   if (!out->handle) {
      D3DKMT_DESTROYALLOCATION a = {0};
      a.hDevice = d->device;
      a.hResource = o.hResource;
      D3DKMTDestroyAllocation(&a);
      memset(out, 0, sizeof(*out));
      return 0;
   }
   out->pitch = meta.Pitch;
   out->width = meta.Width;
   out->height = meta.Height;
   out->tiled = meta.Tiled;
   return 1;
}

static int open_shared(void *ptr, void *share, struct i915_shared *out)
{
   struct device *d = ptr;
   NTSTATUS status = 0;
   unsigned generation;
   int ok;
   do {
      AcquireSRWLockShared(&d->gate);
      generation = d->generation;
      ok = open_gated(d, share, out, &status);
      ReleaseSRWLockShared(&d->gate);
   } while (!ok && renew(d, status, generation));
   return ok;
}

// XY_SRC_COPY_BLT. Gen 4 and 5 read and write X tiles with these bits, and then count the pitch in DWORDs.
#define COPY 0x54f00006u
#define COPY_TO_TILES (1u << 11)
#define COPY_FROM_TILES (1u << 15)

// Copies a frame to where the compositor picks it up. On Gen 3 neither side has tiles.
static int compose(void *ptr, const struct i915_frame *f, const struct i915_shared *s)
{
   struct device *d = ptr;
   static const uint32_t nothing[2] = {0, 0};
   const i915_handle handles[2] = {s->handle, f->handle};
   static const uint8_t written[2] = {1, 0};
   const struct i915_reloc relocs[2] = {{4, 0, 0, 1}, {7, 1, 0, 0}};
   const int right = min(f->x + (int)f->width, (int)s->width);
   const int bottom = min(f->y + (int)f->height, (int)s->height);
   if (s->handle && from(s->handle)->handle && f->x >= 0 && f->y >= 0 && right > f->x &&
       bottom > f->y && f->pitch <= (f->tiled ? TILED_PITCH : LINEAR_PITCH)) {
      const uint32_t copy[8] = {
         COPY | (s->tiled ? COPY_TO_TILES : 0) | (f->tiled ? COPY_FROM_TILES : 0),
         0x03cc0000 | (s->tiled ? s->pitch / 4 : s->pitch), (uint32_t)f->y << 16 | f->x,
         (uint32_t)bottom << 16 | right, 0, 0, f->tiled ? f->pitch / 4 : f->pitch, 0,
      };
      if (render(d, copy, 8, 0, relocs, 2, handles, written, 2, &f->token)) return 1;
   }
   render(d, nothing, 2, 0, NULL, 0, NULL, NULL, 0, &f->token);
   return 0;
}

static int wait(void *ptr)
{
   struct device *d = ptr;
   D3DKMT_WAITFORIDLE w = {0};
   NTSTATUS status;
   unsigned generation;
   do {
      AcquireSRWLockShared(&d->gate);
      generation = d->generation;
      w.hDevice = d->device;
      status = D3DKMTWaitForIdle(&w);
      ReleaseSRWLockShared(&d->gate);
   } while (renew(d, status, generation));
   return check(d, "WaitForIdle", status);
}

// Windows Vista does not have these two, and would not load the DLL if it imported them. Without
// marks the callers wait for the GPU by other means.
typedef NTSTATUS (APIENTRY *create_object)(D3DKMT_CREATESYNCHRONIZATIONOBJECT2 *);
typedef NTSTATUS (APIENTRY *signal_object)(const D3DKMT_SIGNALSYNCHRONIZATIONOBJECT2 *);

static FARPROC gdi_function(const char *name)
{
   return GetProcAddress(GetModuleHandleW(L"gdi32.dll"), name);
}

static unsigned mark(void *ptr)
{
   struct device *d = ptr;
   D3DKMT_SIGNALSYNCHRONIZATIONOBJECT2 s = {0};
   struct mark *m;
   unsigned id = 0;
   AcquireSRWLockShared(&d->gate);
   EnterCriticalSection(&d->guard);
   if (d->no_marks) goto out;
   const create_object create = (create_object)gdi_function("D3DKMTCreateSynchronizationObject2");
   const signal_object signal = (signal_object)gdi_function("D3DKMTSignalSynchronizationObject2");
   if (!create || !signal) {
      d->no_marks = 1;
      goto out;
   }
   if (!++d->marked) d->marked = MARKS;
   m = &d->marks[d->marked % MARKS];
   if (!m->object) {
      D3DKMT_CREATESYNCHRONIZATIONOBJECT2 c = {0};
      if (!m->event) m->event = CreateEventW(NULL, TRUE, FALSE, NULL);
      c.hDevice = d->device;
      c.Info.Type = D3DDDI_CPU_NOTIFICATION;
      c.Info.CPUNotification.Event = m->event;
      const NTSTATUS status = m->event ? create(&c) : (NTSTATUS)STATUS_REFUSED;
      if ((ULONG)status == STATUS_REMOVED) goto out;
      if (!check(d, "CreateSynchronizationObject", status)) {
         d->no_marks = 1;
         goto out;
      }
      m->object = c.hSyncObject;
   } else if (WaitForSingleObject(m->event, 5000) != WAIT_OBJECT_0) {
      goto out; // The last use is still ahead of the GPU.
   }
   ResetEvent(m->event);
   m->id = d->marked;
   s.hContext = d->ctx.hContext;
   s.ObjectCount = 1;
   s.ObjectHandleArray[0] = m->object;
   if (check(d, "SignalSynchronizationObject", signal(&s)))
      id = m->id;
   else
      SetEvent(m->event);
out:
   LeaveCriticalSection(&d->guard);
   ReleaseSRWLockShared(&d->gate);
   return id;
}

static int reached(void *ptr, unsigned id, unsigned milliseconds)
{
   struct device *d = ptr;
   const struct mark *m = &d->marks[id % MARKS];
   // Once the entry has another mark, this one has been reached.
   return m->id != id || WaitForSingleObject(m->event, milliseconds) == WAIT_OBJECT_0;
}

// GPU copy to the window. Win32k supplies the clip list.
static int present(void *ptr, i915_handle h, void *window, unsigned width, unsigned height)
{
   struct device *d = ptr;
   D3DKMT_PRESENT p = {0};
   p.Flags.Rotate = 1; /* If the screen is turned */
   RECT client;
   NTSTATUS status;
   unsigned generation;
   if (!window || !GetClientRect(window, &client)) return 0;
   if (client.right > (LONG)width) client.right = width;
   if (client.bottom > (LONG)height) client.bottom = height;
   if (client.right <= 0 || client.bottom <= 0) return 1; // Minimised
   p.hWindow = window;
   p.SrcRect = p.DstRect = client; // Both relative to the window
   p.SubRectCnt = 1; // Zero is refused
   p.pSrcSubRects = &client;
   p.Flags.Blt = 1;
   p.Flags.SrcRectValid = 1;
   p.Flags.DstRectValid = 1;
   do {
      AcquireSRWLockShared(&d->gate);
      generation = d->generation;
      EnterCriticalSection(&d->guard);
      p.hContext = d->ctx.hContext;
      p.hSource = from(h)->handle;
      status = p.hContext ? D3DKMTPresent(&p) : (NTSTATUS)STATUS_REMOVED;
      LeaveCriticalSection(&d->guard);
      ReleaseSRWLockShared(&d->gate);
   } while (renew(d, status, generation));
   return check(d, "Present", status);
}

// The GPU and the output of a monitor. A DC of the whole screen will not do, because Windows
// refuses it as soon as there are two monitors.
static NTSTATUS open_monitor(HMONITOR monitor, D3DKMT_OPENADAPTERFROMHDC *a)
{
   MONITORINFOEXA info = {0};
   info.cbSize = sizeof(info);
   const BOOL known = GetMonitorInfoA(monitor, (MONITORINFO *)&info);
   a->hDc = known ? CreateDCA(info.szDevice, info.szDevice, NULL, NULL) : CreateDCA("DISPLAY", NULL, NULL, NULL);
   if (!a->hDc) return (NTSTATUS)STATUS_MISSING;
   const NTSTATUS status = D3DKMTOpenAdapterFromHdc(a);
   DeleteDC(a->hDc);
   return status;
}

// Each monitor has its own vertical blanks. One at another GPU leaves everything as it is.
static void follow(struct device *d, HMONITOR monitor)
{
   D3DKMT_OPENADAPTERFROMHDC a = {0};
   if (open_monitor(monitor, &a) < 0) return;
   const D3DKMT_CLOSEADAPTER c = {a.hAdapter};
   D3DKMTCloseAdapter(&c);
   if (a.AdapterLuid.LowPart == d->luid.LowPart && a.AdapterLuid.HighPart == d->luid.HighPart)
      d->source = a.VidPnSourceId;
   d->monitor = monitor;
}

static int vblank(void *ptr, void *window)
{
   struct device *d = ptr;
   const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
   if (monitor != d->monitor) follow(d, monitor);
   D3DKMT_WAITFORVERTICALBLANKEVENT w = {0};
   w.hAdapter = d->adapter;
   w.VidPnSourceId = d->source;
   if (D3DKMTWaitForVerticalBlankEvent(&w) == 0) return 1;
   d->monitor = NULL; // The display is off, or the monitors have changed.
   return 0;
}

__declspec(dllexport) int __cdecl fri915_open(struct i915_transport *io)
{
   struct device *d;
   D3DKMT_OPENADAPTERFROMHDC a = {0};
   D3DKMT_QUERYADAPTERINFO q = {0};
   IGFX_ADAPTER_INFO info = {0};
   NTSTATUS status;
   if (io->version != I915_TRANSPORT_VERSION) return 0;
   d = calloc(1, sizeof(*d));
   if (!d) return 0;
   InitializeCriticalSection(&d->guard);
   InitializeSRWLock(&d->gate);
   status = open_monitor(MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY), &a);
   if (!check(d, "OpenAdapter", status)) goto fail;
   d->adapter = q.hAdapter = a.hAdapter;
   d->source = a.VidPnSourceId;
   d->luid = a.AdapterLuid;
   io->luid[0] = a.AdapterLuid.LowPart;
   io->luid[1] = (uint32_t)a.AdapterLuid.HighPart;
   q.Type = KMTQAITYPE_UMDRIVERPRIVATE;
   q.pPrivateDriverData = &info;
   q.PrivateDriverDataSize = sizeof(info);
   if (!check(d, "QueryAdapterInfo", D3DKMTQueryAdapterInfo(&q)) ||
       info.VendorId != 0x8086 ||
       !(info.Generation == 3 || ((info.Generation == 4 || info.Generation == 5) && info.Features & IGFX_FEATURE_STATE))) goto fail;
   if (!new_device(d)) goto fail;
   io->device = d;
   io->pci_id = info.DeviceId;
   io->aperture_mb = info.ApertureSize >> 20;
   io->tiles = (info.Features & IGFX_FEATURE_TILES) != 0;
   io->generation = info.Generation;
   io->swizzle[0] = info.Features >> IGFX_FEATURE_SWIZZLE_SHIFT & 15;
   io->swizzle[1] = info.Features >> (IGFX_FEATURE_SWIZZLE_SHIFT + 4) & 15;
   io->alloc = alloc;
   if (info.Generation >= 4 && info.Features & IGFX_FEATURE_TILED_WINDOWS) io->alloc_tiled = alloc_tiled;
   io->release = release;
   io->lock = lock;
   io->unlock = unlock;
   io->idle = idle;
   io->submit = submit;
   io->submit_state = submit_state;
   io->wait = wait;
   io->mark = mark;
   io->reached = reached;
   io->resets = &d->generation;
   io->settle = settle;
   io->present = present;
   io->open_shared = open_shared;
   io->close_shared = close_shared;
   io->compose = compose;
   io->vblank = vblank;
   io->close = close_device;
   return 1;
fail:
   close_device(d);
   return 0;
}
