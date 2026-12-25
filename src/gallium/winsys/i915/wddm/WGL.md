# Fri915 OpenGL frames on Windows 7 x86

Extract the full archive to a new directory on the SX280. Keep the verified Fri915 3.3bc KMD installed. This build uses v3 submissions. Run `triangle.exe` locally on Windows 7 x86 with the desktop unobstructed. Keep the DLLs beside the executable. No system DLL replacement or ICD registration is needed.

The program requests i915 for its own process. Expect Mesa 25.1.9, renderer i915 (chipset 915G), OpenGL 2.1 and a depthless double-buffered format. It clears and draws using ordinary immediate-mode GL, with a finish between operations. Look for two D3DKMTRender lines (6 words at relocation 4 and 65 at 37) and matching Render v3 and PRB0 op=3 entries in DebugView.

Expected coverage is 1,352 pixels, center RGB near (125, 67, 63) at GL (32, 31), background (16, 32, 48), GL error zero. SwapBuffers copies the synchronized top-down 64x64 BGRA surface to a window with GDI. The probe checks the displayed center and corner, then magnifies the window 8x for 15 seconds. Red belongs at the top, blue at bottom left and green at bottom right. Occlusion can interfere with screen sampling.

## Performance diagnostics

Run `bench.cmd` from a writable extracted directory at the SX280 console. It logs to a new timings-*.txt file. Leave the window unobstructed. The script runs the 10-second spin check, then four five-second passes each at 320x240 and 640x480. A stationary or blank window during render-only passes is expected. Escape or minimizing interrupts the run.

For individual runs use `frames bench` for the suite or one command below. Append `small` for 320x240. The default is 640x480.

| Command | Timed work |
| --- | --- |
| `frames full` | Synchronous clear and rotating draw, then SwapBuffers |
| `frames render` | The same two submissions to the back buffer without swapping |
| `frames noscan` | Render-only with CPU guard comparisons suspended during timing |
| `frames present` | Repeated SwapBuffers of two pre-rendered, identical buffers without new draws |

Warmup, readback verification and console output are outside the timed intervals. During noscan the KMD still validates every batch and the bridge waits for each completion. Scanning resumes for an untimed verification submission. Full and present count actual SetDIBitsToDevice calls. The probe fails on unexpected submission, presentation, completion-lock or scan counts.

Compare milliseconds per frame. Full minus render estimates presentation overhead, including switching buffers. Present measures that path independently. Render minus noscan estimates the cost of CPU guard comparisons. Timings are nested. GDI is part of swap, and D3DKMTRender, locks, guard comparisons and unlocks are already in the frame times. Each lock line reports calls, mean and maximum elapsed milliseconds per lock, total busy retries and time asleep per frame. Sleep is included in lock time. These CPU wall times include waiting and do not directly measure GPU execution.

Spin and stress time the normal application including periodic verification. Readback deadlines advance independently of the title counter. The first two frames are checked, then roughly one per second. A long stall can skip missed intervals. The summary includes the check count and average glReadPixels duration.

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
