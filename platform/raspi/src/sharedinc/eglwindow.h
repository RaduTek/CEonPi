//
// eglwindow.h - options for OpenGL ES window surfaces, CEonPi
//
// Exported by libEGL.dll (BSP_GLES). A program that also has to run with
// another libEGL.dll gets the function with GetProcAddress.
//
#ifndef EGLWINDOW_H
#define EGLWINDOW_H

#ifdef __cplusplus
extern "C" {
#endif

// The desktop and the video show through where the surface is transparent.
// The colours must be premultiplied with alpha; choose an EGL config with
// EGL_ALPHA_SIZE 8.
#define EGLWINDOW_ALPHA         0x00000001

// Options for the next eglCreateWindowSurface with this window. The surface
// always has cx * cy pixels (up to 2048 each) and the display scales it to the
// client area; 0, 0 = the size of the client area, as without this call.
// FALSE: bad parameter (ERROR_INVALID_PARAMETER) or the window already has a
// surface (ERROR_BUSY).
BOOL WINAPI EglSetWindowOptions(HWND hWnd, int cx, int cy, DWORD dwFlags);
typedef BOOL (WINAPI *PFN_EGLSETWINDOWOPTIONS)(HWND hWnd, int cx, int cy, DWORD dwFlags);

#ifdef __cplusplus
}
#endif

#endif
