//
// dsibkl.cpp - backlight of a DSI display (Raspberry Pi 7" display and
// compatible panels), set through the VideoCore firmware
// (src\drivers\dsibkl, dsibkl.dll). See docs\dsidisplay.md.
//
// PDD under the CE 7 backlight MDD (backlight_mdd.lib, device BKL1:). The
// firmware drives the display's backlight controller over the display's own
// I2C bus; property tag SET_BACKLIGHT takes a level 0..255 (0 = off). The
// same tag as the Raspberry Pi Linux driver rpi_backlight.c (GPL, read as
// documentation only), which also treats a negative value in the reply as a
// failed change.
//
// Level: the user's brightness, HKCU\ControlPanel\Backlight\Brightness
// (1..255, default 255; the "Brightness" control panel applet bklcpl.cpl
// writes it), scaled by the MDD's level (IOCTL_BKL_SET_SETTINGS, default
// MaxBrightness = 255). The MDD watches that key and calls
// PddUpdateBacklight when it changes; the applet also sends
// IOCTL_BKL_FORCE_UPDATE. Power states: D0 full level, D1 (the power
// manager's UserIdle) dimmed to DimLevel, D2..D4 off.
//
#include <windows.h>
#include <devload.h>
#include <pkfuncs.h>
#include <backlight.h>
#include <backlightddsi.h>
#include <image_cfg.h>

#define FW_TAG_SET_BACKLIGHT    0x0004800F  // in/out: level 0..255
#define FW_TAG_RESPONSE         0x80000000

#define BKL_LEVEL_MAX           255

#define USER_KEY                L"ControlPanel\\Backlight"
#define USER_BRIGHTNESS         L"Brightness"

#define REG_DIM_LEVEL           L"DimLevel"
#define REG_LOG_CHANGES         L"LogChanges"
#define DEFAULT_DIM_LEVEL       16

#define LEVEL_NONE              0xFFFFFFFF

typedef struct {
    DWORD dwDimLevel;
    DWORD dwLogChanges;
    DWORD dwLastSent;
    BOOL  fReported;            // first result logged
} BKL_PDD_INFO;

static DWORD RegDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwValue, dwType, cb = sizeof(dwValue);

    if ((hKey != NULL) &&
        (RegQueryValueEx(hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue, &cb) == ERROR_SUCCESS) &&
        (dwType == REG_DWORD))
        return dwValue;
    return dwDefault;
}

static DWORD ReadUserLevel(void)
{
    HKEY hKey;
    DWORD dwLevel = BKL_LEVEL_MAX;

    if (RegOpenKeyEx(HKEY_CURRENT_USER, USER_KEY, 0, 0, &hKey) == ERROR_SUCCESS) {
        dwLevel = RegDword(hKey, USER_BRIGHTNESS, BKL_LEVEL_MAX);
        RegCloseKey(hKey);
    }
    // Never 0 from the slider: the screen would go dark with no way back
    if (dwLevel < 1)
        dwLevel = 1;
    if (dwLevel > BKL_LEVEL_MAX)
        dwLevel = BKL_LEVEL_MAX;
    return dwLevel;
}

// Sends the level; FALSE if the firmware rejected it.
static BOOL FwSetBacklight(DWORD dwLevel, DWORD *pdwReply, BOOL *pfAnswered)
{
    DWORD adw[4];
    DWORD cbOut = 0;

    adw[0] = FW_TAG_SET_BACKLIGHT;
    adw[1] = sizeof(DWORD);
    adw[2] = 0;
    adw[3] = dwLevel;
    if (!KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, adw, sizeof(adw), adw, sizeof(adw),
                         &cbOut)) {
        *pdwReply = 0;
        *pfAnswered = FALSE;
        return FALSE;
    }
    *pdwReply = adw[3];
    *pfAnswered = (adw[2] & FW_TAG_RESPONSE) != 0;
    return (LONG)adw[3] >= 0;
}

static VOID WINAPI PddDeInit(DWORD pddContext)
{
    BKL_PDD_INFO *pInfo = (BKL_PDD_INFO *)pddContext;

    if (pInfo != NULL)
        LocalFree(pInfo);
}

static BOOL WINAPI PddIOControl(DWORD pddContext, DWORD dwIoControlCode, LPBYTE lpInBuf,
                                DWORD nInBufSize, LPBYTE lpOutBuf, DWORD nOutBufSize,
                                LPDWORD lpBytesReturned)
{
    UNREFERENCED_PARAMETER(pddContext);
    UNREFERENCED_PARAMETER(dwIoControlCode);
    UNREFERENCED_PARAMETER(lpInBuf);
    UNREFERENCED_PARAMETER(nInBufSize);
    UNREFERENCED_PARAMETER(lpOutBuf);
    UNREFERENCED_PARAMETER(nOutBufSize);
    UNREFERENCED_PARAMETER(lpBytesReturned);

    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

// Works out the level for the power state and sends it if it changed.
static void ApplyLevel(BKL_PDD_INFO *pInfo, CEDEVICE_POWER_STATE powerState,
                       DWORD dwBrightnessToSet)
{
    DWORD dwUser = ReadUserLevel();
    DWORD dwLevel, dwReply = 0;
    BOOL fOk, fAnswered = FALSE;

    if (dwBrightnessToSet > BKL_LEVEL_MAX)
        dwBrightnessToSet = BKL_LEVEL_MAX;

    switch (powerState) {
    case D0:
        dwLevel = dwUser * dwBrightnessToSet / BKL_LEVEL_MAX;
        if ((dwLevel == 0) && (dwBrightnessToSet != 0))
            dwLevel = 1;
        break;
    case D1:
        dwLevel = (dwUser < pInfo->dwDimLevel) ? dwUser : pInfo->dwDimLevel;
        break;
    default:
        dwLevel = 0;
        break;
    }

    if (dwLevel == pInfo->dwLastSent)
        return;

    fOk = FwSetBacklight(dwLevel, &dwReply, &fAnswered);
    if (fOk)
        pInfo->dwLastSent = dwLevel;

    // Retail: the first result and failures. Debug builds: every change
    // with LogChanges=1.
    if (!fOk || !pInfo->fReported) {
        RETAILMSG(1, (L"DSIBKL: D%u level %u -> %s (reply 0x%08X, answered %d)\r\n",
                      powerState, dwLevel, fOk ? L"OK" : L"FAILED", dwReply, fAnswered));
        pInfo->fReported = TRUE;
    } else {
        DEBUGMSG(pInfo->dwLogChanges, (L"DSIBKL: D%u level %u -> OK\r\n", powerState, dwLevel));
    }
}

static BOOL WINAPI PddUpdateBacklight(DWORD pddContext, CEDEVICE_POWER_STATE powerState,
                                      BOOL fOnAC, DWORD dwBrightnessToSet,
                                      DWORD *pdwActualBrightness)
{
    UNREFERENCED_PARAMETER(fOnAC);

    ApplyLevel((BKL_PDD_INFO *)pddContext, powerState, dwBrightnessToSet);

    // The MDD's state follows its own request whatever the firmware does, so
    // a display without backlight control does not upset power management.
    *pdwActualBrightness = dwBrightnessToSet;
    return TRUE;
}

extern "C" DWORD WINAPI PddInit(const LPCTSTR pszActiveKey, const BKL_MDD_INTERFACE_INFO *pMddIfc,
                                BKL_PDD_INTERFACE_INFO *pPddIfc, const HKEY hKeyToWatch,
                                const LPCTSTR szSubKey)
{
    BKL_PDD_INFO *pInfo;
    HKEY hKey;

    UNREFERENCED_PARAMETER(pMddIfc);

    pInfo = (BKL_PDD_INFO *)LocalAlloc(LPTR, sizeof(BKL_PDD_INFO));
    if (pInfo == NULL)
        return 0;

    hKey = OpenDeviceKey(pszActiveKey);
    pInfo->dwDimLevel = RegDword(hKey, REG_DIM_LEVEL, DEFAULT_DIM_LEVEL);
    pInfo->dwLogChanges = RegDword(hKey, REG_LOG_CHANGES, 0);
    if (hKey != NULL)
        RegCloseKey(hKey);
    if (pInfo->dwDimLevel > BKL_LEVEL_MAX)
        pInfo->dwDimLevel = BKL_LEVEL_MAX;
    pInfo->dwLastSent = LEVEL_NONE;

    pPddIfc->version = 1;
    pPddIfc->pfnDeinit = PddDeInit;
    pPddIfc->pfnIoctl = PddIOControl;
    pPddIfc->pfnUpdate = PddUpdateBacklight;

    RETAILMSG(1, (L"DSIBKL: loaded, brightness %u, dim %u, watching %s\r\n",
                  ReadUserLevel(), pInfo->dwDimLevel,
                  ((hKeyToWatch != NULL) && (szSubKey != NULL)) ? szSubKey : L"nothing"));

    // The MDD starts in D0 and the power manager sends no D0 at boot (verified
    // on a Pi 3), so nothing would set the saved level until the next change:
    // apply it now (the firmware starts the backlight at full).
    ApplyLevel(pInfo, D0, BKL_LEVEL_MAX);
    return (DWORD)pInfo;
}
