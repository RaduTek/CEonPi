# OpenGL ES 2.0 (VideoCore IV)

`libEGL.dll` and `libGLESv2.dll` give Windows CE programs EGL 1.4 and OpenGL ES 2.0 on the Pi's
GPU. The OpenGL ES implementation itself is in the VideoCore firmware (`start.elf`); the DLLs send
it the calls through `vchiq.dll`.

**State:** window and off-screen (pbuffer) surfaces work, also while a video plays. Bitmaps
(pixmap surfaces) are refused.

## Using it

- Catalog items: "OpenGL ES 2.0 (VideoCore)" (`BSP_GLES`, `Device Drivers\Display Options`), needs
  "VideoCore VCHIQ interface" (`BSP_VCHIQ`); "Silverlight for Windows Embedded on OpenGL ES"
  (`BSP_XRPLUGIN_OPENGL`, see below); "Gears demo" (`BSP_GLXGEARS`); "OpenGL ES tests"
  (`BSP_GLESTEST`).
- The OpenGL ES server is in `start.elf`. The firmware's cut-down version (`start_cd.elf`) has none.
- GPU memory: with `BSP_GLES` the build adds `gpu_mem_256=96`, `gpu_mem_512=96` (Pi 1) and
  `gpu_mem_1024=128` (Pi 3) to the card's `config.txt` (`mksdcard.ps1`; by RAM size, the same for both
  BSPs), unless that file sets `gpu_mem` itself; the environment variable
  `BSP_GPUMEM` (MB, e.g. in an OS design's `postWINCE.bat`) sets another size. With the firmware's default
  split (64 MB, 76 MB) OpenGL ES and a 1080p video do not fit together: on the Pi 1 the second one
  failed (`eglGetError` 0x3003, or a black video), on the Pi 3 the decoder stopped with `vcvdec:
  decoder ERROR event ... status ENOSPC` next to a program with 10 to 20 MB of textures. It costs
  Windows CE 32 MB on the Pi 1 and 52 MB on the Pi 3. `gltest` prints the free GPU memory.
- Programs use Microsoft's headers `EGL\egl.h` and `GLES2\gl2.h` (`public\common\sdk\inc`) and link
  `libEGL.lib` and `libGLESv2.lib`. Extension functions come from `eglGetProcAddress`.
- **An SDK made by Platform Builder does not contain them** (its sysgen step leaves the `EGL` and `GLES2`
  headers and the two libraries out). For a Visual Studio project copy `EGL`, `GLES2` and
  `khronos_types.h` from `public\common\sdk\inc` and the libraries from
  `public\common\sdk\lib\<cpu>\retail`; untested so far.
- `eglGetDisplay` accepts any display argument. `EGL_NO_DISPLAY` means that `VCQ1:` or the
  firmware's services could not be opened; the debug output says which.
- End a thread's use with `eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)` or
  `eglReleaseThread`: a context that is still current is not deleted.

Windows (`eglCreateWindowSurface` with an `HWND`, also a child window):

- The picture is a display plane above the desktop, the video and the UI plane of `vc4disp`
  (layer -123, see `docs/overlay.md`), laid over the client area. It is opaque: alpha in the
  surface is ignored, unless the program asks for it (below). The mouse pointer stays visible above it.
- It follows the window when it moves, changes its size (the surface takes the new size at the next
  `eglSwapBuffers`), is hidden or destroyed, and is cut at the screen edges.
- **It covers menus, dialogs and other windows in front of a part of the window.** Only when the
  whole window is behind others it disappears (checked every 50 ms at five points).
- The pixels are not in the desktop's memory: GDI and agent screenshots show what GDI drew there.
- `eglSwapBuffers` waits for the display (60 frames/s); `eglSwapInterval(dpy, 0)` turns that off, up
  to about 200 frames/s (see Traps).
- Up to 2048x2048 pixels and 16 windows per process.

Transparent and scaled windows, for a user interface over video: call `EglSetWindowOptions(hWnd, cx, cy,
flags)` (`src\sharedinc\eglwindow.h`, exported by `libEGL.dll`) before `eglCreateWindowSurface`.

- `cx`, `cy`: the surface always has this size and the display scales it to the client area, at no cost for
  the GPU (1280x720 on a 1920x1080 screen has 2.25 times fewer pixels to draw). 0, 0 = the client area.
- `EGLWINDOW_ALPHA`: the desktop and the video show through by the alpha of each pixel. The colours must be
  premultiplied (`glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA)`); choose a config with `EGL_ALPHA_SIZE` 8.
- The options are for the next surface of that window only. Without the call nothing changes.

Behaviour of the firmware to know about:

- **Shaders are compiled when the program is linked.** `GL_COMPILE_STATUS` is always 1 and the
  shader log always says "Compiled"; check `GL_LINK_STATUS` and `glGetProgramInfoLog`.
- Textures up to 2048x2048; other sizes than powers of two and `GL_EXT_texture_format_BGRA8888`
  are supported.
- Uploads are copies (about 0.4 GB/s on a Pi 3, 0.14 GB/s on a Pi 1 for 1 MB): upload pictures
  once, not per frame.

## Gears demo

`glxgears.exe [-fullscreen] [-novsync] [-aa] [-seconds n]`, a port of es2gears, with a shortcut in
Programs. Arrow keys turn the gears, F11 or a double click switches to full screen, Esc ends it. The
frame rate is in the title bar.

## Silverlight for Windows Embedded

With "Silverlight for Windows Embedded on OpenGL ES" the runtime draws through Microsoft's own renderer
(`XRRendererOpenGL.dll`, in the image as `xamlrenderplugin.dll`), unchanged. Without it, Silverlight
draws in software. The item adds the runtime (`SYSGEN_XAML_RUNTIME`) to the image.

`slbench.exe`, 24 moving translucent tiles in a 1280x720 window on a Pi 3:

| Renderer | Updates/s | CPU load (100 % = one core) |
|---|---|---|
| software | 17 | 303 % |
| OpenGL ES | 47 | 80 % |

On a Pi 1, OpenGL ES (software was not measured):

| Tiles | Updates/s | Pictures shown/s | CPU load |
|---|---|---|---|
| 8 | 45 | 61 | 85 % |
| 24 | 23 | 44 to 47 | 100 % |

`slbench` counts updates of the animation, which the runtime makes in the program's thread, at most about
47 a second. Another thread draws, so the number of pictures shown is a different one. `CacheMode="BitmapCache"` made no difference to
tiles that only move.

## Performance

`glesbench` on a Pi 3: a 1280x720 window with n blended quads of
200x200 pixels, scaled from 256x256 textures.

| Quads | Alone | While 1080p H.264 plays |
|---|---|---|
| 50 | 60 frames/s (105 without waiting for the display) | 60 |
| 80 | 60 (69) | 60 |
| 100 | 56 (56) | 57 |

The GPU's fill rate is the limit: 100 quads paint the window four times over. The video kept its
quality (picture match 0.98 to 0.99 in the playback test). The calls cost about 14 % of one core.

On a Pi 1 (`gpu_mem=96`):

| Quads | Alone | While 1080p H.264 plays |
|---|---|---|
| 50 | 60 frames/s (87), CPU about 30 % | 50, CPU 97 % |
| 100 | 46, CPU 30 % | 34 to 38, CPU 94 to 98 % |

**With both, the Pi 1 is out of CPU time and the video suffers** (100 quads: only 72 % of the pictures
matched in the playback test, which wants more). The capture card also often stopped delivering
data in these runs, never with the video alone; the reason is unknown.

## Tests

- `glestest.exe [-n loops] [-hold]`: draws through the two DLLs, reads back and compares every
  pixel (triangle, gradient, blending, textures, buffers, errors, two threads). Exit code 0 =
  passed. `-hold` takes 20 MB of GPU memory and waits to be killed.
- `glestest.exe -window [-seconds n]`: a window that is moved, resized, clipped, hidden and covered,
  with coloured corners. Watch the HDMI output (`bench.py capture --seconds 34 file.ts`).
  `-stage n` runs one step only, `-fps n` limits the frame rate. `-overlay [cx cy]` instead of `-window`
  does the same with a transparent surface of a fixed size.
- `glesbench.exe [-quads n] [-size w h] [-pos x y] [-seconds n] [-noupload]`: the frame rates above,
  the longest frame, the CPU load and texture upload speeds.
- `slbench.exe [-tiles n] [-seconds n]`: the Silverlight animation above.
- `gltest.exe [-n loops] [-nobulk] [-stuck]`: the firmware interface below the DLLs, with
  hand-made messages, and the bulk transfers of `vchiq.dll`. Prints the free GPU memory.

## How it works

Source `platform\raspi\src\gles` (junction `src\gles` in each BSP; origin, licence and the changes to
upstream files in its `README.txt`):

| Folder | Result |
|---|---|
| `interface\khronos` | Broadcom's client library (Raspberry Pi userland, BSD), `khrn_*.lib` |
| `libEGL` | `libEGL.dll`: the client plus our layers `ce_rpc.cpp` (calls over `VCQ1:`), `ce_platform.cpp` (threads, DllMain) and `ce_window.cpp` (windows) |
| `libGLESv2` | `libGLESv2.dll`: jump stubs to `libEGL.dll`'s `khrn_gl*` functions |
| `glestest`, `glesbench`, `slbench`, `glxgears` | the programs above |

All state is in `libEGL.dll`. Names and ordinals of both DLLs are those of Microsoft's stubs in
`public\common\oak\OpenX`, so programs built against the stubs work.

- **Calls** are collected per thread (4080 bytes) and sent as one message to the service `KHRN`;
  calls that return something wait for the answer. Data above 2032 bytes goes as a bulk transfer.
- **`glGetError`** asks the firmware only if a call that can fail was sent since the last clean answer
  (`ce_rpc.cpp`). Microsoft's Silverlight renderer calls it after every call, and each question costs
  two thread switches: about 160 a frame with 24 tiles. In a process with `xamlrenderplugin.dll`
  the drawing calls are therefore checked once per frame and **their errors are reported late**; calls
  that allocate or compile are still checked at once. All other programs get exact answers.
- **`KHAN`** carries semaphore commands from the firmware, executed by a thread of `libEGL.dll`.
  That thread is why the DLL stays loaded until the process ends once it was used.
- **Windows:** each has a dispmanx element, made through the firmware's `DISP` service; its handle
  is the "native window" the firmware draws to. A thread of `libEGL.dll` (50 ms, only while there are
  windows) and `eglSwapBuffers` keep its position, size and visibility up to date.
- **Client id:** `vchiq.dll` announces the process id for each service; the firmware keeps the
  objects of different processes apart by it.
- **Crashes:** when a process ends, `vchiq.dll` closes its services and the firmware frees its
  objects (tested by killing a program that holds 20 MB, 50 times).
- If the firmware stops answering for 30 s, OpenGL ES stops working in that process: calls are
  dropped, results read as 0.

## Traps

- **The firmware ignores the opacity of an element with per-pixel alpha**, so opacity 0 does not hide it
  (and with the "mix" flag it tints the picture). `ce_window.cpp` hides such a window by moving its
  element below the opaque desktop (layer -128). Without the "premultiplied" flag edges get a dark outline.
- A process cannot end while one of its threads waits in `IOCTL_VCHIQ_MSG_RECV`: never use
  `INFINITE` in a background thread.
- **Do not swap a window without a limit.** At about 1700 swaps a second the firmware now and then lost
  an update of `vc4disp`'s video plane, and the last video picture stayed on the screen until a
  reboot. `ce_window.cpp` keeps 4 ms between two swaps (`SWAP_MIN_MS`); 800 a second was still clean.
- Microsoft's Silverlight renderer imports the two DLLs by ordinal: never renumber the `.def` files.
- The client is compiled as C++ (`-TP`): the CE C compiler only knows C89.
- CE makes a DLL's import library in a pass of its own, which finds exports only in the DLL's
  objects and `SOURCELIBS`; exports from a library in `TARGETLIBS` fail there with LNK2001.
- With `BSP_XRPLUGIN_OPENGL` (Silverlight's OpenGL renderer) `common.bib` already lists the two
  DLLs; `platform.bib` then leaves them out.
