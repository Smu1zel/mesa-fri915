# Fri915 first OpenGL triangle

Extract the full archive to a new directory on the SX280. Install the Fri915 3.3a KMD first. The older validator rejects the native GL line width. Run `triangle.exe` locally on Windows 7 x86 with the desktop unobstructed. Keep the DLLs beside the executable. No system DLL replacement or ICD registration is needed.

The program requests i915 for its own process. Expect Mesa 25.1.9, renderer i915 (chipset 915G), OpenGL 2.1 and a depthless double-buffered format. It clears and draws using ordinary immediate-mode GL, with a finish between operations. Look for two D3DKMTRender lines (6 words at relocation 4 and 65 at 37) and matching Render v2 and PRB0 op=3 entries in DebugView.

Expected coverage is 1,352 pixels, center RGB near (125, 67, 63) at GL (32, 31), background (16, 32, 48), GL error zero. SwapBuffers copies the synchronized top-down 64x64 BGRA surface to a window with GDI. The probe checks the displayed center and corner, then magnifies the window 8x for 15 seconds. Red belongs at the top, blue at bottom left and green at bottom right. Occlusion can interfere with screen sampling.

This build targets this single draw. Additional sizes, depth, textures, repeated swaps and general GL applications are untested or unsupported. The reported GL version does not guarantee full support.

## Host checks

Run `build-wgl.ps1` from this source directory after configuring build-i915 and building Fri915's render-test. The separate offline bridge preloads two marker pixels for readback and swap checks. No GPU commands execute there. The build runs the KMD validator on both captures. It checks that only the LIS4 line width differs (GL 1.0, Gallium probe 0.5). Only the real KMT bridge ships. The included wgl.txt is the offline trace.
