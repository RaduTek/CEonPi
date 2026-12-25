//
// CEonPi BSP: OpenGL ES firmware probe (gltest.exe).
//
//   gltest [-n loops]
//
// Talks to the OpenGL ES / EGL server inside the VideoCore firmware through
// vchiq.dll (VCQ1:), with hand-made messages and without a GL library:
//
//   1. opens the services KHAN, KHRN, KHHN (EGL/GL) and DISP (dispmanx);
//   2. asks DISP for the size of display 0;
//   3. creates a GLES 2.0 context and a 16x16 off-screen surface, clears it
//      to two colours in turn and reads the pixels back (1024 bytes, small
//      enough to come as a message instead of a bulk transfer);
//   4. deletes both and compares the free GPU memory.
//
// Step 3 is repeated "loops" times (default 1). Exit code 0 = all passed.
//
// The message formats are those of Raspberry Pi userland (BSD),
// interface\khronos: khrn_client_rpc.h, khrn_int_ids.h, egl_int_impl.h and
// interface\peer\vc_vchi_dispmanx_common.h. A message is an array of 32-bit
// words: the function id, then its parameters. Several calls may share one
// message.
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vchiqapi.h>

#define TIMEOUT_MS                  3000

// khrn_int_ids.h
#define EGLINTCREATESURFACE_ID      0x4000
#define EGLINTCREATEGLES20_ID       0x4002
#define EGLINTDESTROYSURFACE_ID     0x4004
#define EGLINTDESTROYGL_ID          0x4005
#define EGLINTMAKECURRENT_ID        0x4008
#define GLCLEAR_ID                  0x7006
#define GLCLEARCOLOR_ID             0x7007
#define GLFINISH_ID                 0x701B
#define GLGETERROR_ID               0x7022
#define GLREADPIXELS_ID             0x702E

#define EGL_SERVER_GL20             2           // egl_int.h
#define EGL_CONTEXT_GLES20          1           // egl_int.h OPENGL_ES_20
#define SURFACE_PBUFFER             1           // egl_client_surface.h
#define KHRN_NO_SEMAPHORE           0xFFFFFFFF
#define PLATFORM_WIN_NONE           0xFFFFFFFF
#define FORMAT_ABGR_8888            0x9428      // khrn_int_image.h
#define FORMAT_INVALID              0xFFFFFFFF

#define GL_COLOR_BUFFER_BIT         0x4000
#define GL_RGBA                     0x1908
#define GL_UNSIGNED_BYTE            0x1401

// vc_vchi_dispmanx_common.h
#define DISPMAN_DISPLAY_OPEN        8
#define DISPMAN_DISPLAY_GET_INFO    14
#define DISPMAN_DISPLAY_CLOSE       15
#define DISPMAN_NO_REPLY            0x80000000

#define SURFACE_SIZE                16
#define MAX_WORDS                   64

static HANDLE g_hDev = INVALID_HANDLE_VALUE;

static void Log(LPCWSTR pszFormat, ...)
{
    WCHAR sz[256];
    va_list args;

    va_start(args, pszFormat);
    _vsnwprintf(sz, 255, pszFormat, args);
    va_end(args);
    sz[255] = 0;

    wprintf(L"%s", sz);
    fflush(stdout);
    RETAILMSG(1, (L"gltest: %s", sz));
}

//------------------------------------------------------------------------------
// VCHIQ
//

static DWORD OpenService(DWORD dwFourCC, LPCWSTR pszName)
{
    VCHIQ_SERVICE_OPEN_IN in;
    DWORD hService = 0, cb = 0;

    in.dwFourCC = dwFourCC;
    in.wVersion = 1;
    in.wVersionMin = 1;
    if (!DeviceIoControl(g_hDev, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in),
        &hService, sizeof(hService), &cb, NULL)) {
        Log(L"service %s: REFUSED (error %u)\r\n", pszName, GetLastError());
        return 0;
    }
    Log(L"service %s: open\r\n", pszName);
    return hService;
}

static BOOL Send(DWORD hService, const void *pv, DWORD cbData)
{
    DWORD buf[(sizeof(VCHIQ_MSG_SEND_HDR) + 3) / 4 + MAX_WORDS];
    VCHIQ_MSG_SEND_HDR *pHdr = (VCHIQ_MSG_SEND_HDR *)buf;
    DWORD cb = 0;

    if (cbData > MAX_WORDS * 4) return FALSE;
    pHdr->hService = hService;
    pHdr->cbData = cbData;
    memcpy(pHdr + 1, pv, cbData);
    if (!DeviceIoControl(g_hDev, IOCTL_VCHIQ_MSG_SEND, buf, sizeof(*pHdr) + cbData,
        NULL, 0, &cb, NULL)) {
        Log(L"send failed (error %u)\r\n", GetLastError());
        return FALSE;
    }
    return TRUE;
}

// Receives one message of exactly cbWant bytes
static BOOL Recv(DWORD hService, void *pv, DWORD cbWant, LPCWSTR pszWhat)
{
    VCHIQ_MSG_RECV_IN in;
    DWORD cb = 0;

    in.hService = hService;
    in.dwTimeoutMs = TIMEOUT_MS;
    if (!DeviceIoControl(g_hDev, IOCTL_VCHIQ_MSG_RECV, &in, sizeof(in), pv, cbWant,
        &cb, NULL)) {
        Log(L"%s: no answer (error %u, message size %u, expected %u)\r\n", pszWhat,
            GetLastError(), cb, cbWant);
        return FALSE;
    }
    if (cb != cbWant) {
        Log(L"%s: answer of %u bytes, expected %u\r\n", pszWhat, cb, cbWant);
        return FALSE;
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// General commands: free GPU memory
//

static void GpuMemory(LPCWSTR pszWhen, char *pszOut, DWORD cchOut)
{
    static const char s_szCmd[] = "get_mem reloc";
    VCHIQ_SERVICE_OPEN_IN open;
    VCHIQ_MSG_RECV_IN in;
    DWORD hService = 0, cb = 0;
    BYTE reply[256];

    strcpy(pszOut, "?");
    open.dwFourCC = VCHIQ_FOURCC('G', 'C', 'M', 'D');
    open.wVersion = 1;
    open.wVersionMin = 1;
    if (!DeviceIoControl(g_hDev, IOCTL_VCHIQ_SERVICE_OPEN, &open, sizeof(open),
        &hService, sizeof(hService), &cb, NULL)) return;
    in.hService = hService;
    in.dwTimeoutMs = TIMEOUT_MS;
    if (Send(hService, s_szCmd, sizeof(s_szCmd)) &&
        DeviceIoControl(g_hDev, IOCTL_VCHIQ_MSG_RECV, &in, sizeof(in), reply,
            sizeof(reply) - 1, &cb, NULL) && cb > 4) {
        reply[cb] = 0;
        _snprintf(pszOut, cchOut - 1, "%s", (const char *)reply + 4);
        pszOut[cchOut - 1] = 0;
        strtok(pszOut, "\r\n");
    }
    DeviceIoControl(g_hDev, IOCTL_VCHIQ_SERVICE_CLOSE, &hService, sizeof(hService),
        NULL, 0, &cb, NULL);
    Log(L"GPU memory %s: %S\r\n", pszWhen, pszOut);
}

//------------------------------------------------------------------------------
// Dispmanx
//

static BOOL TestDisplay(DWORD hDisp)
{
    DWORD msg[2], hDisplay = 0;
    DWORD info[5];      // response, width, height, transform, input format

    msg[0] = DISPMAN_DISPLAY_OPEN;
    msg[1] = 0;
    if (!Send(hDisp, msg, sizeof(msg)) ||
        !Recv(hDisp, &hDisplay, sizeof(hDisplay), L"display open")) return FALSE;
    if (hDisplay == 0) {
        Log(L"display 0: cannot be opened\r\n");
        return FALSE;
    }
    msg[0] = DISPMAN_DISPLAY_GET_INFO;
    msg[1] = hDisplay;
    if (!Send(hDisp, msg, sizeof(msg)) ||
        !Recv(hDisp, info, sizeof(info), L"display info")) return FALSE;
    Log(L"display 0: %ux%u (handle 0x%x, response %d, input format %u)\r\n",
        info[1], info[2], hDisplay, info[0], info[4]);
    msg[0] = DISPMAN_DISPLAY_CLOSE | DISPMAN_NO_REPLY;
    Send(hDisp, msg, sizeof(msg));
    return info[1] != 0 && info[2] != 0;
}

//------------------------------------------------------------------------------
// OpenGL ES
//

static DWORD FloatBits(float f)
{
    DWORD dw;

    memcpy(&dw, &f, sizeof(dw));
    return dw;
}

static BOOL MakeCurrent(DWORD hGl, DWORD dwContext, DWORD dwSurface)
{
    DWORD msg[9];

    msg[0] = EGLINTMAKECURRENT_ID;
    msg[1] = GetCurrentProcessId();
    msg[2] = 0;
    msg[3] = dwContext ? EGL_SERVER_GL20 : 0;
    msg[4] = dwContext;
    msg[5] = dwSurface;
    msg[6] = dwSurface;
    msg[7] = 0;         // no OpenVG context
    msg[8] = 0;
    return Send(hGl, msg, sizeof(msg));     // no answer
}

static BOOL CallResult(DWORD hGl, const DWORD *pMsg, DWORD cWords, DWORD *pdwResult,
    LPCWSTR pszWhat)
{
    return Send(hGl, pMsg, cWords * 4) && Recv(hGl, pdwResult, sizeof(*pdwResult), pszWhat);
}

static BOOL ClearAndCheck(DWORD hGl, float r, float g, float b, BOOL fVerbose)
{
    static BYTE pixels[SURFACE_SIZE * SURFACE_SIZE * 4];
    DWORD msg[8], cbPixels = 0, dwError = 0, nBad = 0, i, c;
    int want[4];

    want[0] = (int)(r * 255.0f + 0.5f);
    want[1] = (int)(g * 255.0f + 0.5f);
    want[2] = (int)(b * 255.0f + 0.5f);
    want[3] = 255;

    msg[0] = GLCLEARCOLOR_ID;
    msg[1] = FloatBits(r);
    msg[2] = FloatBits(g);
    msg[3] = FloatBits(b);
    msg[4] = FloatBits(1.0f);
    msg[5] = GLCLEAR_ID;            // two calls in one message
    msg[6] = GL_COLOR_BUFFER_BIT;
    if (!Send(hGl, msg, 7 * 4)) return FALSE;

    memset(pixels, 0xCD, sizeof(pixels));
    msg[0] = GLREADPIXELS_ID;
    msg[1] = 0;
    msg[2] = 0;
    msg[3] = SURFACE_SIZE;
    msg[4] = SURFACE_SIZE;
    msg[5] = GL_RGBA;
    msg[6] = GL_UNSIGNED_BYTE;
    msg[7] = 4;                     // pack alignment
    if (!CallResult(hGl, msg, 8, &cbPixels, L"glReadPixels length")) return FALSE;
    if (cbPixels != sizeof(pixels)) {
        Log(L"glReadPixels: length %u, expected %u\r\n", cbPixels, sizeof(pixels));
        return FALSE;
    }
    if (!Recv(hGl, pixels, sizeof(pixels), L"glReadPixels data")) return FALSE;

    for (i = 0; i < SURFACE_SIZE * SURFACE_SIZE; i++) {
        for (c = 0; c < 4; c++) {
            if (abs((int)pixels[i * 4 + c] - want[c]) > 1) {
                nBad++;
                break;
            }
        }
    }
    msg[0] = GLGETERROR_ID;
    if (!CallResult(hGl, msg, 1, &dwError, L"glGetError")) return FALSE;

    if (fVerbose || nBad || dwError) {
        Log(L"clear to %d,%d,%d,%d: read back %u,%u,%u,%u; %u of %u pixels wrong, "
            L"glGetError 0x%x\r\n", want[0], want[1], want[2], want[3],
            pixels[0], pixels[1], pixels[2], pixels[3], nBad,
            SURFACE_SIZE * SURFACE_SIZE, dwError);
    }
    return nBad == 0 && dwError == 0;
}

static BOOL TestGl(DWORD hGl, BOOL fVerbose)
{
    DWORD msg[16], surf[4], dwContext = 0, dwResult = 0;
    BOOL fOk;

    // The server files new objects under the current process id
    if (!MakeCurrent(hGl, 0, 0)) return FALSE;

    msg[0] = EGLINTCREATEGLES20_ID;
    msg[1] = 0;                     // no shared context
    msg[2] = EGL_CONTEXT_GLES20;
    if (!CallResult(hGl, msg, 3, &dwContext, L"create context")) return FALSE;

    msg[0] = EGLINTCREATESURFACE_ID;
    msg[1] = PLATFORM_WIN_NONE;
    msg[2] = 1;                     // buffers
    msg[3] = SURFACE_SIZE;
    msg[4] = SURFACE_SIZE;
    msg[5] = FORMAT_ABGR_8888;
    msg[6] = FORMAT_INVALID;        // no depth/stencil
    msg[7] = FORMAT_INVALID;        // no mask
    msg[8] = FORMAT_INVALID;        // no multisampling
    msg[9] = 0;                     // largest pbuffer
    msg[10] = 0;                    // mipmap texture
    msg[11] = 0;                    // depth bits
    msg[12] = 0;                    // stencil bits
    msg[13] = KHRN_NO_SEMAPHORE;
    msg[14] = SURFACE_PBUFFER;
    // Answer: length (12), then width, height, surface id
    if (!Send(hGl, msg, 15 * 4) || !Recv(hGl, surf, sizeof(surf), L"create surface"))
        return FALSE;
    if (fVerbose) {
        Log(L"GLES 2.0 context %u, surface %u (%ux%u)\r\n", dwContext, surf[3],
            surf[1], surf[2]);
    }
    if (dwContext == 0 || surf[3] == 0) {
        Log(L"the server created no context or no surface\r\n");
        return FALSE;
    }

    fOk = MakeCurrent(hGl, dwContext, surf[3]) &&
        ClearAndCheck(hGl, 1.0f, 0.5f, 0.0f, fVerbose) &&
        ClearAndCheck(hGl, 0.0f, 0.25f, 1.0f, fVerbose);

    MakeCurrent(hGl, 0, 0);
    msg[0] = EGLINTDESTROYGL_ID;
    msg[1] = dwContext;
    Send(hGl, msg, 2 * 4);          // no answer
    msg[0] = EGLINTDESTROYSURFACE_ID;
    msg[1] = surf[3];
    if (!CallResult(hGl, msg, 2, &dwResult, L"destroy surface")) fOk = FALSE;
    return fOk;
}

int wmain(int argc, WCHAR *argv[])
{
    DWORD hKhan, hKhrn, hKhhn, hDisp, dwStart, dwMs;
    int nLoops = 1, i, nFailed = 0;
    char szBefore[64], szAfter[64];
    BOOL fOk = TRUE;

    for (i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-n") == 0 && i + 1 < argc) {
            nLoops = _wtoi(argv[++i]);
        } else {
            wprintf(L"usage: gltest [-n loops]\r\n");
            return 2;
        }
    }

    g_hDev = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (g_hDev == INVALID_HANDLE_VALUE) {
        Log(L"cannot open VCQ1: (error %u); is vchiq.dll in the image?\r\n",
            GetLastError());
        return 1;
    }

    GpuMemory(L"before", szBefore, sizeof(szBefore));
    hKhan = OpenService(VCHIQ_FOURCC('K', 'H', 'A', 'N'), L"KHAN");
    hKhrn = OpenService(VCHIQ_FOURCC('K', 'H', 'R', 'N'), L"KHRN");
    hKhhn = OpenService(VCHIQ_FOURCC('K', 'H', 'H', 'N'), L"KHHN");
    hDisp = OpenService(VCHIQ_FOURCC('D', 'I', 'S', 'P'), L"DISP");
    if (hKhan == 0 || hKhrn == 0 || hKhhn == 0) fOk = FALSE;
    if (hDisp == 0 || !TestDisplay(hDisp)) fOk = FALSE;

    if (hKhrn != 0) {
        dwStart = GetTickCount();
        for (i = 0; i < nLoops; i++) {
            if (!TestGl(hKhrn, i == 0)) {
                nFailed++;
                fOk = FALSE;
                break;              // the message stream may be out of step
            }
        }
        dwMs = GetTickCount() - dwStart;
        Log(L"OpenGL ES: %d of %d loops run, %d failed, %u ms\r\n",
            (i < nLoops) ? i + 1 : nLoops, nLoops, nFailed, dwMs);
    }
    GpuMemory(L"after", szAfter, sizeof(szAfter));

    CloseHandle(g_hDev);            // closes the services
    Log(L"%s\r\n", fOk ? L"PASSED" : L"FAILED");
    return fOk ? 0 : 1;
}
