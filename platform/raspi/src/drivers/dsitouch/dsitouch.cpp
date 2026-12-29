//
// dsitouch.cpp - touch screen of a DSI display (Raspberry Pi 7" display and
// compatible panels), read through the VideoCore firmware
// (src\drivers\dsitouch, dsitouch.dll). See docs\dsidisplay.md.
//
// The touch controller (FT5406 type) sits on the display's own I2C bus,
// which only the firmware drives. When the firmware finds the display at
// boot it copies the controller's registers into a memory buffer about 60
// times a second. This driver gives the firmware that buffer (property tag
// SET_TOUCHBUF; older firmware: GET_TOUCHBUF returns the firmware's own),
// polls it and reports the first finger to the CE 7 touch stream MDD
// (tchstreammdd.lib) as calibrated samples in screen pixels, so no touch
// calibration is needed.
//
// Buffer layout and handshake: the firmware interface as the Raspberry Pi
// Linux driver uses it (raspberrypi-ts.c, GPL, read as documentation only):
//   byte 0 device mode, 1 gesture id, 2 number of points (0..10), then 10
//   points of 6 bytes each: xh xl yh yl pressure area, with
//     x = (xh & 0x0F) << 8 | xl        y = (yh & 0x0F) << 8 | yl
//     touch id = yh >> 4               event = xh >> 6
//   (event 0 down, 1 up, 2 contact, 3 none; 0 and 2 mean "touching").
//   After reading, the driver writes 99 into the point count; the firmware
//   overwrites it with 0..10 when it has copied the controller again.
//
#include <windows.h>
#include <types.h>
#include <ceddk.h>
#include <devload.h>
#include <pkfuncs.h>
#include <pm.h>
#include <tchstream.h>
#include <tchstreamddsi.h>
#include <image_cfg.h>
#include <raspi_rotate.h>

//------------------------------------------------------------------------------
// Firmware property tags (frame buffer group, allowed by the OAL's
// IOCTL_HAL_MY_MAILBOX_PROPERTY)
//
#define FW_TAG_GET_PHYS_SIZE    0x00040003  // out: width, height (pixels)
#define FW_TAG_GET_TOUCHBUF     0x0004000F  // out: bus address, 0 = no touch
#define FW_TAG_SET_TOUCHBUF     0x0004801F  // in: bus address; out: 0 = OK
#define FW_TAG_RESPONSE         0x80000000

//------------------------------------------------------------------------------
// Touch buffer
//
#define TS_MAX_POINTS           10
#define TS_POINT_SIZE           6
#define TS_POINTS_OFFSET        3
#define TS_REGS_SIZE            (TS_POINTS_OFFSET + TS_POINT_SIZE * TS_MAX_POINTS)
#define TS_NPOINTS_OFFSET       2
#define TS_NPOINTS_INVALID      99
#define TS_EVENT_DOWN           0
#define TS_EVENT_CONTACT        2

// Calibrated samples are in 1/4 pixels (tchproxy's SUBPIXEL_ACCURACY)
#define TS_SUBPIXEL             4

//------------------------------------------------------------------------------
// Registry (HKLM\Drivers\Touch\Dsi; Priority256 is in Drivers\Touch, where
// tchproxy reads it too) and defaults
//
#define REG_DSI_SUBKEY          L"Dsi"
#define REG_POLL_MS             L"PollMs"
#define REG_PANEL_WIDTH         L"PanelWidth"
#define REG_PANEL_HEIGHT        L"PanelHeight"
#define REG_SWAP_XY             L"SwapXY"
#define REG_FLIP_X              L"FlipX"
#define REG_FLIP_Y              L"FlipY"
#define REG_BUS_OFFSET          L"BusOffset"
#define REG_LOG_TOUCHES         L"LogTouches"

#define DEFAULT_POLL_MS         17          // the firmware's ~60 Hz
#define DEFAULT_PANEL_WIDTH     800
#define DEFAULT_PANEL_HEIGHT    480
#define NO_DATA_WARN_MS         3000
#define DETECT_MS               500         // DsiTouchPddInit: wait for a panel

typedef struct {
    DWORD                       hMddContext;
    PFN_TCH_MDD_REPORTSAMPLESET pfnReport;

    // Registry
    DWORD   dwPollMs;
    DWORD   dwPanelWidth;
    DWORD   dwPanelHeight;
    DWORD   fSwapXY;
    DWORD   fFlipX;
    DWORD   fFlipY;
    DWORD   dwBusOffset;
    DWORD   dwPriority;
    DWORD   dwLogTouches;

    // Clockwise turn of the picture against the sensor, in 90 degree steps
    DWORD   dwRotation;

    // Desktop size (the firmware's physical display size)
    DWORD   dwScreenWidth;
    DWORD   dwScreenHeight;

    // The buffer the firmware writes
    volatile BYTE *pRegs;
    BOOL    fMapped;                    // the firmware's own buffer, mapped

    // Poll thread
    HANDLE  hThread;
    HANDLE  hStop;
    volatile BOOL fPaused;              // D3/D4
    CEDEVICE_POWER_STATE dx;
    DWORD   dwSampleRate;

    // Touch state (poll thread only)
    BOOL    fDown;
    DWORD   dwId;
    INT     xLast;
    INT     yLast;
} DSITOUCH;

static DSITOUCH g_ts;

//------------------------------------------------------------------------------
// One firmware property tag with up to two value words. *pfAnswered tells
// whether the firmware marked the tag as answered.
//
static BOOL FwProperty(DWORD dwTag, DWORD cWords, DWORD *pdwValues, BOOL *pfAnswered)
{
    DWORD adw[3 + 2];
    DWORD cb, cbOut = 0, i;

    if (cWords > 2)
        return FALSE;
    adw[0] = dwTag;
    adw[1] = cWords * sizeof(DWORD);
    adw[2] = 0;
    for (i = 0; i < cWords; i++)
        adw[3 + i] = pdwValues[i];
    cb = (3 + cWords) * sizeof(DWORD);

    if (!KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, adw, cb, adw, cb, &cbOut))
        return FALSE;

    *pfAnswered = (adw[2] & FW_TAG_RESPONSE) != 0;
    for (i = 0; i < cWords; i++)
        pdwValues[i] = adw[3 + i];
    return TRUE;
}

static DWORD RegDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwValue, dwType, cb = sizeof(dwValue);

    if ((hKey != NULL) &&
        (RegQueryValueEx(hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue, &cb) == ERROR_SUCCESS) &&
        (dwType == REG_DWORD))
        return dwValue;
    return dwDefault;
}

static void ReadRegistry(LPCTSTR pszActiveKey)
{
    HKEY hDevKey = OpenDeviceKey(pszActiveKey);
    HKEY hKey = NULL;

    g_ts.dwPriority    = RegDword(hDevKey, TOUCH_IST_THREAD_PRIORITY_KEY_TEXT,
                                  DEFAULT_TOUCH_IST_PRIORITY256);
    if (hDevKey != NULL) {
        if (RegOpenKeyEx(hDevKey, REG_DSI_SUBKEY, 0, 0, &hKey) != ERROR_SUCCESS)
            hKey = NULL;
        RegCloseKey(hDevKey);
    }

    g_ts.dwPollMs      = RegDword(hKey, REG_POLL_MS, DEFAULT_POLL_MS);
    g_ts.dwPanelWidth  = RegDword(hKey, REG_PANEL_WIDTH, DEFAULT_PANEL_WIDTH);
    g_ts.dwPanelHeight = RegDword(hKey, REG_PANEL_HEIGHT, DEFAULT_PANEL_HEIGHT);
    g_ts.fSwapXY       = RegDword(hKey, REG_SWAP_XY, 0);
    g_ts.fFlipX        = RegDword(hKey, REG_FLIP_X, 0);
    g_ts.fFlipY        = RegDword(hKey, REG_FLIP_Y, 0);
    g_ts.dwBusOffset   = RegDword(hKey, REG_BUS_OFFSET, RASPI_DMA_BUS_OFFSET);
    g_ts.dwLogTouches  = RegDword(hKey, REG_LOG_TOUCHES, 0);
    if (hKey != NULL)
        RegCloseKey(hKey);

    if ((g_ts.dwPollMs < 5) || (g_ts.dwPollMs > 1000))
        g_ts.dwPollMs = DEFAULT_POLL_MS;
    if ((g_ts.dwPanelWidth == 0) || (g_ts.dwPanelWidth > 4095))
        g_ts.dwPanelWidth = DEFAULT_PANEL_WIDTH;
    if ((g_ts.dwPanelHeight == 0) || (g_ts.dwPanelHeight > 4095))
        g_ts.dwPanelHeight = DEFAULT_PANEL_HEIGHT;
}

// The desktop runs at the firmware's physical display size (the OAL allocates
// the frame buffer at that size).
static void ReadScreenSize(void)
{
    DWORD adw[2] = { 0, 0 };
    BOOL fAnswered = FALSE;

    if (FwProperty(FW_TAG_GET_PHYS_SIZE, 2, adw, &fAnswered) && fAnswered &&
        (adw[0] != 0) && (adw[1] != 0)) {
        g_ts.dwScreenWidth = adw[0];
        g_ts.dwScreenHeight = adw[1];
    } else {
        // Assume the panel fills the screen
        BOOL fSwap = (g_ts.fSwapXY != 0) != ((g_ts.dwRotation & 1) != 0);

        g_ts.dwScreenWidth = fSwap ? g_ts.dwPanelHeight : g_ts.dwPanelWidth;
        g_ts.dwScreenHeight = fSwap ? g_ts.dwPanelWidth : g_ts.dwPanelHeight;
        RETAILMSG(1, (L"DSITOUCH: display size query failed, assuming %ux%u\r\n",
                      g_ts.dwScreenWidth, g_ts.dwScreenHeight));
    }
}

//------------------------------------------------------------------------------
// Gives the firmware a buffer to copy the touch registers into, or maps the
// firmware's own buffer. The buffer is never freed: the firmware may keep
// writing it (there is no documented way to make it stop).
//
static BOOL SetupBuffer(void)
{
    DWORD dwPhys = 0, dwBus, dwValue;
    BOOL fAnswered = FALSE;
    PVOID pv;
    PHYSICAL_ADDRESS pa;

    pv = AllocPhysMem(PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE, 0, 0, &dwPhys);
    if (pv != NULL) {
        memset(pv, 0, PAGE_SIZE);
        ((BYTE *)pv)[TS_NPOINTS_OFFSET] = TS_NPOINTS_INVALID;
        dwBus = dwPhys | g_ts.dwBusOffset;
        dwValue = dwBus;
        if (FwProperty(FW_TAG_SET_TOUCHBUF, 1, &dwValue, &fAnswered) && (dwValue == 0)) {
            RETAILMSG(1, (L"DSITOUCH: SET_TOUCHBUF accepted (phys 0x%08X, bus 0x%08X%s)\r\n",
                          dwPhys, dwBus, fAnswered ? L"" : L", tag not marked answered"));
            g_ts.pRegs = (volatile BYTE *)pv;
            return TRUE;
        }
        RETAILMSG(1, (L"DSITOUCH: SET_TOUCHBUF refused (answered %d, value 0x%08X)\r\n",
                      fAnswered, dwValue));
        FreePhysMem(pv);
    } else {
        RETAILMSG(1, (L"DSITOUCH: AllocPhysMem failed (%u)\r\n", GetLastError()));
    }

    // Older firmware: read its own buffer
    dwValue = 0;
    if (!FwProperty(FW_TAG_GET_TOUCHBUF, 1, &dwValue, &fAnswered) || !fAnswered) {
        RETAILMSG(1, (L"DSITOUCH: the firmware answers neither touch buffer tag\r\n"));
        return FALSE;
    }
    if (dwValue == 0) {
        RETAILMSG(1, (L"DSITOUCH: the firmware found no touch screen (GET_TOUCHBUF 0)\r\n"));
        return FALSE;
    }
    pa.QuadPart = dwValue & ~0xC0000000;
    g_ts.pRegs = (volatile BYTE *)MmMapIoSpace(pa, TS_REGS_SIZE, FALSE);
    if (g_ts.pRegs == NULL) {
        RETAILMSG(1, (L"DSITOUCH: cannot map the firmware buffer at 0x%08X\r\n", dwValue));
        return FALSE;
    }
    g_ts.fMapped = TRUE;
    RETAILMSG(1, (L"DSITOUCH: using the firmware's touch buffer (bus 0x%08X)\r\n", dwValue));
    return TRUE;
}

// Accepting the buffer does not prove there is a panel: wait until the
// firmware writes a point count into it (it does so ~60 times a second).
static BOOL DetectPanel(void)
{
    DWORD dwStart = GetTickCount();

    g_ts.pRegs[TS_NPOINTS_OFFSET] = TS_NPOINTS_INVALID;
    do {
        Sleep(10);
        if (g_ts.pRegs[TS_NPOINTS_OFFSET] != TS_NPOINTS_INVALID) {
            RETAILMSG(1, (L"DSITOUCH: panel found after %u ms (%u points)\r\n",
                          GetTickCount() - dwStart, g_ts.pRegs[TS_NPOINTS_OFFSET]));
            return TRUE;
        }
    } while (GetTickCount() - dwStart < DETECT_MS);

    RETAILMSG(1, (L"DSITOUCH: no panel (no data from the firmware in %u ms)\r\n", DETECT_MS));
    return FALSE;
}

// Our own page is not freed, see SetupBuffer
static void DropBuffer(void)
{
    if (g_ts.fMapped)
        MmUnmapIoSpace((PVOID)g_ts.pRegs, TS_REGS_SIZE);
    g_ts.fMapped = FALSE;
    g_ts.pRegs = NULL;
}

//------------------------------------------------------------------------------
// Sample reporting
//
static void Report(DWORD dwFlags, INT x, INT y)
{
    CETOUCHINPUT in;

    memset(&in, 0, sizeof(in));
    in.x = x * TS_SUBPIXEL;
    in.y = y * TS_SUBPIXEL;
    in.dwID = 0;
    in.dwFlags = dwFlags | TOUCHEVENTF_CALIBRATED;
    g_ts.pfnReport(g_ts.hMddContext, 1, &in);
}

// Panel coordinates -> screen pixels
static void ToScreen(INT *px, INT *py)
{
    INT x = *px, y = *py, t;
    INT w = (INT)g_ts.dwPanelWidth, h = (INT)g_ts.dwPanelHeight;
    DWORD dwX, dwY, dwW, dwH;

    if (g_ts.fSwapXY) {
        t = x; x = y; y = t;
        t = w; w = h; h = t;
    }
    if (x < 0) x = 0;
    if (x > w - 1) x = w - 1;
    if (y < 0) y = 0;
    if (y > h - 1) y = h - 1;
    if (g_ts.fFlipX)
        x = w - 1 - x;
    if (g_ts.fFlipY)
        y = h - 1 - y;

    dwX = x; dwY = y; dwW = w; dwH = h;
    RaspiRotatePoint(g_ts.dwRotation, &dwX, &dwW, &dwY, &dwH);
    *px = (INT)(dwX * g_ts.dwScreenWidth / dwW);
    *py = (INT)(dwY * g_ts.dwScreenHeight / dwH);
}

static void ReportUp(void)
{
    g_ts.fDown = FALSE;
    Report(TOUCHEVENTF_UP, g_ts.xLast, g_ts.yLast);
    DEBUGMSG(g_ts.dwLogTouches, (L"DSITOUCH: up   %d,%d\r\n", g_ts.xLast, g_ts.yLast));
}

// Single touch: follows the first finger until it lifts.
static void ProcessFrame(const BYTE *pRegs)
{
    DWORD nPoints = pRegs[TS_NPOINTS_OFFSET], i, dwEvent, dwId;
    const BYTE *p;
    BOOL fFound = FALSE;
    INT x = 0, y = 0, xRaw, yRaw;

    if (nPoints > TS_MAX_POINTS)
        nPoints = TS_MAX_POINTS;

    for (i = 0; i < nPoints; i++) {
        p = pRegs + TS_POINTS_OFFSET + TS_POINT_SIZE * i;
        dwEvent = p[0] >> 6;
        dwId = p[2] >> 4;
        if ((dwEvent != TS_EVENT_DOWN) && (dwEvent != TS_EVENT_CONTACT))
            continue;
        if (g_ts.fDown && (dwId != g_ts.dwId))
            continue;
        x = ((p[0] & 0x0F) << 8) | p[1];
        y = ((p[2] & 0x0F) << 8) | p[3];
        fFound = TRUE;
        if (!g_ts.fDown)
            g_ts.dwId = dwId;
        break;
    }

    if (fFound) {
        DEBUGMSG(g_ts.dwLogTouches > 1, (L"DSITOUCH: raw %d,%d id %u\r\n", x, y, g_ts.dwId));
        xRaw = x;
        yRaw = y;
        ToScreen(&x, &y);
        if (!g_ts.fDown) {
            g_ts.fDown = TRUE;
            Report(TOUCHEVENTF_DOWN | TOUCHEVENTF_INRANGE, x, y);
            DEBUGMSG(g_ts.dwLogTouches, (L"DSITOUCH: down %d,%d (sensor %d,%d)\r\n", x, y, xRaw, yRaw));
        } else if ((x != g_ts.xLast) || (y != g_ts.yLast)) {
            Report(TOUCHEVENTF_MOVE | TOUCHEVENTF_INRANGE, x, y);
        }
        g_ts.xLast = x;
        g_ts.yLast = y;
    } else if (g_ts.fDown) {
        ReportUp();
    }
}

static DWORD WINAPI PollThread(LPVOID pv)
{
    BYTE abRegs[TS_REGS_SIZE];
    DWORD i, dwStart = GetTickCount();
    BOOL fSeen = FALSE, fWarned = FALSE;

    UNREFERENCED_PARAMETER(pv);

    while (WaitForSingleObject(g_ts.hStop, g_ts.dwPollMs) == WAIT_TIMEOUT) {
        if (g_ts.fPaused) {
            if (g_ts.fDown)
                ReportUp();
            continue;
        }

        for (i = 0; i < TS_REGS_SIZE; i++)
            abRegs[i] = g_ts.pRegs[i];
        g_ts.pRegs[TS_NPOINTS_OFFSET] = TS_NPOINTS_INVALID;

        if (abRegs[TS_NPOINTS_OFFSET] == TS_NPOINTS_INVALID) {
            // Nothing new
            if (!fSeen && !fWarned && (GetTickCount() - dwStart > NO_DATA_WARN_MS)) {
                fWarned = TRUE;
                RETAILMSG(1, (L"DSITOUCH: no data from the firmware after %u ms\r\n",
                              NO_DATA_WARN_MS));
            }
            continue;
        }
        if (!fSeen) {
            fSeen = TRUE;
            RETAILMSG(1, (L"DSITOUCH: first data from the firmware (%u points)\r\n",
                          abRegs[TS_NPOINTS_OFFSET]));
        }
        ProcessFrame(abRegs);
    }

    if (g_ts.fDown)
        ReportUp();
    return 0;
}

static BOOL TouchEnable(void)
{
    if (g_ts.hThread != NULL)
        return TRUE;

    g_ts.hStop = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (g_ts.hStop == NULL)
        return FALSE;
    g_ts.hThread = CreateThread(NULL, 0, PollThread, NULL, 0, NULL);
    if (g_ts.hThread == NULL) {
        CloseHandle(g_ts.hStop);
        g_ts.hStop = NULL;
        return FALSE;
    }
    CeSetThreadPriority(g_ts.hThread, (int)g_ts.dwPriority);
    return TRUE;
}

static void TouchDisable(void)
{
    if (g_ts.hThread == NULL)
        return;
    SetEvent(g_ts.hStop);
    WaitForSingleObject(g_ts.hThread, 1000);
    CloseHandle(g_ts.hThread);
    CloseHandle(g_ts.hStop);
    g_ts.hThread = NULL;
    g_ts.hStop = NULL;
}

//------------------------------------------------------------------------------
// PDD interface
//
static void WINAPI TchPdd_Deinit(DWORD hPddContext)
{
    UNREFERENCED_PARAMETER(hPddContext);
    TouchDisable();
}

static BOOL WINAPI TchPdd_Ioctl(DWORD hPddContext, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
                                PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    DWORD dwErr = ERROR_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(hPddContext);

    switch (dwCode) {
    case IOCTL_TOUCH_ENABLE_TOUCHPANEL:
        dwErr = TouchEnable() ? ERROR_SUCCESS : ERROR_OUTOFMEMORY;
        break;

    case IOCTL_TOUCH_DISABLE_TOUCHPANEL:
        TouchDisable();
        dwErr = ERROR_SUCCESS;
        break;

    case IOCTL_TOUCH_GET_SAMPLE_RATE:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(DWORD))) {
            *(DWORD *)pBufOut = g_ts.dwSampleRate;
            if (pdwActualOut != NULL)
                *pdwActualOut = sizeof(DWORD);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_TOUCH_SET_SAMPLE_RATE:
        // The firmware's rate is fixed; remember the value only
        if ((pBufIn != NULL) && (dwLenIn >= sizeof(DWORD))) {
            g_ts.dwSampleRate = *(DWORD *)pBufIn;
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_TOUCH_GET_TOUCH_PROPS:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(TCH_PROPS))) {
            TCH_PROPS *pProps = (TCH_PROPS *)pBufOut;
            memset(pProps, 0, sizeof(*pProps));
            pProps->minSampleRate = 1000 / g_ts.dwPollMs;
            pProps->maxSampleRate = 1000 / g_ts.dwPollMs;
            pProps->minCalCount = TCH_CALIBMODE_DEFAULT_MINCALCOUNT;
            pProps->calHoldSteadyTime = TCH_CALIBMODE_DEFAULT_CALHOLDSTEADYTIME;
            pProps->calDeltaReset = TCH_CALIBMODE_DEFAULT_CALDELTARESET;
            pProps->xRangeMin = 0;
            pProps->xRangeMax = (int)g_ts.dwScreenWidth;
            pProps->yRangeMin = 0;
            pProps->yRangeMax = (int)g_ts.dwScreenHeight;
            pProps->touchType = TOUCHTYPE_SINGLETOUCH;
            pProps->maxSimultaneousSamples = 1;
            if (pdwActualOut != NULL)
                *pdwActualOut = sizeof(TCH_PROPS);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_POWER_CAPABILITIES:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(POWER_CAPABILITIES))) {
            PPOWER_CAPABILITIES ppc = (PPOWER_CAPABILITIES)pBufOut;
            memset(ppc, 0, sizeof(*ppc));
            ppc->DeviceDx = DX_MASK(D0) | DX_MASK(D1) | DX_MASK(D2) | DX_MASK(D3) | DX_MASK(D4);
            if (pdwActualOut != NULL)
                *pdwActualOut = sizeof(POWER_CAPABILITIES);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_POWER_GET:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(CEDEVICE_POWER_STATE))) {
            *(PCEDEVICE_POWER_STATE)pBufOut = g_ts.dx;
            if (pdwActualOut != NULL)
                *pdwActualOut = sizeof(CEDEVICE_POWER_STATE);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_POWER_SET:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(CEDEVICE_POWER_STATE))) {
            CEDEVICE_POWER_STATE dx = *(PCEDEVICE_POWER_STATE)pBufOut;
            if (VALID_DX(dx)) {
                g_ts.dx = dx;
                // Keep sampling in D0..D2, so a touch wakes the screen
                g_ts.fPaused = (dx == D3) || (dx == D4);
                if (pdwActualOut != NULL)
                    *pdwActualOut = sizeof(CEDEVICE_POWER_STATE);
                dwErr = ERROR_SUCCESS;
            }
        }
        break;

    default:
        // IOCTL_TOUCH_GET_CALIBRATION_POINTS: tchproxy uses its defaults
        dwErr = ERROR_NOT_SUPPORTED;
        break;
    }

    if (dwErr != ERROR_SUCCESS) {
        SetLastError(dwErr);
        return FALSE;
    }
    return TRUE;
}

static void WINAPI TchPdd_PowerUp(DWORD hPddContext)
{
    UNREFERENCED_PARAMETER(hPddContext);
}

static void WINAPI TchPdd_PowerDown(DWORD hPddContext)
{
    UNREFERENCED_PARAMETER(hPddContext);
}

static DWORD InitPdd(LPCTSTR pszActiveKey, TCH_MDD_INTERFACE_INFO *pMddIfc,
                     TCH_PDD_INTERFACE_INFO *pPddIfc, DWORD hMddContext, BOOL fDetect)
{
    RASPI_DISPLAY_ROTATION rot;

    if (g_ts.pRegs != NULL) {
        RETAILMSG(1, (L"DSITOUCH: only one instance is supported\r\n"));
        return 0;
    }

    ReadRegistry(pszActiveKey);
    // Not dwPanelRotation: see "Rotation" in docs\dsidisplay.md
    RaspiGetDisplayRotation(&rot);
    g_ts.dwRotation = rot.dwRotation;
    ReadScreenSize();
    if (!SetupBuffer())
        return 0;
    if (fDetect && !DetectPanel()) {
        DropBuffer();
        return 0;
    }

    g_ts.hMddContext = hMddContext;
    g_ts.pfnReport = pMddIfc->pfnMddReportSampleSet;
    g_ts.dx = D0;
    g_ts.dwSampleRate = 1000 / g_ts.dwPollMs;

    pPddIfc->version = 1;
    pPddIfc->pfnDeinit = TchPdd_Deinit;
    pPddIfc->pfnIoctl = TchPdd_Ioctl;
    pPddIfc->pfnPowerDown = TchPdd_PowerDown;
    pPddIfc->pfnPowerUp = TchPdd_PowerUp;

    RETAILMSG(1, (L"DSITOUCH: panel %ux%u -> screen %ux%u, swap %u flip %u/%u, rotation %u (panel %u), poll %u ms\r\n",
                  g_ts.dwPanelWidth, g_ts.dwPanelHeight, g_ts.dwScreenWidth,
                  g_ts.dwScreenHeight, g_ts.fSwapXY, g_ts.fFlipX, g_ts.fFlipY,
                  rot.dwRotation * 90, rot.dwPanelRotation * 90, g_ts.dwPollMs));
    return (DWORD)&g_ts;
}

// The only touch driver in the image: loads even if no data arrives
extern "C" DWORD WINAPI TchPdd_Init(LPCTSTR pszActiveKey, TCH_MDD_INTERFACE_INFO *pMddIfc,
                                    TCH_PDD_INTERFACE_INFO *pPddIfc, DWORD hMddContext)
{
    return InitPdd(pszActiveKey, pMddIfc, pPddIfc, hMddContext, FALSE);
}

// Called by usbtouch.dll (tchpdd.cpp) under its own MDD when both drivers are
// in the image: 0 = no panel, use the USB touch screen.
extern "C" DWORD WINAPI DsiTouchPddInit(LPCTSTR pszActiveKey, TCH_MDD_INTERFACE_INFO *pMddIfc,
                                        TCH_PDD_INTERFACE_INFO *pPddIfc, DWORD hMddContext)
{
    return InitPdd(pszActiveKey, pMddIfc, pPddIfc, hMddContext, TRUE);
}
