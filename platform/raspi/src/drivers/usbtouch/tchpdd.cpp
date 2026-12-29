//
// tchpdd.cpp - the touch half of usbtouch.dll: PDD under the CE 7 touch
// stream MDD (tchstreammdd.lib) and the finger tracking. Reports calibrated
// samples in screen pixels, so tchproxy needs no calibration.
//
// tchproxy and GWES want every finger that is down in each sample set (a
// resting finger as MOVE), with an ID that stays the same from down to up.
//
#include "usbtouch.h"
#include <image_cfg.h>
#include <raspi_rotate.h>

#define TOUCH_KEY               L"Drivers\\Touch"
#define FW_TAG_GET_PHYS_SIZE    0x00040003  // out: width, height (pixels)
#define FW_TAG_RESPONSE         0x80000000

#define DEFAULT_CONTACTS        10
#define SAMPLE_RATE             100         // only informative

CTouchPanel g_tp;

CTouchPanel::CTouchPanel()
{
    InitializeCriticalSection(&cs);
    dwMaxContacts = DEFAULT_CONTACTS;
    fSwapXY = fFlipX = fFlipY = 0;
    dwPriority = DEFAULT_TOUCH_IST_PRIORITY256;
    dwLog = 0;
    dwScreenWidth = dwScreenHeight = 0;
    hMddContext = 0;
    pfnReport = NULL;
    fEnabled = FALSE;
    fPaused = FALSE;
    memset(aContacts, 0, sizeof(aContacts));
}

CTouchPanel::~CTouchPanel()
{
    DeleteCriticalSection(&cs);
}

//------------------------------------------------------------------------------
// Configuration
//
static DWORD RegDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwValue, dwType, cb = sizeof(dwValue);

    if ((RegQueryValueEx(hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue, &cb) == ERROR_SUCCESS) &&
        (dwType == REG_DWORD))
        return dwValue;
    return dwDefault;
}

// Both halves read it: either can be loaded first.
void TpReadRegistry(void)
{
    HKEY hKey;

    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOUCH_KEY, 0, 0, &hKey) != ERROR_SUCCESS)
        return;

    EnterCriticalSection(&g_tp.cs);
    g_tp.dwMaxContacts = RegDword(hKey, L"MaxContacts", DEFAULT_CONTACTS);
    if (g_tp.dwMaxContacts < 1)
        g_tp.dwMaxContacts = 1;
    if (g_tp.dwMaxContacts > UT_MAX_CONTACTS)
        g_tp.dwMaxContacts = UT_MAX_CONTACTS;
    g_tp.fSwapXY    = RegDword(hKey, L"SwapXY", 0);
    g_tp.fFlipX     = RegDword(hKey, L"FlipX", 0);
    g_tp.fFlipY     = RegDword(hKey, L"FlipY", 0);
    g_tp.dwLog      = RegDword(hKey, L"LogTouches", 0);
    g_tp.dwPriority = RegDword(hKey, TOUCH_IST_THREAD_PRIORITY_KEY_TEXT,
                               DEFAULT_TOUCH_IST_PRIORITY256);
    LeaveCriticalSection(&g_tp.cs);
    RegCloseKey(hKey);
}

// The desktop runs at the firmware's physical display size (the OAL allocates
// the frame buffer at that size).
static BOOL ReadScreenSize(void)
{
    DWORD adw[5] = { FW_TAG_GET_PHYS_SIZE, 2 * sizeof(DWORD), 0, 0, 0 };
    DWORD cbOut = 0;

    if (!KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, adw, sizeof(adw), adw, sizeof(adw), &cbOut) ||
        !(adw[2] & FW_TAG_RESPONSE) || (adw[3] == 0) || (adw[4] == 0))
        return FALSE;
    g_tp.dwScreenWidth = adw[3];
    g_tp.dwScreenHeight = adw[4];
    return TRUE;
}

//------------------------------------------------------------------------------
// Finger tracking
//
void TpFrameBegin(void)
{
    DWORD i;

    EnterCriticalSection(&g_tp.cs);
    for (i = 0; i < UT_MAX_CONTACTS; i++) {
        g_tp.aContacts[i].fSeen = FALSE;
        g_tp.aContacts[i].fMoved = FALSE;
        // Left over from a frame that was dropped before its end
        if (!g_tp.aContacts[i].fDown)
            g_tp.aContacts[i].fUsed = FALSE;
    }
    LeaveCriticalSection(&g_tp.cs);
}

void TpFrameContact(DWORD dwHidId, DWORD nx, DWORD dx, DWORD ny, DWORD dy)
{
    UT_CONTACT *pc = NULL;
    DWORD i, cUsed = 0, t;
    INT x, y;

    EnterCriticalSection(&g_tp.cs);
    if ((g_tp.hMddContext == 0) || !g_tp.fEnabled || g_tp.fPaused)
        goto done;

    for (i = 0; i < UT_MAX_CONTACTS; i++) {
        if (!g_tp.aContacts[i].fUsed)
            continue;
        cUsed++;
        if (g_tp.aContacts[i].dwHidId == dwHidId)
            pc = &g_tp.aContacts[i];
    }
    if (pc == NULL) {
        if (cUsed >= g_tp.dwMaxContacts)
            goto done;
        for (i = 0; g_tp.aContacts[i].fUsed; i++)
            ;
        pc = &g_tp.aContacts[i];
        memset(pc, 0, sizeof(*pc));
        pc->fUsed = TRUE;
        pc->dwHidId = dwHidId;
    }

    if (g_tp.fSwapXY) {
        t = nx; nx = ny; ny = t;
        t = dx; dx = dy; dy = t;
    }
    if (g_tp.fFlipX)
        nx = dx - 1 - nx;
    if (g_tp.fFlipY)
        ny = dy - 1 - ny;
    RaspiRotatePoint(g_tp.dwRotation, &nx, &dx, &ny, &dy);
    x = (INT)((ULONGLONG)nx * g_tp.dwScreenWidth * TOUCH_SCALING_FACTOR / dx);
    y = (INT)((ULONGLONG)ny * g_tp.dwScreenHeight * TOUCH_SCALING_FACTOR / dy);

    pc->fSeen = TRUE;
    pc->fMoved = (x != pc->x) || (y != pc->y);
    pc->x = x;
    pc->y = y;

done:
    LeaveCriticalSection(&g_tp.cs);
}

void TpFrameEnd(void)
{
    CETOUCHINPUT aIn[UT_MAX_CONTACTS];
    UT_CONTACT *pc;
    DWORD i, cIn = 0;
    BOOL fChanged = FALSE;

    EnterCriticalSection(&g_tp.cs);
    if (g_tp.hMddContext == 0)
        goto done;

    memset(aIn, 0, sizeof(aIn));
    for (i = 0; i < UT_MAX_CONTACTS; i++) {
        pc = &g_tp.aContacts[i];
        if (!pc->fUsed)
            continue;
        if (!pc->fSeen && !pc->fDown) {
            pc->fUsed = FALSE;
            continue;
        }

        aIn[cIn].x = pc->x;
        aIn[cIn].y = pc->y;
        aIn[cIn].dwID = i;
        aIn[cIn].dwFlags = TOUCHEVENTF_CALIBRATED;
        if (!pc->fSeen) {
            aIn[cIn].dwFlags |= TOUCHEVENTF_UP;
            pc->fUsed = FALSE;
            pc->fDown = FALSE;
            fChanged = TRUE;
        } else if (!pc->fDown) {
            aIn[cIn].dwFlags |= TOUCHEVENTF_DOWN | TOUCHEVENTF_INRANGE;
            pc->fDown = TRUE;
            fChanged = TRUE;
        } else {
            aIn[cIn].dwFlags |= TOUCHEVENTF_MOVE | TOUCHEVENTF_INRANGE;
            fChanged = fChanged || pc->fMoved;
        }
        RETAILMSG((g_tp.dwLog >= UT_LOG_TOUCH) && !(aIn[cIn].dwFlags & TOUCHEVENTF_MOVE),
                  (L"USBTOUCH: %s id %u (hid %u) %d,%d\r\n",
                   (aIn[cIn].dwFlags & TOUCHEVENTF_UP) ? L"up  " : L"down", i, pc->dwHidId,
                   pc->x / TOUCH_SCALING_FACTOR, pc->y / TOUCH_SCALING_FACTOR));
        cIn++;
    }

    if (fChanged)
        g_tp.pfnReport(g_tp.hMddContext, cIn, aIn);

done:
    LeaveCriticalSection(&g_tp.cs);
}

void TpReleaseAll(void)
{
    EnterCriticalSection(&g_tp.cs);
    TpFrameBegin();
    TpFrameEnd();
    LeaveCriticalSection(&g_tp.cs);
}

//------------------------------------------------------------------------------
// PDD interface
//
static void SetActive(BOOL fEnabled, BOOL fPaused)
{
    EnterCriticalSection(&g_tp.cs);
    g_tp.fEnabled = fEnabled;
    g_tp.fPaused = fPaused;
    if (!fEnabled || fPaused)
        TpReleaseAll();
    LeaveCriticalSection(&g_tp.cs);
}

static void WINAPI TchPdd_Deinit(DWORD hPddContext)
{
    UNREFERENCED_PARAMETER(hPddContext);
    EnterCriticalSection(&g_tp.cs);
    g_tp.hMddContext = 0;
    g_tp.pfnReport = NULL;
    g_tp.fEnabled = FALSE;
    memset(g_tp.aContacts, 0, sizeof(g_tp.aContacts));
    LeaveCriticalSection(&g_tp.cs);
}

static CEDEVICE_POWER_STATE s_dx = D0;

static BOOL WINAPI TchPdd_Ioctl(DWORD hPddContext, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
                                PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    DWORD dwErr = ERROR_INVALID_PARAMETER;
    DWORD cbOut = 0;

    UNREFERENCED_PARAMETER(hPddContext);
    UNREFERENCED_PARAMETER(pBufIn);
    UNREFERENCED_PARAMETER(dwLenIn);

    switch (dwCode) {
    case IOCTL_TOUCH_ENABLE_TOUCHPANEL:
        SetActive(TRUE, g_tp.fPaused);
        dwErr = ERROR_SUCCESS;
        break;

    case IOCTL_TOUCH_DISABLE_TOUCHPANEL:
        SetActive(FALSE, g_tp.fPaused);
        dwErr = ERROR_SUCCESS;
        break;

    case IOCTL_TOUCH_GET_SAMPLE_RATE:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(DWORD))) {
            *(DWORD *)pBufOut = SAMPLE_RATE;
            cbOut = sizeof(DWORD);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_TOUCH_SET_SAMPLE_RATE:
        dwErr = ERROR_SUCCESS;          // the monitor sets the rate
        break;

    case IOCTL_TOUCH_GET_TOUCH_PROPS:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(TCH_PROPS))) {
            TCH_PROPS *pProps = (TCH_PROPS *)pBufOut;
            memset(pProps, 0, sizeof(*pProps));
            pProps->minSampleRate = SAMPLE_RATE;
            pProps->maxSampleRate = SAMPLE_RATE;
            pProps->minCalCount = TCH_CALIBMODE_DEFAULT_MINCALCOUNT;
            pProps->calHoldSteadyTime = TCH_CALIBMODE_DEFAULT_CALHOLDSTEADYTIME;
            pProps->calDeltaReset = TCH_CALIBMODE_DEFAULT_CALDELTARESET;
            pProps->xRangeMin = 0;
            pProps->xRangeMax = (int)g_tp.dwScreenWidth;
            pProps->yRangeMin = 0;
            pProps->yRangeMax = (int)g_tp.dwScreenHeight;
            pProps->touchType = (g_tp.dwMaxContacts > 1) ? TOUCHTYPE_MULTITOUCH :
                                                           TOUCHTYPE_SINGLETOUCH;
            pProps->maxSimultaneousSamples = g_tp.dwMaxContacts;
            cbOut = sizeof(TCH_PROPS);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_POWER_CAPABILITIES:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(POWER_CAPABILITIES))) {
            PPOWER_CAPABILITIES ppc = (PPOWER_CAPABILITIES)pBufOut;
            memset(ppc, 0, sizeof(*ppc));
            ppc->DeviceDx = DX_MASK(D0) | DX_MASK(D1) | DX_MASK(D2) | DX_MASK(D3) | DX_MASK(D4);
            cbOut = sizeof(POWER_CAPABILITIES);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_POWER_GET:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(CEDEVICE_POWER_STATE))) {
            *(PCEDEVICE_POWER_STATE)pBufOut = s_dx;
            cbOut = sizeof(CEDEVICE_POWER_STATE);
            dwErr = ERROR_SUCCESS;
        }
        break;

    case IOCTL_POWER_SET:
        if ((pBufOut != NULL) && (dwLenOut >= sizeof(CEDEVICE_POWER_STATE))) {
            CEDEVICE_POWER_STATE dx = *(PCEDEVICE_POWER_STATE)pBufOut;
            if (VALID_DX(dx)) {
                s_dx = dx;
                // Keep reporting in D0..D2, so a touch wakes the screen
                SetActive(g_tp.fEnabled, (dx == D3) || (dx == D4));
                cbOut = sizeof(CEDEVICE_POWER_STATE);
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
    if (pdwActualOut != NULL)
        *pdwActualOut = cbOut;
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

// A DSI display's touch screen comes first. With both drivers in the image
// tchproxy loads this one, and dsitouch.dll, if it finds a panel, takes over
// the MDD: its PDD functions go into pPddIfc. This half then stays unloaded
// (hMddContext 0), so reports of a USB touch screen are ignored.
typedef DWORD (WINAPI *PFN_PDD_INIT)(LPCTSTR, TCH_MDD_INTERFACE_INFO *,
                                     TCH_PDD_INTERFACE_INFO *, DWORD);

static DWORD InitDsiTouch(LPCTSTR pszActiveKey, TCH_MDD_INTERFACE_INFO *pMddIfc,
                          TCH_PDD_INTERFACE_INFO *pPddIfc, DWORD hMddContext)
{
    HMODULE hDll;
    PFN_PDD_INIT pfnInit;
    DWORD dwContext = 0;

    hDll = LoadLibrary(L"dsitouch.dll");
    if (hDll == NULL)
        return 0;                       // not in the image
    pfnInit = (PFN_PDD_INIT)GetProcAddress(hDll, L"DsiTouchPddInit");
    if (pfnInit != NULL)
        dwContext = pfnInit(pszActiveKey, pMddIfc, pPddIfc, hMddContext);
    else
        RETAILMSG(1, (L"USBTOUCH: dsitouch.dll has no DsiTouchPddInit\r\n"));
    if (dwContext == 0)
        FreeLibrary(hDll);
    return dwContext;
}

extern "C" DWORD WINAPI TchPdd_Init(LPCTSTR pszActiveKey, TCH_MDD_INTERFACE_INFO *pMddIfc,
                                    TCH_PDD_INTERFACE_INFO *pPddIfc, DWORD hMddContext)
{
    RASPI_DISPLAY_ROTATION rot;
    DWORD dwDsi;

    if (g_tp.hMddContext != 0) {
        RETAILMSG(1, (L"USBTOUCH: only one touch driver instance is supported\r\n"));
        return 0;
    }

    dwDsi = InitDsiTouch(pszActiveKey, pMddIfc, pPddIfc, hMddContext);
    if (dwDsi != 0) {
        RETAILMSG(1, (L"USBTOUCH: using the DSI touch screen, USB touch screens are ignored\r\n"));
        return dwDsi;
    }

    TpReadRegistry();
    RaspiGetDisplayRotation(&rot);
    g_tp.dwRotation = (rot.dwRotation + rot.dwPanelRotation) & 3;
    if (!ReadScreenSize()) {
        RETAILMSG(1, (L"USBTOUCH: display size query failed\r\n"));
        return 0;
    }

    pPddIfc->version = 1;
    pPddIfc->pfnDeinit = TchPdd_Deinit;
    pPddIfc->pfnIoctl = TchPdd_Ioctl;
    pPddIfc->pfnPowerDown = TchPdd_PowerDown;
    pPddIfc->pfnPowerUp = TchPdd_PowerUp;

    EnterCriticalSection(&g_tp.cs);
    memset(g_tp.aContacts, 0, sizeof(g_tp.aContacts));
    g_tp.pfnReport = pMddIfc->pfnMddReportSampleSet;
    g_tp.hMddContext = hMddContext;
    LeaveCriticalSection(&g_tp.cs);

    RETAILMSG(1, (L"USBTOUCH: touch driver loaded, screen %ux%u, %u contacts, swap %u flip %u/%u, rotation %u (%08X)\r\n",
                  g_tp.dwScreenWidth, g_tp.dwScreenHeight, g_tp.dwMaxContacts,
                  g_tp.fSwapXY, g_tp.fFlipX, g_tp.fFlipY, g_tp.dwRotation * 90, &g_tp));
    return (DWORD)&g_tp;
}
