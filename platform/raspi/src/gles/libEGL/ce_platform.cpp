//
// ce_platform.cpp - platform layer of the OpenGL ES client and DllMain of
// libEGL.dll, CEonPi. The counterpart of upstream's
// common\linux\khrn_client_platform_linux.c.
//
// Off-screen (pbuffer) surfaces only so far: windows and bitmaps are refused
// with EGL_BAD_NATIVE_WINDOW / EGL_BAD_NATIVE_PIXMAP.
//
#include "interface/khronos/common/khrn_client_platform.h"
#include "interface/khronos/common/khrn_client.h"
#include "interface/khronos/common/khrn_client_rpc.h"
#include "ce_egl.h"

HINSTANCE g_hInstance;

extern bool client_process_attach();
extern bool client_thread_attach();
extern void client_thread_detach(void *dummy);

extern "C" void KhrnCeLog(const char *pszFormat, ...)
{
    char sz[256];
    va_list args;

    va_start(args, pszFormat);
    _vsnprintf(sz, sizeof(sz) - 1, pszFormat, args);
    va_end(args);
    sz[sizeof(sz) - 1] = 0;
    RETAILMSG(1, (L"libEGL: %S", sz));
}

//------------------------------------------------------------------------------
// Process and threads
//

extern "C" BOOL WINAPI DllMain(HANDLE hInstance, DWORD dwReason, LPVOID)
{
    switch (dwReason) {
    case DLL_PROCESS_ATTACH:
        g_hInstance = (HINSTANCE)hInstance;
        // TLS slot and mutexes only; the device is opened by eglGetDisplay
        return client_process_attach();

    case DLL_THREAD_DETACH:
        if (vcos_tls_get(client_tls) != NULL) client_thread_detach(NULL);
        break;

    // Nothing at DLL_PROCESS_DETACH: once in use the DLL stays until the
    // process ends (ce_rpc.cpp), and vchiq.dll then closes the services,
    // which makes the firmware free everything
    }
    return TRUE;
}

// The state is created by the first call on a thread
void *platform_tls_get(PLATFORM_TLS_T tls)
{
    void *pv = vcos_tls_get(tls);

    if (pv == NULL) {
        client_thread_attach();
        pv = vcos_tls_get(tls);
    }
    return pv;
}

void *platform_tls_get_check(PLATFORM_TLS_T tls)
{
    return platform_tls_get(tls);
}

void platform_hint_thread_finished(void) {}
void platform_maybe_free_process(void) {}
void platform_init_rpc(struct CLIENT_THREAD_STATE *) {}
void platform_term_rpc(struct CLIENT_THREAD_STATE *) {}

void platform_client_lock(void)
{
    platform_mutex_acquire(&client_mutex);
}

void platform_client_release(void)
{
    platform_mutex_release(&client_mutex);
}

uint64_t khronos_platform_get_process_id(void)
{
    return GetCurrentProcessId();
}

// name: process id (2 words) and number. An existing one is opened, whatever
// its count.
KHR_STATUS_T khronos_platform_semaphore_create(PLATFORM_SEMAPHORE_T *sem, int name[3], int count)
{
    WCHAR sz[64];

    wsprintf(sz, L"KhanSemaphore%08x%08x%08x", name[0], name[1], name[2]);
    *sem = CreateSemaphore(NULL, count, 0x7FFFFFFF, sz);
    return (*sem != NULL) ? KHR_SUCCESS : VCOS_ENOMEM;
}

//------------------------------------------------------------------------------
// Memory
//

void *khrn_platform_malloc(size_t size, const char *)
{
    return malloc(size);
}

void khrn_platform_free(void *v)
{
    free(v);
}

uint32_t platform_memcmp(const void *a, const void *b, size_t cb)
{
    return memcmp(a, b, cb);
}

void platform_memcpy(void *pDest, const void *pSrc, size_t cb)
{
    memcpy(pDest, pSrc, cb);
}

//------------------------------------------------------------------------------
// Display, windows, bitmaps
//

// Applications pass EGL_DEFAULT_DISPLAY or a device context; there is one
// display
EGLDisplay khrn_platform_set_display_id(EGLNativeDisplayType)
{
    return CeRpcOpen() ? (EGLDisplay)1 : EGL_NO_DISPLAY;
}

uint32_t platform_get_handle(EGLDisplay, EGLNativeWindowType)
{
    return PLATFORM_WIN_NONE;
}

void platform_get_dimensions(EGLDisplay, EGLNativeWindowType, uint32_t *width, uint32_t *height,
    uint32_t *swapchain_count)
{
    *width = 0;
    *height = 0;
    *swapchain_count = 0;
}

uint32_t khrn_platform_get_window_position(EGLNativeWindowType)
{
    return 0;
}

void platform_surface_update(uint32_t) {}
void platform_destroy_winhandle(void *, uint32_t) {}
void platform_dequeue(EGLDisplay, EGLNativeWindowType) {}
void egl_gce_win_change_image(void) {}

uint32_t platform_get_color_format(uint32_t format)
{
    return format;
}

bool platform_get_pixmap_info(EGLNativePixmapType, KHRN_IMAGE_WRAP_T *)
{
    return false;
}

bool platform_match_pixmap_api_support(EGLNativePixmapType, uint32_t)
{
    return false;
}

void khrn_platform_release_pixmap_info(EGLNativePixmapType, KHRN_IMAGE_WRAP_T *) {}
void platform_retrieve_pixmap_completed(EGLNativePixmapType) {}
void platform_send_pixmap_completed(EGLNativePixmapType) {}
void khrn_platform_bind_pixmap_to_egl_image(EGLNativePixmapType, EGLImageKHR, bool) {}
void khrn_platform_unbind_pixmap_from_egl_image(EGLImageKHR) {}

// Broadcom's images shared between processes: not supported
extern "C" bool platform_use_global_image_as_egl_image(uint32_t, uint32_t, EGLNativePixmapType,
    EGLint *error)
{
    *error = EGL_BAD_PARAMETER;
    return false;
}

extern "C" void platform_acquire_global_image(uint32_t, uint32_t) {}
extern "C" void platform_release_global_image(uint32_t, uint32_t) {}

extern "C" void platform_get_global_image_info(uint32_t, uint32_t, uint32_t *pixel_format,
    uint32_t *width, uint32_t *height)
{
    if (pixel_format != NULL) *pixel_format = 0;
    if (width != NULL) *width = 0;
    if (height != NULL) *height = 0;
}

void platform_get_pixmap_server_handle(EGLNativePixmapType, uint32_t *handle)
{
    handle[0] = 0;
    handle[1] = 0;
}
