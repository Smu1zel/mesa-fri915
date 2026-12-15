// SPDX-License-Identifier: MIT
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>

#include <math.h>
#include <stdlib.h>

static int running = 1;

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

static void draw(int quad, int animate, float angle, float aspect)
{
    glClearColor(16/255.f, 32/255.f, 48/255.f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish(); // The clear and the draw each own a single relocation.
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
                       unsigned char (*pixels)[4])
{
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    if (glGetError()) return 0;
    if (!SwapBuffers(dc)) return 0;
    GdiFlush();
#ifdef OFFLINE_CAPTURE
    (void)quad;
    (void)animate;
    (void)angle;
    // Marker in the first mapped DWORD must be at the top left in GDI.
    return !memcmp(pixels[(height-1)*width], "\x12\x34\x56", 3) &&
           !memcmp(pixels[width-1], "\xab\xcd\xef", 3) &&
           GetPixel(dc, 0, 0) == RGB(0x12, 0x34, 0x56) &&
           GetPixel(dc, width-1, height-1) == RGB(0xab, 0xcd, 0xef);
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
    // Compare the displayed surface to the bottom-up GL readback off-center too.
    for (int y = 0; y < height; y += height/5)
        for (int x = 0; x < width; x += width/5) {
            unsigned char *p = pixels[(height-1-y)*width+x];
            if (GetPixel(dc,x,y) != RGB(p[0],p[1],p[2])) return 0;
        }
    return 1;
#endif
}

int main(int argc, char **argv)
{
    int width = 320, height = 240;
    const char *mode = argc == 2 ? argv[1] : "";
    int quad = !strcmp(mode, "quad");
    int stress = !strcmp(mode, "stress");
    int animate = stress || !strcmp(mode, "spin");
    if (!strcmp(mode, "odd")) { width = 321; height = 241; }
    else if (!strcmp(mode, "large") || animate) { width = 640; height = 480; }
    else if (!quad && strcmp(mode, "small")) {
        puts("frames small | odd | large | quad | spin | stress");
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
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    last = start;
    int frames = 0, previous = 0, ok = 1;
    double elapsed = 0;
    do {
        MSG msg;
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&msg);
        if (!running || IsIconic(window)) { ok = 0; break; }
        float angle = (float)(elapsed * 1.8);
        draw(quad, animate, angle, (float)height/width);
        QueryPerformanceCounter(&now);
        int sample = frames < 2 || elapsed >= (stress ? 59.95 : 9.95) || now.QuadPart-last.QuadPart >= freq.QuadPart;
#ifdef OFFLINE_CAPTURE
        sample = 1;
#endif
        ok = !glGetError() && (sample ? check_frame(dc,width,height,quad,animate,angle,pixels) : SwapBuffers(dc));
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
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(ctx);
    ReleaseDC(window,dc);
    DestroyWindow(window);
    free(pixels);
    puts(ok ? "PASS frames" : "FAIL frames");
    return ok ? 0 : 2;
}
