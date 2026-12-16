// SPDX-License-Identifier: MIT
// SDK side of the Windows winsys. This DLL owns all KMT handles and mappings.
#define _WIN32_WINNT 0x0601
#define NTDDI_VERSION 0x06010000
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <stdio.h>
#include <stdlib.h>
#include "igfx_shared.h"
#include "transport.h"
#define FRI915_PROFILE_PROVIDER
#include "profile.h"

struct storage {
   unsigned handle, bytes;
};

struct device {
   struct storage buffers[64];
   unsigned submissions;
   D3DKMT_HANDLE adapter, device;
   D3DKMT_CREATECONTEXT ctx;
   int failed;
};

static int check(struct device *d, const char *step, NTSTATUS status)
{
   if (!status) return 1;
   fprintf(stderr, "%s failed: NTSTATUS %08lx\n", step, (ULONG)status);
   d->failed = 1;
   return 0;
}

static void close_device(void *ptr)
{
   struct device *d = ptr;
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
   free(d);
}

static struct storage *find_storage(struct device *d, unsigned h)
{
   unsigned i;
   for (i = 0; i < 64; ++i)
      if (d->buffers[i].handle == h) return &d->buffers[i];
   return NULL;
}

static void release(void *ptr, unsigned h)
{
   struct device *d = ptr;
   D3DKMT_DESTROYALLOCATION a = {0};
   struct storage *bo = find_storage(d, h);
   if (bo) bo->handle = 0;
   a.hDevice = d->device;
   a.AllocationCount = 1;
   a.phAllocationList = &h;
   check(d, "DestroyAllocation", D3DKMTDestroyAllocation(&a));
}

static int unlock(void *ptr, unsigned h)
{
   struct device *d = ptr;
   D3DKMT_UNLOCK u = {0};
   NTSTATUS status;
   int64_t start = stats.active ? fri915_now() : 0;
   u.hDevice = d->device;
   u.NumAllocations = 1;
   u.phAllocations = &h;
   status = D3DKMTUnlock(&u);
   if (stats.active) stats.unlock += fri915_now() - start;
   return check(d, "Unlock", status);
}

static void *lock_buffer(void *ptr, unsigned h, int write, struct fri915_lock_stats *sample)
{
   struct device *d = ptr;
   D3DKMT_LOCK l = {0};
   NTSTATUS s;
   DWORD start = GetTickCount();
   int64_t begin = stats.active ? fri915_now() : 0;
   if (d->failed) return NULL;
   l.hDevice = d->device;
   l.hAllocation = h;
   l.Flags.LockEntire = 1;
   l.Flags.DonotWait = 1;
   if (!write) l.Flags.ReadOnly = 1;
   for (;;) {
      s = D3DKMTLock(&l);
      if ((ULONG)s != 0xc01e0102u || GetTickCount()-start >= 5000) break;
      if (stats.active) {
         int64_t sleep = fri915_now();
         Sleep(1);
         sample->sleep += fri915_now() - sleep;
         sample->retries++;
      } else Sleep(1);
   }
   if (stats.active) {
      int64_t cost = fri915_now() - begin;
      sample->calls++;
      sample->total += cost;
      if (cost > sample->longest) sample->longest = cost;
   }
   if (!check(d, "Lock", s)) return NULL;
   if (!l.pData) { unlock(d,h); return NULL; }
   return (BYTE *)l.pData + IGFX_RENDER_GUARD;
}

static void *lock(void *ptr, unsigned h, int write)
{
   return lock_buffer(ptr, h, write, &stats.map);
}

static unsigned alloc(void *ptr, unsigned bytes)
{
   struct device *d = ptr;
   D3DKMT_CREATEALLOCATION ca = {0};
   D3DDDI_ALLOCATIONINFO ai = {0};
   IGFX_ALLOCATION_PRIVDATA meta = {IGFX_ALLOC_PRIVDATA_MAGIC, 1024, 0,
                                    4096, 32, D3DDDIFMT_A8R8G8B8, 0, 0};
   struct storage *bo = find_storage(d, 0);
   BYTE *data;
   if (!bo || !bytes || bytes > IGFX_TARGET_MAX_BYTES || d->failed) return 0;
   // Encode storage in page rows. Put the trailing sentinel immediately
   // after the requested bytes, before any page-rounding slack.
   meta.Size = ((bytes + 4095u) & ~4095u) + 2 * IGFX_RENDER_GUARD;
   meta.Height = meta.Size / 4096;
   ai.pPrivateDriverData = &meta;
   ai.PrivateDriverDataSize = sizeof(meta);
   ca.hDevice = d->device;
   ca.NumAllocations = 1;
   ca.pAllocationInfo = &ai;
   if (!check(d, "CreateAllocation", D3DKMTCreateAllocation(&ca))) return 0;
   data = lock(d, ai.hAllocation, 1);
   if (data) {
      memset(data - IGFX_RENDER_GUARD, 0xa5, IGFX_RENDER_GUARD);
      memset(data, 0, bytes);
      memset(data + bytes, 0x5a, IGFX_RENDER_GUARD);
      if (unlock(d, ai.hAllocation)) {
         bo->handle = ai.hAllocation;
         bo->bytes = bytes;
         return ai.hAllocation;
      }
   }
   release(d, ai.hAllocation);
   return 0;
}

static int submit(void *ptr, unsigned h, const uint32_t *words, unsigned count,
                  unsigned reloc, unsigned usage)
{
   struct device *d = ptr;
   D3DKMT_CREATECONTEXT *ctx = &d->ctx;
   D3DKMT_RENDER r = {0};
   IGFX_BATCH_COMMAND cmd = {IGFX_RENDER_MAGIC, IGFX_BATCH_VERSION, IGFX_RENDER_SLOT};
   BYTE *data, *before, *after;
   int64_t begin;
   NTSTATUS status;
   unsigned i;
   struct storage *bo = find_storage(d, h);
   if (!h || !bo || d->failed || !count || count > IGFX_BATCH_MAX_WORDS || reloc >= count ||
       !ctx->pCommandBuffer || ctx->CommandBufferSize < sizeof(cmd) ||
       !ctx->pAllocationList || ctx->AllocationListSize < 2) return 0;
   cmd.Usage = usage;
   cmd.Count = count;
   cmd.RelocWord = reloc;
   memcpy(cmd.Words, words, count * sizeof(*words));
   memcpy(ctx->pCommandBuffer, &cmd, sizeof(cmd));
   memset(ctx->pAllocationList, 0, 2 * sizeof(*ctx->pAllocationList));
   ctx->pAllocationList[IGFX_RENDER_SLOT].hAllocation = h;
   ctx->pAllocationList[IGFX_RENDER_SLOT].WriteOperation = 1;
   r.hContext = ctx->hContext;
   r.CommandLength = sizeof(cmd);
   r.AllocationCount = 2;
   if (d->submissions++ < 4) {
      printf("D3DKMTRender bo=%x words=%u reloc=%u\n", h, count, reloc);
      fflush(stdout);
   }
   begin = stats.active ? fri915_now() : 0;
   status = D3DKMTRender(&r);
   if (stats.active) {
      stats.render += fri915_now() - begin;
      stats.submissions++;
   }
   if (!check(d, "Render", status)) return 0;
   ctx->pCommandBuffer = r.pNewCommandBuffer;
   ctx->CommandBufferSize = r.NewCommandBufferSize;
   ctx->pAllocationList = r.pNewAllocationList;
   ctx->AllocationListSize = r.NewAllocationListSize;
   // Synchronized lock waits for this allocation's VidSch write fence.
   data = lock_buffer(d, h, 0, usage == IGFX_BATCH_FILL ? &stats.clear : &stats.draw);
   if (!data) return 0;
   // Only skip the CPU sentinel comparison. Both fence waits and all guard
   // allocations stay in place. The probe rechecks the BO after timing.
   if (stats.active && stats.skip_scan) return unlock(d, h) && !d->failed;
   begin = stats.active ? fri915_now() : 0;
   before = data - IGFX_RENDER_GUARD;
   after = data + bo->bytes;
   for (i = 0; i < IGFX_RENDER_GUARD; ++i) {
      if (before[i] != 0xa5 || after[i] != 0x5a) {
         fprintf(stderr, "Guard changed at %u\n", i);
         d->failed = 1;
         break;
      }
   }
   if (stats.active) {
      stats.scans++;
      stats.guards += fri915_now() - begin;
   }
   return unlock(d, h) && !d->failed;
}

__declspec(dllexport) int __cdecl fri915_open(struct i915_transport *io)
{
   struct device *d = calloc(1, sizeof(*d));
   D3DKMT_OPENADAPTERFROMHDC a = {0};
   D3DKMT_QUERYADAPTERINFO q = {0};
   IGFX_ADAPTER_INFO info = {0};
   D3DKMT_CREATEDEVICE dev = {0};
   NTSTATUS status;
   if (!d) return 0;
   a.hDc = CreateDCA("DISPLAY", NULL, NULL, NULL);
   if (!a.hDc) goto fail;
   status = D3DKMTOpenAdapterFromHdc(&a);
   DeleteDC(a.hDc);
   if (!check(d, "OpenAdapter", status)) goto fail;
   d->adapter = q.hAdapter = a.hAdapter;
   q.Type = KMTQAITYPE_UMDRIVERPRIVATE;
   q.pPrivateDriverData = &info;
   q.PrivateDriverDataSize = sizeof(info);
   if (!check(d, "QueryAdapterInfo", D3DKMTQueryAdapterInfo(&q)) ||
       info.VendorId != 0x8086 || info.DeviceId != 0x2582 || info.Generation != 3) goto fail;
   dev.hAdapter = d->adapter;
   if (!check(d, "CreateDevice", D3DKMTCreateDevice(&dev))) goto fail;
   d->device = d->ctx.hDevice = dev.hDevice;
   d->ctx.EngineAffinity = 1;
   d->ctx.ClientHint = D3DKMT_CLIENTHINT_OPENGL;
   if (!check(d, "CreateContext", D3DKMTCreateContext(&d->ctx))) goto fail;
   io->device = d;
   io->pci_id = info.DeviceId;
   io->aperture_mb = info.ApertureSize >> 20;
   io->alloc = alloc;
   io->release = release;
   io->lock = lock;
   io->unlock = unlock;
   io->submit = submit;
   io->close = close_device;
   return 1;
fail:
   close_device(d);
   return 0;
}
