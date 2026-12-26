// SPDX-License-Identifier: MIT
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>

#include <math.h>
#include <stdlib.h>
#include "profile.h"

static int running = 1;
static int64_t read_ticks;

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_CLOSE || (msg == WM_KEYDOWN && wp == VK_ESCAPE)) {
        running = 0;
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void vertex(float x, float y, unsigned color)
{
    glColor3ub((color >> 16) & 255, (color >> 8) & 255, color & 255);
    glVertex3f(x, y, -1);
}

static void draw(int quad, int animate, float angle, float aspect, int64_t *cleared)
{
    glClearColor(16/255.f, 32/255.f, 48/255.f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish(); // The clear and the draw each own a single relocation.
    if (cleared) *cleared = fri915_now();
    glBegin(GL_TRIANGLES);
    if (quad) {
        vertex(-.75f, .75f, 0xff0000);
        vertex(.75f, .75f, 0x00ff00);
        vertex(.75f, -.75f, 0x0000ff);
        vertex(-.75f, .75f, 0xff0000);
        vertex(.75f, -.75f, 0x0000ff);
        vertex(-.75f, -.75f, 0xffff00);
    } else if (animate) {
        for (int i = 0; i < 3; i++) {
            float a = angle + i * 2.0943951f;
            vertex(.86f * sinf(a) * aspect, .86f * cosf(a), 0xff0000u >> (8*i));
        }
    } else {
        vertex(0, .8125f, 0xff0000);
        vertex(.8125f, -.8125f, 0x00ff00);
        vertex(-.8125f, -.8125f, 0x0000ff);
    }
    glEnd();
    glFinish();
}

static int check_frame(HDC dc, int width, int height, int quad, int animate, float angle,
                       int present, unsigned char (*pixels)[4])
{
    int64_t start = fri915_now();
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    read_ticks += fri915_now()-start;
    if (glGetError()) return 0;
    if (present) {
        if (!SwapBuffers(dc)) return 0;
        GdiFlush();
    }
#ifdef OFFLINE_CAPTURE
    (void)quad;
    (void)animate;
    (void)angle;
    // Marker in the first mapped DWORD must be at the top left in GDI.
    return !memcmp(pixels[(height-1)*width], "\x12\x34\x56", 3) &&
           !memcmp(pixels[width-1], "\xab\xcd\xef", 3) &&
           (!present || (GetPixel(dc, 0, 0) == RGB(0x12, 0x34, 0x56) &&
           GetPixel(dc, width-1, height-1) == RGB(0xab, 0xcd, 0xef)));
#else
    int changed = 0;
    for (int i = 0; i < width*height; ++i)
        if (memcmp(pixels[i], "\x10\x20\x30", 3)) changed++;
    unsigned char *mid = pixels[(height-1-height/2)*width + width/2];
    double fraction = quad ? .5625 : animate ? .86*.86*1.299038*height/(4*width) : .8125*.8125/2;
    printf("%dx%d coverage=%d center=%u,%u,%u\n", width, height, changed, mid[0], mid[1], mid[2]);
    if (fabs(changed - fraction*width*height) > width + height ||
        memcmp(pixels[0], "\x10\x20\x30", 3) || memcmp(pixels[width*height-1], "\x10\x20\x30", 3))
        return 0;
    if (!quad && !animate && (abs(mid[0]-128)>5 || abs(mid[1]-64)>5 || abs(mid[2]-64)>5))
        return 0;
    if (quad && (pixels[height/4*width + width/4][1] < 140 ||
                 pixels[height*3/4*width + width*3/4][1] < 140)) return 0;
    if (animate && (abs(mid[0]-85)>6 || abs(mid[1]-85)>6 || abs(mid[2]-85)>6)) return 0;
    if (animate) {
        // A stale buffer can have the right area and center. Follow the red tip.
        int x = (int)(width*.5f + height*.32f*sinf(angle));
        int y = (int)(height*(.5f + .32f*cosf(angle)));
        if (pixels[y*width+x][0] < 195) return 0;
    }
    if (!present) return 1;
    // Compare the displayed surface to the bottom-up GL readback off-center too.
    for (int y = 0; y < height; y += height/5)
        for (int x = 0; x < width; x += width/5) {
            unsigned char *p = pixels[(height-1-y)*width+x];
            if (GetPixel(dc,x,y) != RGB(p[0],p[1],p[2])) return 0;
        }
    return 1;
#endif
}

static int pump(HWND window)
{
    MSG msg;
    while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&msg);
    return running && !IsIconic(window);
}

#ifndef OFFLINE_CAPTURE
static void report_locks(const char *name, const struct fri915_lock_stats *s,
                         double ms, int frames)
{
    if (!s->calls) return;
    printf("  %s locks=%u avg=%.3f max=%.3f ms, retries=%u sleep=%.3f ms/frame\n",
           name, s->calls, ms*s->total/s->calls, ms*s->longest,
           s->retries, ms*s->sleep/frames);
}
#endif

static int benchmark(HWND window, HDC dc, int width, int height, const char *mode,
                     unsigned char (*pixels)[4], int64_t frequency)
{
    const int present = !strcmp(mode, "present");
    const int noscan = !strcmp(mode, "noscan");
    const int swap = present || !strcmp(mode, "full");
    const float aspect = (float)height/width;
    HMODULE dll = GetModuleHandleA(sizeof(void *) == 8 ? "fri915-kmt64.dll" : "fri915-kmt.dll");
    fri915_stats_fn get = dll ? (fri915_stats_fn)(void *)GetProcAddress(dll,"fri915_profile") : NULL;
    struct fri915_stats *s = get ? get(sizeof(*s)) : NULL;
    if (!s) {
        puts("Missing profiling bridge. Use the matching DLLs.");
        return 0;
    }
    char title[128];
    snprintf(title,sizeof(title),"Fri915 | %dx%d | %s%s",width,height,mode,
             swap ? "" : " (no display updates)");
    SetWindowTextA(window,title);
    puts(title);
    // Seed both swap targets with the same image. Render-only never swaps.
    for (int i=0; i<2; i++) {
        draw(0,1,0,aspect,NULL);
        if (!check_frame(dc,width,height,0,1,0,swap,pixels)) return 0;
    }
    if (!pump(window)) return 0;
    memset(s,0,sizeof(*s));
    s->skip_scan = noscan;
    s->active = 1;
    int frames = 0, ok = 1;
    int64_t clear = 0, triangle = 0, swaps = 0;
    int64_t start = fri915_now(), now = start;
    float angle = 0;
    do {
        if (!pump(window)) { ok = 0; break; }
        if (!present) {
            int64_t before = fri915_now(), cleared;
            angle = (float)((now-start)*1.8/frequency);
            draw(0,1,angle,aspect,&cleared);
            clear += cleared-before;
            triangle += fri915_now()-cleared;
        }
        if (swap) {
            int64_t before = fri915_now();
            if (!SwapBuffers(dc)) { ok = 0; break; }
            swaps += fri915_now()-before;
        }
        if (glGetError()) { ok = 0; break; }
        frames++;
        now = fri915_now();
#ifdef OFFLINE_CAPTURE
        if (frames == 4) break;
#endif
    } while (now-start < 5*frequency);
    s->active = s->skip_scan = 0;
    if (!ok || !frames || now <= start) return 0;
    unsigned submissions = present ? 0 : 2u*frames;
    printf("  frames=%d submissions=%u presents=%u scans=%u\n",
           frames,s->submissions,s->presents,s->scans);
    if (s->errors || s->submissions != submissions ||
        s->presents != (swap ? (unsigned)frames : 0)) return 0;
#ifndef OFFLINE_CAPTURE
    if (s->scans != (noscan ? 0 : submissions) ||
        s->clear.calls != submissions/2 || s->draw.calls != submissions/2) return 0;
    double seconds = (double)(now-start)/frequency;
    double ms = 1000.0/frequency, per = ms/frames;
    printf("  %.3f s, %.2f FPS, %.3f ms/frame\n",seconds,frames/seconds,1000*seconds/frames);
    printf("  ms/frame clear=%.3f draw=%.3f swap=%.3f (GDI=%.3f)\n",
           clear*per,triangle*per,swaps*per,s->gdi*per);
    printf("  nested ms/frame D3DKMTRender=%.3f locks=%.3f guards=%.3f unlock=%.3f\n",
           s->render*per,(s->clear.total+s->draw.total+s->map.total)*per,
           s->guards*per,s->unlock*per);
    report_locks("clear",&s->clear,ms,frames);
    report_locks("draw",&s->draw,ms,frames);
    report_locks("map",&s->map,ms,frames);
    if (swap) {
        GdiFlush();
        COLORREF c = GetPixel(dc,width/2,height/2);
        if (abs((int)GetRValue(c)-85)>6 || abs((int)GetGValue(c)-85)>6 ||
            abs((int)GetBValue(c)-85)>6) return 0;
    }
#else
    (void)clear;
    (void)triangle;
    (void)swaps;
#endif
    // Verify the last render outside the timer. Recheck both guard regions
    // with a normal synchronous submission after the scan-free pass.
    if (!swap && !check_frame(dc,width,height,0,1,angle,0,pixels)) return 0;
    if (noscan) {
        draw(0,1,0,aspect,NULL);
        if (!check_frame(dc,width,height,0,1,0,0,pixels)) return 0;
    }
    return 1;
}

int main(int argc, char **argv)
{
    int width = 320, height = 240;
    const char *mode = argc >= 2 ? argv[1] : "";
    const char *passes[] = {"full","render","noscan","present"};
    int suite = !strcmp(mode,"bench");
    int perf = suite;
    for (unsigned i=0; i<4; ++i) perf |= !strcmp(mode,passes[i]);
    if (argc > 2 && (!perf || argc != 3 || strcmp(argv[2],"small"))) return 1;
    int quad = !strcmp(mode, "quad");
    int stress = !strcmp(mode, "stress");
    int animate = stress || !strcmp(mode, "spin");
    if (perf) {
        if (argc == 2) { width = 640; height = 480; }
    } else if (!strcmp(mode, "odd")) { width = 321; height = 241; }
    else if (!strcmp(mode, "large") || animate) { width = 640; height = 480; }
    else if (!quad && strcmp(mode, "small")) {
        puts("frames small | odd | large | quad | spin | stress");
        puts("frames bench | full | render | noscan | present [small]");
        return 1;
    }
    DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rect = {0,0,width,height};
    if (!AdjustWindowRect(&rect, style, FALSE)) return 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (_putenv("GALLIUM_DRIVER=i915")) return 1;
    WNDCLASSA wc = {0};
    PIXELFORMATDESCRIPTOR pfd = {0};
    unsigned char (*pixels)[4] = calloc(width*height, 4);
    if (!pixels) return 1;
    char path[MAX_PATH];
    HMODULE gl = GetModuleHandleA("opengl32.dll");
    if (!gl || !GetModuleFileNameA(gl, path, MAX_PATH)) return 1;
    printf("OpenGL DLL: %s\n", path);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "Fri915Triangle";
    if (!RegisterClassA(&wc)) return 1;
    HWND window = CreateWindowA(wc.lpszClassName, "Fri915 OpenGL", style, 80, 80,
                                rect.right-rect.left, rect.bottom-rect.top,
                                NULL, NULL, wc.hInstance, NULL);
    if (!window) return 1;
    HDC dc = GetDC(window);
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    int fmt = ChoosePixelFormat(dc, &pfd);
    if (!fmt || !SetPixelFormat(dc, fmt, &pfd)) {
        fprintf(stderr, "Pixel format failed (%lu)\n", GetLastError());
        return 1;
    }
    DescribePixelFormat(dc, fmt, sizeof(pfd), &pfd);
    printf("Format %d color=%u alpha=%u depth=%u stencil=%u\n", fmt, pfd.cColorBits, pfd.cAlphaBits, pfd.cDepthBits, pfd.cStencilBits);
    HGLRC ctx = wglCreateContext(dc);
    if (!ctx || !wglMakeCurrent(dc, ctx)) {
        fprintf(stderr, "WGL context failed (%lu)\n", GetLastError());
        return 1;
    }
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    printf("Renderer: %s\nVersion: %s\n", renderer ? renderer : "(none)", glGetString(GL_VERSION));
    if (!renderer || !strstr(renderer, "915G") || pfd.cDepthBits || pfd.cStencilBits ||
        !(pfd.dwFlags & PFD_DOUBLEBUFFER)) return 1;
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);
    glViewport(0, 0, width, height);
    glDisable(GL_DITHER);
    LARGE_INTEGER freq, start, now, last;
    if (!QueryPerformanceFrequency(&freq) || !freq.QuadPart) return 1;
    int ok = 1;
    if (perf) {
        for (unsigned i=0; ok && i<(suite ? 4u : 1u); i++)
            ok = benchmark(window,dc,width,height,suite ? passes[i] : mode,pixels,freq.QuadPart);
        goto cleanup;
    }
    QueryPerformanceCounter(&start);
    last = start;
    int frames = 0, previous = 0, checks = 0;
    int64_t next_check = start.QuadPart + freq.QuadPart;
    double elapsed = 0;
    do {
        if (!pump(window)) { ok = 0; break; }
        float angle = (float)(elapsed * 1.8);
        draw(quad, animate, angle, (float)height/width,NULL);
        QueryPerformanceCounter(&now);
        // A slow SwapBuffers can cross a deadline after this decision.
        // Only a sample can advance this clock, never the FPS title update.
        int sample = frames < 2 || now.QuadPart >= next_check;
        if (sample) {
            while (next_check <= now.QuadPart) next_check += freq.QuadPart;
        }
#ifdef OFFLINE_CAPTURE
        sample = 1;
#endif
        checks += sample;
        ok = !glGetError() && (sample ? check_frame(dc,width,height,quad,animate,angle,1,pixels) : SwapBuffers(dc));
        if (!ok) break;
        frames++;
        QueryPerformanceCounter(&now);
        elapsed = (now.QuadPart-start.QuadPart)/(double)freq.QuadPart;
        if (now.QuadPart-last.QuadPart >= freq.QuadPart) {
            char title[128];
            snprintf(title,sizeof(title),"Fri915 | %dx%d | %.1f FPS | %.1f s",width,height,
                     (frames-previous)*(double)freq.QuadPart/(now.QuadPart-last.QuadPart),elapsed);
            SetWindowTextA(window,title);
            last = now;
            previous = frames;
        }
#ifdef OFFLINE_CAPTURE
        if (frames >= 4) break;
        elapsed = frames * .2;
#endif
    } while (animate && elapsed < (stress ? 60 : 10));
#ifndef OFFLINE_CAPTURE
    if (animate) {
        printf("%d frames in %.2f s, %.2f FPS\n",frames,elapsed,frames/(elapsed+1e-9));
        if (frames < 2) ok = 0;
    } else if (ok) Sleep(1500);
#endif
    if (checks) printf("Readback checks=%d glReadPixels avg=%.3f ms\n", checks,
                       1000.0*read_ticks/freq.QuadPart/checks);
cleanup:
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(ctx);
    ReleaseDC(window,dc);
    DestroyWindow(window);
    free(pixels);
    puts(ok ? "PASS frames" : "FAIL frames");
    return ok ? 0 : 2;
}
