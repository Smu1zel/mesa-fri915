/* SPDX-License-Identifier: MIT */
/* WDDM Direct3D 9 user-mode driver: the runtime's driver interface on top of
 * Gallium Nine. The runtime has checked the parameters already, tracks the
 * state itself, and lets only one thread at a time use a device. With several
 * processors that is a thread of its own, which receives the calls of the
 * program with a delay. Only LockAsync, UnlockAsync and GetQueryData may come
 * from the program's thread at the same time. */
#include <stdlib.h>
#include <string.h>

#include "adapter9.h"
#include "basetexture9.h"
#include "cubetexture9.h"
#include "device9.h"
#include "indexbuffer9.h"
#include "nine_pipe.h"
#include "nine_state.h"
#include "pixelshader9.h"
#include "stateblock9.h"
#include "surface9.h"
#include "swapchain9.h"
#include "texture9.h"
#include "vertexbuffer9.h"
#include "vertexdeclaration9.h"
#include "vertexshader9.h"
#include "volumetexture9.h"

#include "frontend/winsys_handle.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/format/u_format.h"
#include "util/set.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_pack_color.h"
#include "util/u_surface.h"
#include "util/u_upload_mgr.h"

#include "i915/i915_public.h"
#include "i915/i915_resource.h"
#include "i915/i915_screen.h"
#include "i915/i915_winsys.h"
#include "i915/wddm/driver.h"
#include "null/null_sw_winsys.h"
#include "softpipe/sp_public.h"

#include "ddi.h"
#include "runtime.h"
#include "memory.h"
#include "decoder.h"
#include "video.h"
#include "overlay.h"
#include "vsync.h"
#include "i915/wddm/settings.h"

_Static_assert(sizeof(D3DDDIVERTEXELEMENT) == sizeof(D3DVERTEXELEMENT9), "declarations");
_Static_assert(sizeof(D3DDDI_LIGHT) == sizeof(D3DLIGHT9), "lights");
_Static_assert(sizeof(D3DDDIARG_SETMATERIAL) == sizeof(D3DMATERIAL9), "materials");

struct pipe_resource *
softpipe_user_buffer_create(struct pipe_screen *screen, void *ptr,
                            unsigned bytes, unsigned bind_flags);

enum { STREAMS = 16, TEXTURES = 16, COPIES = 16, TARGETS = 4 };

/* Bytes of a buffer. Empty if the end is zero. */
struct range { unsigned begin, end; };

/* Also from d3dhal.h */
#define D3DPMISCCAPS_FOGINFVF 0x2000
#define D3DDEVCAPS_HWVERTEXBUFFER 0x02000000
#define D3DDEVCAPS_HWINDEXBUFFER 0x04000000
#define D3DDEVCAPS_SUBVOLUMELOCK 0x08000000
#ifndef MAXD3DDECLLENGTH
#define MAXD3DDECLLENGTH 64
#endif
#ifndef D3DCLEAR_COMPUTERECTS
#define D3DCLEAR_COMPUTERECTS 8
#endif

struct adapter {
   HANDLE runtime;
   IGFX_ADAPTER_INFO info;
   bool soft; /* Tests without the hardware */
   struct pipe_screen *screen; /* Answers questions only */
   D3DCAPS9 caps;
   FORMATOP formats[64];
   unsigned nr_formats;
};

/* From d3dhal.h, which wants the DirectDraw headers */
enum {
   D3DHAL_STATESETBEGIN, D3DHAL_STATESETEND, D3DHAL_STATESETDELETE,
   D3DHAL_STATESETEXECUTE, D3DHAL_STATESETCAPTURE, D3DHAL_STATESETCREATE,
};

struct state_set {
   struct NineStateBlock9 *block;
};

struct decoder {
   struct umd_decoder *umd;
   struct decoder *next;
};

struct device {
   struct adapter *adapter;
   HANDLE runtime;
   D3DDDI_DEVICECALLBACKS cb;
   struct umd_runtime *rt; /* NULL with softpipe */
   struct pipe_screen *screen;
   struct d3dadapter9_context ctx;
   struct NineDevice9 *nine;
   struct pipe_context *pipe;
   IDirect3DSurface9 *idle_target; /* Bound when the runtime has no target */
   struct state_set *recording;
   bool flips; /* Direct3D 8 and 9. DirectDraw may also draw into the visible surface. */
   bool hides; /* Draws into other surfaces than the flipped ones, see hide_buffer */
   unsigned back_buffers; /* In fullscreen. The front one comes from OpenResource. */
   /* Vertices and indices in the application's own memory */
   struct { const void *data, *owner; unsigned stride; } um[STREAMS];
   const void *um_index;
   unsigned um_index_size;
   /* Gen 4: what Nine sees instead of that memory */
   struct NineUnknown *um_buffer[STREAMS], *um_indices;
   struct umd_blender *blender; /* For video, made when needed */
   bool keys, keys_changed; /* Color keys of textures are on, their state is out of date */
   struct decoder *decoders;
   struct picture_of { struct resource *r; unsigned sub; } target, front; /* Drawn into, and on the screen in fullscreen */
   bool drew; /* The target has changed since update_visible or present() has seen it */
   unsigned moment; /* Counts the places at which the program can learn that the GPU has finished */
   struct umd_vsync *vsync; /* If the user wants it for all programs, or for this one */
   /* Shaders and vertex declarations that the runtime has not deleted yet. The Direct3D 8 runtime never
    * deletes some of its declarations. Each of them holds a reference to the device of Nine, which would
    * stay alive together with its threads, and a DLL with running threads cannot be unloaded. */
   struct set *shaders;
};

/* NOTHING is a render target with the format NULL. Programs use it when they only want to draw to the
 * depth buffer, since Direct3D 9 always requires a render target. It has no memory. */
enum kind { SYSTEM, TEXTURE, CUBE, VOLUME, DEPTH, NOTHING, VERTICES, INDICES, YUV, DECODER_INPUT };

struct resource {
   enum kind kind;
   HANDLE runtime;
   D3DDDI_RESOURCEFLAGS flags;
   D3DFORMAT format;
   enum pipe_format pf;
   bool attached; /* Windows knows the allocation by the runtime's handle */
   unsigned nr_info, mips;
   D3DDDI_SURFACEINFO *info; /* One per subresource */
   unsigned nr_nine;
   struct NineUnknown **nine; /* One per 2D texture, otherwise a single one */
   struct NineUnknown **shown; /* What Windows gets instead, or NULL, see hide_buffer. One per 2D texture. */
   /* Of a fullscreen program on a turned screen. The program draws into upright pictures, and
    * the screen gets these, which lie on their side or upside down. One per 2D texture. */
   struct NineUnknown **turned;
   unsigned turn; /* Quarter turns counterclockwise */
   unsigned looked; /* One bit per 2D texture that hide_buffer has seen */
   unsigned exact; /* One bit per 2D texture that Windows can read in spite of its tiles, see tile_picture */
   bool drawn; /* With the 3D engine */
   bool opened; /* A surface that Windows has made. In fullscreen it is the one that GDI draws into. */
   uint8_t *data; /* Buffers */
   /* A buffer whose contents the program throws away continues in other memory, while
    * earlier drawing still reads the old one. "front" is what the program has seen last. */
   uint8_t *copies[COPIES], *front;
   volatile LONG taken[COPIES];
   unsigned current;
   struct pipe_transfer *persistent;
   /* The GPU of Gen 4 reads vertices by itself, and later. There the program only sees the copies,
    * and what it wrote goes to a buffer of the GPU before the next draw. "locked" is what it may
    * be writing right now. */
   SRWLOCK gate; /* For all of this */
   struct range written[COPIES], locked;
   unsigned holds, shown_copy;
   bool fresh; /* The GPU needs nothing of what it has */
   struct range ready; /* What the GPU already has of "written", see needed_part */
   unsigned parts; /* Uploads of such parts since the program has written something */
   /* What the buffer of the GPU contains, for buffers that the runtime draws from while it holds them.
    * Only the drawing thread uses these. */
   uint8_t *sent_data;
   struct range sent;
   /* The part of it that draws have used since "drawn_moment". A program that locks a buffer with NoOverwrite
    * promises not to change what the GPU may still have to read, and until the next such moment that is
    * all of this. "changing" is set while the program holds the buffer without that promise. */
   struct range drawn_part;
   unsigned drawn_moment;
   bool changing;
   struct umd_yuv **yuv; /* One per subresource */
   D3DDDI_OVERLAYCOLORCONTROLS colors; /* As an overlay */
   struct lock {
      struct pipe_transfer *transfer;
      uint8_t *copy; /* Instead of the texture itself, see needs_copy */
      struct pipe_box box;
      unsigned pitch, slice;
      bool write;
   } *locks;
};

struct query {
   D3DDDIQUERYTYPE type;
   unsigned sequence;
   struct pipe_query *counter; /* The visible pixels, the time, or the time when a disjoint query began */
   struct pipe_query *last;    /* The time when a disjoint query ended */
   bool counting;
};

static HRESULT failed(const char *what, HRESULT hr)
{
   if (FAILED(hr)) umd_log("%s: %08lx", what, hr);
   return hr;
}

static OSVERSIONINFOW windows_version(void)
{
   /* GetVersionEx tells programs without a manifest that this is Windows 8. */
   typedef LONG (WINAPI *get_version)(OSVERSIONINFOW *);
   const get_version get =
      (get_version)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
   OSVERSIONINFOW v = {.dwOSVersionInfoSize = sizeof(v)};
   if (!get || get(&v) < 0) v = (OSVERSIONINFOW){0};
   return v;
}

/* Its interface for drivers, WDDM 1.0, is a shorter version of the one used here. */
static bool is_vista(void)
{
   const OSVERSIONINFOW v = windows_version();
   return v.dwMajorVersion == 6 && v.dwMinorVersion == 0;
}

static unsigned decoders_of(const struct adapter *a)
{
   return (a->info.Features & IGFX_FEATURE_MEDIA ? UMD_MPEG2_SLICES : a->info.Features & IGFX_FEATURE_VIDEO ? UMD_MPEG2_MOTION : 0) |
          (a->info.Features & IGFX_FEATURE_BITSTREAM ? UMD_H264 : 0) |
          (a->info.Features & IGFX_FEATURE_VC1 ? UMD_VC1 | UMD_VC1_MACROBLOCKS | UMD_WMV9_MACROBLOCKS : 0);
}

static void flush(struct device *d)
{
   d->pipe->flush(d->pipe, NULL, 0);
   d->moment++;
}

/* Or Gen 5. Vertices have to be in memory of the GPU there. */
static bool gen4(const struct device *d) { return d->rt && d->adapter->info.Generation >= 4; }

/* Whether the kernel driver can present from surfaces with X tiles */
static bool tiled_windows(const struct device *d)
{
   return gen4(d) && (d->adapter->info.Features & IGFX_FEATURE_TILED_WINDOWS);
}

/* Whether the chip supports shader model 3.0, occlusion queries, and several render targets. Gen 3 has
 * none of these, and neither does the software fallback claim them. */
static bool modern(const struct adapter *a) { return !a->soft && a->info.Generation >= 4; }

/* The clock of the 4 series counts real time. The one of the 965 family counts at the speed of the bus, which
 * the kernel driver does not report, and the one of Gen 5 is untested. */
static bool has_clock(const struct adapter *a)
{
   return modern(a) && ((a->info.DeviceId & 0xff00) == 0x2e00 || a->info.DeviceId == 0x2a42);
}

/* ---- Parts of Nine that need a window system elsewhere ------------------ */

static HRESULT WINAPI no_interface(void *self, REFIID riid, void **out)
{
   *out = NULL;
   return E_NOINTERFACE;
}
static ULONG WINAPI one(void *self) { return 1; }
static HRESULT WINAPI present_params(ID3DPresent *p, D3DPRESENT_PARAMETERS *pp, D3DDISPLAYMODEEX *m) { return D3D_OK; }
static HRESULT WINAPI present_new(ID3DPresent *p, int fd, int w, int h, int stride, int depth, int bpp, D3DWindowBuffer **out)
{
   *out = (D3DWindowBuffer *)p;
   return D3D_OK;
}
static HRESULT WINAPI present_buffer(ID3DPresent *p, D3DWindowBuffer *b) { return D3D_OK; }
static HRESULT WINAPI present_present(ID3DPresent *p, D3DWindowBuffer *b, HWND w, const RECT *s, const RECT *t, const RGNDATA *r, DWORD f) { return D3D_OK; }
static HRESULT WINAPI present_raster(ID3DPresent *p, D3DRASTER_STATUS *s) { return D3DERR_INVALIDCALL; }
static HRESULT WINAPI present_mode(ID3DPresent *p, D3DDISPLAYMODEEX *m, D3DDISPLAYROTATION *r) { return D3DERR_INVALIDCALL; }
static HRESULT WINAPI present_stats(ID3DPresent *p, D3DPRESENTSTATS *s) { return D3DERR_INVALIDCALL; }
static HRESULT WINAPI present_point(ID3DPresent *p, POINT *pt) { return D3DERR_INVALIDCALL; }
static HRESULT WINAPI present_cursor(ID3DPresent *p, void *b, POINT *h, BOOL s) { return D3D_OK; }
static HRESULT WINAPI present_gamma(ID3DPresent *p, const D3DGAMMARAMP *r, HWND w) { return D3D_OK; }
static HRESULT WINAPI present_window(ID3DPresent *p, HWND w, int *x, int *y, int *z)
{
   *x = *y = 16;
   *z = 24;
   return D3D_OK;
}
static BOOL WINAPI present_no(ID3DPresent *p) { return FALSE; }
static HANDLE WINAPI present_thread(ID3DPresent *p, void *f, void *a) { return NULL; }
static BOOL WINAPI present_join(ID3DPresent *p, HANDLE t) { return TRUE; }
static HRESULT WINAPI present_params2(ID3DPresent *p, D3DPRESENT_PARAMETERS2 *pp) { return D3D_OK; }
static BOOL WINAPI present_released(ID3DPresent *p, D3DWindowBuffer *b) { return TRUE; }
static HRESULT WINAPI present_event(ID3DPresent *p) { return D3D_OK; }

static ID3DPresentVtbl present_table = {
   (void *)no_interface, (void *)one, (void *)one,
   present_params, present_new, present_buffer, present_buffer, present_buffer,
   present_present, present_raster, present_mode, present_stats, present_point,
   present_point, present_cursor, present_gamma, present_window, present_no,
   present_no, present_thread, present_join, present_params2, present_released,
   present_event,
};
static ID3DPresent present_object = {&present_table};

static UINT WINAPI group_heads(ID3DPresentGroup *g) { return 1; }
static HRESULT WINAPI group_get(ID3DPresentGroup *g, UINT i, ID3DPresent **out)
{
   *out = &present_object;
   return D3D_OK;
}
static HRESULT WINAPI group_new(ID3DPresentGroup *g, D3DPRESENT_PARAMETERS *pp, ID3DPresent **out)
{
   *out = NULL;
   return D3DERR_INVALIDCALL;
}
static void WINAPI group_version(ID3DPresentGroup *g, int *major, int *minor)
{
   *major = 1;
   *minor = 0;
}
static ID3DPresentGroupVtbl group_table = {
   (void *)no_interface, (void *)one, (void *)one,
   group_heads, group_get, group_new, group_version,
};
static ID3DPresentGroup group_object = {&group_table};

/* Nine only counts references on this one. */
static void *d3d9_table[3] = {no_interface, one, one};
static struct { void **table; } d3d9_object = {d3d9_table};

/* ---- Adapter ------------------------------------------------------------ */

/* A screen that only answers questions still wants some memory. */
static i915_handle none_alloc(void *p, unsigned bytes, unsigned stride) { return (i915_handle)calloc(1, bytes); }
static void none_release(void *p, i915_handle handle) { free((void *)handle); }
static void *none_lock(void *p, i915_handle handle, int mode) { return (void *)handle; }
static int none_unlock(void *p, i915_handle handle) { return 1; }
static int none_idle(void *p, i915_handle handle) { return 1; }
static int none_submit(void *p, const uint32_t *words, unsigned count,
                       const struct i915_reloc *relocs, unsigned nr_relocs,
                       const i915_handle *handles, const uint8_t *written, unsigned nr) { return 0; }
static int none_submit_state(void *p, const uint32_t *words, unsigned commands, unsigned state_words,
                             const struct i915_reloc *relocs, unsigned nr_relocs,
                             const i915_handle *handles, const uint8_t *written, unsigned nr) { return 0; }
static int none_wait(void *p) { return 1; }
static void none_close(void *p) {}

/* Without a window system there is nothing to show surfaces on. */
static struct pipe_resource *(*soft_create)(struct pipe_screen *, const struct pipe_resource *);
static struct pipe_resource *soft_resource_create(struct pipe_screen *screen, const struct pipe_resource *templ)
{
   struct pipe_resource t = *templ;
   t.bind &= ~(PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED);
   return soft_create(screen, &t);
}

static struct pipe_screen *open_screen(const struct adapter *a, struct i915_transport *io)
{
   if (a->soft) {
      struct sw_winsys *ws = null_sw_create();
      struct pipe_screen *s = ws ? softpipe_create_screen(ws) : NULL;
      if (s) {
         soft_create = s->resource_create;
         s->resource_create = soft_resource_create;
         /* Lost between NIR and TGSI, and i915 has to do without it, too */
         ((struct pipe_caps *)&s->caps)->vs_window_space_position = false;
      }
      return s;
   }
   struct pipe_screen *screen = fri915_screen_create(io);
   if (screen && io->generation < 4) i915_screen(screen)->exact_binds = true;
   return screen;
}

static void describe_screen(struct d3dadapter9_context *ctx, struct pipe_screen *screen)
{
   *ctx = (struct d3dadapter9_context){
      .hal = screen, .ref = screen, .csmt_force = 0, .allow_sm2 = TRUE,
      .memfd_virtualsizelimit = 512, .override_vram_size = 4095,
   };
}

#ifndef DDCAPS_3D
#define DDCAPS_3D 0x00000001
#endif
#ifndef DDCAPS_BLT
#define DDCAPS_BLT 0x00000040
#endif
#ifndef DDCAPS_BLTSTRETCH
#define DDCAPS_BLTSTRETCH 0x00000200
#endif
#ifndef DDCAPS_GDI
#define DDCAPS_GDI 0x00000400
#endif
#ifndef DDCAPS_BLTCOLORFILL
#define DDCAPS_BLTCOLORFILL 0x04000000
#endif

static bool read_caps(struct adapter *a)
{
   struct d3dadapter9_context ctx;
   struct NineAdapter9 *nine;
   D3DCAPS9 *c = &a->caps;
   describe_screen(&ctx, a->screen);
   if (FAILED(failed("Adapter", NineAdapter9_new(&ctx, &nine)))) return false;
   const HRESULT hr = NineAdapter9_GetDeviceCaps(nine, D3DDEVTYPE_HAL, c);
   NineUnknown_Release(NineUnknown(nine));
   if (FAILED(failed("Caps", hr))) return false;

   /* These are DirectDraw flags. Without DDCAPS_BLT the runtime takes the
    * adapter for one without hardware and creates no primary surface, which
    * crashes fullscreen programs. */
   c->Caps |= DDCAPS_3D | DDCAPS_BLT | DDCAPS_BLTSTRETCH | DDCAPS_GDI |
              DDCAPS_BLTCOLORFILL;
   /* Feature level 9_1 needs the gamma flag. Windows gives ramps to the kernel driver. */
   c->Caps2 = D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_CANSHARERESOURCE;
   c->Caps3 = D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
   c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES |
                 D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
   /* The runtime ignores drivers without vertex fog. It turns this into
    * D3DPMISCCAPS_FOGANDSPECULARALPHA for applications. */
   c->PrimitiveMiscCaps |= D3DPMISCCAPS_FOGINFVF;
   c->DevCaps |= D3DDEVCAPS_HWVERTEXBUFFER | D3DDEVCAPS_HWINDEXBUFFER | D3DDEVCAPS_SUBVOLUMELOCK;
   c->MaxVertexShaderConst = 256;
   if (modern(a)) {
      /* The runtime rejects the whole driver if it reports shader model 3.0 without this mode. */
      c->TextureAddressCaps |= D3DPTADDRESSCAPS_MIRRORONCE;
      c->VolumeTextureAddressCaps |= D3DPTADDRESSCAPS_MIRRORONCE;
   } else {
      c->PrimitiveMiscCaps &= ~(D3DPMISCCAPS_INDEPENDENTWRITEMASKS |
                                D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS |
                                D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING);
      c->NumSimultaneousRTs = 1;
      c->VertexShaderVersion = D3DVS_VERSION(2, 0);
      c->VS20Caps = (D3DVSHADERCAPS2_0){.NumTemps = 12, .StaticFlowControlDepth = 1};
      c->PixelShaderVersion = D3DPS_VERSION(2, 0);
      c->PS20Caps = (D3DPSHADERCAPS2_0){.NumTemps = 12, .NumInstructionSlots = 96};
      c->MaxVertexShader30InstructionSlots = c->MaxPixelShader30InstructionSlots = 0;
      c->VertexTextureFilterCaps = 0;
   }
   /* Windows 7 is the first with overlays in Direct3D 9. */
   if ((a->info.Features & IGFX_FEATURE_OVERLAY) && !is_vista()) c->Caps |= D3DCAPS_OVERLAY;
   if (!a->soft && a->info.Generation == 3) {
      const DWORD wide = D3DPTFILTERCAPS_MINFPYRAMIDALQUAD | D3DPTFILTERCAPS_MINFGAUSSIANQUAD |
                         D3DPTFILTERCAPS_MAGFPYRAMIDALQUAD | D3DPTFILTERCAPS_MAGFGAUSSIANQUAD;
      c->TextureFilterCaps |= wide;
      c->CubeTextureFilterCaps |= wide;
   }
   c->MaxTextureBlendStages = c->MaxSimultaneousTextures = 8;
   return true;
}

static bool usable(struct adapter *a, D3DFORMAT f, enum pipe_texture_target target,
                   unsigned bind, bool srgb)
{
   const enum pipe_format pf =
      d3d9_to_pipe_format_checked(a->screen, f, target, 0, bind, srgb, false);
   /* Only depth buffers may end up in a different format: nobody reads them. */
   return pf != PIPE_FORMAT_NONE &&
          ((bind & PIPE_BIND_DEPTH_STENCIL) || srgb || pf == d3d9_to_pipe_format_internal(f));
}

static void read_formats(struct adapter *a)
{
   static const D3DFORMAT all[] = {
      D3DFMT_X8R8G8B8, D3DFMT_A8R8G8B8, D3DFMT_R5G6B5, D3DFMT_X1R5G5B5, D3DFMT_A1R5G5B5,
      D3DFMT_A4R4G4B4, D3DFMT_X4R4G4B4, D3DFMT_X8B8G8R8, D3DFMT_A8B8G8R8, D3DFMT_A2R10G10B10,
      D3DFMT_L8, D3DFMT_A8, D3DFMT_A8L8, D3DFMT_L16, D3DFMT_G16R16, D3DFMT_V8U8, D3DFMT_Q8W8V8U8, D3DFMT_V16U16,
      D3DFMT_X8L8V8U8, D3DFMT_A2W10V10U10, D3DFMT_L6V5U5, D3DFMT_A4L4,
      D3DFMT_DXT1, D3DFMT_DXT2, D3DFMT_DXT3, D3DFMT_DXT4, D3DFMT_DXT5,
      D3DFMT_D16, D3DFMT_D24X8, D3DFMT_D24S8,
      /* The formats from here on need Gen 4. */
      D3DFMT_R16F, D3DFMT_G16R16F, D3DFMT_A16B16G16R16F, D3DFMT_R32F, D3DFMT_G32R32F, D3DFMT_A32B32G32R32F,
      D3DFMT_A2B10G10R10, D3DFMT_A16B16G16R16, D3DFMT_ATI1, D3DFMT_ATI2, D3DFMT_INTZ, D3DFMT_DF16, D3DFMT_DF24,
   };
   unsigned nr = 0;
   while (all[nr] != D3DFMT_R16F) nr++;
   if (modern(a)) nr = ARRAY_SIZE(all);
   for (unsigned i = 0; i < nr; i++) {
      const D3DFORMAT f = all[i];
      const enum pipe_format pf = d3d9_to_pipe_format_internal(f);
      const bool packed = util_format_is_compressed(pf);
      UINT op = 0;
      if (depth_stencil_format(f)) {
         if (usable(a, f, PIPE_TEXTURE_2D, PIPE_BIND_DEPTH_STENCIL, false))
            op = FORMATOP_ZSTENCIL | FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH;
         /* Shadow maps are depth buffers that a shader reads. INTZ, DF16, and DF24 return the depth,
          * while the other formats return the result of a comparison. */
         if (modern(a) && op && usable(a, f, PIPE_TEXTURE_2D, PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW, false))
            op |= FORMATOP_TEXTURE;
      } else {
         if (usable(a, f, PIPE_TEXTURE_2D, PIPE_BIND_SAMPLER_VIEW, false))
            op |= FORMATOP_TEXTURE | FORMATOP_OFFSCREENPLAIN;
         if (usable(a, f, PIPE_TEXTURE_CUBE, PIPE_BIND_SAMPLER_VIEW, false))
            op |= FORMATOP_CUBETEXTURE;
         if (!packed && usable(a, f, PIPE_TEXTURE_3D, PIPE_BIND_SAMPLER_VIEW, false))
            op |= FORMATOP_VOLUMETEXTURE;
         if (util_format_srgb(pf) != pf &&
             usable(a, f, PIPE_TEXTURE_2D, PIPE_BIND_SAMPLER_VIEW, true))
            op |= FORMATOP_SRGBREAD;
         if (modern(a) && (op & FORMATOP_TEXTURE)) op |= FORMATOP_VERTEXTEXTURE;
         const bool wide = f == D3DFMT_R32F || f == D3DFMT_G32R32F || f == D3DFMT_A32B32G32R32F;
         if (wide && a->info.Generation == 4) op |= FORMATOP_NOFILTER;
         const bool bump = f == D3DFMT_V8U8 || f == D3DFMT_Q8W8V8U8 || f == D3DFMT_V16U16 ||
                           f == D3DFMT_X8L8V8U8 || f == D3DFMT_A2W10V10U10 || f == D3DFMT_L6V5U5;
         if (bump && op) op |= FORMATOP_BUMPMAP;
         const bool deep = wide || f == D3DFMT_R16F || f == D3DFMT_G16R16F || f == D3DFMT_A16B16G16R16F ||
                           f == D3DFMT_G16R16 || f == D3DFMT_A16B16G16R16;
         if (!packed && !bump && f != D3DFMT_L16 && (f != D3DFMT_G16R16 || modern(a)) &&
             usable(a, f, PIPE_TEXTURE_2D, PIPE_BIND_RENDER_TARGET, false)) {
            op |= FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_SAME_FORMAT_RENDERTARGET |
                  FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET;
            if (!(op & FORMATOP_NOFILTER)) op |= FORMATOP_AUTOGENMIPMAP;
            if (util_format_srgb(pf) != pf &&
                usable(a, f, PIPE_TEXTURE_2D, PIPE_BIND_RENDER_TARGET, true))
               op |= FORMATOP_SRGBWRITE;
            if (f != D3DFMT_L8 && f != D3DFMT_A8 && !deep)
               op |= FORMATOP_CONVERT_TO_ARGB;
            /* The runtime turns the whole driver down for any other member. */
            if (f != D3DFMT_L8 && f != D3DFMT_A8 && f != D3DFMT_A8L8 && f != D3DFMT_A4R4G4B4 &&
                f != D3DFMT_X4R4G4B4 && f != D3DFMT_A4L4 && !deep)
               op |= FORMATOP_MEMBEROFGROUP_ARGB;
         }
         /* What the kernel driver shows */
         if (f == D3DFMT_X8R8G8B8 || f == D3DFMT_R5G6B5) op |= FORMATOP_DISPLAYMODE | FORMATOP_3DACCELERATION;
      }
      if (op && (a->info.Features & IGFX_FEATURE_OVERLAY) && umd_overlay_format((D3DDDIFORMAT)f)) op |= FORMATOP_OVERLAY;
      /* The runtime does not know the size of these two formats. Unless the driver reports it, the
       * runtime cannot allocate system memory for managed textures, and locking them fails. */
      const bool sized = op && (f == D3DFMT_ATI1 || f == D3DFMT_ATI2);
      if (sized) op |= FORMATOP_PIXELSIZE;
      if (op) a->formats[a->nr_formats++] = (FORMATOP){(D3DDDIFORMAT)f, op, 0, 0, sized ? 8 : 0};
   }
   if (modern(a))
      a->formats[a->nr_formats++] = (FORMATOP){
         (D3DDDIFORMAT)D3DFMT_NULL, FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_SAME_FORMAT_RENDERTARGET, 0, 0, 0};
   /* For video. Direct3D converts them only to RGB, and only when it copies. The chip can
    * also convert two of them while it samples a texture. */
   static const D3DFORMAT yuv[] = {
      MAKEFOURCC('N', 'V', '1', '2'), MAKEFOURCC('Y', 'V', '1', '2'), MAKEFOURCC('I', 'M', 'C', '3'),
      D3DFMT_YUY2, D3DFMT_UYVY, MAKEFOURCC('A', 'Y', 'U', 'V'), MAKEFOURCC('A', 'I', '4', '4'),
   };
   for (unsigned i = 0; i < ARRAY_SIZE(yuv) && !a->soft; i++) {
      UINT op = FORMATOP_OFFSCREENPLAIN | (i < 5 ? FORMATOP_CONVERT_TO_ARGB : 0);
      if ((yuv[i] == D3DFMT_YUY2 || yuv[i] == D3DFMT_UYVY) &&
          usable(a, yuv[i], PIPE_TEXTURE_2D, PIPE_BIND_SAMPLER_VIEW, false))
         op |= FORMATOP_TEXTURE;
      if ((a->info.Features & IGFX_FEATURE_OVERLAY) && umd_overlay_format((D3DDDIFORMAT)yuv[i])) op |= FORMATOP_OVERLAY;
      a->formats[a->nr_formats++] = (FORMATOP){(D3DDDIFORMAT)yuv[i], op, 0, 0, 0};
   }
}

/* DirectDraw and Direct3D 3 to 7 describe a device with structures that clash with
 * the Direct3D 9 headers: D3DHAL_GLOBALDRIVERDATA and D3DHAL_D3DEXTENDEDCAPS. */
struct primitive_caps {
   UINT size, misc, raster, zcmp, src_blend, dst_blend, alpha_cmp, shade, texture, filter,
        texture_blend, address, stipple_width, stipple_height;
};

struct global_data {
   UINT size;
   struct {
      UINT size, flags, color_model, dev_caps, transform_size, transform_caps, clipping;
      UINT lighting_size, lighting_caps, lighting_model, lights;
      struct primitive_caps line, triangle;
      UINT render_depth, z_depth, max_buffer, max_vertices;
   } hw;
   UINT vertices, clip_vertices, texture_formats, texture_list;
};
_Static_assert(sizeof(struct global_data) == 192, "D3DHAL_GLOBALDRIVERDATA");

struct extended_caps {
   UINT size, min_width, max_width, min_height, max_height, stipple[4];
   UINT repeat, aspect, anisotropy;
   float guard[4], extents;
   UINT stencil, fvf, texture_op;
   WORD stages, textures;
   UINT lights;
   float max_w;
   WORD planes, matrices;
   UINT vertex_processing, reserved[4];
};
_Static_assert(sizeof(struct extended_caps) == 116, "D3DHAL_D3DEXTENDEDCAPS");

static struct global_data old_global_data(const D3DCAPS9 *c)
{
   enum { DEPTH_16 = 0x400, DEPTH_24 = 0x200, DEPTH_32 = 0x100 }; /* DDBD_ */
   const struct primitive_caps prim = {
      .size = sizeof(prim), .misc = c->PrimitiveMiscCaps & 0x72, .raster = c->RasterCaps & 0x7ffff,
      .zcmp = c->ZCmpCaps, .src_blend = c->SrcBlendCaps & 0x1fff, .dst_blend = c->DestBlendCaps & 0x1fff,
      .alpha_cmp = c->AlphaCmpCaps,
      .shade = c->ShadeCaps | 0x4108a, /* Everything flat, too */
      .texture = (c->TextureCaps & 0xfff) | 0x1008, /* Color keys, also blended */
      .filter = c->TextureFilterCaps | 0x3f,
      .texture_blend = 0xcf, .address = c->TextureAddressCaps & 0x1f,
   };
   return (struct global_data){
      .size = sizeof(struct global_data),
      .hw = {
         .size = sizeof(((struct global_data *)0)->hw), .flags = 0x7ff, .color_model = 2 /* RGB */,
         .dev_caps = (c->DevCaps & 0xffff0) | 1 /* TLVERTEX */, .transform_size = 8, .transform_caps = 1,
         .clipping = 1, .lighting_size = 16, .lighting_caps = 7, .lighting_model = 1, .lights = 0,
         .line = prim, .triangle = prim, .render_depth = DEPTH_16 | DEPTH_32,
         .z_depth = DEPTH_16 | DEPTH_24 | DEPTH_32,
      },
   };
}

static struct extended_caps old_extended_caps(const D3DCAPS9 *c)
{
   return (struct extended_caps){
      .size = sizeof(struct extended_caps), .min_width = 1, .max_width = c->MaxTextureWidth,
      .min_height = 1, .max_height = c->MaxTextureHeight, .repeat = c->MaxTextureRepeat,
      .aspect = c->MaxTextureAspectRatio, .anisotropy = c->MaxAnisotropy,
      .guard = {c->GuardBandLeft, c->GuardBandTop, c->GuardBandRight, c->GuardBandBottom},
      .stencil = c->StencilCaps & 0xff, .fvf = c->FVFCaps, .texture_op = c->TextureOpCaps,
      .stages = c->MaxTextureBlendStages, .textures = c->MaxSimultaneousTextures,
      .lights = c->MaxActiveLights, .max_w = c->MaxVertexW, .planes = c->MaxUserClipPlanes,
      .matrices = c->MaxVertexBlendMatrices, .vertex_processing = c->VertexProcessingCaps & 0x3f,
   };
}

static HRESULT APIENTRY get_caps(HANDLE h, const D3DDDIARG_GETCAPS *arg)
{
   struct adapter *a = h;
   TRACE("GetCaps %d size %u", arg->Type, arg->DataSize);
   if (!arg->pData || !arg->DataSize) return S_OK;
   const void *from = NULL;
   unsigned bytes = 0;
   UINT count = 0;
   static const D3DDDIQUERYTYPE queries[] = {D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION, D3DDDIQUERYTYPE_TIMESTAMP,
                                             D3DDDIQUERYTYPE_TIMESTAMPDISJOINT, D3DDDIQUERYTYPE_TIMESTAMPFREQ};
   const unsigned nr_queries = has_clock(a) ? 5 : modern(a) ? 2 : 1;
   HRESULT hr;
   /* Color keys, mirrors and any scale are drawn by blt() below. */
   enum { SOURCE_KEY = 0x200, MIRROR_AND_STRETCH = 0x3fcc0 }; /* DDCKEYCAPS_ and DDFXCAPS_ */
   const DDRAW_CAPS ddraw = {
      .Caps = DDRAW_CAPS_COLORKEY | DDRAW_CAPS_BLTDEPTHFILL, .Caps2 = DDRAW_CAPS2_DYNAMICTEXTURES,
      .CKeyCaps = SOURCE_KEY, .FxCaps = MIRROR_AND_STRETCH,
   };
   const struct global_data global = old_global_data(&a->caps);
   const struct extended_caps extended = old_extended_caps(&a->caps);
   switch (arg->Type) {
   case D3DDDICAPS_DDRAW:
      from = &ddraw;
      bytes = sizeof(ddraw);
      break;
   case D3DDDICAPS_GETD3D3CAPS:
      from = &global;
      bytes = sizeof(global);
      break;
   case D3DDDICAPS_GETD3D7CAPS:
      from = &extended;
      bytes = sizeof(extended);
      break;
   case D3DDDICAPS_GETD3D9CAPS:
      from = &a->caps;
      bytes = sizeof(a->caps);
      break;
   case D3DDDICAPS_GETD3D8CAPS: {
      D3DCAPS9 old = a->caps; /* D3DCAPS8 is its first part */
      old.VertexShaderVersion = D3DVS_VERSION(1, 1);
      old.PixelShaderVersion = D3DPS_VERSION(1, 4);
      memcpy(arg->pData, &old, MIN2(arg->DataSize, sizeof(old)));
      return S_OK;
   }
   case D3DDDICAPS_GETFORMATCOUNT:
      count = a->nr_formats;
      from = &count;
      bytes = sizeof(count);
      break;
   case D3DDDICAPS_GETFORMATDATA:
      from = a->formats;
      bytes = a->nr_formats * sizeof(a->formats[0]);
      break;
   case D3DDDICAPS_GETD3DQUERYCOUNT:
      count = nr_queries;
      from = &count;
      bytes = sizeof(count);
      break;
   case D3DDDICAPS_GETD3DQUERYDATA:
      from = queries;
      bytes = nr_queries * sizeof(queries[0]);
      break;
   case D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS:
      if (arg->DataSize >= sizeof(DDIMULTISAMPLEQUALITYLEVELSDATA)) {
         DDIMULTISAMPLEQUALITYLEVELSDATA *ms = arg->pData;
         ms->QualityLevels = ms->MsType == D3DDDIMULTISAMPLE_NONE;
      }
      return S_OK;
   case D3DDDICAPS_GETGAMMARAMPCAPS:
      count = GAMMA_CAP_RGB256x3x16;
      from = &count;
      bytes = sizeof(count);
      break;
   default: /* No encryption */
      if ((a->info.Features & IGFX_FEATURE_OVERLAY) && umd_overlay_caps(arg, &hr)) return hr;
      if (!a->soft && (umd_decoder_caps(arg, decoders_of(a)) || umd_video_caps(arg, a->info.Generation >= 4))) return S_OK;
      memset(arg->pData, 0, arg->DataSize);
      return S_OK;
   }
   if (arg->DataSize > bytes) memset(arg->pData, 0, arg->DataSize);
   memcpy(arg->pData, from, MIN2(arg->DataSize, bytes));
   return S_OK;
}

static HRESULT APIENTRY close_adapter(HANDLE h)
{
   struct adapter *a = h;
   TRACE("CloseAdapter");
   if (a->screen) a->screen->destroy(a->screen);
   free(a);
   return S_OK;
}

/* ---- Resources ---------------------------------------------------------- */

static bool video(const struct resource *r)
{
   return r->kind == TEXTURE || r->kind == CUBE || r->kind == VOLUME || r->kind == DEPTH;
}

/* The storage behind a subresource. Buffers and system memory have none. */
static struct pipe_resource *
storage(const struct resource *r, unsigned sub, unsigned *level, unsigned *layer)
{
   *level = *layer = 0;
   if (sub >= r->nr_info) return NULL;
   switch (r->kind) {
   case TEXTURE:
      *level = sub % r->mips;
      return NineResource9(r->nine[sub / r->mips])->resource;
   case CUBE:
      *level = sub % r->mips;
      *layer = sub / r->mips;
      return NineResource9(r->nine[0])->resource;
   case VOLUME:
      *level = sub;
      return NineResource9(r->nine[0])->resource;
   case DEPTH:
      return NineResource9(r->nine[0])->resource;
   default:
      return NULL;
   }
}

static IDirect3DSurface9 *surface(const struct resource *r, unsigned sub)
{
   if (sub >= r->nr_info) return NULL;
   if (r->kind == DEPTH || r->kind == NOTHING) return (IDirect3DSurface9 *)r->nine[0];
   if (r->kind == TEXTURE)
      return (IDirect3DSurface9 *)((struct NineTexture9 *)r->nine[sub / r->mips])->surfaces[sub % r->mips];
   IDirect3DSurface9 *s = NULL;
   if (r->kind == CUBE &&
       SUCCEEDED(NineCubeTexture9_GetCubeMapSurface((struct NineCubeTexture9 *)r->nine[0],
                                                    sub / r->mips, sub % r->mips, &s)))
      NineUnknown_Release(NineUnknown(s)); /* The texture keeps it */
   return s;
}

static void set_target(struct device *d, IDirect3DSurface9 *s)
{
   /* Nine follows the application interface and resets both of these. */
   const D3DVIEWPORT9 view = d->nine->state.viewport;
   const struct pipe_scissor_state old = d->nine->state.scissor;
   const RECT scissor = {old.minx, old.miny, old.maxx, old.maxy};
   failed("SetRenderTarget", NineDevice9_SetRenderTarget(d->nine, 0, s ? s : d->idle_target));
   NineDevice9_SetViewport(d->nine, &view);
   NineDevice9_SetScissorRect(d->nine, &scissor);
}

static void unbind(struct device *d, const struct resource *r)
{
   struct nine_state *s = &d->nine->state;
   for (unsigned n = 0; n < r->nr_nine; n++) {
      const void *object = r->nine[n];
      for (unsigned i = 0; i < NINE_MAX_SAMPLERS; i++)
         if (s->texture[i] == object) NineDevice9_SetTexture(d->nine, i < TEXTURES ? i : D3DDMAPSAMPLER + i - TEXTURES, NULL);
      for (unsigned i = 0; i < STREAMS; i++)
         if (s->stream[i] == object) NineDevice9_SetStreamSource(d->nine, i, NULL, 0, 0);
      if (s->idxbuf == object) NineDevice9_SetIndices(d->nine, NULL);
      if (s->ds == object) NineDevice9_SetDepthStencilSurface(d->nine, NULL);
      if (s->ds && NineUnknown(s->ds)->container == object) NineDevice9_SetDepthStencilSurface(d->nine, NULL);
      for (unsigned i = 0; i < TARGETS; i++) {
         if (!s->rt[i] || (s->rt[i] != object && NineUnknown(s->rt[i])->container != object)) continue;
         if (i) NineDevice9_SetRenderTarget(d->nine, i, NULL);
         else set_target(d, NULL);
      }
   }
}

static void free_resource(struct device *d, struct resource *r)
{
   unbind(d, r);
   if (d->target.r == r) d->target.r = NULL;
   if (d->front.r == r) d->front.r = NULL;
   if (r->locks) {
      for (unsigned i = 0; i < r->nr_info; i++) {
         if (r->locks[i].transfer) d->pipe->texture_unmap(d->pipe, r->locks[i].transfer);
         align_free(r->locks[i].copy);
      }
      free(r->locks);
   }
   if (r->persistent) d->pipe->buffer_unmap(d->pipe, r->persistent);
   if (gen4(d)) align_free(r->copies[0]);
   else if (r->copies[0]) i915_buffer(NineResource9(r->nine[0])->resource)->data = r->copies[0];
   for (unsigned i = 1; i < COPIES; i++) align_free(r->copies[i]);
   align_free(r->sent_data);
   for (unsigned i = 0; i < STREAMS; i++)
      if (r->kind == VERTICES && d->um[i].owner == r) d->um[i].data = d->um[i].owner = NULL;
   if (r->kind == INDICES && d->um_index == r->data) d->um_index = NULL;
   for (unsigned i = 0; i < r->nr_nine; i++)
      if (r->nine[i]) NineUnknown_Release(r->nine[i]);
   for (unsigned i = 0; i < r->nr_nine; i++)
      if (r->shown[i]) NineUnknown_Release(r->shown[i]);
   free(r->shown);
   for (unsigned i = 0; r->turned && i < r->nr_nine; i++)
      if (r->turned[i]) NineUnknown_Release(r->turned[i]);
   free(r->turned);
   for (unsigned i = 0; r->yuv && i < r->nr_info; i++) {
      for (struct decoder *q = d->decoders; q; q = q->next) umd_decoder_forget(q->umd, r->yuv[i]);
      umd_yuv_destroy(r->yuv[i]);
   }
   free(r->yuv);
   free(r->nine);
   free(r->info);
   free(r);
}

static struct pipe_resource *
wrap_memory(struct device *d, const void *data, unsigned bytes, unsigned bind)
{
   return d->adapter->soft ?
      softpipe_user_buffer_create(d->screen, (void *)data, bytes, bind) :
      i915_user_buffer_create(d->screen, (void *)data, bytes, bind);
}

static void add_range(struct range *to, struct range r)
{
   if (!r.end) return;
   *to = to->end ? (struct range){MIN2(to->begin, r.begin), MAX2(to->end, r.end)} : r;
}

/* Notes that the program has written to a copy. The caller holds the gate. */
static void add_written(struct resource *r, unsigned copy, struct range w)
{
   add_range(&r->written[copy], w);
   if (copy != r->current) return;
   if (w.begin < r->ready.end && w.end > r->ready.begin) r->ready = (struct range){0, 0};
   r->parts = 0;
}

static struct range locked_range(const struct resource *r, bool valid, D3DDDIRANGE range)
{
   const unsigned bytes = r->info[0].Width * MAX2(r->info[0].Height, 1);
   if (!valid) return (struct range){0, bytes};
   const unsigned begin = MIN2(range.Offset, bytes);
   return range.Size ? (struct range){begin, begin + MIN2(range.Size, bytes - begin)} : (struct range){begin, bytes};
}

/* Takes away from both ends what the GPU already has. */
static struct range unsent(const struct resource *r, struct range w)
{
   enum { STEP = 256 };
   const struct range s = r->sent;
   while (w.begin >= s.begin && w.begin < MIN2(w.end, s.end)) {
      const unsigned n = MIN2(STEP, MIN2(w.end, s.end) - w.begin);
      if (memcmp(r->data + w.begin, r->sent_data + w.begin, n)) break;
      w.begin += n;
   }
   while (w.end <= s.end && w.end > MAX2(w.begin, s.begin)) {
      const unsigned n = MIN2(STEP, w.end - MAX2(w.begin, s.begin));
      if (memcmp(r->data + w.end - n, r->sent_data + w.end - n, n)) break;
      w.end -= n;
   }
   return w;
}

/* Some programs lock all of a large index buffer for every few triangles that they add, and do not
 * say where they write. Unigine Valley does so 200 times per frame with a buffer of 4 MB. This returns
 * only the part of it that the draw uses, and leaves the rest for later. If a few parts follow without
 * a change, the program draws from everywhere in the buffer, and the rest is sent at once. Vertex
 * buffers do not take part, because programs may name too few vertices. The caller holds the gate. */
static struct range needed_part(struct resource *r, struct range used)
{
   enum { SMALL = 64 * 1024, PARTS = 16 };
   const struct range w = r->written[r->current], had = r->ready;
   struct range part = {MAX2(w.begin, used.begin), MIN2(w.end, used.end)};
   if (part.begin >= part.end || (part.begin >= had.begin && part.end <= had.end)) return (struct range){0, 0};
   if (had.end) { /* Without a gap, a single range describes all that the GPU has. */
      if (part.begin >= had.begin) part.begin = had.end;
      else if (part.end <= had.end) part.end = had.begin;
   }
   if (w.end - w.begin <= SMALL || part.end - part.begin > (w.end - w.begin) / 4 || ++r->parts > PARTS) {
      r->written[r->current] = r->ready = (struct range){0, 0};
      return w;
   }
   add_range(&r->ready, part);
   return part;
}

/* The same for a buffer that the runtime also draws from while it holds it. When the processor transforms
 * the vertices, the runtime locks everything from the current position to the end of such a buffer again for
 * every draw, which is megabytes for a few kilobytes of new vertices. What is left out stays in "written"
 * until a draw uses it. The caller holds the gate. */
static struct range used_part(struct resource *r, struct range used, struct range changed)
{
   struct range *w = &r->written[r->current];
   if (used.begin <= w->begin) w->begin = MIN2(MAX2(w->begin, used.end), w->end);
   else if (used.end >= w->end) w->end = MAX2(MIN2(w->end, used.begin), w->begin);
   if (w->begin == w->end) *w = (struct range){0, 0};
   struct range part = {MAX2(changed.begin, used.begin), MIN2(changed.end, used.end)};
   if (part.begin >= part.end) return (struct range){0, 0};
   if (!r->sent_data || r->changing) return part;
   struct range *drawn = &r->drawn_part;
   const struct range whole = part;
   if (part.begin >= drawn->begin && part.begin < drawn->end) part.begin = MIN2(drawn->end, part.end);
   /* A single range has no gaps. */
   if (whole.begin <= drawn->end && whole.end >= drawn->begin) add_range(drawn, whole);
   else *drawn = whole;
   return part.begin < part.end ? part : (struct range){0, 0};
}

/* Gives a buffer of Gen 4 what the program has written since the last draw. The runtime also draws
 * from buffers that it has still locked, then only the part that the draw uses is sure to be there.
 * It may do so a hundred times without a change, and nothing tells whether it has written more.
 * "exact" means that the draw reads nothing outside of "used". */
static void show_buffer(struct device *d, struct NineBuffer9 *b, struct range used, bool exact)
{
   struct resource *r = b ? b->managed.data : NULL; /* Nine does not use it for this pool. */
   if (!r) return;
   AcquireSRWLockExclusive(&r->gate);
   struct range w = r->written[r->current];
   const bool fresh = r->fresh;
   bool held = false;
   if (fresh) r->ready = (struct range){0, 0};
   if (fresh || r->drawn_moment != d->moment) r->drawn_part = (struct range){0, 0};
   r->drawn_moment = d->moment;
   if (r->holds && r->shown_copy == r->current) {
      const struct range both = {MAX2(used.begin, r->locked.begin), MIN2(used.end, r->locked.end)};
      held = both.begin < both.end;
      if (held) add_range(&w, both);
   }
   if (exact && (held || r->sent_data)) {
      w = used_part(r, used, w);
      r->ready = (struct range){0, 0};
   } else if (r->kind == INDICES && !held) {
      w = needed_part(r, used);
   } else {
      r->written[r->current] = r->ready = (struct range){0, 0};
   }
   if (w.end) r->fresh = false;
   ReleaseSRWLockExclusive(&r->gate);
   if (!w.end) return;
   if (fresh) r->sent = (struct range){0, 0};
   if (held && !r->sent_data) r->sent_data = align_malloc(b->size, 64);
   const uint8_t *data = r->data;
   if (r->sent_data) {
      w = unsent(r, w);
      if (w.begin >= w.end) return;
      if (r->sent.end) { /* Without a gap, a single range describes all that the GPU has. */
         w.begin = MIN2(w.begin, r->sent.end);
         w.end = MAX2(w.end, r->sent.begin);
      }
      /* The program may be writing. Both copies have to be the same. */
      memcpy(r->sent_data + w.begin, data + w.begin, w.end - w.begin);
      data = r->sent_data;
      add_range(&r->sent, w);
   }
   struct pipe_transfer *t;
   struct pipe_box box;
   u_box_1d(w.begin, w.end - w.begin, &box);
   const int64_t begin = umd_begin();
   const bool all = fresh || (!w.begin && w.end == b->size);
   void *to = d->pipe->buffer_map(d->pipe, b->base.resource, 0, PIPE_MAP_WRITE |
                                  (all ? PIPE_MAP_DISCARD_WHOLE_RESOURCE : PIPE_MAP_DISCARD_RANGE), &box, &t);
   if (to) {
      memcpy(to, data + w.begin, w.end - w.begin);
      d->pipe->buffer_unmap(d->pipe, t);
   } else {
      AcquireSRWLockExclusive(&r->gate);
      r->sent = r->drawn_part = (struct range){0, 0};
      ReleaseSRWLockExclusive(&r->gate);
      failed("Vertex upload", E_OUTOFMEMORY);
   }
   umd_end(UMD_UPLOAD, begin);
}

static struct range used_bytes(unsigned offset, int64_t first, unsigned count, unsigned stride)
{
   const int64_t begin = offset + first * stride, end = begin + (int64_t)count * stride;
   if (!stride || begin < 0) return (struct range){0, ~0u};
   return (struct range){MIN2(begin, UINT32_MAX), MIN2(end, UINT32_MAX)};
}

/* "exact" is for draws of the runtime itself. Programs may use more vertices than they say. */
static void show_buffers(struct device *d, int64_t first, unsigned vertices, unsigned start, unsigned indices, bool exact)
{
   if (!gen4(d)) return;
   const struct nine_state *n = &d->nine->state;
   for (unsigned i = 0; i < STREAMS; i++)
      if (n->stream[i])
         show_buffer(d, &n->stream[i]->base, n->stream_freq[i] & D3DSTREAMSOURCE_INSTANCEDATA ? (struct range){0, ~0u} :
                                             used_bytes(n->vtxbuf[i].buffer_offset, first, vertices, n->vtxstride[i]), exact);
   if (indices && n->idxbuf)
      show_buffer(d, &n->idxbuf->base, used_bytes(0, start, indices, n->idxbuf->index_size), true);
}

/* A Nine buffer, optionally in memory that belongs to somebody else. Drawing
 * reads vertices and indices with the CPU before it returns. */
static struct NineUnknown *
new_buffer(struct device *d, bool indices, unsigned index_size, unsigned bytes,
           const void *data, HRESULT *hr)
{
   struct NineBuffer9 *b = NULL;
   if (indices) {
      D3DINDEXBUFFER_DESC desc = {
         .Format = index_size == 4 ? D3DFMT_INDEX32 : D3DFMT_INDEX16,
         .Pool = D3DPOOL_DEFAULT, .Size = data ? 4 : bytes,
      };
      *hr = NineIndexBuffer9_new(d->nine, &desc, (struct NineIndexBuffer9 **)&b);
   } else {
      D3DVERTEXBUFFER_DESC desc = {.Pool = D3DPOOL_DEFAULT, .Size = data ? 4 : bytes};
      *hr = NineVertexBuffer9_new(d->nine, &desc, (struct NineVertexBuffer9 **)&b);
   }
   if (FAILED(*hr)) return NULL;
   if (data) {
      struct pipe_resource *user =
         wrap_memory(d, data, bytes, indices ? PIPE_BIND_INDEX_BUFFER : PIPE_BIND_VERTEX_BUFFER);
      if (!user) {
         NineUnknown_Release(NineUnknown(b));
         *hr = E_OUTOFMEMORY;
         return NULL;
      }
      pipe_resource_reference(&b->base.resource, NULL);
      b->base.resource = user;
      b->size = bytes;
   }
   return NineUnknown(b);
}

static HRESULT create_buffer(struct device *d, struct resource *r)
{
   const D3DDDI_SURFACEINFO *s = &r->info[0];
   const unsigned bytes = s->Width * MAX2(s->Height, 1);
   HRESULT hr;
   r->kind = r->flags.IndexBuffer ? INDICES : VERTICES;
   if (!bytes) return E_INVALIDARG;
   InitializeSRWLock(&r->gate);
   if (gen4(d) && s->pSysMem) { /* The program may write to it at any time, see set_stream. */
      r->nr_nine = 0;
      r->data = (uint8_t *)s->pSysMem;
      return S_OK;
   }
   r->nine[0] = new_buffer(d, r->flags.IndexBuffer, r->format == D3DFMT_INDEX32 ? 4 : 2,
                           bytes, s->pSysMem, &hr);
   if (!r->nine[0]) return hr;
   if (s->pSysMem) {
      r->data = (uint8_t *)s->pSysMem;
      return S_OK;
   }
   if (gen4(d)) {
      r->copies[0] = r->data = r->front = align_malloc(bytes, 64);
      if (!r->data) return E_OUTOFMEMORY;
      r->taken[0] = 1;
      r->fresh = true;
      ((struct NineBuffer9 *)r->nine[0])->managed.data = r;
      return S_OK;
   }
   struct pipe_box box;
   u_box_1d(0, bytes, &box);
   r->data = d->pipe->buffer_map(d->pipe, NineResource9(r->nine[0])->resource, 0,
                                 PIPE_MAP_READ_WRITE | PIPE_MAP_UNSYNCHRONIZED |
                                 PIPE_MAP_PERSISTENT | PIPE_MAP_COHERENT,
                                 &box, &r->persistent);
   r->front = r->data;
   if (d->rt) {
      r->copies[0] = r->data;
      r->taken[0] = 1;
   }
   return r->data ? S_OK : E_OUTOFMEMORY;
}

static struct pipe_resource *
import(struct device *d, const struct resource *r, D3DKMT_HANDLE handle,
       unsigned width, unsigned height, unsigned pitch, bool tiles)
{
   const struct pipe_resource t = {
      .target = PIPE_TEXTURE_2D, .format = r->pf, .width0 = width, .height0 = height,
      .depth0 = 1, .array_size = 1, .usage = PIPE_USAGE_DEFAULT,
      .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET,
   };
   return fri915_screen_import(d->screen, &t, handle, (uint64_t)pitch * (tiles ? align(height, 8) : height), 0, pitch,
                               tiles);
}

static DWORD nine_usage(const struct resource *r)
{
   return (r->flags.RenderTarget || r->attached ? D3DUSAGE_RENDERTARGET : 0) |
          (r->flags.ZBuffer ? D3DUSAGE_DEPTHSTENCIL : 0) | (r->flags.Dynamic ? D3DUSAGE_DYNAMIC : 0);
}

static HRESULT wrap_texture(struct device *d, const struct resource *r, struct NineUnknown **out,
                            struct pipe_resource *res)
{
   if (!res) return E_OUTOFMEMORY;
   d->nine->import_resource = res;
   const HRESULT hr = NineTexture9_new(d->nine, res->width0, res->height0, 1, nine_usage(r),
                                       r->format, D3DPOOL_DEFAULT,
                                       (struct NineTexture9 **)out, NULL);
   d->nine->import_resource = NULL;
   pipe_resource_reference(&res, NULL);
   return hr;
}

/* Windows and the CPU can't read the pixels of a tiled one. Windows can if tile_picture has made it. */
static bool tiled(struct device *d, struct pipe_resource *res)
{
   struct fri915_surface s;
   return !d->adapter->soft && (gen4(d) ? !fri915_screen_surface(d->screen, res, &s) || !s.linear : i915_texture(res)->unfenced);
}

/* With an exact description, because Windows may present or share it. The kernel driver does not know the
 * format and the layout of the other textures. */
static HRESULT create_described(struct device *d, const struct resource *r, unsigned index,
                                const D3DDDIARG_CREATERESOURCE *arg, bool tiles, struct NineUnknown **out)
{
   const D3DDDI_SURFACEINFO *s = &r->info[index * r->mips];
   const unsigned width = r->turn & 1 ? s->Height : s->Width, height = r->turn & 1 ? s->Width : s->Height;
   const unsigned bpp = util_format_get_blocksizebits(r->pf);
   const unsigned pitch = tiles ? align(width * bpp / 8, 512) : IgfxPitch(width * bpp / 8);
   const struct umd_surface desc = {
      .resource = r->attached ? r->runtime : NULL,
      .width = width, .height = height, .pitch = pitch,
      .bytes = pitch * align(height, 8), /* Also whole rows of tiles */
      .bpp = bpp, .format = r->format, .primary = r->flags.Primary,
      .overlay = r->flags.Overlay, .tiled = tiles,
      .source = arg ? arg->VidPnSourceId : 0,
      .refresh = {arg ? arg->RefreshRate.Numerator : 0, arg ? arg->RefreshRate.Denominator : 0},
   };
   const D3DKMT_HANDLE handle = umd_runtime_create(d->rt, &desc);
   if (!handle) return D3DERR_OUTOFVIDEOMEMORY;
   struct pipe_resource *res = import(d, r, handle, width, height, pitch, tiles);
   if (!res) umd_runtime_release(d->rt, handle);
   return wrap_texture(d, r, out, res);
}

static HRESULT create_linear(struct device *d, const struct resource *r, unsigned index,
                             const D3DDDIARG_CREATERESOURCE *arg, struct NineUnknown **out)
{
   return create_described(d, r, index, arg, false, out);
}

/* What the program draws into when Windows gets something else */
static HRESULT create_hidden(struct device *d, struct resource *r, unsigned index)
{
   const D3DDDI_SURFACEINFO *s = &r->info[index];
   return NineTexture9_new(d->nine, s->Width, s->Height, 1, nine_usage(r), r->format, D3DPOOL_DEFAULT,
                           (struct NineTexture9 **)&r->nine[index], NULL);
}

static HRESULT create_texture(struct device *d, struct resource *r, unsigned index,
                              const D3DDDIARG_CREATERESOURCE *arg)
{
   const D3DDDI_SURFACEINFO *s = &r->info[index * r->mips];
   if (d->rt && r->mips == 1 && r->flags.Overlay) return create_linear(d, r, index, arg, &r->nine[index]);
   /* Gen 4 draws about three times as fast into tiles. The kernel driver does not know about those, so
    * present() replaces such a picture, or makes a linear copy of it. */
   if (!d->rt || r->mips > 1 || r->flags.AutogenMipmap || !(r->flags.RenderTarget || r->attached) ||
       (!r->attached && (gen4(d) || (r->flags.Texture && r->nr_info == 1)))) {
      if (r->attached && d->rt) return E_NOTIMPL;
      return NineTexture9_new(d->nine, s->Width, s->Height, r->flags.AutogenMipmap ? 0 : r->mips,
                              nine_usage(r), r->format, D3DPOOL_DEFAULT,
                              (struct NineTexture9 **)&r->nine[index], NULL);
   }
   const bool hidden = gen4(d) && d->hides && r->flags.Primary;
   if (!r->turn && !hidden) return create_linear(d, r, index, arg, &r->nine[index]);
   const HRESULT hr = create_hidden(d, r, index);
   return FAILED(hr) ? hr : create_linear(d, r, index, arg, r->turn ? &r->turned[index] : &r->shown[index]);
}

/* Gives a picture other storage with the same contents, and returns the old one. Whatever draws into the
 * picture continues in the new one. */
static struct NineUnknown *change_storage(struct device *d, struct resource *r, unsigned sub, struct NineUnknown *with)
{
   struct NineUnknown *old = r->nine[sub];
   struct pipe_box box;
   u_box_2d(0, 0, r->info[sub].Width, r->info[sub].Height, &box);
   d->pipe->resource_copy_region(d->pipe, NineResource9(with)->resource, 0, 0, 0, 0,
                                 NineResource9(old)->resource, 0, &box);
   /* The runtime does not set its targets again, and unbind() removes all pictures of the resource. */
   unsigned bound[TARGETS];
   for (unsigned i = 0; i < TARGETS; i++)
      for (bound[i] = 0; bound[i] < r->nr_nine; bound[i]++)
         if (d->nine->state.rt[i] && d->nine->state.rt[i] == (struct NineSurface9 *)surface(r, bound[i])) break;
   unbind(d, r);
   r->nine[sub] = with;
   for (unsigned i = 0; i < TARGETS; i++) {
      if (bound[i] == r->nr_nine) continue;
      if (i) NineDevice9_SetRenderTarget(d->nine, i, surface(r, bound[i]));
      else set_target(d, surface(r, bound[i]));
   }
   return old;
}

/* A program in a window usually draws into a texture, and Windows copies that into the surface of the window.
 * This gives the picture storage that the kernel driver can read in spite of the tiles, and no other copy is
 * needed. Only pictures that a program really presents get it, and they get it when that happens for the first
 * time. Nothing else says which ones these are, and Windows has to be asked for every such allocation, while
 * the memory of all the other textures comes from the cache of crocus. Returns whether the picture has it. */
static bool tile_picture(struct device *d, struct resource *r, unsigned sub)
{
   struct NineUnknown *tiles = NULL;
   if (sub >= 32 || !tiled_windows(d) || r->attached || !r->flags.RenderTarget || r->kind != TEXTURE) return false;
   if (r->exact & 1u << sub) return true;
   if (r->locks[sub].transfer || r->locks[sub].copy) return false;
   if (FAILED(failed("Tiled picture", create_described(d, r, sub, NULL, true, &tiles)))) {
      if (tiles) NineUnknown_Release(tiles);
      return false;
   }
   NineUnknown_Release(change_storage(d, r, sub, tiles));
   r->exact |= 1u << sub;
   return true;
}

/* Gen 3 shows a flipped surface at the next vertical blank, and with one back buffer
 * the next frame goes into the surface that is visible until then. The kernel driver
 * holds such work back, so the frame rate falls in steps of the refresh rate. Here the
 * surface gets a hidden twin to draw into, and present() copies the finished frame.
 * Each of the two has its own, so a program finds the contents it expects.
 *
 * On Gen 4 all surfaces of a fullscreen program have a twin, because they can be tiled.
 * The back buffers get theirs from create_texture, and the front one gets it here.
 *
 * DirectDraw programs get all of them here, and only for surfaces that they draw 3D graphics into. Many
 * others write every pixel themselves, and tiles would only slow that down. Here the visible surface can
 * change without a flip. See update_visible and fetch_visible. */
static void hide_buffer(struct device *d, struct resource *r, unsigned sub)
{
   const D3DDDI_SURFACEINFO *s = &r->info[sub];
   struct NineUnknown *twin = NULL;
   r->looked |= 1u << sub;
   if (r->locks[sub].transfer || r->locks[sub].copy) return;
   if (FAILED(failed("Hidden buffer", NineTexture9_new(d->nine, s->Width, s->Height, 1, nine_usage(r),
                                                       r->format, D3DPOOL_DEFAULT,
                                                       (struct NineTexture9 **)&twin, NULL)))) {
      if (twin) NineUnknown_Release(twin);
      return;
   }
   r->shown[sub] = change_storage(d, r, sub, twin);
}

static HRESULT create_yuv(struct device *d, struct resource *r)
{
   r->kind = YUV;
   r->nr_nine = 0;
   if (!d->rt || r->attached || r->mips > 1) return E_NOTIMPL;
   r->yuv = calloc(r->nr_info, sizeof(*r->yuv));
   if (!r->yuv) return E_OUTOFMEMORY;
   for (unsigned i = 0; i < r->nr_info; i++)
      if (!(r->yuv[i] = umd_yuv_create(d->rt, d->screen, (D3DDDIFORMAT)r->format, r->info[i].Width,
                                         r->info[i].Height, r->flags.Overlay)))
         return D3DERR_OUTOFVIDEOMEMORY;
   return S_OK;
}

static struct resource *new_resource(unsigned nr_info, unsigned nr_nine)
{
   struct resource *r = calloc(1, sizeof(*r));
   if (!r) return NULL;
   r->nr_info = nr_info;
   r->nr_nine = nr_nine;
   r->mips = 1;
   r->info = calloc(nr_info, sizeof(*r->info));
   r->locks = calloc(nr_info, sizeof(*r->locks));
   r->nine = calloc(MAX2(nr_nine, 1), sizeof(*r->nine));
   r->shown = calloc(MAX2(nr_nine, 1), sizeof(*r->shown));
   if (r->info && r->locks && r->nine && r->shown) return r;
   free(r->info);
   free(r->locks);
   free(r->nine);
   free(r->shown);
   free(r);
   return NULL;
}

static void turn_picture(struct device *d, struct resource *r, unsigned sub, bool back);
static void update_visible(struct device *d, struct resource *r, unsigned sub, const RECT *part);
static void fetch_visible(struct device *d, struct resource *r, unsigned sub, const RECT *part);
static void show_written(struct device *d, struct resource *r, unsigned sub);

static bool set_turn(struct resource *r, D3DDDI_ROTATION rotation)
{
   if (rotation < D3DDDI_ROTATION_90 || rotation > D3DDDI_ROTATION_270) return true;
   r->turn = rotation - D3DDDI_ROTATION_IDENTITY;
   r->turned = calloc(r->nr_nine, sizeof(*r->turned));
   return r->turned != NULL;
}

static HRESULT APIENTRY create_resource(HANDLE h, D3DDDIARG_CREATERESOURCE *arg)
{
   struct device *d = h;
   const D3DDDI_RESOURCEFLAGS f = arg->Flags;
   TRACE("CreateResource format %d pool %d flags %08x surfaces %u mips %u %ux%ux%u rotation %d", arg->Format,
         arg->Pool, f.Value, arg->SurfCount, arg->MipLevels, arg->pSurfList[0].Width,
         arg->pSurfList[0].Height, arg->pSurfList[0].Depth, arg->Rotation);
   if (!arg->SurfCount) return E_INVALIDARG;
   if (arg->MultisampleType > D3DDDIMULTISAMPLE_NONE) return D3DERR_NOTAVAILABLE;

   const unsigned mips = CLAMP(arg->MipLevels, 1, arg->SurfCount);
   const bool plain = !f.VertexBuffer && !f.IndexBuffer && (!f.ZBuffer || f.Texture) && !f.CubeMap && !f.Volume;
   struct resource *r = new_resource(arg->SurfCount, plain ? arg->SurfCount / mips : 1);
   if (!r) return E_OUTOFMEMORY;
   memcpy(r->info, arg->pSurfList, arg->SurfCount * sizeof(*r->info));
   r->runtime = arg->hResource;
   r->flags = f;
   r->format = (D3DFORMAT)arg->Format;
   r->mips = mips;
   r->attached = arg->Pool != D3DDDIPOOL_SYSTEMMEM && (f.SharedResource || f.Primary);
   r->colors = umd_overlay_colors;
   if (d->rt && plain && f.Primary && !set_turn(r, arg->Rotation)) {
      free_resource(d, r);
      return E_OUTOFMEMORY;
   }

   HRESULT hr = S_OK;
   const D3DDDI_SURFACEINFO *s = &r->info[0];
   const bool packed_yuv = r->format == D3DFMT_YUY2 || r->format == D3DFMT_UYVY;
   if (f.VertexBuffer || f.IndexBuffer) {
      hr = create_buffer(d, r);
   } else if (f.DecodeCompressedBuffer) {
      r->kind = DECODER_INPUT;
      r->nr_nine = 0;
      if (arg->Pool != D3DDDIPOOL_SYSTEMMEM) hr = E_NOTIMPL; /* The runtime keeps their memory */
   } else if (arg->Pool != D3DDDIPOOL_SYSTEMMEM && umd_yuv_format(arg->Format) && (f.Overlay || !(f.Texture && packed_yuv))) {
      hr = create_yuv(d, r);
   } else {
      r->pf = d3d9_to_pipe_format_internal(r->format);
      if (arg->Pool == D3DDDIPOOL_SYSTEMMEM) {
         r->kind = SYSTEM;
         r->nr_nine = 0;
      } else if (r->format == D3DFMT_NULL) {
         r->kind = NOTHING;
         hr = NineDevice9_CreateRenderTarget(d->nine, s->Width, s->Height, r->format, D3DMULTISAMPLE_NONE, 0, FALSE,
                                             (IDirect3DSurface9 **)&r->nine[0], NULL);
      } else if (f.ZBuffer && !f.Texture) {
         r->kind = DEPTH;
         hr = NineDevice9_CreateDepthStencilSurface(d->nine, s->Width, s->Height, r->format,
                                                    D3DMULTISAMPLE_NONE, 0, FALSE,
                                                    (IDirect3DSurface9 **)&r->nine[0], NULL);
      } else if (f.CubeMap) {
         r->kind = CUBE;
         hr = NineCubeTexture9_new(d->nine, s->Width, f.AutogenMipmap ? 0 : mips, nine_usage(r),
                                   r->format, D3DPOOL_DEFAULT,
                                   (struct NineCubeTexture9 **)&r->nine[0], NULL);
      } else if (f.Volume) {
         r->kind = VOLUME;
         hr = NineVolumeTexture9_new(d->nine, s->Width, s->Height, s->Depth, mips, nine_usage(r),
                                     r->format, D3DPOOL_DEFAULT,
                                     (struct NineVolumeTexture9 **)&r->nine[0], NULL);
      } else {
         r->kind = TEXTURE;
         for (unsigned i = 0; i < r->nr_nine && SUCCEEDED(hr); i++)
            hr = create_texture(d, r, i, arg);
      }
   }
   if (FAILED(hr)) {
      umd_log("CreateResource format %d pool %d flags %08x %ux%u, %u surfaces: %08lx", arg->Format,
              arg->Pool, f.Value, s->Width, s->Height, arg->SurfCount, hr);
      const bool attached = r->attached && d->rt;
      free_resource(d, r);
      if (attached) umd_runtime_destroy(d->rt, arg->hResource);
      return hr;
   }
   if (f.Primary) d->back_buffers = arg->SurfCount;
   arg->hResource = r;
   return S_OK;
}

static HRESULT APIENTRY open_resource(HANDLE h, D3DDDIARG_OPENRESOURCE *arg)
{
   struct device *d = h;
   if (!d->rt || arg->NumAllocations != 1) return E_NOTIMPL;
   const D3DDDI_OPENALLOCATIONINFO *open = arg->pOpenAllocationInfo;
   const IGFX_ALLOCATION_PRIVDATA *meta = open->pPrivateDriverData;
   if (open->PrivateDriverDataSize < IGFX_ALLOC_PRIVDATA_MIN_SIZE || meta->Magic != IGFX_ALLOC_PRIVDATA_MAGIC) {
      umd_log("OpenResource: foreign allocation");
      return E_INVALIDARG;
   }
   /* The record of an older driver ends before this. */
   const bool tiles = open->PrivateDriverDataSize >= RTL_SIZEOF_THROUGH_FIELD(IGFX_ALLOCATION_PRIVDATA, Tiled) && meta->Tiled;
   TRACE("OpenResource %ux%u pitch %u format %u tiled %d rotation %d", meta->Width, meta->Height, meta->Pitch, meta->Format,
         tiles, arg->Rotation);
   struct resource *r = new_resource(1, 1);
   if (!r) return E_OUTOFMEMORY;
   r->kind = TEXTURE;
   r->runtime = arg->hResource;
   r->attached = r->opened = true;
   r->format = (D3DFORMAT)meta->Format;
   r->pf = d3d9_to_pipe_format_internal(r->format);
   if (r->pf == PIPE_FORMAT_NONE || util_format_get_blocksizebits(r->pf) != meta->BitsPerPixel) {
      r->format = meta->BitsPerPixel == 16 ? D3DFMT_R5G6B5 : D3DFMT_X8R8G8B8;
      r->pf = d3d9_to_pipe_format_internal(r->format);
   }
   HRESULT hr = E_OUTOFMEMORY;
   if (set_turn(r, arg->Rotation) && umd_runtime_adopt(d->rt, open->hAllocation, arg->hResource))
      hr = wrap_texture(d, r, r->turn ? &r->turned[0] : &r->nine[0],
                        import(d, r, open->hAllocation, meta->Width, meta->Height, meta->Pitch, tiles));
   r->info[0].Width = r->turn & 1 ? meta->Height : meta->Width;
   r->info[0].Height = r->turn & 1 ? meta->Width : meta->Height;
   d->front = (struct picture_of){r, 0};
   if (r->turn && SUCCEEDED(hr) && SUCCEEDED(hr = create_hidden(d, r, 0))) turn_picture(d, r, 0, true);
   if (FAILED(failed("OpenResource", hr))) {
      free_resource(d, r);
      return hr;
   }
   arg->hResource = r;
   return S_OK;
}

static HRESULT APIENTRY destroy_resource(HANDLE h, HANDLE resource)
{
   struct device *d = h;
   struct resource *r = resource;
   TRACE("DestroyResource %p", resource);
   if (!r) return S_OK;
   const HANDLE runtime = r->runtime;
   const bool attached = r->attached && d->rt;
   free_resource(d, r);
   if (!attached) return S_OK;
   flush(d); /* Pending commands may still name it */
   return umd_runtime_destroy(d->rt, runtime);
}

static bool region(const struct resource *r, const D3DDDIARG_LOCK *arg, struct pipe_box *box)
{
   const D3DDDI_SURFACEINFO *s = &r->info[arg->SubResourceIndex];
   if (arg->Flags.AreaValid)
      u_box_2d(arg->Area.left, arg->Area.top, arg->Area.right - arg->Area.left,
               arg->Area.bottom - arg->Area.top, box);
   else if (arg->Flags.BoxValid)
      u_box_3d(arg->Box.Left, arg->Box.Top, arg->Box.Front, arg->Box.Right - arg->Box.Left,
               arg->Box.Bottom - arg->Box.Top, arg->Box.Back - arg->Box.Front, box);
   else
      u_box_3d(0, 0, 0, s->Width, MAX2(s->Height, 1), MAX2(s->Depth, 1), box);
   return box->x >= 0 && box->y >= 0 && box->z >= 0 && box->width > 0 && box->height > 0 &&
          box->depth > 0 && box->x + box->width <= s->Width &&
          box->y + box->height <= MAX2(s->Height, 1) && box->z + box->depth <= MAX2(s->Depth, 1);
}

static unsigned offset_of(enum pipe_format f, int x, int y, int z, unsigned pitch, unsigned slice)
{
   return z * slice + util_format_get_nblocksy(f, y) * pitch +
          util_format_get_nblocksx(f, x) * util_format_get_blocksize(f);
}

/* The runtime treats ATI1 and ATI2 like uncompressed formats, so the pitch that it reports is wrong for
 * them. Programs are aware of this and write the rows of blocks without gaps. */
static unsigned memory_pitch(const struct resource *r, unsigned sub)
{
   return r->format == D3DFMT_ATI1 || r->format == D3DFMT_ATI2 ? util_format_get_stride(r->pf, r->info[sub].Width) :
                                                                 r->info[sub].SysMemPitch;
}

/* Slices of volumes are not adjacent in i915 memory. For compressed surfaces the runtime
 * works out the pitch itself and ignores ours, so their rows have to be packed. */
static bool needs_copy(struct device *d, const struct resource *r, unsigned sub, struct pipe_resource *res)
{
   return r->kind == VOLUME ||
          (util_format_is_compressed(r->pf) &&
           (gen4(d) || i915_texture(res)->stride != util_format_get_stride(r->pf, r->info[sub].Width)));
}

static bool busy(struct device *d, struct pipe_resource *res)
{
   if (!gen4(d)) {
      struct i915_winsys *ws = i915_screen(d->screen)->iws;
      return ws->buffer_is_busy(ws, i915_texture(res)->buffer);
   }
   const struct i915_transport *io = fri915_screen_transport(d->screen);
   struct fri915_surface s;
   return fri915_screen_surface(d->screen, res, &s) && !io->idle(io->device, s.handle);
}

/* What the program wrote between the two is ready for the GPU now. */
static void buffer_unlocked(struct device *d, struct resource *r)
{
   if (!gen4(d) || !r->copies[0]) return;
   AcquireSRWLockExclusive(&r->gate);
   add_written(r, r->shown_copy, r->locked);
   if (r->holds && !--r->holds) {
      r->locked = (struct range){0, 0};
      r->changing = false;
   }
   ReleaseSRWLockExclusive(&r->gate);
}

static HRESULT APIENTRY lock_resource(HANDLE h, D3DDDIARG_LOCK *arg)
{
   struct device *d = h;
   struct resource *r = arg->hResource;
   const unsigned sub = arg->SubResourceIndex;
   struct pipe_box box;
   TRACE("Lock %p.%u kind %d flags %x", r, sub, r->kind, arg->Flags.Value);
   if (r->data) {
      r->front = r->data;
      if (gen4(d) && r->copies[0] && !arg->Flags.ReadOnly) {
         AcquireSRWLockExclusive(&r->gate);
         r->shown_copy = r->current;
         /* Some programs set both flags each time they add something to a large buffer. As in Nine,
          * NoOverwrite wins, because otherwise the GPU would get a new buffer for every addition. */
         if (arg->Flags.Discard && !arg->Flags.NoOverwrite) {
            r->fresh = true;
            r->written[r->current] = (struct range){0, 0};
         }
         if (!arg->Flags.NoOverwrite) {
            r->changing = true;
            r->drawn_part = (struct range){0, 0};
         }
         add_range(&r->locked, locked_range(r, arg->Flags.RangeValid, arg->Range));
         r->holds++;
         ReleaseSRWLockExclusive(&r->gate);
      }
      arg->pSurfData = r->data + (arg->Flags.RangeValid ? arg->Range.Offset : 0);
      return S_OK;
   }
   if (sub >= r->nr_info || !region(r, arg, &box)) return E_INVALIDARG;
   if (r->kind == SYSTEM) {
      const D3DDDI_SURFACEINFO *s = &r->info[sub];
      arg->pSurfData = (uint8_t *)s->pSysMem +
                       offset_of(r->pf, box.x, box.y, box.z, s->SysMemPitch, s->SysMemSlicePitch);
      arg->Pitch = s->SysMemPitch;
      arg->SlicePitch = s->SysMemSlicePitch;
      return S_OK;
   }
   if (arg->Flags.NotifyOnly) return S_OK;
   if (r->kind == YUV) {
      flush(d);
      if (arg->Flags.DoNotWait && umd_yuv_busy(r->yuv[sub])) return D3DERR_WASSTILLDRAWING;
      unsigned pitch;
      uint8_t *data = umd_yuv_map(r->yuv[sub], !arg->Flags.ReadOnly, &pitch);
      if (!data) return failed("Lock", D3DERR_DRIVERINTERNALERROR);
      const unsigned cpp = r->format == MAKEFOURCC('A', 'Y', 'U', 'V') ? 4 :
                           r->format == D3DFMT_YUY2 || r->format == D3DFMT_UYVY ? 2 : 1;
      arg->pSurfData = data + box.y * pitch + box.x * cpp;
      arg->Pitch = pitch;
      arg->SlicePitch = pitch * r->info[sub].Height;
      return S_OK;
   }

   struct lock *l = &r->locks[sub];
   unsigned level, layer;
   struct pipe_resource *res = storage(r, sub, &level, &layer);
   if (!res || l->transfer || l->copy) return E_INVALIDARG;
   d->moment++;
   /* New contents never wait. */
   if (arg->Flags.DoNotWait && !arg->Flags.Discard && d->rt) {
      flush(d);
      if (busy(d, res)) return D3DERR_WASSTILLDRAWING;
   }
   l->write = !arg->Flags.ReadOnly;
   if (!arg->Flags.Discard) fetch_visible(d, r, sub, &(RECT){box.x, box.y, box.x + box.width, box.y + box.height});
   box.z += layer;
   l->box = box;
   if (needs_copy(d, r, sub, res)) {
      const D3DDDI_SURFACEINFO *s = &r->info[sub];
      const bool packed = util_format_is_compressed(r->pf);
      l->pitch = util_format_get_stride(r->pf, packed ? s->Width : box.width);
      l->slice = l->pitch * util_format_get_nblocksy(r->pf, packed ? s->Height : box.height);
      l->copy = align_malloc(l->slice * box.depth, 64);
      if (!l->copy) return E_OUTOFMEMORY;
      for (int z = 0; z < box.depth && !arg->Flags.Discard; z++) {
         struct pipe_box one_slice = box;
         struct pipe_transfer *t;
         one_slice.z = box.z + z;
         one_slice.depth = 1;
         const void *from = d->pipe->texture_map(d->pipe, res, level, PIPE_MAP_READ, &one_slice, &t);
         if (!from) {
            align_free(l->copy);
            l->copy = NULL;
            return D3DERR_DRIVERINTERNALERROR;
         }
         util_copy_rect(l->copy + z * l->slice, r->pf, l->pitch, 0, 0, box.width, box.height,
                        from, t->stride, 0, 0);
         d->pipe->texture_unmap(d->pipe, t);
      }
      arg->pSurfData = l->copy;
      arg->Pitch = l->pitch;
      arg->SlicePitch = l->slice;
      return S_OK;
   }
   arg->pSurfData = d->pipe->texture_map(
      d->pipe, res, level,
      (arg->Flags.WriteOnly || arg->Flags.Discard ? 0 : PIPE_MAP_READ) |
      (l->write ? PIPE_MAP_WRITE : 0) | (arg->Flags.NoOverwrite ? PIPE_MAP_UNSYNCHRONIZED : 0) |
      (arg->Flags.Discard ? PIPE_MAP_DISCARD_RANGE : 0),
      &box, &l->transfer);
   if (!arg->pSurfData) {
      l->transfer = NULL;
      return failed("Lock", D3DERR_DRIVERINTERNALERROR);
   }
   arg->Pitch = l->transfer->stride;
   arg->SlicePitch = l->transfer->layer_stride;
   return S_OK;
}

static HRESULT APIENTRY unlock_resource(HANDLE h, const D3DDDIARG_UNLOCK *arg)
{
   struct device *d = h;
   struct resource *r = arg->hResource;
   TRACE("Unlock %p.%u", r, arg->SubResourceIndex);
   buffer_unlocked(d, r);
   if (r->kind == YUV && arg->SubResourceIndex < r->nr_info && !arg->Flags.NotifyOnly)
      umd_yuv_unmap(r->yuv[arg->SubResourceIndex]);
   if (!video(r) || arg->SubResourceIndex >= r->nr_info) return S_OK;
   struct lock *l = &r->locks[arg->SubResourceIndex];
   if (l->transfer) d->pipe->texture_unmap(d->pipe, l->transfer);
   l->transfer = NULL;
   if (l->copy) {
      unsigned level, layer;
      struct pipe_resource *res = storage(r, arg->SubResourceIndex, &level, &layer);
      if (l->write)
         d->pipe->texture_subdata(d->pipe, res, level, PIPE_MAP_WRITE, &l->box, l->copy,
                                  l->pitch, l->slice);
      align_free(l->copy);
      l->copy = NULL;
   }
   if (l->write) {
      const struct pipe_box *b = &l->box;
      update_visible(d, r, arg->SubResourceIndex, &(RECT){b->x, b->y, b->x + b->width, b->y + b->height});
      show_written(d, r, arg->SubResourceIndex);
   }
   return S_OK;
}

/* Comes from the program's thread while the other one may be drawing with the buffer.
 * After an error the runtime waits for that and calls Lock instead. */
static HRESULT APIENTRY lock_async(HANDLE h, D3DDDIARG_LOCKASYNC *arg)
{
   struct resource *r = arg->hResource;
   TRACE("LockAsync %p.%u kind %d flags %x", r, arg->SubResourceIndex, r->kind, arg->Flags.Value);
   if (arg->Flags.NotifyOnly) return S_OK;
   const unsigned offset = arg->Flags.RangeValid ? arg->Range.Offset : 0;
   const struct range range = locked_range(r, arg->Flags.RangeValid, arg->Range);
   if (arg->Flags.NoOverwrite && r->data) {
      if (r->copies[0]) {
         AcquireSRWLockExclusive(&r->gate);
         add_range(&r->locked, range);
         r->holds++;
         ReleaseSRWLockExclusive(&r->gate);
      }
      arg->pSurfData = (r->copies[0] ? r->front : r->data) + offset;
      return S_OK;
   }
   if (!arg->Flags.Discard || !r->copies[0]) return E_NOTIMPL;
   for (unsigned i = 0; i < COPIES; i++) {
      if (InterlockedCompareExchange(&r->taken[i], 1, 0)) continue;
      if (!r->copies[i]) r->copies[i] = align_malloc(r->info[0].Width * MAX2(r->info[0].Height, 1), 64);
      if (!r->copies[i]) {
         r->taken[i] = 0;
         return E_OUTOFMEMORY;
      }
      r->front = r->copies[i];
      AcquireSRWLockExclusive(&r->gate);
      r->shown_copy = i;
      r->written[i] = (struct range){0, 0};
      r->locked = range;
      r->holds = 1;
      r->changing = false;
      ReleaseSRWLockExclusive(&r->gate);
      arg->hCookie = (HANDLE)(uintptr_t)(i + 1);
      arg->pSurfData = r->front + offset;
      return S_OK;
   }
   return D3DERR_WASSTILLDRAWING;
}

static HRESULT APIENTRY unlock_async(HANDLE h, const D3DDDIARG_UNLOCKASYNC *arg)
{
   TRACE("UnlockAsync %p.%u", arg->hResource, arg->SubResourceIndex);
   buffer_unlocked(h, arg->hResource);
   return S_OK;
}

/* Drawing has finished with the old memory when it returns. */
static HRESULT APIENTRY rename_resource(HANDLE h, const D3DDDIARG_RENAME *arg)
{
   struct resource *r = arg->hResource;
   const unsigned next = (uintptr_t)arg->hCookie - 1, old = r->current;
   TRACE("Rename %p to copy %u", r, next);
   if (next >= COPIES || !r->copies[next]) return E_INVALIDARG;
   if (!gen4(h)) i915_buffer(NineResource9(r->nine[0])->resource)->data = r->copies[next];
   AcquireSRWLockExclusive(&r->gate);
   r->data = r->copies[next];
   r->current = next;
   r->fresh = true;
   ReleaseSRWLockExclusive(&r->gate);
   if (old != next) InterlockedExchange(&r->taken[old], 0);
   return S_OK;
}

/* ---- Copies ------------------------------------------------------------- */

/* Both sides cover the same number of pixels and use the same format. */
static HRESULT copy(struct device *d, struct resource *dst, unsigned dst_sub, int x, int y, int z,
                    struct resource *src, unsigned src_sub, const struct pipe_box *from)
{
   unsigned dst_level, dst_layer, src_level, src_layer;
   struct pipe_resource *to = storage(dst, dst_sub, &dst_level, &dst_layer);
   struct pipe_resource *res = storage(src, src_sub, &src_level, &src_layer);
   const D3DDDI_SURFACEINFO *di = &dst->info[dst_sub], *si = &src->info[src_sub];
   struct pipe_box box = *from;
   if (from->width <= 0 || from->height <= 0 || from->depth <= 0) return S_OK;
   if (to && !res) {
      const uint8_t *data = (const uint8_t *)si->pSysMem +
         offset_of(src->pf, from->x, from->y, from->z, memory_pitch(src, src_sub), si->SysMemSlicePitch);
      u_box_3d(x, y, z + dst_layer, from->width, from->height, from->depth, &box);
      const int64_t begin = umd_begin();
      d->pipe->texture_subdata(d->pipe, to, dst_level, PIPE_MAP_WRITE, &box, data,
                               memory_pitch(src, src_sub), si->SysMemSlicePitch);
      umd_end(UMD_UPLOAD, begin);
      return S_OK;
   }
   if (to && res) {
      box.z += src_layer;
      const int64_t begin = umd_begin();
      d->pipe->resource_copy_region(d->pipe, to, dst_level, x, y, z + dst_layer, res, src_level, &box);
      umd_end(UMD_COPY, begin);
      return S_OK;
   }
   for (int i = 0; i < from->depth; i++) {
      const uint8_t *data;
      unsigned pitch;
      struct pipe_transfer *t = NULL;
      if (res) {
         box = *from;
         box.z = from->z + src_layer + i;
         box.depth = 1;
         d->moment++;
         data = d->pipe->texture_map(d->pipe, res, src_level, PIPE_MAP_READ, &box, &t);
         if (!data) return D3DERR_DRIVERINTERNALERROR;
         pitch = t->stride;
      } else {
         data = (const uint8_t *)si->pSysMem +
            offset_of(src->pf, from->x, from->y, from->z + i, memory_pitch(src, src_sub), si->SysMemSlicePitch);
         pitch = memory_pitch(src, src_sub);
      }
      util_copy_rect((uint8_t *)di->pSysMem + (z + i) * di->SysMemSlicePitch, dst->pf,
                     memory_pitch(dst, dst_sub), x, y, from->width, from->height, data, pitch, 0, 0);
      if (t) d->pipe->texture_unmap(d->pipe, t);
   }
   return S_OK;
}

static uint8_t *map_rect(struct device *d, struct resource *r, unsigned sub, const RECT *rect,
                         unsigned usage, unsigned *pitch, struct pipe_transfer **t)
{
   unsigned level, layer;
   struct pipe_resource *res = storage(r, sub, &level, &layer);
   const D3DDDI_SURFACEINFO *s = &r->info[sub];
   *t = NULL;
   if (!res) {
      *pitch = s->SysMemPitch;
      return (uint8_t *)s->pSysMem + offset_of(r->pf, rect->left, rect->top, 0, *pitch, 0);
   }
   struct pipe_box box;
   u_box_2d_zslice(rect->left, rect->top, layer, rect->right - rect->left, rect->bottom - rect->top, &box);
   d->moment++;
   uint8_t *data = d->pipe->texture_map(d->pipe, res, level, usage, &box, t);
   if (data) *pitch = (*t)->stride;
   return data;
}

static uint32_t read_pixel(const uint8_t *p, unsigned cpp)
{
   return cpp == 4 ? *(const uint32_t *)p : cpp == 2 ? *(const uint16_t *)p : *p;
}

/* Color keys, and everything in system memory that needs more than a copy */
static HRESULT slow_blt(struct device *d, const D3DDDIARG_BLT *arg)
{
   struct resource *src = arg->hSrcResource, *dst = arg->hDstResource;
   const RECT *s = &arg->SrcRect, *t = &arg->DstRect;
   const int sw = s->right - s->left, sh = s->bottom - s->top;
   const int dw = t->right - t->left, dh = t->bottom - t->top;
   const unsigned scpp = util_format_get_blocksize(src->pf), dcpp = util_format_get_blocksize(dst->pf);
   if (arg->Flags.DstColorKey || (arg->Flags.Rotate && !src->turn && !dst->turn) || util_format_is_compressed(src->pf) ||
       util_format_is_compressed(dst->pf) || util_format_is_depth_or_stencil(src->pf)) {
      umd_log("Blt flags %x formats %d and %d", arg->Flags.Value, src->format, dst->format);
      return E_NOTIMPL;
   }
   struct pipe_transfer *from_map, *to_map;
   unsigned from_pitch, to_pitch;
   uint8_t *converted = NULL;
   /* A copy first, since source and destination may be the same surface */
   uint8_t *raw = malloc(sw * sh * scpp);
   if (!raw) return E_OUTOFMEMORY;
   const uint8_t *from = map_rect(d, src, arg->SrcSubResourceIndex, s, PIPE_MAP_READ, &from_pitch, &from_map);
   if (from) util_copy_rect(raw, src->pf, sw * scpp, 0, 0, sw, sh, from, from_pitch, 0, 0);
   if (from_map) d->pipe->texture_unmap(d->pipe, from_map);
   const uint8_t *colors = raw;
   if (from && src->pf != dst->pf) {
      converted = malloc(sw * sh * dcpp);
      if (converted && util_format_translate(dst->pf, converted, sw * dcpp, 0, 0, src->pf, raw, sw * scpp, 0, 0, sw, sh))
         colors = converted;
      else
         from = NULL;
   }
   uint8_t *to = from ? map_rect(d, dst, arg->DstSubResourceIndex, t,
                                 PIPE_MAP_WRITE | (arg->Flags.SrcColorKey ? PIPE_MAP_READ : PIPE_MAP_DISCARD_RANGE), &to_pitch, &to_map) : NULL;
   if (to) {
      /* X8R8G8B8 keys leave the unused bits open. */
      const uint32_t mask = scpp < 4 ? (1u << 8 * scpp) - 1 : 0xffffff;
      for (int y = 0; y < dh; y++) {
         const int row = (2 * y + 1) * sh / (2 * dh);
         const int sy = arg->Flags.MirrorUpDown ? sh - 1 - row : row;
         for (int x = 0; x < dw; x++) {
            const int column = (2 * x + 1) * sw / (2 * dw);
            const int sx = arg->Flags.MirrorLeftRight ? sw - 1 - column : column;
            if (arg->Flags.SrcColorKey &&
                !((read_pixel(raw + (sy * sw + sx) * scpp, scpp) ^ arg->ColorKey) & mask))
               continue;
            memcpy(to + y * to_pitch + x * dcpp, colors + (sy * sw + sx) * dcpp, dcpp);
         }
      }
      if (to_map) d->pipe->texture_unmap(d->pipe, to_map);
   }
   free(converted);
   free(raw);
   return to ? S_OK : D3DERR_DRIVERINTERNALERROR;
}

static struct umd_blender *blender(struct device *d)
{
   if (!d->blender && d->rt) d->blender = umd_blender_create(d->screen, gen4(d));
   return d->blender;
}

static struct umd_picture picture(const struct resource *r, unsigned sub)
{
   struct umd_picture p = {NULL};
   if (r->kind == YUV && sub < r->nr_info) p.yuv = r->yuv[sub];
   else p.rgb = storage(r, sub, &p.level, &p.layer);
   return p;
}

static void turn_picture(struct device *d, struct resource *r, unsigned sub, bool back)
{
   const struct umd_picture upright = picture(r, sub);
   const struct umd_picture other = {.rgb = NineResource9(r->turned[sub])->resource};
   flush(d);
   failed("Turn", !blender(d) ? E_OUTOFMEMORY : back ? umd_blender_turn(d->blender, &upright, &other, (4 - r->turn) & 3) :
                                                     umd_blender_turn(d->blender, &other, &upright, r->turn));
}

/* Copies between a surface of Windows and its twin, see hide_buffer. Without a part it copies everything. */
static void copy_twin(struct device *d, struct resource *r, unsigned sub, const RECT *part, bool back)
{
   struct pipe_resource *hidden = NineResource9(r->nine[sub])->resource;
   struct pipe_resource *shown = NineResource9(r->shown[sub])->resource;
   const RECT all = {0, 0, r->info[sub].Width, r->info[sub].Height};
   struct pipe_box box;
   if (!part) part = &all;
   u_box_2d(part->left, part->top, part->right - part->left, part->bottom - part->top, &box);
   d->pipe->resource_copy_region(d->pipe, back ? hidden : shown, 0, box.x, box.y, 0, back ? shown : hidden, 0, &box);
}

static bool on_screen(const struct device *d, const struct resource *r, unsigned sub)
{
   return r && r == d->front.r && sub == d->front.sub && sub < r->nr_nine;
}

/* The program may have drawn into something that is on the screen already. Nothing else announces that, so
 * the picture on the screen has to follow at once. The part is what has changed, or NULL for everything.
 *
 * GDI may have drawn into the rest, but only if the surface is its own. The kernel driver may have left out
 * the last copy to any other one, see present(). That one needs all of the picture. */
static void update_visible(struct device *d, struct resource *r, unsigned sub, const RECT *part)
{
   if (!on_screen(d, r, sub)) return;
   if (r->turned) turn_picture(d, r, sub, false);
   if (d->flips || !r->shown[sub]) return; /* Only DirectDraw lets a program change the visible surface. */
   flush(d); /* Alone in its command stream, so that the kernel driver can tell what it does */
   copy_twin(d, r, sub, r->opened ? part : NULL, false);
   flush(d);
}

/* The program is about to read a part of the visible surface, or to draw into it. Dialogs of GDI and other
 * DirectDraw objects draw into the surface of GDI without telling us, and Windows does fills there by
 * itself. So take the pixels from that surface. A turned picture always comes and goes as a whole. */
static void fetch_visible(struct device *d, struct resource *r, unsigned sub, const RECT *part)
{
   if (d->flips || !on_screen(d, r, sub) || !r->opened) return;
   if (d->drew && r == d->target.r && sub == d->target.sub) return; /* That is newer */
   if (r->turned) turn_picture(d, r, sub, true);
   else if (r->shown[sub]) copy_twin(d, r, sub, part, true);
}

/* What the 3D engine has drawn becomes visible when the runtime asks for it or when the target changes. */
static void update_target(struct device *d)
{
   if (d->drew) update_visible(d, d->target.r, d->target.sub, NULL);
   d->drew = false;
}

/* The kernel driver scales the visible picture again when the GPU has drawn into it, but
 * nobody tells it about the CPU. So copy a pixel to itself. */
static void show_written(struct device *d, struct resource *r, unsigned sub)
{
   if (!(d->adapter->info.Features & IGFX_FEATURE_SCALED) || r->turned || r != d->front.r || sub != d->front.sub) return;
   unsigned level, layer;
   struct pipe_resource *res = storage(r, sub, &level, &layer);
   if (!res || tiled(d, res)) return;
   struct pipe_box box;
   u_box_2d_zslice(0, 0, layer, 1, 1, &box);
   d->pipe->resource_copy_region(d->pipe, res, level, 0, 0, layer, res, level, &box);
   flush(d);
}

/* All planes of a YUV surface or of one in system memory */
static struct umd_pixels map_yuv(struct resource *r, unsigned sub, bool write)
{
   struct umd_pixels p = {.height = r->info[sub].Height};
   if (r->kind == YUV) {
      p.data = umd_yuv_map(r->yuv[sub], write, &p.pitch);
   } else {
      p.data = (uint8_t *)r->info[sub].pSysMem;
      p.pitch = r->info[sub].SysMemPitch;
   }
   return p;
}

static HRESULT blt_yuv(struct device *d, const D3DDDIARG_BLT *arg)
{
   struct resource *src = arg->hSrcResource, *dst = arg->hDstResource;
   const RECT *s = &arg->SrcRect, *t = &arg->DstRect;
   const bool same = s->right - s->left == t->right - t->left && s->bottom - s->top == t->bottom - t->top;
   if (src->kind == YUV && video(dst)) {
      const struct umd_picture to = picture(dst, arg->DstSubResourceIndex), from = picture(src, arg->SrcSubResourceIndex);
      flush(d);
      return blender(d) ? umd_blender_convert(d->blender, &to, t, &from, s, arg->Flags.Linear) : E_OUTOFMEMORY;
   }
   if (src->format != dst->format || !same || video(src)) return E_NOTIMPL;
   if (src->kind == YUV && dst->kind == YUV) {
      umd_yuv_copy(d->pipe, dst->yuv[arg->DstSubResourceIndex], t->left, t->top, src->yuv[arg->SrcSubResourceIndex], s);
      return S_OK;
   }
   flush(d);
   const struct umd_pixels from = map_yuv(src, arg->SrcSubResourceIndex, false);
   const struct umd_pixels to = map_yuv(dst, arg->DstSubResourceIndex, true);
   if (from.data && to.data) umd_yuv_copy_memory((D3DDDIFORMAT)src->format, to, t->left, t->top, from, s);
   if (from.data && src->kind == YUV) umd_yuv_unmap(src->yuv[arg->SrcSubResourceIndex]);
   if (to.data && dst->kind == YUV) umd_yuv_unmap(dst->yuv[arg->DstSubResourceIndex]);
   return from.data && to.data ? S_OK : D3DERR_DRIVERINTERNALERROR;
}

static HRESULT APIENTRY blt(HANDLE h, const D3DDDIARG_BLT *arg)
{
   struct device *d = h;
   struct resource *src = arg->hSrcResource, *dst = arg->hDstResource;
   const RECT *s = &arg->SrcRect, *t = &arg->DstRect;
   const int sw = s->right - s->left, sh = s->bottom - s->top;
   const int dw = t->right - t->left, dh = t->bottom - t->top;
   TRACE("Blt %p.%u (%ld,%ld %dx%d) -> %p.%u (%ld,%ld %dx%d) flags %x", src, arg->SrcSubResourceIndex,
         s->left, s->top, sw, sh, dst, arg->DstSubResourceIndex, t->left, t->top, dw, dh,
         arg->Flags.Value);
   if (arg->SrcSubResourceIndex >= src->nr_info || arg->DstSubResourceIndex >= dst->nr_info)
      return E_INVALIDARG;
   if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return S_OK;
   /* The program never sees a turned surface, so that flag changes nothing. */
   const bool hard = arg->Flags.SrcColorKey || arg->Flags.DstColorKey || (arg->Flags.Rotate && !src->turn && !dst->turn);
   const bool mirrored = arg->Flags.MirrorLeftRight || arg->Flags.MirrorUpDown;
   HRESULT hr = S_OK;
   fetch_visible(d, src, arg->SrcSubResourceIndex, s);
   if (hard || dst->turned) fetch_visible(d, dst, arg->DstSubResourceIndex, t); /* Some of its pixels stay */
   if (src->kind == YUV || dst->kind == YUV) {
      hr = blt_yuv(d, arg);
   } else if (sw == dw && sh == dh && src->pf == dst->pf && !mirrored && !hard) {
      struct pipe_box box;
      u_box_2d(s->left, s->top, sw, sh, &box);
      hr = copy(d, dst, arg->DstSubResourceIndex, t->left, t->top, 0, src, arg->SrcSubResourceIndex, &box);
   } else if (hard || !video(src) || !video(dst)) {
      hr = slow_blt(d, arg);
   } else {
      struct pipe_blit_info b = {0};
      unsigned level, layer;
      b.src.resource = storage(src, arg->SrcSubResourceIndex, &level, &layer);
      b.src.level = level;
      u_box_3d(s->left, s->top, layer, sw, sh, 1, &b.src.box);
      if (arg->Flags.MirrorLeftRight) {
         b.src.box.x += sw;
         b.src.box.width = -sw;
      }
      if (arg->Flags.MirrorUpDown) {
         b.src.box.y += sh;
         b.src.box.height = -sh;
      }
      b.dst.resource = storage(dst, arg->DstSubResourceIndex, &level, &layer);
      b.dst.level = level;
      u_box_3d(t->left, t->top, layer, dw, dh, 1, &b.dst.box);

      b.src.format = b.src.resource->format;
      b.dst.format = b.dst.resource->format;
      b.mask = util_format_is_depth_or_stencil(b.dst.format) ? PIPE_MASK_ZS : PIPE_MASK_RGBA;
      b.filter = arg->Flags.Linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
      d->pipe->blit(d->pipe, &b);
   }
   /* Other programs may look at the result next. */
   if (dst->attached || arg->Flags.EndPresentToDwm) flush(d);
   update_visible(d, dst, arg->DstSubResourceIndex, t);
   return failed("Blt", hr);
}

/* Shrinks an edge of a rectangle to a smaller mip level. */
static int shrink(int v, unsigned level, bool up) { return (v + (up ? (1 << level) - 1 : 0)) >> level; }

static HRESULT copy_levels(struct device *d, struct resource *dst, struct resource *src, unsigned face,
                           int x, int y, int z, const struct pipe_box *top)
{
   /* The source may start with larger levels than the destination has. */
   unsigned skip = 0;
   while (skip + 1 < src->mips && (src->info[skip].Width > dst->info[0].Width ||
                                   src->info[skip].Height > dst->info[0].Height ||
                                   src->info[skip].Depth > dst->info[0].Depth)) skip++;
   const unsigned src_base = src->nr_info > face * src->mips ? face * src->mips : 0;
   const unsigned dst_base = dst->nr_info > face * dst->mips ? face * dst->mips : 0;
   const int bw = util_format_get_blockwidth(dst->pf), bh = util_format_get_blockheight(dst->pf);
   HRESULT hr = S_OK;
   for (unsigned l = 0; l < dst->mips && l + skip < src->mips && SUCCEEDED(hr); l++) {
      const D3DDDI_SURFACEINFO *s = &src->info[src_base + l + skip];
      const unsigned down = l + skip;
      struct pipe_box box;
      box.x = ROUND_DOWN_TO(shrink(top->x, down, false), bw);
      box.y = ROUND_DOWN_TO(shrink(top->y, down, false), bh);
      box.z = shrink(top->z, down, false);
      box.width = MIN2(align(MAX2(shrink(top->x + top->width, down, true), box.x + 1), bw), (int)s->Width) - box.x;
      box.height = MIN2(align(MAX2(shrink(top->y + top->height, down, true), box.y + 1), bh), (int)s->Height) - box.y;
      box.depth = MIN2(MAX2(shrink(top->z + top->depth, down, true), box.z + 1), (int)MAX2(s->Depth, 1)) - box.z;
      hr = copy(d, dst, dst_base + l, ROUND_DOWN_TO(shrink(x, down, false), bw),
                ROUND_DOWN_TO(shrink(y, down, false), bh), shrink(z, down, false),
                src, src_base + l + skip, &box);
   }
   return failed("Texture upload", hr);
}

static HRESULT APIENTRY tex_blt(HANDLE h, const D3DDDIARG_TEXBLT *arg)
{
   struct pipe_box box;
   const RECT *r = &arg->SrcRect;
   TRACE("TexBlt %p -> %p face %u", arg->hSrcResource, arg->hDstResource, arg->CubeMapFace);
   u_box_2d(r->left, r->top, r->right - r->left, r->bottom - r->top, &box);
   return copy_levels(h, arg->hDstResource, arg->hSrcResource, arg->CubeMapFace,
                      arg->DstPoint.x, arg->DstPoint.y, 0, &box);
}

static HRESULT APIENTRY vol_blt(HANDLE h, const D3DDDIARG_VOLUMEBLT *arg)
{
   struct pipe_box box;
   const D3DDDIBOX *b = &arg->SrcBox;
   TRACE("VolBlt %p -> %p", arg->hSrcResource, arg->hDstResource);
   u_box_3d(b->Left, b->Top, b->Front, b->Right - b->Left, b->Bottom - b->Top, b->Back - b->Front, &box);
   return copy_levels(h, arg->hDstResource, arg->hSrcResource, 0, arg->DstX, arg->DstY, arg->DstZ, &box);
}

static HRESULT APIENTRY buf_blt(HANDLE h, const D3DDDIARG_BUFFERBLT *arg)
{
   struct resource *dst = arg->hDstResource, *src = arg->hSrcResource;
   TRACE("BufBlt %p -> %p %u bytes", src, dst, arg->SrcRange.Size);
   if (!dst->data || !src->data) return E_INVALIDARG;
   memcpy(dst->data + arg->Offset, src->data + arg->SrcRange.Offset, arg->SrcRange.Size);
   AcquireSRWLockExclusive(&dst->gate);
   add_written(dst, dst->current, (struct range){arg->Offset, arg->Offset + arg->SrcRange.Size});
   dst->drawn_part = (struct range){0, 0};
   ReleaseSRWLockExclusive(&dst->gate);
   return S_OK;
}

static HRESULT APIENTRY color_fill(HANDLE h, const D3DDDIARG_COLORFILL *arg)
{
   struct device *d = h;
   struct resource *r = arg->hResource;
   const RECT *t = &arg->DstRect;
   const int w = t->right - t->left, ht = t->bottom - t->top;
   unsigned level, layer;
   TRACE("ColorFill %p.%u %08lx", r, arg->SubResourceIndex, arg->Color);
   if (arg->SubResourceIndex >= r->nr_info) return E_INVALIDARG;
   if (w <= 0 || ht <= 0) return S_OK;
   if (r->turned) fetch_visible(d, r, arg->SubResourceIndex, t);
   if (r->kind == YUV) {
      flush(d);
      const struct umd_pixels to = map_yuv(r, arg->SubResourceIndex, true);
      if (!to.data) return D3DERR_DRIVERINTERNALERROR;
      umd_yuv_fill_memory((D3DDDIFORMAT)r->format, to, t, arg->Color);
      umd_yuv_unmap(r->yuv[arg->SubResourceIndex]);
      return S_OK;
   }
   struct pipe_resource *res = storage(r, arg->SubResourceIndex, &level, &layer);
   union pipe_color_union color;
   d3dcolor_to_pipe_color_union(&color, arg->Color);
   if (res && (res->bind & PIPE_BIND_RENDER_TARGET)) {
      struct pipe_surface s = {.format = res->format, .level = level, .first_layer = layer, .last_layer = layer, .texture = res};
      d->pipe->clear_render_target(d->pipe, &s, &color, t->left, t->top, w, ht, false);
      if (r->attached || arg->Flags.PresentToDwm) flush(d);
      update_visible(d, r, arg->SubResourceIndex, t);
      return S_OK;
   }
   union util_color uc;
   util_pack_color(color.f, r->pf, &uc);
   if (!res) {
      const D3DDDI_SURFACEINFO *s = &r->info[arg->SubResourceIndex];
      util_fill_rect((uint8_t *)s->pSysMem, r->pf, s->SysMemPitch, t->left, t->top, w, ht, &uc);
      return S_OK;
   }
   struct pipe_box box;
   struct pipe_transfer *map;
   u_box_2d_zslice(t->left, t->top, layer, w, ht, &box);
   void *data = d->pipe->texture_map(d->pipe, res, level, PIPE_MAP_WRITE, &box, &map);
   if (!data) return D3DERR_DRIVERINTERNALERROR;
   util_fill_rect(data, r->pf, map->stride, 0, 0, w, ht, &uc);
   d->pipe->texture_unmap(d->pipe, map);
   return S_OK;
}

static HRESULT APIENTRY depth_fill(HANDLE h, const D3DDDIARG_DEPTHFILL *arg)
{
   struct device *d = h;
   struct resource *r = arg->hResource;
   const RECT *t = &arg->DstRect;
   TRACE("DepthFill %p", r);
   unsigned level, layer;
   struct pipe_resource *res = storage(r, arg->SubResourceIndex, &level, &layer);
   if (!res || !util_format_is_depth_or_stencil(res->format)) return E_INVALIDARG;
   struct pipe_surface s = {.format = res->format, .level = level, .first_layer = layer, .last_layer = layer, .texture = res};
   const bool d16 = r->format == D3DFMT_D16;
   const double depth = d16 ? (arg->Depth & 0xffff) / 65535.0 :
                        r->format == D3DFMT_D24S8 ? (arg->Depth >> 8) / 16777215.0 :
                                                    (arg->Depth & 0xffffff) / 16777215.0;
   d->pipe->clear_depth_stencil(d->pipe, &s, PIPE_CLEAR_DEPTH, depth, 0, t->left, t->top,
                                t->right - t->left, t->bottom - t->top, false);
   return S_OK;
}

static HRESULT APIENTRY generate_mips(HANDLE h, const D3DDDIARG_GENERATEMIPSUBLEVELS *arg)
{
   struct device *d = h;
   struct resource *r = arg->hResource;
   TRACE("GenerateMipSubLevels %p", r);
   for (unsigned i = 0; i < r->nr_nine; i++) {
      struct pipe_resource *res = NineResource9(r->nine[i])->resource;
      if (res->target != PIPE_BUFFER && res->last_level)
         nine_context_gen_mipmap(d->nine, r->nine[i], res, 0, res->last_level, 0,
                                 r->kind == CUBE ? 5 : 0,
                                 arg->Filter == D3DDDITEXF_POINT ? PIPE_TEX_FILTER_NEAREST :
                                                                   PIPE_TEX_FILTER_LINEAR);
   }
   return S_OK;
}

/* ---- State -------------------------------------------------------------- */

/* The range of A8R8G8B8 colors that a key in the format of the texture stands for.
 * The chip compares after it has widened the channels, and that fills the low bits. */
static bool key_range(D3DFORMAT f, DWORD key, DWORD range[2])
{
   static const struct { D3DFORMAT format; uint8_t bits[4], shift[4]; } all[] = { /* B, G, R, A */
      {D3DFMT_A8R8G8B8, {8, 8, 8, 8}, {0, 8, 16, 24}}, {D3DFMT_X8R8G8B8, {8, 8, 8}, {0, 8, 16}},
      {D3DFMT_A8B8G8R8, {8, 8, 8, 8}, {16, 8, 0, 24}}, {D3DFMT_X8B8G8R8, {8, 8, 8}, {16, 8, 0}},
      {D3DFMT_R5G6B5, {5, 6, 5}, {0, 5, 11}}, {D3DFMT_X1R5G5B5, {5, 5, 5}, {0, 5, 10}},
      {D3DFMT_A1R5G5B5, {5, 5, 5, 1}, {0, 5, 10, 15}}, {D3DFMT_A4R4G4B4, {4, 4, 4, 4}, {0, 4, 8, 12}},
      {D3DFMT_X4R4G4B4, {4, 4, 4}, {0, 4, 8}}, {D3DFMT_L8, {8, 8, 8}, {0, 0, 0}},
      {D3DFMT_A8L8, {8, 8, 8, 8}, {0, 0, 0, 8}}, {D3DFMT_A4L4, {4, 4, 4, 4}, {0, 0, 0, 4}},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(all); i++) {
      if (all[i].format != f) continue;
      range[0] = range[1] = 0;
      for (unsigned c = 0; c < 4; c++) {
         const unsigned bits = all[i].bits[c], open = 8 - bits;
         const DWORD low = (key >> all[i].shift[c] & ((1u << bits) - 1)) << open;
         range[0] |= low << 8 * c;
         range[1] |= (low | ((1u << open) - 1)) << 8 * c;
      }
      return true;
   }
   return false;
}

static void update_keys(struct device *d)
{
   const struct nine_state *s = &d->nine->state;
   const bool on = s->rs_advertised[D3DDDIRS_COLORKEYENABLE] != 0;
   const bool blend = s->rs_advertised[D3DDDIRS_COLORKEYBLENDENABLE] != 0;
   for (unsigned i = 0; i < 8; i++) {
      const struct NineBaseTexture9 *t = s->texture[i];
      DWORD range[2] = {0, 0};
      const bool use = on && t && t->keyed && key_range(t->format, t->color_key, range);
      if (use) TRACE("Color key %u: %08lx to %08lx", i, range[0], range[1]);
      nine_context_set_color_key(d->nine, i, !use ? PIPE_TEX_COLOR_KEY_NONE : blend ?
                                 PIPE_TEX_COLOR_KEY_BLEND : PIPE_TEX_COLOR_KEY_KILL,
                                 use ? range[0] : 0, use ? range[1] : 0);
   }
   d->keys = on;
   d->keys_changed = false;
}

static HRESULT APIENTRY set_render_state(HANDLE h, const D3DDDIARG_RENDERSTATE *arg)
{
   struct device *d = h;
   TRACE("RenderState %d = %08x", arg->State, arg->Value);
   if (arg->State == D3DDDIRS_COLORKEYENABLE || arg->State == D3DDDIRS_COLORKEYBLENDENABLE)
      d->keys_changed = true;
   NineDevice9_SetRenderState(d->nine, (D3DRENDERSTATETYPE)arg->State, arg->Value);
   return S_OK;
}

/* The samplers for vertex textures do not follow those for pixels. They have separate numbers. */
static bool sampler_exists(const struct device *d, UINT stage)
{
   return stage < TEXTURES || (modern(d->adapter) && stage >= D3DVERTEXTEXTURESAMPLER0 && stage <= D3DVERTEXTEXTURESAMPLER3);
}

static HRESULT APIENTRY set_stage_state(HANDLE h, const D3DDDIARG_TEXTURESTAGESTATE *arg)
{
   struct device *d = h;
   static const uint8_t sampler[32] = {
      [D3DDDITSS_ADDRESSU] = D3DSAMP_ADDRESSU, [D3DDDITSS_ADDRESSV] = D3DSAMP_ADDRESSV,
      [D3DDDITSS_ADDRESSW] = D3DSAMP_ADDRESSW, [D3DDDITSS_BORDERCOLOR] = D3DSAMP_BORDERCOLOR,
      [D3DDDITSS_MAGFILTER] = D3DSAMP_MAGFILTER, [D3DDDITSS_MINFILTER] = D3DSAMP_MINFILTER,
      [D3DDDITSS_MIPFILTER] = D3DSAMP_MIPFILTER, [D3DDDITSS_MIPMAPLODBIAS] = D3DSAMP_MIPMAPLODBIAS,
      [D3DDDITSS_MAXMIPLEVEL] = D3DSAMP_MAXMIPLEVEL, [D3DDDITSS_MAXANISOTROPY] = D3DSAMP_MAXANISOTROPY,
      [D3DDDITSS_SRGBTEXTURE] = D3DSAMP_SRGBTEXTURE, [D3DDDITSS_ELEMENTINDEX] = D3DSAMP_ELEMENTINDEX,
      [D3DDDITSS_DMAPOFFSET] = D3DSAMP_DMAPOFFSET,
   };
   TRACE("StageState %u.%d = %08x", arg->Stage, arg->State, arg->Value);
   if (!sampler_exists(d, arg->Stage) || arg->State <= 0 || arg->State > D3DDDITSS_TEXTURECOLORKEYVAL) return S_OK;
   if (arg->State == D3DDDITSS_DISABLETEXTURECOLORKEY || arg->State == D3DDDITSS_TEXTURECOLORKEYVAL) {
      if (arg->Stage >= TEXTURES) return S_OK;
      /* These belong to the texture that is bound. */
      struct NineBaseTexture9 *t = d->nine->state.texture[arg->Stage];
      if (t) {
         t->keyed = arg->State == D3DDDITSS_TEXTURECOLORKEYVAL;
         if (t->keyed) t->color_key = arg->Value;
         d->keys_changed = true;
      }
   } else if (arg->State < 32 && sampler[arg->State])
      NineDevice9_SetSamplerState(d->nine, arg->Stage, sampler[arg->State], arg->Value);
   else if (arg->Stage < 8)
      NineDevice9_SetTextureStageState(d->nine, arg->Stage, (D3DTEXTURESTAGESTATETYPE)arg->State,
                                       arg->Value);
   return S_OK;
}

static HRESULT APIENTRY set_texture(HANDLE h, UINT stage, HANDLE texture)
{
   struct device *d = h;
   struct resource *r = texture;
   TRACE("SetTexture %u = %p", stage, r);
   if (!sampler_exists(d, stage)) return S_OK;
   if (r && r->kind != TEXTURE && r->kind != CUBE && r->kind != VOLUME) {
      umd_log("SetTexture: kind %d", r->kind);
      r = NULL;
   }
   d->keys_changed |= d->keys;
   return NineDevice9_SetTexture(d->nine, stage, r ? (IDirect3DBaseTexture9 *)r->nine[0] : NULL);
}

static HRESULT APIENTRY set_render_target(HANDLE h, const D3DDDIARG_SETRENDERTARGET *arg)
{
   struct device *d = h;
   struct resource *r = arg->hRenderTarget;
   TRACE("SetRenderTarget %u = %p.%u", arg->RenderTargetIndex, r, arg->SubResourceIndex);
   if (arg->RenderTargetIndex >= d->adapter->caps.NumSimultaneousRTs) return S_OK;
   if (arg->RenderTargetIndex)
      return failed("SetRenderTarget", NineDevice9_SetRenderTarget(d->nine, arg->RenderTargetIndex,
                                                                   r ? surface(r, arg->SubResourceIndex) : NULL));
   update_target(d);
   fetch_visible(d, r, arg->SubResourceIndex, NULL); /* All of it goes back to the screen after the drawing. */
   d->target = (struct picture_of){r, arg->SubResourceIndex};
   set_target(d, r ? surface(r, arg->SubResourceIndex) : NULL);
   return S_OK;
}

static HRESULT APIENTRY set_depth_stencil(HANDLE h, const D3DDDIARG_SETDEPTHSTENCIL *arg)
{
   struct device *d = h;
   struct resource *r = arg->hZBuffer;
   TRACE("SetDepthStencil %p", r);
   return NineDevice9_SetDepthStencilSurface(d->nine, r && (r->kind == DEPTH || r->flags.ZBuffer) ? surface(r, 0) : NULL);
}

/* Windows sets one half of it at a time, also while it records a state block. */
static D3DVIEWPORT9 last_viewport(const struct device *d)
{
   const struct nine_state *u = d->nine->update;
   return d->recording && (u->changed.group & NINE_STATE_VIEWPORT) ? u->viewport : d->nine->state.viewport;
}

static HRESULT APIENTRY set_viewport(HANDLE h, const D3DDDIARG_VIEWPORTINFO *arg)
{
   struct device *d = h;
   D3DVIEWPORT9 v = last_viewport(d);
   TRACE("Viewport %u,%u %ux%u", arg->X, arg->Y, arg->Width, arg->Height);
   v.X = arg->X;
   v.Y = arg->Y;
   v.Width = arg->Width;
   v.Height = arg->Height;
   return NineDevice9_SetViewport(d->nine, &v);
}

static HRESULT APIENTRY set_z_range(HANDLE h, const D3DDDIARG_ZRANGE *arg)
{
   struct device *d = h;
   D3DVIEWPORT9 v = last_viewport(d);
   TRACE("ZRange %f %f", arg->MinZ, arg->MaxZ);
   v.MinZ = arg->MinZ;
   v.MaxZ = arg->MaxZ;
   return NineDevice9_SetViewport(d->nine, &v);
}

static HRESULT APIENTRY set_scissor(HANDLE h, const RECT *r)
{
   TRACE("Scissor %ld,%ld - %ld,%ld", r->left, r->top, r->right, r->bottom);
   return NineDevice9_SetScissorRect(((struct device *)h)->nine, r);
}

static HRESULT APIENTRY clear(HANDLE h, const D3DDDIARG_CLEAR *arg, UINT count, const RECT *rects)
{
   struct device *d = h;
   TRACE("Clear flags %x color %08x z %f, %u rects", arg->Flags, arg->FillColor, arg->FillDepth, count);
   if (!count && !(arg->Flags & D3DCLEAR_COMPUTERECTS)) return S_OK;
   d->drew = true;
   return failed("Clear", NineDevice9_Clear(d->nine, count, count ? (const D3DRECT *)rects : NULL,
                                            arg->Flags & 7, arg->FillColor, arg->FillDepth,
                                            arg->FillStencil));
}

static HRESULT APIENTRY set_transform(HANDLE h, const D3DDDIARG_SETTRANSFORM *arg)
{
   TRACE("Transform %d", arg->TransformType);
   return NineDevice9_SetTransform(((struct device *)h)->nine, arg->TransformType, &arg->Matrix);
}

static HRESULT APIENTRY multiply_transform(HANDLE h, const D3DDDIARG_MULTIPLYTRANSFORM *arg)
{
   return NineDevice9_MultiplyTransform(((struct device *)h)->nine, arg->TransformType, &arg->Matrix);
}

static HRESULT APIENTRY set_material(HANDLE h, const D3DDDIARG_SETMATERIAL *arg)
{
   return NineDevice9_SetMaterial(((struct device *)h)->nine, (const D3DMATERIAL9 *)arg);
}

static HRESULT APIENTRY set_light(HANDLE h, const D3DDDIARG_SETLIGHT *arg, const D3DDDI_LIGHT *light)
{
   struct device *d = h;
   if (arg->DataType == D3DDDI_SETLIGHT_DATA)
      return light ? NineDevice9_SetLight(d->nine, arg->Index, (const D3DLIGHT9 *)light) : E_INVALIDARG;
   return NineDevice9_LightEnable(d->nine, arg->Index, arg->DataType == D3DDDI_SETLIGHT_ENABLE);
}

static HRESULT APIENTRY create_light(HANDLE h, const D3DDDIARG_CREATELIGHT *arg) { return S_OK; }

static HRESULT APIENTRY destroy_light(HANDLE h, const D3DDDIARG_DESTROYLIGHT *arg)
{
   struct device *d = h;
   if (arg->Index < d->nine->state.ff.num_lights) NineDevice9_LightEnable(d->nine, arg->Index, FALSE);
   return S_OK;
}

static HRESULT APIENTRY set_clip_plane(HANDLE h, const D3DDDIARG_SETCLIPPLANE *arg)
{
   return NineDevice9_SetClipPlane(((struct device *)h)->nine, arg->Index, arg->Plane);
}

static HRESULT APIENTRY state_set(HANDLE h, D3DDDIARG_STATESET *arg)
{
   struct device *d = h;
   struct state_set *s = arg->hStateSet;
   HRESULT hr = S_OK;
   TRACE("StateSet operation %u %p", arg->Operation, s);
   switch (arg->Operation) {
   case D3DHAL_STATESETBEGIN:
   case D3DHAL_STATESETCREATE:
      s = calloc(1, sizeof(*s));
      if (!s) return E_OUTOFMEMORY;
      if (arg->Operation == D3DHAL_STATESETBEGIN) {
         hr = NineDevice9_BeginStateBlock(d->nine);
         if (SUCCEEDED(hr)) d->recording = s;
      } else {
         hr = NineDevice9_CreateStateBlock(d->nine, arg->StateBlockType,
                                           (IDirect3DStateBlock9 **)&s->block);
      }
      if (FAILED(hr)) free(s);
      else arg->hStateSet = s;
      break;
   case D3DHAL_STATESETEND:
      if (!d->recording) return E_INVALIDARG;
      hr = NineDevice9_EndStateBlock(d->nine, (IDirect3DStateBlock9 **)&d->recording->block);
      d->recording = NULL;
      break;
   case D3DHAL_STATESETDELETE:
      if (s && s->block) NineUnknown_Release(NineUnknown(s->block));
      free(s);
      break;
   case D3DHAL_STATESETEXECUTE:
      if (s && s->block) {
         /* Streams of the block replace memory that the program has passed in. */
         const struct nine_state *b = &s->block->state;
         d->keys_changed = true;
         hr = NineStateBlock9_Apply(s->block);
         for (unsigned i = 0; i < ARRAY_SIZE(d->um); i++)
            if (b->changed.vtxbuf & (1u << i)) d->um[i].data = NULL;
         if (b->changed.group & NINE_STATE_IDXBUF) d->um_index = NULL;
      }
      break;
   case D3DHAL_STATESETCAPTURE:
      if (s && s->block) hr = NineStateBlock9_Capture(s->block);
      break;
   default:
      hr = E_INVALIDARG;
   }
   return failed("StateSet", hr);
}

/* ---- Shaders ------------------------------------------------------------ */

/* Notes a new object, so that destroy_device can release it if the runtime does not. */
static HANDLE keep_object(struct device *d, void *object)
{
   _mesa_set_add(d->shaders, object);
   return object;
}

static HRESULT APIENTRY create_decl(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERDECL *arg,
                                    const D3DDDIVERTEXELEMENT *elements)
{
   struct device *d = h;
   D3DVERTEXELEMENT9 list[MAXD3DDECLLENGTH + 1];
   const D3DVERTEXELEMENT9 end = D3DDECL_END();
   struct NineVertexDeclaration9 *decl;
   TRACE("CreateVertexShaderDecl %u elements", arg->NumVertexElements);
   if (arg->NumVertexElements > MAXD3DDECLLENGTH) return E_INVALIDARG;
   memcpy(list, elements, arg->NumVertexElements * sizeof(*list));
   list[arg->NumVertexElements] = end;
   const HRESULT hr = NineVertexDeclaration9_new(d->nine, list, &decl);
   if (SUCCEEDED(hr)) arg->ShaderHandle = keep_object(d, decl);
   return failed("CreateVertexShaderDecl", hr);
}

static HRESULT APIENTRY set_decl(HANDLE h, HANDLE decl)
{
   TRACE("SetVertexShaderDecl %p", decl);
   if (decl) NineDevice9_SetVertexDeclaration(((struct device *)h)->nine, decl);
   return S_OK;
}

static HRESULT APIENTRY delete_object(HANDLE h, HANDLE object)
{
   TRACE("Delete %p", object);
   if (!object) return S_OK;
   _mesa_set_remove_key(((struct device *)h)->shaders, object);
   NineUnknown_Release(object);
   return S_OK;
}

/* Called before the translation of a shader, so that the log also contains those that fail. */
static void trace_code(const char *what, const UINT *code, UINT bytes)
{
   char line[16 * 9 + 1];
   if (!umd_trace && !umd_shaders) return;
   for (UINT i = 0; i < bytes / 4; i += 16) {
      for (UINT k = 0; k < 16 && i + k < bytes / 4; k++) sprintf(line + k * 9, " %08x", code[i + k]);
      umd_log("%s:%s", what, line);
   }
}

static HRESULT APIENTRY create_vs(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERFUNC *arg, const UINT *code)
{
   struct NineVertexShader9 *vs = NULL;
   TRACE("CreateVertexShaderFunc %u bytes", arg->Size);
   trace_code("vs", code, arg->Size);
   const HRESULT hr = NineVertexShader9_new(((struct device *)h)->nine, &vs, (const DWORD *)code, NULL);
   if (SUCCEEDED(hr)) arg->ShaderHandle = keep_object(h, vs);
   TRACE(" = %p", vs);
   return failed("CreateVertexShaderFunc", hr);
}


static HRESULT APIENTRY set_vs(HANDLE h, HANDLE vs)
{
   TRACE("SetVertexShaderFunc %p", vs);
   return NineDevice9_SetVertexShader(((struct device *)h)->nine, vs);
}

static HRESULT APIENTRY create_ps(HANDLE h, D3DDDIARG_CREATEPIXELSHADER *arg, const UINT *code)
{
   struct NinePixelShader9 *ps = NULL;
   TRACE("CreatePixelShader %u bytes", arg->CodeSize);
   trace_code("ps", code, arg->CodeSize);
   const HRESULT hr = NinePixelShader9_new(((struct device *)h)->nine, &ps, (const DWORD *)code, NULL);
   if (SUCCEEDED(hr)) arg->ShaderHandle = keep_object(h, ps);
   TRACE(" = %p", ps);
   return failed("CreatePixelShader", hr);
}

static HRESULT APIENTRY set_ps(HANDLE h, HANDLE ps)
{
   TRACE("SetPixelShader %p", ps);
   return NineDevice9_SetPixelShader(((struct device *)h)->nine, ps);
}

static HRESULT APIENTRY set_vs_f(HANDLE h, const D3DDDIARG_SETVERTEXSHADERCONST *arg, const void *v)
{
   if (umd_trace)
      for (UINT i = 0; i < arg->Count; i++)
         TRACE("vs c%u = %g %g %g %g", arg->Register + i, ((const float *)v)[4 * i],
               ((const float *)v)[4 * i + 1], ((const float *)v)[4 * i + 2], ((const float *)v)[4 * i + 3]);
   return NineDevice9_SetVertexShaderConstantF(((struct device *)h)->nine, arg->Register, v, arg->Count);
}
static HRESULT APIENTRY set_vs_i(HANDLE h, const D3DDDIARG_SETVERTEXSHADERCONSTI *arg, const INT *v)
{
   return NineDevice9_SetVertexShaderConstantI(((struct device *)h)->nine, arg->Register, v, arg->Count);
}
static HRESULT APIENTRY set_vs_b(HANDLE h, const D3DDDIARG_SETVERTEXSHADERCONSTB *arg, const BOOL *v)
{
   return NineDevice9_SetVertexShaderConstantB(((struct device *)h)->nine, arg->Register, v, arg->Count);
}
static HRESULT APIENTRY set_ps_f(HANDLE h, const D3DDDIARG_SETPIXELSHADERCONST *arg, const FLOAT *v)
{
   if (umd_trace)
      for (UINT i = 0; i < arg->Count; i++)
         TRACE("ps c%u = %g %g %g %g", arg->Register + i, ((const float *)v)[4 * i],
               ((const float *)v)[4 * i + 1], ((const float *)v)[4 * i + 2], ((const float *)v)[4 * i + 3]);
   return NineDevice9_SetPixelShaderConstantF(((struct device *)h)->nine, arg->Register, v, arg->Count);
}
static HRESULT APIENTRY set_ps_i(HANDLE h, const D3DDDIARG_SETPIXELSHADERCONSTI *arg, const INT *v)
{
   return NineDevice9_SetPixelShaderConstantI(((struct device *)h)->nine, arg->Register, v, arg->Count);
}
static HRESULT APIENTRY set_ps_b(HANDLE h, const D3DDDIARG_SETPIXELSHADERCONSTB *arg, const BOOL *v)
{
   return NineDevice9_SetPixelShaderConstantB(((struct device *)h)->nine, arg->Register, v, arg->Count);
}

/* ---- Drawing ------------------------------------------------------------ */

static HRESULT APIENTRY set_stream(HANDLE h, const D3DDDIARG_SETSTREAMSOURCE *arg)
{
   struct device *d = h;
   struct resource *r = arg->hVertexBuffer;
   TRACE("SetStreamSource %u = %p + %u stride %u", arg->Stream, r, arg->Offset, arg->Stride);
   if (arg->Stream >= STREAMS) return E_INVALIDARG;
   if (r && r->kind == VERTICES && !r->nine[0]) {
      d->um[arg->Stream].data = r->data + arg->Offset;
      d->um[arg->Stream].owner = r;
      d->um[arg->Stream].stride = arg->Stride;
      return S_OK;
   }
   if (!d->recording) d->um[arg->Stream].data = NULL;
   return NineDevice9_SetStreamSource(d->nine, arg->Stream,
                                      r && r->kind == VERTICES ? (IDirect3DVertexBuffer9 *)r->nine[0] : NULL,
                                      arg->Offset, arg->Stride);
}

static HRESULT APIENTRY set_stream_um(HANDLE h, const D3DDDIARG_SETSTREAMSOURCEUM *arg, const void *data)
{
   struct device *d = h;
   TRACE("SetStreamSourceUm %u = %p stride %u", arg->Stream, data, arg->Stride);
   if (arg->Stream >= STREAMS) return E_INVALIDARG;
   d->um[arg->Stream].data = data;
   d->um[arg->Stream].owner = NULL;
   d->um[arg->Stream].stride = arg->Stride;
   return S_OK;
}

static HRESULT APIENTRY set_stream_freq(HANDLE h, const D3DDDIARG_SETSTREAMSOURCEFREQ *arg)
{
   return NineDevice9_SetStreamSourceFreq(((struct device *)h)->nine, arg->Stream, arg->Divider);
}

static HRESULT APIENTRY set_indices_um(HANDLE h, UINT size, const void *data);

static HRESULT APIENTRY set_indices(HANDLE h, const D3DDDIARG_SETINDICES *arg)
{
   struct device *d = h;
   struct resource *r = arg->hIndexBuffer;
   TRACE("SetIndices %p stride %u", r, arg->Stride);
   if (!d->recording) d->um_index = NULL;
   if (!r || r->kind != INDICES) return NineDevice9_SetIndices(d->nine, NULL);
   if (!r->nine[0]) return set_indices_um(h, arg->Stride, r->data);
   struct NineIndexBuffer9 *b = (struct NineIndexBuffer9 *)r->nine[0];
   if (b->index_size != arg->Stride) {
      b->index_size = arg->Stride;
      NineDevice9_SetIndices(d->nine, NULL); /* Nine copies the size when it changes */
   }
   return NineDevice9_SetIndices(d->nine, (IDirect3DIndexBuffer9 *)b);
}

static HRESULT APIENTRY set_indices_um(HANDLE h, UINT size, const void *data)
{
   struct device *d = h;
   TRACE("SetIndicesUm %p size %u", data, size);
   d->um_index = data;
   d->um_index_size = size;
   return S_OK;
}

static unsigned corners(D3DPRIMITIVETYPE type, unsigned count)
{
   switch (type) {
   case D3DPT_POINTLIST: return count;
   case D3DPT_LINELIST: return 2 * count;
   case D3DPT_LINESTRIP: return count + 1;
   case D3DPT_TRIANGLELIST: return 3 * count;
   default: return count + 2;
   }
}

/* Copies a part of the application's memory to the GPU. The buffer that Nine sees gets it at a place
 * from which the parts before could be counted back, although they are not there. */
static struct NineUnknown *upload(struct device *d, struct NineUnknown **b, bool indices, const void *data,
                                  unsigned begin, unsigned bytes, unsigned *offset, HRESULT *hr)
{
   if (!*b && !(*b = new_buffer(d, indices, 2, 4, NULL, hr))) return NULL;
   begin &= ~3u;
   struct NineBuffer9 *n = (struct NineBuffer9 *)*b;
   u_upload_data_ref(d->pipe->stream_uploader, begin, MAX2(bytes, begin + 1) - begin, 4,
                     (const uint8_t *)data + begin, offset, &n->base.resource);
   *hr = n->base.resource ? S_OK : E_OUTOFMEMORY;
   if (FAILED(*hr)) return NULL;
   *offset -= begin;
   n->size = n->base.resource->width0;
   return *b;
}

/* Gives Nine the application's memory for the length of one draw. */
static HRESULT attach_streams(struct device *d, unsigned first_vertex, unsigned last_vertex)
{
   const UINT *freq = d->nine->state.stream_freq;
   HRESULT hr = S_OK;
   for (unsigned i = 0; i < STREAMS; i++) {
      if (!d->um[i].data) continue;
      unsigned first = first_vertex, vertices = last_vertex;
      /* Streams with data for instances advance once per a number of instances, not per vertex. */
      if (freq[i] & D3DSTREAMSOURCE_INSTANCEDATA) {
         first = 0;
         vertices = DIV_ROUND_UP(MAX2(freq[0] & 0x7fffff, 1), MAX2(freq[i] & 0x7fffff, 1));
      }
      if (gen4(d)) {
         const unsigned stride = d->um[i].stride;
         unsigned offset;
         struct NineUnknown *b = upload(d, &d->um_buffer[i], false, d->um[i].data, first * stride,
                                        MAX2(vertices * stride, stride ? 0 : 64), &offset, &hr);
         if (b) hr = NineDevice9_SetStreamSource(d->nine, i, (IDirect3DVertexBuffer9 *)b, offset, stride);
         if (FAILED(hr)) return hr;
         continue;
      }
      struct NineUnknown *b = new_buffer(d, false, 0, MAX2(vertices * d->um[i].stride, 1), d->um[i].data, &hr);
      if (!b) return hr;
      hr = NineDevice9_SetStreamSource(d->nine, i, (IDirect3DVertexBuffer9 *)b, 0, d->um[i].stride);
      NineUnknown_Release(b);
      if (FAILED(hr)) return hr;
   }
   return hr;
}

static HRESULT attach_indices(struct device *d, const void *data, unsigned size, unsigned *start, unsigned count)
{
   HRESULT hr;
   if (gen4(d)) {
      unsigned offset;
      struct NineIndexBuffer9 *i = (struct NineIndexBuffer9 *)
         upload(d, &d->um_indices, true, data, *start * size, (*start + count) * size, &offset, &hr);
      if (!i) return hr;
      i->index_size = size;
      *start += offset / size;
      return NineDevice9_SetIndices(d->nine, (IDirect3DIndexBuffer9 *)i);
   }
   count += *start;
   struct NineUnknown *b = new_buffer(d, true, size, count * size, data, &hr);
   if (!b) return hr;
   hr = NineDevice9_SetIndices(d->nine, (IDirect3DIndexBuffer9 *)b);
   NineUnknown_Release(b);
   return hr;
}

static void detach(struct device *d, bool indices)
{
   for (unsigned i = 0; i < STREAMS; i++)
      if (d->um[i].data) NineDevice9_SetStreamSource(d->nine, i, NULL, 0, 0);
   if (indices) NineDevice9_SetIndices(d->nine, NULL);
}

static void note_drawing(struct device *d)
{
   d->drew = true;
   if (d->target.r) d->target.r->drawn = true;
}

static HRESULT APIENTRY draw_primitive(HANDLE h, const D3DDDIARG_DRAWPRIMITIVE *arg, const UINT *flags)
{
   struct device *d = h;
   TRACE("DrawPrimitive type %d start %u count %u", arg->PrimitiveType, arg->VStart, arg->PrimitiveCount);
   const int64_t begin = umd_begin();
   note_drawing(d);
   if (d->keys_changed) update_keys(d);
   show_buffers(d, arg->VStart, corners(arg->PrimitiveType, arg->PrimitiveCount), 0, 0, true);
   HRESULT hr = attach_streams(d, arg->VStart, arg->VStart + corners(arg->PrimitiveType, arg->PrimitiveCount));
   if (SUCCEEDED(hr))
      hr = NineDevice9_DrawPrimitive(d->nine, arg->PrimitiveType, arg->VStart, arg->PrimitiveCount);
   detach(d, false);
   umd_end(UMD_DRAW, begin);
   return failed("DrawPrimitive", hr);
}

/* Limits the vertices of a draw to those that its indices use. For Direct3D 7 and older, the runtime
 * reports the vertices of all draws that it has collected, counted from the first vertex of this one.
 * Copying as many would read past the end of the application's memory. */
static void used_vertices(const void *indices, unsigned size, unsigned count, unsigned *first, unsigned *vertices)
{
   unsigned low = ~0u, high = 0;
   if (size == 2) {
      for (unsigned i = 0; i < count; i++) {
         const unsigned index = ((const uint16_t *)indices)[i];
         low = MIN2(low, index);
         high = MAX2(high, index);
      }
   } else {
      for (unsigned i = 0; i < count; i++) {
         const unsigned index = ((const uint32_t *)indices)[i];
         low = MIN2(low, index);
         high = MAX2(high, index);
      }
   }
   /* An index outside of the reported range is an error of the application. */
   low = MAX2(low, *first);
   high = MIN2(high, *first + *vertices - 1);
   if (!count || !*vertices || low > high) return;
   *first = low;
   *vertices = high - low + 1;
}

static HRESULT draw_indexed(struct device *d, const D3DDDIARG_DRAWINDEXEDPRIMITIVE *arg,
                            const void *indices, unsigned size, bool exact)
{
   const int64_t begin = umd_begin();
   note_drawing(d);
   if (d->keys_changed) update_keys(d);
   unsigned start = arg->StartIndex;
   const unsigned count = corners(arg->PrimitiveType, arg->PrimitiveCount);
   unsigned first = arg->MinIndex, vertices = arg->NumVertices;
   if (indices && (gen4(d) || d->um[0].data))
      used_vertices((const uint8_t *)indices + start * size, size, count, &first, &vertices);
   show_buffers(d, (int64_t)arg->BaseVertexIndex + first, vertices, start, indices ? 0 : count, exact);
   first += arg->BaseVertexIndex;
   HRESULT hr = attach_streams(d, first, first + vertices);
   if (SUCCEEDED(hr) && indices)
      hr = attach_indices(d, indices, size, &start, count);
   if (SUCCEEDED(hr))
      hr = NineDevice9_DrawIndexedPrimitive(d->nine, arg->PrimitiveType, arg->BaseVertexIndex,
                                            arg->MinIndex, arg->NumVertices, start,
                                            arg->PrimitiveCount);
   detach(d, indices != NULL);
   umd_end(UMD_DRAW, begin);
   return failed("DrawIndexedPrimitive", hr);
}

static HRESULT APIENTRY draw_indexed_primitive(HANDLE h, const D3DDDIARG_DRAWINDEXEDPRIMITIVE *arg)
{
   struct device *d = h;
   TRACE("DrawIndexedPrimitive type %d base %d min %u vertices %u start %u count %u", arg->PrimitiveType,
         arg->BaseVertexIndex, arg->MinIndex, arg->NumVertices, arg->StartIndex, arg->PrimitiveCount);
   return draw_indexed(d, arg, d->um_index, d->um_index_size, false);
}

/* These two give byte offsets into stream 0. The runtime also uses them for vertices
 * that it collects in a buffer of its own, one draw behind the other whatever their
 * size. So the offset need not be a multiple of the stride. The rest goes into the
 * offset of the stream for the length of the draw. */
struct shifted {
   int base;           /* In vertices */
   const void *um;
   struct NineVertexBuffer9 *buffer;
   unsigned offset, stride;
   bool moved;
};

static HRESULT shift_stream(struct device *d, int bytes, struct shifted *s)
{
   const struct nine_state *n = &d->nine->state;
   *s = (struct shifted){.um = d->um[0].data};
   s->stride = s->um ? d->um[0].stride : n->vtxstride[0];
   if (!s->stride) {
      if (!bytes) return S_OK;
      umd_log("Offset %d into a stream without a stride", bytes);
      return E_INVALIDARG;
   }
   int rest = bytes % (int)s->stride;
   if (rest < 0) rest += s->stride;
   s->base = (bytes - rest) / (int)s->stride;
   if (!rest) return S_OK;
   s->moved = true;
   if (s->um) {
      d->um[0].data = (const uint8_t *)s->um + rest;
      return S_OK;
   }
   s->buffer = n->stream[0];
   s->offset = n->vtxbuf[0].buffer_offset;
   return NineDevice9_SetStreamSource(d->nine, 0, (IDirect3DVertexBuffer9 *)s->buffer, s->offset + rest, s->stride);
}

static void shift_back(struct device *d, const struct shifted *s)
{
   if (!s->moved) return;
   if (s->um) d->um[0].data = s->um;
   else NineDevice9_SetStreamSource(d->nine, 0, (IDirect3DVertexBuffer9 *)s->buffer, s->offset, s->stride);
}

static HRESULT APIENTRY draw_primitive2(HANDLE h, const D3DDDIARG_DRAWPRIMITIVE2 *arg)
{
   struct shifted s;
   TRACE("DrawPrimitive2 type %d at byte %u count %u", arg->PrimitiveType, arg->FirstVertexOffset, arg->PrimitiveCount);
   HRESULT hr = shift_stream(h, arg->FirstVertexOffset, &s);
   if (FAILED(failed("DrawPrimitive2", hr))) return hr;
   const D3DDDIARG_DRAWPRIMITIVE a = {arg->PrimitiveType, s.base, arg->PrimitiveCount};
   hr = draw_primitive(h, &a, NULL);
   shift_back(h, &s);
   return hr;
}

static HRESULT APIENTRY draw_indexed_primitive2(HANDLE h, const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *arg,
                                                UINT size, const void *indices, const UINT *flags)
{
   struct shifted s;
   TRACE("DrawIndexedPrimitive2 type %d at byte %d min %u vertices %u start %u count %u", arg->PrimitiveType,
         arg->BaseVertexOffset, arg->MinIndex, arg->NumVertices, arg->StartIndexOffset, arg->PrimitiveCount);
   if (size != 2 && size != 4) return E_INVALIDARG;
   HRESULT hr = shift_stream(h, arg->BaseVertexOffset, &s);
   if (FAILED(failed("DrawIndexedPrimitive2", hr))) return hr;
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE a = {
      arg->PrimitiveType, s.base, arg->MinIndex, arg->NumVertices,
      arg->StartIndexOffset / size, arg->PrimitiveCount,
   };
   hr = draw_indexed(h, &a, indices, size, true);
   shift_back(h, &s);
   return hr;
}

/* ---- Submission --------------------------------------------------------- */

static HRESULT APIENTRY flush_device(HANDLE h)
{
   struct device *d = h;
   TRACE("Flush");
   flush(d);
   update_target(d);
   return S_OK;
}

/* The one that Windows knows and may show */
static D3DKMT_HANDLE allocation(struct device *d, const struct resource *r, unsigned sub)
{
   unsigned level, layer;
   struct pipe_resource *res = r ? storage(r, sub, &level, &layer) : NULL;
   if (res && sub < r->nr_nine && r->shown[sub]) res = NineResource9(r->shown[sub])->resource;
   if (res && r->turned) res = NineResource9(r->turned[sub])->resource;
   struct fri915_surface s;
   return res && fri915_screen_surface(d->screen, res, &s) ? (D3DKMT_HANDLE)s.handle : 0;
}

static HRESULT APIENTRY present(HANDLE h, const D3DDDIARG_PRESENT *arg)
{
   struct device *d = h;
   struct resource *src = arg->hSrcResource;
   const unsigned sub = arg->SrcSubResourceIndex;
   TRACE("Present %p.%u -> %p.%u flags %x interval %d", src, arg->SrcSubResourceIndex,
         arg->hDstResource, arg->DstSubResourceIndex, arg->Flags.Value, arg->FlipInterval);
   /* The kernel needs to know the real format, and a texture of ours is described as 32 bits. */
   if (src && src->turned && sub < src->nr_nine) turn_picture(d, src, sub, false);
   if (arg->Flags.Flip) d->front = (struct picture_of){src, sub};
   if (src == d->target.r && sub == d->target.sub) d->drew = false;
   const bool vague = src && !src->turned && src->kind == TEXTURE && !src->attached && util_format_get_blocksize(src->pf) != 4;
   const bool whole = src && src->mips == 1 && sub < src->nr_nine; /* One texture for each picture */
   if (whole && !src->turned && !src->shown[sub] && d->rt && video(src) &&
       (vague || tiled(d, NineResource9(src->nine[sub])->resource)) && !tile_picture(d, src, sub))
      failed("Linear copy", create_linear(d, src, sub, NULL, &src->shown[sub]));
   if (whole && src->shown[sub]) {
      flush(d); /* The kernel driver may have to hold the copy back, but not the frame */
      const int64_t begin = umd_begin();
      copy_twin(d, src, sub, NULL, false);
      /* The kernel driver may leave this copy out, but then the surface of Windows has an old picture.
       * That must not happen to the one that GDI draws into, and only DirectDraw programs mix both. */
      if (d->rt && src->attached && arg->Flags.Flip && (d->flips || !src->opened)) {
         struct fri915_surface from;
         if (fri915_screen_surface(d->screen, NineResource9(src->nine[sub])->resource, &from))
            umd_runtime_picture(d->rt, from.handle, from.stride, from.x_tiles, allocation(d, src, sub));
      }
      umd_end(UMD_COPY, begin);
   }
   d->pipe->flush(d->pipe, NULL, PIPE_FLUSH_END_OF_FRAME);
   d->moment++;
   if (d->rt) umd_runtime_picture(d->rt, 0, 0, false, 0);
   /* DirectDraw lets Windows fill or copy into the visible surface itself. That surface may still have an old
    * picture. The one of GDI never has, and what GDI has drawn there must stay. If it is the destination, the
    * runtime may not even name it, see fetch_visible. */
   struct resource *dst = arg->hDstResource;
   if (dst && !dst->opened && !dst->turned) update_visible(d, dst, arg->DstSubResourceIndex, NULL);
   if (!d->rt) return S_OK;
   D3DDDICB_PRESENT p = {0};
   p.hSrcAllocation = allocation(d, arg->hSrcResource, arg->SrcSubResourceIndex);
   p.hDstAllocation = allocation(d, arg->hDstResource, arg->DstSubResourceIndex);
   p.hContext = umd_runtime_context(d->rt);
   /* Windows waits by itself when a fullscreen program asks for it. */
   if (!arg->Flags.Flip || arg->FlipInterval == D3DDDI_FLIPINTERVAL_IMMEDIATE) umd_vsync_wait(d->vsync);
   const int64_t begin = umd_begin();
   umd_runtime_enter(d->rt);
   const HRESULT hr = d->cb.pfnPresentCb(d->runtime, &p);
   umd_runtime_leave(d->rt);
   umd_end(UMD_PRESENT, begin);
   umd_frame();
   if (dst && dst->turned && arg->DstSubResourceIndex < dst->nr_nine) turn_picture(d, dst, arg->DstSubResourceIndex, true);
   if (dst && arg->DstSubResourceIndex < dst->nr_nine && dst->shown[arg->DstSubResourceIndex])
      copy_twin(d, dst, arg->DstSubResourceIndex, NULL, true);
   const bool fast = arg->FlipInterval == D3DDDI_FLIPINTERVAL_IMMEDIATE && d->back_buffers == 1;
   const bool wanted = d->hides ? gen4(d) || fast : gen4(d) && !d->flips && src && src->drawn;
   if (wanted && whole && !src->turned && !(src->looked & 1u << sub) && SUCCEEDED(hr) && arg->Flags.Flip &&
       src->kind == TEXTURE && src->attached && sub < 32 && !src->shown[sub])
      hide_buffer(d, src, sub);
   return failed("Present", hr);
}

static HRESULT APIENTRY set_display_mode(HANDLE h, const D3DDDIARG_SETDISPLAYMODE *arg)
{
   struct device *d = h;
   TRACE("SetDisplayMode %p.%u", arg->hResource, arg->SubResourceIndex);
   if (!d->rt) return S_OK;
   flush(d);
   D3DDDICB_SETDISPLAYMODE m = {0};
   m.hPrimaryAllocation = allocation(d, arg->hResource, arg->SubResourceIndex);
   umd_runtime_enter(d->rt);
   const HRESULT hr = d->cb.pfnSetDisplayModeCb(d->runtime, &m);
   umd_runtime_leave(d->rt);
   return failed("SetDisplayMode", hr);
}

/* The display does not wait for the GPU, so the picture has to be finished. */
static bool overlay_surface(struct device *d, const struct resource *r, unsigned sub, struct umd_overlay_surface *s)
{
   const struct i915_transport *io = d->rt ? fri915_screen_transport(d->screen) : NULL;
   memset(s, 0, sizeof(*s));
   if (!io || !r || sub >= r->nr_info || !r->flags.Overlay) return false;
   if (r->kind == YUV) {
      umd_yuv_describe(r->yuv[sub], &s->layout);
      s->handle = umd_memory_handle(umd_yuv_memory(r->yuv[sub]));
   } else {
      unsigned level, layer;
      struct pipe_resource *res = storage(r, sub, &level, &layer);
      struct fri915_surface at;
      if (!res || !fri915_screen_surface(d->screen, res, &at)) return false;
      s->layout.Format = IGFX_OVERLAY_RGB32;
      s->layout.Width = res->width0;
      s->layout.Height = res->height0;
      s->layout.Pitch = at.stride;
      s->handle = (D3DKMT_HANDLE)at.handle;
   }
   flush(d);
   if (!io->idle(io->device, s->handle) && io->lock(io->device, s->handle, I915_LOCK_READ)) io->unlock(io->device, s->handle);
   return true;
}

static HRESULT APIENTRY create_overlay(HANDLE h, D3DDDIARG_CREATEOVERLAY *arg)
{
   struct device *d = h;
   const D3DDDI_OVERLAYINFO *i = &arg->OverlayInfo;
   struct umd_overlay_surface s;
   struct umd_overlay *o;
   TRACE("CreateOverlay %p.%u %ld,%ld-%ld,%ld -> %ld,%ld-%ld,%ld key %x flags %x", i->hResource, i->SubResourceIndex,
         i->SrcRect.left, i->SrcRect.top, i->SrcRect.right, i->SrcRect.bottom, i->DstRect.left, i->DstRect.top,
         i->DstRect.right, i->DstRect.bottom, i->DstColorKeyLow, i->Flags.Value);
   if (!overlay_surface(d, i->hResource, i->SubResourceIndex, &s)) return E_INVALIDARG;
   const HRESULT hr = umd_overlay_create(d->rt, arg->VidPnSourceId, &s, i,
                                         &((struct resource *)i->hResource)->colors, &o);
   if (SUCCEEDED(hr)) arg->hOverlay = o;
   return hr;
}

static HRESULT APIENTRY update_overlay(HANDLE h, const D3DDDIARG_UPDATEOVERLAY *arg)
{
   struct device *d = h;
   const D3DDDI_OVERLAYINFO *i = &arg->OverlayInfo;
   struct umd_overlay_surface s;
   TRACE("UpdateOverlay %p.%u -> %ld,%ld-%ld,%ld key %x flags %x", i->hResource, i->SubResourceIndex, i->DstRect.left,
         i->DstRect.top, i->DstRect.right, i->DstRect.bottom, i->DstColorKeyLow, i->Flags.Value);
   return overlay_surface(d, i->hResource, i->SubResourceIndex, &s) ? umd_overlay_update(arg->hOverlay, &s, i) : E_INVALIDARG;
}

static HRESULT APIENTRY flip_overlay(HANDLE h, const D3DDDIARG_FLIPOVERLAY *arg)
{
   struct device *d = h;
   struct umd_overlay_surface s;
   TRACE("FlipOverlay %p.%u flags %x", arg->hSource, arg->SourceIndex, arg->Flags.Value);
   const HRESULT hr = overlay_surface(d, arg->hSource, arg->SourceIndex, &s) ?
                      umd_overlay_flip(arg->hOverlay, &s, arg->Flags) : E_INVALIDARG;
   umd_frame();
   return hr;
}

static HRESULT APIENTRY get_overlay_colors(HANDLE h, D3DDDIARG_GETOVERLAYCOLORCONTROLS *arg)
{
   const struct resource *r = arg->hResource;
   if (!r) return E_INVALIDARG;
   arg->ColorControls = r->colors;
   return S_OK;
}

static HRESULT APIENTRY set_overlay_colors(HANDLE h, const D3DDDIARG_SETOVERLAYCOLORCONTROLS *arg)
{
   struct resource *r = arg->hResource;
   if (!r) return E_INVALIDARG;
   umd_overlay_change_colors(&r->colors, &arg->ColorControls);
   return arg->hOverlay ? umd_overlay_set_colors(arg->hOverlay, &r->colors) : S_OK;
}

static HRESULT APIENTRY destroy_overlay(HANDLE h, const D3DDDIARG_DESTROYOVERLAY *arg)
{
   TRACE("DestroyOverlay");
   return umd_overlay_destroy(arg->hOverlay);
}

static HRESULT APIENTRY destroy_query(HANDLE h, const HANDLE query)
{
   struct device *d = h;
   struct query *q = query;
   if (!q) return S_OK;
   if (q->counting && q->type == D3DDDIQUERYTYPE_OCCLUSION) d->pipe->end_query(d->pipe, q->counter);
   if (q->counter) d->pipe->destroy_query(d->pipe, q->counter);
   if (q->last) d->pipe->destroy_query(d->pipe, q->last);
   free(q);
   return S_OK;
}

static HRESULT APIENTRY create_query(HANDLE h, D3DDDIARG_CREATEQUERY *arg)
{
   struct device *d = h;
   bool available = true, complete = true;
   TRACE("CreateQuery %d", arg->QueryType);
   struct query *q = calloc(1, sizeof(*q));
   if (!q) return E_OUTOFMEMORY;
   q->type = arg->QueryType;
   switch (q->type) {
   case D3DDDIQUERYTYPE_EVENT:
      break;
   case D3DDDIQUERYTYPE_TIMESTAMPFREQ:
      available = has_clock(d->adapter);
      break;
   case D3DDDIQUERYTYPE_OCCLUSION:
      available = modern(d->adapter);
      complete = available && (q->counter = d->pipe->create_query(d->pipe, PIPE_QUERY_OCCLUSION_COUNTER, 0));
      break;
   case D3DDDIQUERYTYPE_TIMESTAMPDISJOINT:
      available = has_clock(d->adapter);
      complete = available && (q->last = d->pipe->create_query(d->pipe, PIPE_QUERY_TIMESTAMP, 0)) &&
                 (q->counter = d->pipe->create_query(d->pipe, PIPE_QUERY_TIMESTAMP, 0));
      break;
   case D3DDDIQUERYTYPE_TIMESTAMP:
      available = has_clock(d->adapter);
      complete = available && (q->counter = d->pipe->create_query(d->pipe, PIPE_QUERY_TIMESTAMP, 0));
      break;
   default:
      available = false;
   }
   if (!available || !complete) {
      destroy_query(h, q);
      return available ? E_OUTOFMEMORY : D3DERR_NOTAVAILABLE;
   }
   arg->hQuery = q;
   return S_OK;
}

/* Puts what the query measures into the commands. */
static bool measure(struct device *d, struct query *q, D3DDDI_ISSUEQUERYFLAGS flags)
{
   struct pipe_context *pipe = d->pipe;
   switch (q->type) {
   case D3DDDIQUERYTYPE_OCCLUSION:
      if (q->counting) pipe->end_query(pipe, q->counter);
      else if (!flags.Begin && !pipe->begin_query(pipe, q->counter)) return false;
      else if (!flags.Begin) pipe->end_query(pipe, q->counter); /* The query was never begun, so its result is zero. */
      q->counting = flags.Begin && pipe->begin_query(pipe, q->counter);
      return q->counting || !flags.Begin;
   case D3DDDIQUERYTYPE_TIMESTAMP:
      return !flags.End || pipe->end_query(pipe, q->counter);
   case D3DDDIQUERYTYPE_TIMESTAMPDISJOINT:
      if ((flags.Begin || !q->counting) && !pipe->end_query(pipe, q->counter)) return false;
      q->counting = !flags.End;
      return !flags.End || pipe->end_query(pipe, q->last);
   default:
      return true;
   }
}

static HRESULT APIENTRY issue_query(HANDLE h, const D3DDDIARG_ISSUEQUERY *arg)
{
   struct device *d = h;
   struct query *q = arg->hQuery;
   TRACE("IssueQuery %p flags %x", q, arg->Flags.Value);
   if (!measure(d, q, arg->Flags)) return failed("Query", E_OUTOFMEMORY);
   if (!arg->Flags.End || q->type == D3DDDIQUERYTYPE_TIMESTAMPFREQ) return S_OK;
   flush(d);
   if (d->rt) q->sequence = umd_runtime_sequence(d->rt);
   return S_OK;
}

/* May run in another thread than the drawing. That is safe, because issue_query has already submitted
 * all commands of the query, and the context has nothing left to do for it. */
static HRESULT APIENTRY get_query_data(HANDLE h, const D3DDDIARG_GETQUERYDATA *arg)
{
   struct device *d = h;
   const struct query *q = arg->hQuery;
   union pipe_query_result result = {0}, last = {0};
   const bool constant = q->type == D3DDDIQUERYTYPE_TIMESTAMPFREQ;
   if (d->rt && !constant && !umd_runtime_passed(d->rt, q->sequence)) return S_FALSE;
   if (!arg->pData) return S_OK;
   if (q->counter) d->pipe->get_query_result(d->pipe, q->counter, true, &result);
   if (q->last) d->pipe->get_query_result(d->pipe, q->last, true, &last);
   switch (q->type) {
   case D3DDDIQUERYTYPE_OCCLUSION:
      *(UINT *)arg->pData = MIN2(result.u64, UINT32_MAX);
      break;
   case D3DDDIQUERYTYPE_TIMESTAMP:
      *(UINT64 *)arg->pData = result.u64;
      break;
   case D3DDDIQUERYTYPE_TIMESTAMPDISJOINT:
      /* The clock starts again after about 73 minutes, and after a reset of the chipset. */
      *(BOOL *)arg->pData = last.u64 < result.u64;
      break;
   case D3DDDIQUERYTYPE_TIMESTAMPFREQ:
      *(UINT64 *)arg->pData = 1000000000; /* Gallium gives the time in nanoseconds. */
      break;
   default:
      *(BOOL *)arg->pData = TRUE;
   }
   return S_OK;
}

/* ---- Video -------------------------------------------------------------- */

static HRESULT APIENTRY create_decoder(HANDLE h, D3DDDIARG_CREATEDECODEDEVICE *arg)
{
   struct device *d = h;
   TRACE("CreateDecodeDevice %08lx format %x %ux%u", arg->pGuid->Data1, arg->VideoDesc.Format,
         arg->VideoDesc.SampleWidth, arg->VideoDesc.SampleHeight);
   const D3DDDIFORMAT format = d->rt ? umd_decoder_format(arg->pGuid, decoders_of(d->adapter)) : D3DDDIFMT_UNKNOWN;
   if (format == D3DDDIFMT_UNKNOWN) return D3DERR_NOTAVAILABLE;
   if (arg->VideoDesc.Format != format) return E_INVALIDARG;
   struct decoder *q = calloc(1, sizeof(*q));
   if (!q) return E_OUTOFMEMORY;
   q->umd = umd_decoder_create(d->rt, d->screen, arg->pGuid);
   if (!q->umd) {
      free(q);
      return failed("CreateDecodeDevice", E_INVALIDARG);
   }
   q->next = d->decoders;
   d->decoders = q;
   arg->hDecode = q;
   return S_OK;
}

static HRESULT APIENTRY destroy_decoder(HANDLE h, HANDLE decoder)
{
   struct device *d = h;
   TRACE("DestroyDecodeDevice");
   for (struct decoder **q = &d->decoders; *q; q = &(*q)->next) {
      struct decoder *old = *q;
      if (old != decoder) continue;
      *q = old->next;
      umd_decoder_destroy(old->umd);
      free(old);
      break;
   }
   return S_OK;
}

static HRESULT APIENTRY set_decode_target(HANDLE h, const D3DDDIARG_SETDECODERENDERTARGET *arg)
{
   const struct resource *r = arg->hRenderTarget;
   TRACE("SetDecodeRenderTarget %p.%u", r, arg->SubResourceIndex);
   if (!r || r->kind != YUV || arg->SubResourceIndex >= r->nr_info) return failed("SetDecodeRenderTarget", E_INVALIDARG);
   umd_decoder_target(((struct decoder *)arg->hDecode)->umd, r->yuv[arg->SubResourceIndex]);
   umd_decoder_surfaces(((struct decoder *)arg->hDecode)->umd, r->yuv, r->nr_info);
   return S_OK;
}

static HRESULT APIENTRY begin_decoding(HANDLE h, D3DDDIARG_DECODEBEGINFRAME *arg)
{
   TRACE("DecodeBeginFrame");
   umd_decoder_begin(((struct decoder *)arg->hDecode)->umd);
   return S_OK;
}

static HRESULT APIENTRY execute_decoding(HANDLE h, const D3DDDIARG_DECODEEXECUTE *arg)
{
   struct umd_decode_data data[16];
   TRACE("DecodeExecute %u buffers", arg->NumCompBuffers);
   if (arg->NumCompBuffers > ARRAY_SIZE(data)) return E_INVALIDARG;
   for (unsigned i = 0; i < arg->NumCompBuffers; i++) {
      const DXVADDI_DECODEBUFFERDESC *b = &arg->pCompressedBuffers[i];
      const struct resource *r = b->hBuffer;
      TRACE(" type %d, %u bytes at %u, %u macroblocks", b->CompressedBufferType, b->DataSize, b->DataOffset,
            b->NumMBsInBuffer);
      if (!r || r->kind != DECODER_INPUT) return failed("DecodeExecute", E_INVALIDARG);
      const D3DDDI_SURFACEINFO *s = &r->info[0];
      const unsigned size = s->Width * MAX2(s->Height, 1);
      if (b->DataOffset > size || b->DataSize > size - b->DataOffset) return failed("DecodeExecute", E_INVALIDARG);
      data[i] = (struct umd_decode_data){b->CompressedBufferType, (const uint8_t *)s->pSysMem + b->DataOffset,
                                         b->DataSize, b->NumMBsInBuffer};
   }
   flush(h); /* The program may have copied one of these surfaces */
   return failed("DecodeExecute",
                 umd_decoder_execute(((struct decoder *)arg->hDecode)->umd, data, arg->NumCompBuffers));
}

static HRESULT APIENTRY execute_extension(HANDLE h, const D3DDDIARG_DECODEEXTENSIONEXECUTE *arg)
{
   const DXVADDI_PRIVATEDATA *out = arg->pPrivateOutput;
   (void)h;
   TRACE("DecodeExtensionExecute %u, %u bytes", arg->Function, out ? out->DataSize : 0);
   return failed("DecodeExtensionExecute", umd_decoder_extension(((struct decoder *)arg->hDecode)->umd, arg->Function,
                                                                out ? out->pData : NULL, out ? out->DataSize : 0));
}

static HRESULT APIENTRY end_decoding(HANDLE h, D3DDDIARG_DECODEENDFRAME *arg)
{
   TRACE("DecodeEndFrame");
   flush(h);
   return failed("DecodeEndFrame", umd_decoder_end(((struct decoder *)arg->hDecode)->umd));
}

struct processor {
   GUID id;
   const struct resource *target;
   unsigned sub;
};

static HRESULT APIENTRY create_processor(HANDLE h, D3DDDIARG_CREATEVIDEOPROCESSDEVICE *arg)
{
   struct device *d = h;
   TRACE("CreateVideoProcessDevice %08lx format %x %ux%u to %d", arg->pVideoProcGuid->Data1, arg->VideoDesc.Format,
         arg->VideoDesc.SampleWidth, arg->VideoDesc.SampleHeight, arg->RenderTargetFormat);
   struct processor *p = blender(d) ? calloc(1, sizeof(*p)) : NULL;
   if (!p) return E_OUTOFMEMORY;
   p->id = *arg->pVideoProcGuid;
   arg->hVideoProcess = p;
   return S_OK;
}

static HRESULT APIENTRY destroy_processor(HANDLE h, HANDLE processor)
{
   TRACE("DestroyVideoProcessDevice");
   free(processor);
   return S_OK;
}

static HRESULT APIENTRY set_process_target(HANDLE h, const D3DDDIARG_SETVIDEOPROCESSRENDERTARGET *arg)
{
   struct processor *p = arg->hVideoProcess;
   TRACE("SetVideoProcessRenderTarget %p.%u", arg->hRenderTarget, arg->SubResourceIndex);
   p->target = arg->hRenderTarget;
   p->sub = arg->SubResourceIndex;
   return S_OK;
}

static HRESULT APIENTRY begin_processing(HANDLE h, HANDLE processor)
{
   TRACE("VideoProcessBeginFrame");
   return S_OK;
}

static HRESULT APIENTRY process_video(HANDLE h, const D3DDDIARG_VIDEOPROCESSBLT *arg)
{
   struct device *d = h;
   const struct processor *p = arg->hVideoProcess;
   struct umd_picture samples[32];
   TRACE("VideoProcessBlt of %u surfaces", arg->NumSrcSurfaces);
   if (!p->target || arg->NumSrcSurfaces > ARRAY_SIZE(samples)) return E_INVALIDARG;
   const struct umd_picture target = picture(p->target, p->sub);
   if (!target.rgb && !target.yuv) return failed("VideoProcessBlt target", E_INVALIDARG);
   for (unsigned i = 0; i < arg->NumSrcSurfaces; i++) {
      const DXVADDI_VIDEOSAMPLE *s = &arg->pSrcSurfaces[i];
      TRACE(" sample %x format %d (%ld,%ld %ld,%ld) -> (%ld,%ld %ld,%ld)", s->SampleFormat.Value,
            ((const struct resource *)s->SrcResource)->format, s->SrcRect.left, s->SrcRect.top, s->SrcRect.right,
            s->SrcRect.bottom, s->DstRect.left, s->DstRect.top, s->DstRect.right, s->DstRect.bottom);
      samples[i] = picture(s->SrcResource, s->SrcSubResourceIndex);
   }
   flush(d);
   return failed("VideoProcessBlt", umd_blender_run(d->blender, &p->id, &target, arg, samples));
}

static HRESULT APIENTRY end_processing(HANDLE h, D3DDDIARG_VIDEOPROCESSENDFRAME *arg)
{
   TRACE("VideoProcessEndFrame");
   return S_OK;
}

/* ---- Entry points without work to do ------------------------------------ */

static HRESULT APIENTRY validate_device(HANDLE h, D3DDDIARG_VALIDATETEXTURESTAGESTATE *arg)
{
   arg->NumPasses = 1;
   return S_OK;
}
static HRESULT APIENTRY get_info(HANDLE h, UINT id, void *data, UINT size) { return S_FALSE; }
static HRESULT APIENTRY ignore2(HANDLE h, const void *arg) { return S_OK; }
static HRESULT APIENTRY ignore3(HANDLE h, const void *a, const void *b) { return S_OK; }
static HRESULT APIENTRY missing2(HANDLE h, const void *arg) { return failed("Unsupported call", E_NOTIMPL); }
static HRESULT APIENTRY missing4(HANDLE h, const void *a, const void *b, const void *c)
{
   return failed("Unsupported patch", E_NOTIMPL);
}

/* ---- Device ------------------------------------------------------------- */

static HRESULT APIENTRY destroy_device(HANDLE h)
{
   struct device *d = h;
   TRACE("DestroyDevice");
   while (d->decoders) destroy_decoder(d, d->decoders);
   umd_blender_destroy(d->blender);
   umd_vsync_destroy(d->vsync);
   for (unsigned i = 0; i < STREAMS; i++)
      if (d->um_buffer[i]) NineUnknown_Release(d->um_buffer[i]);
   if (d->um_indices) NineUnknown_Release(d->um_indices);
   if (d->nine) {
      flush(d);
      set_foreach(d->shaders, left) NineUnknown_Release((struct NineUnknown *)left->key);
      const ULONG users = NineUnknown_Release(NineUnknown(d->nine));
      if (users) umd_log("%lu objects still use a device that was destroyed", users);
   }
   _mesa_set_destroy(d->shaders, NULL);
   if (d->screen) d->screen->destroy(d->screen); /* Closes the transport */
   free(d);
   return S_OK;
}

static HRESULT APIENTRY create_device(HANDLE h, D3DDDIARG_CREATEDEVICE *arg)
{
   struct adapter *a = h;
   struct device *d = calloc(1, sizeof(*d));
   TRACE("CreateDevice interface %u version %x flags %x", arg->Interface, arg->Version, arg->Flags.Value);
   if (!d) return E_OUTOFMEMORY;
   d->shaders = _mesa_pointer_set_create(NULL);
   if (!d->shaders) {
      free(d);
      return E_OUTOFMEMORY;
   }
   d->adapter = a;
   d->runtime = arg->hDevice;
   d->cb = *arg->pCallbacks;
   d->flips = arg->Interface == 8 || arg->Interface == 9;
   /* The desktop composition flips as well, but it mostly redraws small parts of the picture. Copying
    * all of it would take longer than tiles can save. */
   d->hides = d->flips && GetModuleHandleW(L"dwm.exe") != GetModuleHandleW(NULL);
   struct i915_transport io = {0};
   if (!a->soft) {
      d->rt = umd_runtime_open(arg->hDevice, arg->pCallbacks, &a->info, &io);
      if (!d->rt) {
         _mesa_set_destroy(d->shaders, NULL);
         free(d);
         return E_FAIL;
      }
   }
   d->screen = open_screen(a, &io);
   if (!d->screen) {
      _mesa_set_destroy(d->shaders, NULL);
      free(d);
      return failed("Screen", E_FAIL);
   }
   describe_screen(&d->ctx, d->screen);
   D3DDEVICE_CREATION_PARAMETERS params = {
      0, D3DDEVTYPE_HAL, NULL, D3DCREATE_FPU_PRESERVE | D3DCREATE_HARDWARE_VERTEXPROCESSING,
   };
   D3DPRESENT_PARAMETERS pp = {
      .BackBufferWidth = 16, .BackBufferHeight = 16, .BackBufferFormat = D3DFMT_X8R8G8B8,
      .BackBufferCount = 1, .SwapEffect = D3DSWAPEFFECT_DISCARD, .Windowed = TRUE,
      .PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE,
   };
   HRESULT hr = NineDevice9_new(d->screen, &params, &a->caps, &pp, (IDirect3D9 *)&d3d9_object,
                                &group_object, &d->ctx, false, NULL, &d->nine, 0);
   if (SUCCEEDED(hr))
      hr = NineSwapChain9_GetBackBuffer(d->nine->swapchains[0], 0, D3DBACKBUFFER_TYPE_MONO, &d->idle_target);
   if (FAILED(failed("Device", hr))) {
      destroy_device(d);
      return hr;
   }
   NineUnknown_Release(NineUnknown(d->idle_target)); /* The swap chain keeps it */
   d->pipe = NineDevice9_GetPipe(d->nine);
   /* DirectDraw programs draw into the visible picture whenever they like. */
   if (d->flips && fri915_3d_settings().vsync == FRI915_VSYNC_ON) d->vsync = umd_vsync_create();

   D3DDDI_DEVICEFUNCS *f = arg->pDeviceFuncs;
   /* The table of Windows Vista ends before the functions of Windows 7. */
   memset(f, 0, is_vista() ? offsetof(D3DDDI_DEVICEFUNCS, pfnCreateVideoProcessor) : sizeof(*f));
   f->pfnSetRenderState = set_render_state;
   f->pfnUpdateWInfo = (void *)ignore2;
   f->pfnValidateDevice = validate_device;
   f->pfnSetTextureStageState = set_stage_state;
   f->pfnSetTexture = set_texture;
   f->pfnSetPixelShader = set_ps;
   f->pfnSetPixelShaderConst = set_ps_f;
   f->pfnSetStreamSourceUm = set_stream_um;
   f->pfnSetIndices = set_indices;
   f->pfnSetIndicesUm = set_indices_um;
   f->pfnDrawPrimitive = draw_primitive;
   f->pfnDrawIndexedPrimitive = draw_indexed_primitive;
   f->pfnDrawRectPatch = (void *)missing4;
   f->pfnDrawTriPatch = (void *)missing4;
   f->pfnDrawPrimitive2 = draw_primitive2;
   f->pfnDrawIndexedPrimitive2 = draw_indexed_primitive2;
   f->pfnVolBlt = vol_blt;
   f->pfnBufBlt = buf_blt;
   f->pfnTexBlt = tex_blt;
   f->pfnStateSet = state_set;
   f->pfnSetPriority = (void *)ignore2;
   f->pfnClear = clear;
   f->pfnUpdatePalette = (void *)ignore3;
   f->pfnSetPalette = (void *)ignore2;
   f->pfnSetVertexShaderConst = set_vs_f;
   f->pfnMultiplyTransform = multiply_transform;
   f->pfnSetTransform = set_transform;
   f->pfnSetViewport = set_viewport;
   f->pfnSetZRange = set_z_range;
   f->pfnSetMaterial = set_material;
   f->pfnSetLight = set_light;
   f->pfnCreateLight = create_light;
   f->pfnDestroyLight = destroy_light;
   f->pfnSetClipPlane = set_clip_plane;
   f->pfnGetInfo = get_info;
   f->pfnLock = lock_resource;
   f->pfnUnlock = unlock_resource;
   f->pfnLockAsync = lock_async;
   f->pfnUnlockAsync = unlock_async;
   f->pfnRename = rename_resource;
   f->pfnCreateResource = create_resource;
   f->pfnDestroyResource = destroy_resource;
   f->pfnSetDisplayMode = set_display_mode;
   f->pfnPresent = present;
   f->pfnFlush = flush_device;
   f->pfnCreateVertexShaderFunc = create_vs;
   f->pfnDeleteVertexShaderFunc = delete_object;
   f->pfnSetVertexShaderFunc = set_vs;
   f->pfnCreateVertexShaderDecl = create_decl;
   f->pfnDeleteVertexShaderDecl = delete_object;
   f->pfnSetVertexShaderDecl = set_decl;
   f->pfnSetVertexShaderConstI = set_vs_i;
   f->pfnSetVertexShaderConstB = set_vs_b;
   f->pfnSetScissorRect = set_scissor;
   f->pfnSetStreamSource = set_stream;
   f->pfnSetStreamSourceFreq = set_stream_freq;
   f->pfnSetConvolutionKernelMono = (void *)ignore2;
   f->pfnComposeRects = (void *)missing2;
   f->pfnBlt = blt;
   f->pfnColorFill = color_fill;
   f->pfnDepthFill = depth_fill;
   f->pfnCreateQuery = create_query;
   f->pfnDestroyQuery = destroy_query;
   f->pfnIssueQuery = issue_query;
   f->pfnGetQueryData = get_query_data;
   f->pfnSetRenderTarget = set_render_target;
   f->pfnSetDepthStencil = set_depth_stencil;
   f->pfnGenerateMipSubLevels = generate_mips;
   f->pfnSetPixelShaderConstI = set_ps_i;
   f->pfnSetPixelShaderConstB = set_ps_b;
   f->pfnCreatePixelShader = create_ps;
   f->pfnDeletePixelShader = delete_object;
   f->pfnCreateDecodeDevice = create_decoder;
   f->pfnDestroyDecodeDevice = destroy_decoder;
   f->pfnSetDecodeRenderTarget = set_decode_target;
   f->pfnDecodeBeginFrame = begin_decoding;
   f->pfnDecodeEndFrame = end_decoding;
   f->pfnDecodeExecute = execute_decoding;
   f->pfnDecodeExtensionExecute = execute_extension;
   f->pfnCreateVideoProcessDevice = create_processor;
   f->pfnDestroyVideoProcessDevice = destroy_processor;
   f->pfnSetVideoProcessRenderTarget = set_process_target;
   f->pfnVideoProcessBeginFrame = begin_processing;
   f->pfnVideoProcessEndFrame = end_processing;
   f->pfnVideoProcessBlt = process_video;
   f->pfnCreateOverlay = create_overlay;
   f->pfnUpdateOverlay = update_overlay;
   f->pfnFlipOverlay = flip_overlay;
   f->pfnGetOverlayColorControls = get_overlay_colors;
   f->pfnSetOverlayColorControls = set_overlay_colors;
   f->pfnDestroyOverlay = destroy_overlay;
   f->pfnDestroyDevice = destroy_device;
   f->pfnQueryResourceResidency = (void *)ignore2;
   f->pfnOpenResource = open_resource;
   arg->hDevice = d;
   return S_OK;
}

/* WinUI 3 has a compositor of its own in each program. Its shader library is empty below
 * feature level 9_3, which this chip does not reach, so the compositor fails, tries again
 * for every frame and draws in software. The rest of WinUI keeps the hardware and shares
 * its text and icons as surfaces that no software device can open: they are missing in
 * File Explorer, Notepad and Paint of Windows 11. Without a device from here, all of WinUI
 * uses the software device of Direct3D 11 and works.
 *
 * Windows 10 and WinUI 2, which Windows itself composes, keep the hardware. So do
 * Direct3D 9 programs, which have no software device to fall back to. */
static bool winui_needs_software(const void *caller)
{
   HMODULE module = NULL;
   if (!GetModuleHandleW(L"Microsoft.Internal.FrameworkUdk.dll") ||
       !(GetModuleHandleW(L"Microsoft.UI.Xaml.dll") || GetModuleHandleW(L"dcompi.dll")) ||
       !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, caller, &module) ||
       module != GetModuleHandleW(L"d3d10level9.dll"))
      return false;
   return windows_version().dwBuildNumber >= 22000;
}

HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *arg);

HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *arg)
{
   char text[16] = "";
   umd_shaders = GetEnvironmentVariableA("FRI915_UMD_TRACE", text, sizeof(text)) && !strcmp(text, "shaders");
   umd_trace = text[0] && !umd_shaders;
   umd_stats = GetEnvironmentVariableA("FRI915_UMD_STATS", text, sizeof(text)) != 0;
   TRACE("OpenAdapter interface %u version %x", arg->Interface, arg->Version);
   if (winui_needs_software(__builtin_return_address(0))) {
      TRACE("WinUI 3 has to draw in software");
      return E_FAIL;
   }
   struct adapter *a = calloc(1, sizeof(*a));
   if (!a) return E_OUTOFMEMORY;
   a->runtime = arg->hAdapter;
   a->soft = GetEnvironmentVariableA("FRI915_UMD", text, sizeof(text)) && !strcmp(text, "softpipe");
   if (!a->soft) {
      const D3DDDICB_QUERYADAPTERINFO q = {&a->info, sizeof(a->info)};
      const HRESULT hr = arg->pAdapterCallbacks->pfnQueryAdapterInfoCb(arg->hAdapter, &q);
      if (FAILED(failed("QueryAdapterInfo", hr))) {
         free(a);
         return hr;
      }
      if (a->info.Generation >= 4 && !(a->info.Features & IGFX_FEATURE_STATE)) {
         TRACE("The kernel driver has no 3D for this chip");
         free(a);
         return E_FAIL;
      }
   }
   struct i915_transport io = {
      .version = I915_TRANSPORT_VERSION, .device = a, .pci_id = a->info.DeviceId,
      .aperture_mb = a->info.ApertureSize >> 20, .generation = a->info.Generation, .alloc = none_alloc, .release = none_release,
      .lock = none_lock, .unlock = none_unlock, .idle = none_idle, .submit = none_submit,
      .submit_state = none_submit_state,
      .wait = none_wait, .close = none_close,
   };
   a->screen = open_screen(a, &io);
   if (!a->screen || !read_caps(a)) {
      umd_log("OpenAdapter failed for device %04x", a->info.DeviceId);
      close_adapter(a);
      return E_FAIL;
   }
   read_formats(a);
   arg->hAdapter = a;
   arg->DriverVersion = is_vista() ? D3D_UMD_INTERFACE_VERSION_VISTA : D3D_UMD_INTERFACE_VERSION;
   arg->pAdapterFuncs->pfnGetCaps = get_caps;
   arg->pAdapterFuncs->pfnCreateDevice = create_device;
   arg->pAdapterFuncs->pfnCloseAdapter = close_adapter;
   return S_OK;
}
