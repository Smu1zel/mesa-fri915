# Fri915 OpenGL frames on Windows 7 x86

Extract the full archive to a new directory on the SX280. Install the Fri915 3.3bc KMD first. This build uses v3 submissions. Run `triangle.exe` locally on Windows 7 x86 with the desktop unobstructed. Keep the DLLs beside the executable. No system DLL replacement or ICD registration is needed.

The program requests i915 for its own process. Expect Mesa 25.1.9, renderer i915 (chipset 915G), OpenGL 2.1 and a depthless double-buffered format. It clears and draws using ordinary immediate-mode GL, with a finish between operations. Look for two D3DKMTRender lines (6 words at relocation 4 and 65 at 37) and matching Render v3 and PRB0 op=3 entries in DebugView.

Expected coverage is 1,352 pixels, center RGB near (125, 67, 63) at GL (32, 31), background (16, 32, 48), GL error zero. SwapBuffers copies the synchronized top-down 64x64 BGRA surface to a window with GDI. The probe checks the displayed center and corner, then magnifies the window 8x for 15 seconds. Red belongs at the top, blue at bottom left and green at bottom right. Occlusion can interfere with screen sampling.

## Frame tests

Run each mode from a command prompt. Leave the test window unobstructed. The tests read pixels from the window after SwapBuffers, so another window or a menu can cause a failure. Escape, close and minimize interrupt the run.

| Command | Check |
| --- | --- |
| `frames small` | 320x240 triangle |
| `frames odd` | 321x241, 1,344-byte pitch and 248 storage rows |
| `frames large` | 640x480 triangle |
| `frames quad` | 320x240 quad with two triangles in one draw batch |
| `frames spin` | Rotating 640x480 triangle for 10 seconds |
| `frames stress` | Same scene for 60 seconds |

The title bar updates once per second. Save the final frame count, duration and average FPS. The measurement includes two synchronous submissions per frame, guard checks, CPU vertex work, GDI presentation and periodic readback. The sample checks coverage, center color, the rotating red tip and agreement between the GL and window pixels.

These probes use fixed client sizes. They do not exercise live resize, depth, textures, asynchronous submission or general GL applications. Mesa reports OpenGL 2.1 even though this path supports only a subset.

## Host checks

Run `build-wgl.ps1` from this source directory after configuring build-i915 and building Fri915's render-test. The separate offline bridge preloads marker pixels for readback and swap checks. No GPU commands execute there. The build runs the KMD validator on both captures. It checks that only the LIS4 line width differs (GL 1.0, Gallium probe 0.5). The frame captures also check quad length, alternating buffers and valid packets. Only the real KMT bridge ships. The included wgl.txt is the offline trace.
