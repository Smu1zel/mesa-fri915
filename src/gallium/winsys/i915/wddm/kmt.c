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

#define STATUS_REFUSED 0xc000000du // The kernel did not accept the stream
#define STATUS_BUSY 0xc01e0102u    // STATUS_GRAPHICS_ALLOCATION_BUSY

// Windows sets the event when the GPU gets to the mark.
enum { MARKS = 16 };
struct mark {
   HANDLE event;
   D3DKMT_HANDLE object;
   volatile unsigned id;
};

struct device {
   D3DKMT_HANDLE adapter, device;
   D3DDDI_VIDEO_PRESENT_SOURCE_ID source;
   D3DKMT_CREATECONTEXT ctx; // Holds the current command buffer
   CRITICAL_SECTION guard;   // Protects ctx
   volatile LONG reports;
   struct mark marks[MARKS]; // Protected by guard, except for waiting
   unsigned marked;
   int no_marks;
};

static int check(struct device *d, const char *step, NTSTATUS status)
{
   if (status >= 0) return 1;
   if (InterlockedIncrement(&d->reports) <= 16)
      fprintf(stderr, "%s failed: NTSTATUS %08lx\n", step, (ULONG)status);
   return 0;
}

static void close_device(void *ptr)
{
   struct device *d = ptr;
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
   DeleteCriticalSection(&d->guard);
   free(d);
}

static void release(void *ptr, unsigned h)
{
   struct device *d = ptr;
   D3DKMT_DESTROYALLOCATION a = {0};
   a.hDevice = d->device;
   a.AllocationCount = 1;
   a.phAllocationList = &h;
   check(d, "DestroyAllocation", D3DKMTDestroyAllocation(&a));
}

static int unlock(void *ptr, unsigned h)
{
   struct device *d = ptr;
   D3DKMT_UNLOCK u = {0};
   const int64_t start = stats.active ? fri915_now() : 0;
   int ok;
   u.hDevice = d->device;
   u.NumAllocations = 1;
   u.phAllocations = &h;
   ok = check(d, "Unlock", D3DKMTUnlock(&u));
   if (stats.active) stats.unlock += fri915_now() - start;
   return ok;
}

static void *lock(void *ptr, unsigned h, int mode)
{
   struct device *d = ptr;
   D3DKMT_LOCK l = {0};
   NTSTATUS s;
   const DWORD start = GetTickCount();
   const int64_t begin = stats.active ? fri915_now() : 0;
   l.hDevice = d->device;
   l.hAllocation = h;
   l.Flags.LockEntire = 1;
   l.Flags.ReadOnly = mode == I915_LOCK_READ;
   // The kernel normally waits for the GPU itself.
   while ((ULONG)(s = D3DKMTLock(&l)) == STATUS_BUSY && GetTickCount() - start < 5000) {
      if (stats.active) stats.map.retries++;
      Sleep(1);
   }
   if (stats.active) {
      const int64_t cost = fri915_now() - begin;
      stats.map.calls++;
      stats.map.total += cost;
      if (cost > stats.map.longest) stats.map.longest = cost;
   }
   return check(d, "Lock", s) ? l.pData : NULL;
}

static int idle(void *ptr, unsigned h)
{
   struct device *d = ptr;
   D3DKMT_LOCK l = {0};
   NTSTATUS s;
   l.hDevice = d->device;
   l.hAllocation = h;
   l.Flags.LockEntire = 1;
   l.Flags.DonotWait = 1;
   s = D3DKMTLock(&l);
   if ((ULONG)s == STATUS_BUSY || !check(d, "Lock", s)) return 0;
   return unlock(d, h);
}

static unsigned alloc(void *ptr, unsigned bytes, unsigned stride)
{
   struct device *d = ptr;
   D3DKMT_CREATEALLOCATION ca = {0};
   D3DDDI_ALLOCATIONINFO ai = {0};
   IGFX_ALLOCATION_PRIVDATA meta = {IGFX_ALLOC_PRIVDATA_MAGIC, 0, 0, 0, 32, D3DDDIFMT_A8R8G8B8};
   if (!bytes || bytes > UINT_MAX - 4095 || stride < 4) return 0;
   meta.Pitch = stride;
   meta.Width = stride / 4;
   meta.Height = bytes / stride;
   meta.Size = (bytes + 4095u) & ~4095u;
   ai.pPrivateDriverData = &meta;
   ai.PrivateDriverDataSize = sizeof(meta);
   ca.hDevice = d->device;
   ca.NumAllocations = 1;
   ca.pAllocationInfo = &ai;
   return check(d, "CreateAllocation", D3DKMTCreateAllocation(&ca)) ? ai.hAllocation : 0;
}

static int render(struct device *d, const uint32_t *words, unsigned count,
                  const struct i915_reloc *relocs, unsigned nr_relocs,
                  const unsigned *handles, const uint8_t *written, unsigned nr_handles,
                  const uint64_t *token)
{
   D3DKMT_CREATECONTEXT *ctx = &d->ctx;
   IGFX_EXEC_COMMAND head = {IGFX_RENDER_MAGIC, IGFX_EXEC_VERSION};
   D3DKMT_RENDER r = {0};
   NTSTATUS status = (NTSTATUS)STATUS_REFUSED;
   const int64_t begin = stats.active ? fri915_now() : 0;
   unsigned i;
   head.WordCount = count;
   head.RelocCount = nr_relocs;
   r.CommandLength = sizeof(head) + count * sizeof(*words) + nr_relocs * sizeof(*relocs);
   // The kernel wants at least one entry, even for a stream without buffers.
   r.AllocationCount = nr_handles ? nr_handles : 1;
   if (token) {
      r.Flags.PresentRedirected = 1;
      r.PresentHistoryToken = *token;
   }
   EnterCriticalSection(&d->guard);
   if (count && count <= I915_MAX_WORDS && nr_relocs <= I915_MAX_RELOCS &&
       r.CommandLength <= ctx->CommandBufferSize && r.AllocationCount <= ctx->AllocationListSize) {
      BYTE *out = ctx->pCommandBuffer;
      memcpy(out, &head, sizeof(head));
      out += sizeof(head);
      memcpy(out, words, count * sizeof(*words));
      out += count * sizeof(*words);
      memcpy(out, relocs, nr_relocs * sizeof(*relocs));
      memset(ctx->pAllocationList, 0, r.AllocationCount * sizeof(*ctx->pAllocationList));
      for (i = 0; i < nr_handles; ++i) {
         ctx->pAllocationList[i].hAllocation = handles[i];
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
   if (stats.active) {
      stats.render += fri915_now() - begin;
      stats.submissions++;
   }
   return check(d, "Render", status);
}

static int submit(void *ptr, const uint32_t *words, unsigned count,
                  const struct i915_reloc *relocs, unsigned nr_relocs,
                  const unsigned *handles, const uint8_t *written, unsigned nr_handles)
{
   return render(ptr, words, count, relocs, nr_relocs, handles, written, nr_handles, NULL);
}

static void close_shared(void *ptr, const struct i915_shared *s)
{
   struct device *d = ptr;
   D3DKMT_DESTROYALLOCATION a = {0};
   if (!s->resource) return;
   a.hDevice = d->device;
   a.hResource = s->resource;
   check(d, "DestroyAllocation of a shared surface", D3DKMTDestroyAllocation(&a));
}

static int open_shared(void *ptr, void *share, struct i915_shared *out)
{
   struct device *d = ptr;
   D3DKMT_QUERYRESOURCEINFO q = {0};
   D3DKMT_OPENRESOURCE o = {0};
   D3DDDI_OPENALLOCATIONINFO info = {0};
   BYTE runtime[1024], resource[256], driver[256];
   IGFX_ALLOCATION_PRIVDATA meta = {0};
   memset(out, 0, sizeof(*out));
   q.hDevice = o.hDevice = d->device;
   q.hGlobalShare = o.hGlobalShare = (D3DKMT_HANDLE)(ULONG_PTR)share;
   if (!check(d, "QueryResourceInfo", D3DKMTQueryResourceInfo(&q)) || q.NumAllocations != 1 ||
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
   if (!check(d, "OpenResource", D3DKMTOpenResource(&o))) return 0;
   out->resource = o.hResource;
   if (info.pPrivateDriverData && info.PrivateDriverDataSize >= IGFX_ALLOC_PRIVDATA_MIN_SIZE)
      memcpy(&meta, info.pPrivateDriverData, min(info.PrivateDriverDataSize, sizeof(meta)));
   if (meta.Magic != IGFX_ALLOC_PRIVDATA_MAGIC || meta.BitsPerPixel != 32 || !meta.Width || !meta.Height ||
       meta.Pitch < meta.Width * 4 || meta.Pitch > 32764 || meta.Height > 32767) {
      check(d, "Shared surface layout", (NTSTATUS)STATUS_REFUSED);
      close_shared(d, out);
      memset(out, 0, sizeof(*out));
      return 0;
   }
   out->handle = info.hAllocation;
   out->pitch = meta.Pitch;
   out->width = meta.Width;
   out->height = meta.Height;
   return 1;
}

// Copies a frame to where the compositor picks it up.
static int compose(void *ptr, const struct i915_frame *f, const struct i915_shared *s)
{
   struct device *d = ptr;
   static const uint32_t nothing[2] = {0, 0};
   const unsigned handles[2] = {s->handle, f->handle};
   static const uint8_t written[2] = {1, 0};
   const struct i915_reloc relocs[2] = {{4, 0, 0, 1}, {7, 1, 0, 0}};
   const int right = min(f->x + (int)f->width, (int)s->width);
   const int bottom = min(f->y + (int)f->height, (int)s->height);
   if (s->handle && f->x >= 0 && f->y >= 0 && right > f->x && bottom > f->y && f->pitch <= 32764) {
      const uint32_t copy[8] = {
         0x54f00006, 0x03cc0000 | s->pitch, (uint32_t)f->y << 16 | f->x,
         (uint32_t)bottom << 16 | right, 0, 0, f->pitch, 0,
      };
      if (render(d, copy, 8, relocs, 2, handles, written, 2, &f->token)) return 1;
   }
   render(d, nothing, 2, NULL, 0, NULL, NULL, 0, &f->token);
   return 0;
}

static int wait(void *ptr)
{
   struct device *d = ptr;
   D3DKMT_WAITFORIDLE w = {0};
   w.hDevice = d->device;
   return check(d, "WaitForIdle", D3DKMTWaitForIdle(&w));
}

static unsigned mark(void *ptr)
{
   struct device *d = ptr;
   D3DKMT_SIGNALSYNCHRONIZATIONOBJECT2 s = {0};
   struct mark *m;
   unsigned id = 0;
   EnterCriticalSection(&d->guard);
   if (d->no_marks) goto out;
   if (!++d->marked) d->marked = MARKS;
   m = &d->marks[d->marked % MARKS];
   if (!m->object) {
      D3DKMT_CREATESYNCHRONIZATIONOBJECT2 c = {0};
      m->event = CreateEventW(NULL, TRUE, FALSE, NULL);
      c.hDevice = d->device;
      c.Info.Type = D3DDDI_CPU_NOTIFICATION;
      c.Info.CPUNotification.Event = m->event;
      if (!m->event || !check(d, "CreateSynchronizationObject", D3DKMTCreateSynchronizationObject2(&c))) {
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
   if (check(d, "SignalSynchronizationObject", D3DKMTSignalSynchronizationObject2(&s)))
      id = m->id;
   else
      SetEvent(m->event);
out:
   LeaveCriticalSection(&d->guard);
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
static int present(void *ptr, unsigned h, void *window, unsigned width, unsigned height)
{
   struct device *d = ptr;
   D3DKMT_PRESENT p = {0};
   RECT client;
   NTSTATUS status;
   if (!window || !GetClientRect(window, &client)) return 0;
   if (client.right > (LONG)width) client.right = width;
   if (client.bottom > (LONG)height) client.bottom = height;
   if (client.right <= 0 || client.bottom <= 0) return 1; // Minimised
   p.hContext = d->ctx.hContext;
   p.hWindow = window;
   p.hSource = h;
   p.SrcRect = p.DstRect = client; // Both relative to the window
   p.SubRectCnt = 1; // Zero is refused
   p.pSrcSubRects = &client;
   p.Flags.Blt = 1;
   p.Flags.SrcRectValid = 1;
   p.Flags.DstRectValid = 1;
   EnterCriticalSection(&d->guard);
   status = D3DKMTPresent(&p);
   LeaveCriticalSection(&d->guard);
   return check(d, "Present", status);
}

static int vblank(void *ptr)
{
   struct device *d = ptr;
   D3DKMT_WAITFORVERTICALBLANKEVENT w = {0};
   w.hAdapter = d->adapter;
   w.VidPnSourceId = d->source;
   return D3DKMTWaitForVerticalBlankEvent(&w) == 0; // Fails while the display is off
}

__declspec(dllexport) int __cdecl fri915_open(struct i915_transport *io)
{
   struct device *d;
   D3DKMT_OPENADAPTERFROMHDC a = {0};
   D3DKMT_QUERYADAPTERINFO q = {0};
   IGFX_ADAPTER_INFO info = {0};
   D3DKMT_CREATEDEVICE dev = {0};
   NTSTATUS status;
   if (io->version != I915_TRANSPORT_VERSION) return 0;
   d = calloc(1, sizeof(*d));
   if (!d) return 0;
   InitializeCriticalSection(&d->guard);
   a.hDc = CreateDCA("DISPLAY", NULL, NULL, NULL);
   if (!a.hDc) goto fail;
   status = D3DKMTOpenAdapterFromHdc(&a);
   DeleteDC(a.hDc);
   if (!check(d, "OpenAdapter", status)) goto fail;
   d->adapter = q.hAdapter = a.hAdapter;
   d->source = a.VidPnSourceId;
   io->luid[0] = a.AdapterLuid.LowPart;
   io->luid[1] = (uint32_t)a.AdapterLuid.HighPart;
   q.Type = KMTQAITYPE_UMDRIVERPRIVATE;
   q.pPrivateDriverData = &info;
   q.PrivateDriverDataSize = sizeof(info);
   if (!check(d, "QueryAdapterInfo", D3DKMTQueryAdapterInfo(&q)) ||
       info.VendorId != 0x8086 || info.Generation != 3) goto fail;
   dev.hAdapter = d->adapter;
   if (!check(d, "CreateDevice", D3DKMTCreateDevice(&dev))) goto fail;
   d->device = d->ctx.hDevice = dev.hDevice;
   d->ctx.EngineAffinity = 1;
   d->ctx.ClientHint = D3DKMT_CLIENTHINT_OPENGL;
   if (!check(d, "CreateContext", D3DKMTCreateContext(&d->ctx))) goto fail;
   io->device = d;
   io->pci_id = info.DeviceId;
   io->aperture_mb = info.ApertureSize >> 20;
   io->tiles = (info.Features & IGFX_FEATURE_TILES) != 0;
   io->alloc = alloc;
   io->release = release;
   io->lock = lock;
   io->unlock = unlock;
   io->idle = idle;
   io->submit = submit;
   io->wait = wait;
   io->mark = mark;
   io->reached = reached;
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
