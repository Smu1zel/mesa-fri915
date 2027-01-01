/* SPDX-License-Identifier: MIT */
/* Command submission through the Direct3D runtime's callbacks. The runtime
 * makes sure that only one thread at a time uses a device, except for the
 * question whether a submission has finished. */
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9types.h>
#include <d3d9caps.h>
#include "ddi.h"
#include "runtime.h"

_Static_assert(sizeof(struct i915_reloc) == sizeof(IGFX_EXEC_RELOC), "relocation layout");
_Static_assert(I915_MAX_WORDS == IGFX_EXEC_MAX_WORDS && I915_MAX_RELOCS == IGFX_EXEC_MAX_RELOCS &&
               I915_MAX_BUFFERS == IGFX_EXEC_MAX_BUFFERS, "stream limits");
_Static_assert(I915_MAX_STATE_WORDS == IGFX_EXEC_STATE_MAX_WORDS && I915_MAX_STATE_RELOCS == IGFX_EXEC_STATE_MAX_RELOCS &&
               I915_MAX_STATE_BUFFERS == IGFX_EXEC_STATE_MAX_BUFFERS && I915_BITSTREAM_START == IGFX_EXEC_BITSTREAM_START, "limits of streams with tables");

#define STILL_DRAWING ((HRESULT)0x8876021cL)

/* The runtime has no "wait for idle". Every submission also lists one of these
 * small buffers as written, so locking it waits for that submission. A frame may
 * need several submissions. With too few buffers, asking for the last frame
 * would wait for the next one. */
enum { FENCES = 32 };

struct attached {
   D3DKMT_HANDLE handle;
   HANDLE resource;
   bool dead;     /* Freed with its resource, but still in use here */
   bool released; /* The other way round */
};

struct umd_runtime {
   HANDLE device;
   D3DDDI_DEVICECALLBACKS cb;
   D3DDDICB_CREATECONTEXT ctx; /* Holds the current command buffer */
   D3DKMT_HANDLE fence[FENCES];
   unsigned submitted, completed;
   unsigned generation;
   bool pictures;                /* The kernel driver knows IGFX_EXEC_PICTURE */
   IGFX_EXEC_PICTURE picture;    /* For the next submission, with handles. Pitch is zero if there is none. */
   CRITICAL_SECTION calling;
   struct attached *attached;
   unsigned nr_attached, max_attached;
   unsigned reports;
};

bool umd_trace, umd_shaders, umd_stats;

static struct { unsigned calls; int64_t time, longest; } steps[UMD_STEPS];
static unsigned words_sent;

static int64_t ticks(void)
{
   LARGE_INTEGER t;
   QueryPerformanceCounter(&t);
   return t.QuadPart;
}

int64_t umd_begin(void) { return umd_stats ? ticks() : 0; }

void umd_end(enum umd_step step, int64_t begin)
{
   if (!umd_stats) return;
   const int64_t cost = ticks() - begin;
   steps[step].calls++;
   steps[step].time += cost;
   if (cost > steps[step].longest) steps[step].longest = cost;
}

void umd_frame(void)
{
   static const char *const names[UMD_STEPS] = {"draw", "upload", "lock", "submit", "alloc", "copy", "present"};
   static int64_t start, last, worst;
   static unsigned frames;
   LARGE_INTEGER f;
   if (!umd_stats) return;
   const int64_t now = ticks();
   QueryPerformanceFrequency(&f);
   if (last && now - last > worst) worst = now - last;
   last = now;
   frames++;
   if (!start) start = now;
   if (now - start < f.QuadPart) return;
   char text[500];
   int n = snprintf(text, sizeof(text), "%.1f frames/s, worst %.1f ms; per frame",
                    frames * (double)f.QuadPart / (now - start), worst * 1e3 / f.QuadPart);
   for (unsigned i = 0; i < UMD_STEPS && n < (int)sizeof(text); i++)
      n += snprintf(text + n, sizeof(text) - n, ", %s %.1fx %.2f ms (max %.1f)", names[i],
                    (double)steps[i].calls / frames, steps[i].time * 1e3 / f.QuadPart / frames,
                    steps[i].longest * 1e3 / f.QuadPart);
   umd_log("%s, %u words per stream", text,
           steps[UMD_SUBMIT].calls ? words_sent / steps[UMD_SUBMIT].calls : 0);
   words_sent = 0;
   memset(steps, 0, sizeof(steps));
   start = now;
   worst = frames = 0;
}

void umd_log(const char *format, ...)
{
   static char path[MAX_PATH];
   static int state;
   char text[600];
   int n = snprintf(text, sizeof(text), "[igfxumd] ");
   va_list args;
   va_start(args, format);
   vsnprintf(text + n, sizeof(text) - n, format, args);
   va_end(args);
   if (!state) {
      const DWORD got = GetEnvironmentVariableA("FRI915_UMD_LOG", path, sizeof(path));
      state = got && got < sizeof(path) ? 2 : 1;
   }
   if (state == 2) {
      FILE *f = fopen(path, "a");
      if (f) {
         fputs(text, f);
         fputc('\n', f);
         fclose(f);
         return; /* A serial debugger is slow enough to change what happens */
      }
   }
   n = strlen(text);
   if (n < (int)sizeof(text) - 1) strcpy(text + n, "\n");
   OutputDebugStringA(text);
}

static bool check(struct umd_runtime *r, const char *step, HRESULT hr)
{
   if (SUCCEEDED(hr)) return true;
   if (r->reports++ < 32) umd_log("%s failed: %08lx", step, hr);
   return false;
}

void umd_runtime_enter(struct umd_runtime *r) { EnterCriticalSection(&r->calling); }
void umd_runtime_leave(struct umd_runtime *r) { LeaveCriticalSection(&r->calling); }

static struct attached *find(struct umd_runtime *r, D3DKMT_HANDLE handle)
{
   for (unsigned i = 0; i < r->nr_attached; i++)
      if (r->attached[i].handle == handle) return &r->attached[i];
   return NULL;
}

static void forget(struct umd_runtime *r, struct attached *a)
{
   *a = r->attached[--r->nr_attached];
}

bool umd_runtime_adopt(struct umd_runtime *r, D3DKMT_HANDLE handle, HANDLE resource)
{
   struct attached *old = find(r, handle);
   if (old) forget(r, old);
   if (r->nr_attached == r->max_attached) {
      const unsigned max = r->max_attached ? 2 * r->max_attached : 16;
      struct attached *list = realloc(r->attached, max * sizeof(*list));
      if (!list) return false;
      r->attached = list;
      r->max_attached = max;
   }
   r->attached[r->nr_attached++] = (struct attached){handle, resource, false, false};
   return true;
}

D3DKMT_HANDLE umd_runtime_create(struct umd_runtime *r, const struct umd_surface *s)
{
   IGFX_ALLOCATION_PRIVDATA meta = {
      .Magic = IGFX_ALLOC_PRIVDATA_MAGIC, .Width = s->width, .Height = s->height,
      .Pitch = s->pitch, .BitsPerPixel = s->bpp, .Format = s->format,
      .Size = (s->bytes + 4095u) & ~4095u, .IsPrimary = s->primary,
      .RefreshNumerator = s->refresh[0], .RefreshDenominator = s->refresh[1],
      .Overlay = s->overlay, .Tiled = s->tiled,
   };
   D3DDDI_ALLOCATIONINFO info[2] = {{0}}; /* Room for the longer Windows 7 form */
   D3DDDICB_ALLOCATE a = {.hResource = s->resource};
   info[0].Flags.Primary = s->primary;
   info[0].VidPnSourceId = s->primary ? s->source : 0;
   info[0].pPrivateDriverData = &meta;
   info[0].PrivateDriverDataSize = sizeof(meta);
   a.NumAllocations = 1;
   a.pAllocationInfo = info;
   const int64_t begin = umd_begin();
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnAllocateCb(r->device, &a);
   umd_runtime_leave(r);
   umd_end(UMD_ALLOC, begin);
   if (!check(r, "Allocate", hr)) return 0;
   struct attached *old = find(r, info[0].hAllocation);
   if (old) forget(r, old); /* Windows has reused the handle of a dead one */
   if (a.hResource) umd_runtime_adopt(r, info[0].hAllocation, a.hResource);
   return info[0].hAllocation;
}

static i915_handle alloc(void *ptr, unsigned bytes, unsigned stride)
{
   if (!bytes || bytes > UINT_MAX - 4095 || stride < 4) return 0;
   const struct umd_surface s = {
      .width = stride / 4, .height = bytes / stride, .pitch = stride,
      .bpp = 32, .format = D3DDDIFMT_A8R8G8B8, .bytes = bytes,
   };
   return umd_runtime_create(ptr, &s);
}

static void release(void *ptr, i915_handle handle)
{
   struct umd_runtime *r = ptr;
   const D3DKMT_HANDLE list = (D3DKMT_HANDLE)handle;
   struct attached *a = find(r, list);
   if (a) {
      if (a->dead) forget(r, a);
      else a->released = true;
      return; /* umd_runtime_destroy frees it */
   }
   D3DDDICB_DEALLOCATE d = {0};
   d.NumAllocations = 1;
   d.HandleList = &list;
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnDeallocateCb(r->device, &d);
   umd_runtime_leave(r);
   check(r, "Deallocate", hr);
}

void umd_runtime_release(struct umd_runtime *r, D3DKMT_HANDLE handle) { release(r, handle); }

HRESULT umd_runtime_destroy(struct umd_runtime *r, HANDLE resource)
{
   D3DDDICB_DEALLOCATE d = {0};
   d.hResource = resource;
   for (unsigned i = 0; i < r->nr_attached;) {
      struct attached *a = &r->attached[i];
      if (a->resource == resource) {
         if (a->released) {
            forget(r, a); /* Puts another one here */
            continue;
         }
         a->dead = true;
      }
      i++;
   }
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnDeallocateCb(r->device, &d);
   umd_runtime_leave(r);
   check(r, "Deallocate resource", hr);
   return hr;
}

static HRESULT try_lock(struct umd_runtime *r, i915_handle handle, int mode, bool wait, void **data)
{
   D3DDDICB_LOCK l = {0};
   l.hAllocation = (D3DKMT_HANDLE)handle;
   l.Flags.LockEntire = 1;
   l.Flags.ReadOnly = mode == I915_LOCK_READ;
   l.Flags.IgnoreSync = mode == I915_LOCK_KEEP;
   l.Flags.DonotWait = !wait;
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnLockCb(r->device, &l);
   umd_runtime_leave(r);
   *data = l.pData;
   return hr;
}

static int unlock(void *ptr, i915_handle handle)
{
   struct umd_runtime *r = ptr;
   const D3DKMT_HANDLE list = (D3DKMT_HANDLE)handle;
   D3DDDICB_UNLOCK u = {0};
   u.NumAllocations = 1;
   u.phAllocations = &list;
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnUnlockCb(r->device, &u);
   umd_runtime_leave(r);
   return check(r, "Unlock", hr);
}

static void *lock(void *ptr, i915_handle handle, int mode)
{
   struct umd_runtime *r = ptr;
   const DWORD start = GetTickCount();
   void *data = NULL;
   HRESULT hr;
   const int64_t begin = umd_begin();
   while ((hr = try_lock(r, handle, mode, true, &data)) == STILL_DRAWING &&
          GetTickCount() - start < 5000)
      Sleep(1);
   umd_end(UMD_LOCK, begin);
   return check(r, "Lock", hr) ? data : NULL;
}

static int idle(void *ptr, i915_handle handle)
{
   struct umd_runtime *r = ptr;
   void *data;
   /* Crocus writes into a buffer after this question, so drawing that reads it counts as well. */
   const HRESULT hr = try_lock(r, handle, r->generation >= 4 ? I915_LOCK_WRITE : I915_LOCK_READ, false, &data);
   if (hr == E_INVALIDARG) return 1; /* Not ours to lock, see i915_texture_transfer_map */
   if (hr == STILL_DRAWING || !check(r, "Poll", hr)) return 0;
   return unlock(r, handle);
}

void umd_runtime_picture(struct umd_runtime *r, D3DKMT_HANDLE original, unsigned pitch, bool tiled,
                         D3DKMT_HANDLE primary)
{
   if (r->pictures) r->picture = (IGFX_EXEC_PICTURE){original, primary, pitch, tiled};
}

static bool take_picture(struct umd_runtime *r, const i915_handle *handles, unsigned nr, IGFX_EXEC_PICTURE *out)
{
   *out = r->picture;
   r->picture.Pitch = 0;
   if (!out->Pitch) return false;
   unsigned original = 0, primary = 0;
   while (original < nr && handles[original] != out->Original) original++;
   while (primary < nr && handles[primary] != out->Primary) primary++;
   out->Original = original;
   out->Primary = primary;
   return original < nr && primary < nr;
}

/* The record of the version comes last. */
static bool render(struct umd_runtime *r, unsigned version, const uint32_t *words, unsigned count,
                   const struct i915_reloc *relocs, unsigned nr_relocs, const void *record, unsigned bytes,
                   const i915_handle *handles, const uint8_t *written, unsigned nr_handles)
{
   D3DDDICB_CREATECONTEXT *ctx = &r->ctx;
   const IGFX_EXEC_COMMAND head = {IGFX_RENDER_MAGIC, version, count, nr_relocs};
   D3DDDICB_RENDER a = {0};
   a.CommandLength = sizeof(head) + count * sizeof(*words) + nr_relocs * sizeof(*relocs) + bytes;
   a.NumAllocations = nr_handles + 1; /* The fence comes last */
   a.hContext = ctx->hContext;
   const bool tables = version == IGFX_EXEC_STATE_VERSION, bitstream = version == IGFX_EXEC_BITSTREAM_VERSION;
   if (!count || count > (tables ? I915_MAX_STATE_WORDS : bitstream ? I915_MAX_STATE_PART : I915_MAX_WORDS) ||
       nr_relocs > (tables || bitstream ? I915_MAX_STATE_RELOCS : I915_MAX_RELOCS) ||
       a.CommandLength > ctx->CommandBufferSize || a.NumAllocations > ctx->AllocationListSize) {
      umd_log("Stream too large: %u words, %u relocations, %u buffers", count, nr_relocs, nr_handles);
      return false;
   }
   uint8_t *out = ctx->pCommandBuffer;
   memcpy(out, &head, sizeof(head));
   out += sizeof(head);
   memcpy(out, words, count * sizeof(*words));
   out += count * sizeof(*words);
   if (nr_relocs) memcpy(out, relocs, nr_relocs * sizeof(*relocs));
   if (bytes) memcpy(out + nr_relocs * sizeof(*relocs), record, bytes);
   memset(ctx->pAllocationList, 0, a.NumAllocations * sizeof(*ctx->pAllocationList));
   for (unsigned i = 0; i < nr_handles; i++) {
      ctx->pAllocationList[i].hAllocation = (D3DKMT_HANDLE)handles[i];
      ctx->pAllocationList[i].WriteOperation = written[i] != 0;
   }
   ctx->pAllocationList[nr_handles].hAllocation = r->fence[(r->submitted + 1) % FENCES];
   ctx->pAllocationList[nr_handles].WriteOperation = 1;
   const int64_t begin = umd_begin();
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnRenderCb(r->device, &a);
   if (SUCCEEDED(hr)) r->submitted++;
   umd_runtime_leave(r);
   umd_end(UMD_SUBMIT, begin);
   words_sent += count;
   if (!check(r, "Render", hr)) return false;
   ctx->pCommandBuffer = a.pNewCommandBuffer;
   ctx->CommandBufferSize = a.NewCommandBufferSize;
   ctx->pAllocationList = a.pNewAllocationList;
   ctx->AllocationListSize = a.NewAllocationListSize;
   return true;
}

static int submit(void *ptr, const uint32_t *words, unsigned count,
                  const struct i915_reloc *relocs, unsigned nr_relocs,
                  const i915_handle *handles, const uint8_t *written, unsigned nr_handles)
{
   IGFX_EXEC_PICTURE picture;
   const bool copy = take_picture(ptr, handles, nr_handles, &picture);
   return render(ptr, copy ? IGFX_EXEC_PICTURE_VERSION : IGFX_EXEC_VERSION, words, count, relocs, nr_relocs,
                 &picture, copy ? sizeof(picture) : 0, handles, written, nr_handles);
}

static int submit_state(void *ptr, const uint32_t *words, unsigned commands, unsigned state_words,
                        const struct i915_reloc *relocs, unsigned nr_relocs,
                        const i915_handle *handles, const uint8_t *written, unsigned nr_handles)
{
   if (!state_words) return submit(ptr, words, commands, relocs, nr_relocs, handles, written, nr_handles);
   /* A stream that draws does more than copy a picture. */
   ((struct umd_runtime *)ptr)->picture.Pitch = 0;
   const IGFX_EXEC_TABLES tables = {commands};
   return render(ptr, IGFX_EXEC_STATE_VERSION, words, commands + state_words, relocs, nr_relocs,
                 &tables, sizeof(tables), handles, written, nr_handles);
}

static int submit_bitstream(void *ptr, const uint32_t *words, unsigned count,
                            const struct i915_reloc *relocs, unsigned nr_relocs,
                            const i915_handle *handles, const uint8_t *written, unsigned nr_handles)
{
   return render(ptr, IGFX_EXEC_BITSTREAM_VERSION, words, count, relocs, nr_relocs, NULL, 0, handles, written, nr_handles);
}

bool umd_runtime_decode(struct umd_runtime *r, const uint32_t *words, unsigned count, const IGFX_EXEC_VIDEO *video,
                        const D3DKMT_HANDLE *handles, unsigned nr_handles)
{
   static const uint8_t written[4] = {1};
   i915_handle list[4];
   if (nr_handles > 4) return false;
   for (unsigned i = 0; i < nr_handles; i++) list[i] = handles[i];
   return render(r, IGFX_EXEC_VIDEO_VERSION, words, count, NULL, 0, video, sizeof(*video), list, written, nr_handles);
}

unsigned umd_runtime_sequence(struct umd_runtime *r) { return r->submitted; }

static bool passed(struct umd_runtime *r, unsigned sequence)
{
   if ((int)(r->completed - sequence) >= 0) return true;
   /* If a newer submission has taken the buffer, ask for the oldest that still has its own. */
   if (r->submitted - sequence >= FENCES) sequence = r->submitted - FENCES + 1;
   /* On a lost device nothing would ever finish, so only a busy buffer counts. */
   void *data;
   const HRESULT hr = try_lock(r, r->fence[sequence % FENCES], I915_LOCK_READ, false, &data);
   if (hr == STILL_DRAWING) return false;
   if (check(r, "Poll", hr)) unlock(r, r->fence[sequence % FENCES]);
   r->completed = sequence;
   return true;
}

bool umd_runtime_passed(struct umd_runtime *r, unsigned sequence)
{
   if ((int)(r->completed - sequence) >= 0) return true;
   if (!TryEnterCriticalSection(&r->calling)) return false;
   const bool yes = passed(r, sequence);
   umd_runtime_leave(r);
   return yes;
}

static int wait(void *ptr)
{
   struct umd_runtime *r = ptr;
   const unsigned handle = r->fence[r->submitted % FENCES];
   if (r->completed == r->submitted) return 1;
   if (!lock(r, handle, I915_LOCK_READ)) return 0;
   r->completed = r->submitted;
   return unlock(r, handle);
}

static D3DDDI_KERNELOVERLAYINFO overlay_info(D3DKMT_HANDLE surface, const RECT *to, const RECT *from, IGFX_OVERLAY *o)
{
   return (D3DDDI_KERNELOVERLAYINFO){
      .hAllocation = surface, .DstRect = {to->left, to->top, to->right, to->bottom},
      .SrcRect = {from->left, from->top, from->right, from->bottom},
      .pPrivateDriverData = o, .PrivateDriverDataSize = sizeof(*o),
   };
}

HRESULT umd_runtime_create_overlay(struct umd_runtime *r, unsigned source, D3DKMT_HANDLE surface, const RECT *to,
                                   const RECT *from, IGFX_OVERLAY *o, D3DKMT_HANDLE *overlay)
{
   D3DDDICB_CREATEOVERLAY a = {.VidPnSourceId = source, .OverlayInfo = overlay_info(surface, to, from, o)};
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnCreateOverlayCb(r->device, &a);
   umd_runtime_leave(r);
   *overlay = a.hKernelOverlay;
   check(r, "CreateOverlay", hr);
   return hr;
}

HRESULT umd_runtime_update_overlay(struct umd_runtime *r, D3DKMT_HANDLE overlay, D3DKMT_HANDLE surface,
                                   const RECT *to, const RECT *from, IGFX_OVERLAY *o)
{
   const D3DDDICB_UPDATEOVERLAY a = {overlay, overlay_info(surface, to, from, o)};
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnUpdateOverlayCb(r->device, &a);
   umd_runtime_leave(r);
   check(r, "UpdateOverlay", hr);
   return hr;
}

HRESULT umd_runtime_flip_overlay(struct umd_runtime *r, D3DKMT_HANDLE overlay, D3DKMT_HANDLE surface, IGFX_OVERLAY *o)
{
   const D3DDDICB_FLIPOVERLAY a = {overlay, surface, o, sizeof(*o)};
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnFlipOverlayCb(r->device, &a);
   umd_runtime_leave(r);
   check(r, "FlipOverlay", hr);
   return hr;
}

HRESULT umd_runtime_destroy_overlay(struct umd_runtime *r, D3DKMT_HANDLE overlay)
{
   const D3DDDICB_DESTROYOVERLAY a = {overlay};
   umd_runtime_enter(r);
   const HRESULT hr = r->cb.pfnDestroyOverlayCb(r->device, &a);
   umd_runtime_leave(r);
   check(r, "DestroyOverlay", hr);
   return hr;
}

HANDLE umd_runtime_context(struct umd_runtime *r) { return r->ctx.hContext; }

static void close_device(void *ptr)
{
   struct umd_runtime *r = ptr;
   for (unsigned i = 0; i < FENCES; i++)
      if (r->fence[i]) release(r, r->fence[i]);
   if (r->ctx.hContext) {
      const D3DDDICB_DESTROYCONTEXT d = {r->ctx.hContext};
      check(r, "DestroyContext", r->cb.pfnDestroyContextCb(r->device, &d));
   }
   DeleteCriticalSection(&r->calling);
   free(r->attached);
   free(r);
}

struct umd_runtime *
umd_runtime_open(HANDLE device, const D3DDDI_DEVICECALLBACKS *cb,
                 const IGFX_ADAPTER_INFO *info, struct i915_transport *io)
{
   struct umd_runtime *r = calloc(1, sizeof(*r));
   if (!r) return NULL;
   r->device = device;
   r->cb = *cb;
   r->ctx.EngineAffinity = 1;
   r->generation = info->Generation;
   r->pictures = (info->Features & IGFX_FEATURE_PICTURES) != 0;
   InitializeCriticalSection(&r->calling);
   if (!check(r, "CreateContext", r->cb.pfnCreateContextCb(device, &r->ctx))) {
      r->ctx.hContext = NULL;
      close_device(r);
      return NULL;
   }
   for (unsigned i = 0; i < FENCES; i++)
      if (!(r->fence[i] = alloc(r, 4096, 4096))) {
         close_device(r);
         return NULL;
      }
   *io = (struct i915_transport){
      .version = I915_TRANSPORT_VERSION, .device = r, .pci_id = info->DeviceId,
      .aperture_mb = info->ApertureSize >> 20, .generation = info->Generation,
      .swizzle = {info->Features >> IGFX_FEATURE_SWIZZLE_SHIFT & 15, info->Features >> (IGFX_FEATURE_SWIZZLE_SHIFT + 4) & 15},
      .tiles = (info->Features & IGFX_FEATURE_TILES) != 0, .alloc = alloc, .release = release,
      .lock = lock, .unlock = unlock, .idle = idle, .submit = submit, .submit_state = submit_state, .wait = wait,
      .close = close_device,
      .submit_bitstream = info->Features & IGFX_FEATURE_BITSTREAM ? submit_bitstream : NULL,
   };
   return r;
}