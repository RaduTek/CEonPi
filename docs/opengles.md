# OpenGL ES 2.0 (VideoCore IV)

`libEGL.dll` and `libGLESv2.dll` give Windows CE programs EGL 1.4 and OpenGL ES 2.0 on the Pi's
GPU. The OpenGL ES implementation itself is in the VideoCore firmware (`start.elf`); the DLLs send
it the calls through `vchiq.dll`.

**State:** window and off-screen (pbuffer) surfaces work, also while a video plays. Bitmaps
(pixmap surfaces) are refused.

## Using it

- Catalog items: "OpenGL ES 2.0 (VideoCore)" (`BSP_GLES`, `Device Drivers\Display Options`), needs
  "VideoCore VCHIQ interface" (`BSP_VCHIQ`); "OpenGL ES tests" (`BSP_GLESTEST`).
- The card needs the full `start.elf`; `start_cd.elf` (`gpu_mem=16`) has no OpenGL ES.
- Programs use Microsoft's headers `EGL\egl.h` and `GLES2\gl2.h` (`public\common\sdk\inc`) and link
  `libEGL.lib` and `libGLESv2.lib`. Extension functions come from `eglGetProcAddress`.
- `eglGetDisplay` accepts any display argument. `EGL_NO_DISPLAY` means that `VCQ1:` or the
  firmware's services could not be opened; the debug output says which.
- End a thread's use with `eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)` or
  `eglReleaseThread`: a context that is still current is not deleted.

Windows (`eglCreateWindowSurface` with an `HWND`, also a child window):

- The picture is a display plane above the desktop, the video and the UI plane of `vc4disp`
  (layer -123, see `docs/overlay.md`), laid over the client area. It is opaque: alpha in the
  surface is ignored. The mouse pointer stays visible above it.
- It follows the window when it moves, changes its size (the surface takes the new size at the next
  `eglSwapBuffers`), is hidden or destroyed, and is cut at the screen edges.
- **It covers menus, dialogs and other windows in front of a part of the window.** Only when the
  whole window is behind others it disappears (checked every 50 ms at five points).
- The pixels are not in the desktop's memory: GDI and agent screenshots show what GDI drew there.
- `eglSwapBuffers` waits for the display (60 frames/s); `eglSwapInterval(dpy, 0)` turns that off.
- Up to 2048x2048 pixels and 16 windows per process.

Behaviour of the firmware to know about:

- **Shaders are compiled when the program is linked.** `GL_COMPILE_STATUS` is always 1 and the
  shader log always says "Compiled"; check `GL_LINK_STATUS` and `glGetProgramInfoLog`.
- Textures up to 2048x2048; other sizes than powers of two and `GL_EXT_texture_format_BGRA8888`
  are supported.
- Uploads are copies (about 0.4 GB/s on a Pi 3, 0.14 GB/s on a Pi 1 for 1 MB): upload pictures
  once, not per frame.

## Tests

- `glestest.exe [-n loops] [-hold]`: draws through the two DLLs, reads back and compares every
  pixel (triangle, gradient, blending, textures, buffers, errors, two threads). Exit code 0 =
  passed. `-hold` takes 20 MB of GPU memory and waits to be killed.
- `glestest.exe -window [-seconds n]`: a window that is moved, resized, clipped, hidden and covered,
  with coloured corners. Watch the HDMI output (`bench.py capture --seconds 34 file.ts`).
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
| `glestest` | `glestest.exe` |

All state is in `libEGL.dll`. Names and ordinals of both DLLs are those of Microsoft's stubs in
`public\common\oak\OpenX`, so programs built against the stubs work.

- **Calls** are collected per thread (4080 bytes) and sent as one message to the service `KHRN`;
  calls that return something wait for the answer. Data above 2032 bytes goes as a bulk transfer.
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

- A process cannot end while one of its threads waits in `IOCTL_VCHIQ_MSG_RECV`: never use
  `INFINITE` in a background thread.
- The client is compiled as C++ (`-TP`): the CE C compiler only knows C89.
- CE makes a DLL's import library in a pass of its own, which finds exports only in the DLL's
  objects and `SOURCELIBS`; exports from a library in `TARGETLIBS` fail there with LNK2001.
- With `BSP_XRPLUGIN_OPENGL` (Silverlight's OpenGL renderer) `common.bib` already lists the two
  DLLs; `platform.bib` then leaves them out.
