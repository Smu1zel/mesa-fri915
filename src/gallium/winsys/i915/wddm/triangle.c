// SPDX-License-Identifier: MIT
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (_putenv("GALLIUM_DRIVER=i915")) return 1;
    WNDCLASSA wc = {0};
    PIXELFORMATDESCRIPTOR pfd = {0};
    unsigned char pixels[64*64][4] = {0};
    char path[MAX_PATH];
    HMODULE gl = GetModuleHandleA("opengl32.dll");
    if (!gl || !GetModuleFileNameA(gl, path, MAX_PATH)) return 1;
    printf("OpenGL DLL: %s\n", path);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "Fri915Triangle";
    if (!RegisterClassA(&wc)) return 1;
    HWND window = CreateWindowA(wc.lpszClassName, "", WS_POPUP, 200, 200, 64, 64,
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
    glViewport(0, 0, 64, 64);
    glDisable(GL_DITHER);
    glClearColor(16/255.f, 32/255.f, 48/255.f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBegin(GL_TRIANGLES);
    glColor3ub(255, 0, 0); glVertex3f(0, .8125f, -1);
    glColor3ub(0, 255, 0); glVertex3f(.8125f, -.8125f, -1);
    glColor3ub(0, 0, 255); glVertex3f(-.8125f, -.8125f, -1);
    glEnd();
    glFinish();
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    GLenum err = glGetError();
    int changed = 0;
    for (int i=0; i<4096; ++i)
        if (memcmp(pixels[i], "\x10\x20\x30", 3)) changed++;
    unsigned char *center = pixels[31*64+32];
    printf("changed=%d center RGB %u %u %u, GL error 0x%x\n",
           changed, center[0], center[1], center[2], err);
    // OpenGL row 31 is the GPU's top-down row 32.
#ifdef OFFLINE_CAPTURE
    int ok = !err && changed == 4096 && !memcmp(pixels[63*64], "\x12\x34\x56", 3) &&
             !memcmp(pixels[0], "\xab\xcd\xef", 3);
    if (ok) {
        ShowWindow(window, SW_SHOW);
        UpdateWindow(window);
        ok = SwapBuffers(dc);
        GdiFlush();
        ok = ok && GetPixel(dc, 0, 0) == RGB(0x12, 0x34, 0x56) &&
             GetPixel(dc, 0, 63) == RGB(0xab, 0xcd, 0xef);
    }
#else
    int ok = !err && changed == 1352 && abs(center[0]-125)<=2 &&
             abs(center[1]-67)<=2 && abs(center[2]-63)<=2 &&
             !memcmp(pixels[0], "\x10\x20\x30", 3) &&
             pixels[51*64+32][0] > 200 && pixels[10*64+12][2] > 190 &&
             pixels[10*64+51][1] > 190;
    if (ok) {
        ShowWindow(window, SW_SHOW);
        UpdateWindow(window);
        ok = SwapBuffers(dc);
        GdiFlush();
        COLORREF sample = GetPixel(dc, 32, 32);
        printf("Presented center RGB %u %u %u\n", GetRValue(sample),
               GetGValue(sample), GetBValue(sample));
        ok = ok && sample == RGB(center[0], center[1], center[2]) &&
             GetPixel(dc, 0, 0) == RGB(16, 32, 48);
    }
    if (ok) {
        // Magnify the actual presented window without resizing the GL drawable.
        HWND zoom = CreateWindowA(wc.lpszClassName, "Fri915 OpenGL - 8x",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, 300, 120, 528, 552,
            NULL, NULL, wc.hInstance, NULL);
        if (zoom) {
            ShowWindow(zoom, SW_SHOW);
            HDC dst = GetDC(zoom);
            DWORD start = GetTickCount();
            while (IsWindow(zoom) && GetTickCount()-start < 15000) {
                MSG msg;
                while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE))
                    DispatchMessage(&msg);
                if (!IsWindow(zoom)) break;
                StretchBlt(dst, 0, 0, 512, 512, dc, 0, 0, 64, 64, SRCCOPY);
                Sleep(30);
            }
            if (IsWindow(zoom)) {
                ReleaseDC(zoom, dst);
                DestroyWindow(zoom);
            }
        }
    }
#endif
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(ctx);
    ReleaseDC(window, dc);
    DestroyWindow(window);
#ifdef OFFLINE_CAPTURE
    puts(ok ? "Offline capture complete (no rendering)" : "Capture failed");
#else
    puts(ok ? "PASS OpenGL readback and presentation" : "FAIL OpenGL triangle");
#endif
    return ok ? 0 : 2;
}
