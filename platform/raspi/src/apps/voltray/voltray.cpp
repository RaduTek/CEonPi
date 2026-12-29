//
// voltray.cpp - volume tray icon (src\apps\voltray, voltray.exe)
//
// Puts a speaker icon in the taskbar notification area. A left click opens
// a Windows XP style popup just above the taskbar, centered on the click's X
// coordinate: no caption, a vertical volume slider and a "Mute" check box.
// The slider has 6 ticks (0, 20, ..., 100 %) like the Volume & Sounds
// control panel, but moves in 1 % steps. When the slider is released at a
// new level the default system sound plays (unless muted). The popup closes
// when it loses focus or on Esc. Right click: menu with the audio output
// devices, "Volume & Sounds Settings" and "VideoCore Audio Settings" (they
// open those control panel applets) and Exit.
//
// Output devices: picking one makes it the default device, for all programs
// that do not ask for a certain one. CE then numbers it 0. CE forgets the
// choice at a restart, so it is saved (HKCU\Software\CEonPi\VolTray "Device",
// the wave device's name) and made again at start; a USB device may appear
// later than this program, so it waits for it a while.
//
// A USB audio device that is plugged in becomes the default device; when it is
// unplugged, the default goes back to the device used before. This does not
// change the saved choice, which counts at start: a USB device that is there
// from the start only takes over if it is the saved choice or there is none.
// All of this uses CE's interfaces only: usbaudio.dll registers its wave
// device at the first attach and keeps it; its device topology property tells
// whether a USB device is attached, and it sends a message when that changes.
//
// The tray icon changes only when mute is switched; the tooltip's level is
// refreshed when the popup closes (updating the tray on every slider move
// made the taskbar flicker).
//
// Volume: waveOutSetVolume on wave output device 0 (the same level for left
// and right). The level is saved in HKCU\ControlPanel\Volume "Volume", the
// value the Volume & Sounds control panel uses, when the popup closes (not
// on every slider move: the registry hive may live on the SD card). Mute
// sets the device volume to 0 and keeps the level; it is saved in
// HKCU\Software\CEonPi\VolTray "Mute" and applied again at start.
//
// Started from \Windows\StartUp (platform.dat) by Explorer. One instance.
//
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <msgqueue.h>
#include <pnp.h>
#include <initguid.h>
#include <wavertgctrl.h>
#include <wavetopologyguids.h>
#include "resource.h"

#define WM_TRAYNOTIFY       (WM_USER + 1)
#define TRAY_ID             1
#define TIMER_TRAY_RETRY    1
#define TIMER_KEY_SAVE      2           // debounce registry/tooltip update after volume keys
#define TIMER_KEY_REPEAT    3           // key repeat while Volume Up/Down is held

#define TIMER_DEVICE        4           // wait for the saved output device
#define DEVICE_RETRY_MS     2000
#define DEVICE_RETRIES      30

#define TIMER_USB           5           // wait for the wave device of a new USB device
#define USB_RETRY_MS        500
#define USB_RETRIES         20
#define USB_START_MS        15000       // USB devices found this soon were there at start

#define HOTKEY_VOL_MUTE     1
#define HOTKEY_VOL_DOWN     2
#define HOTKEY_VOL_UP       3

#define VOL_MAX             100         // slider range 0..100 (%)
#define VOL_TICK_FREQ       20          // 6 ticks: 0, 20, 40, 60, 80, 100
#define VOL_PAGE            10
#define VOL_KEY_STEP        5           // % change per volume up/down key press
#define VOL_REPEAT_DELAY_MS 400         // initial delay before repeating held volume key
#define VOL_REPEAT_RATE_MS  80          // repeat interval while held

#define REG_CPL_KEY         L"ControlPanel\\Volume"
#define REG_CPL_VOLUME      L"Volume"
#define REG_APP_KEY         L"Software\\CEonPi\\VolTray"
#define REG_APP_MUTE        L"Mute"
#define REG_APP_DEVICE      L"Device"

// Volume & Sounds: applet 10 (CPL_Sounds) of cplmain.cpl, started the way
// Explorer's Start menu starts applets (ctlpnl.exe "<cpl>,<index>"). The
// index is into cplmain's fixed applet table (public\wceshellfe\oak\ctlpnl\
// cplmain\cpltable.cpp); applets whose component is missing are hidden, not
// renumbered.
#define CPL_LAUNCHER        L"ctlpnl.exe"
#define CPL_SOUNDS          L"cplmain.cpl,10"

// "VideoCore Audio Settings": the VideoCore audio applet (vcaudiocpl.cpl,
// only in images with BSP_VCAUDIO). The menu item is removed when the file
// is not there.
#define CPL_AUDIODEST_FILE  L"\\Windows\\vcaudiocpl.cpl"
#define CPL_AUDIODEST       L"vcaudiocpl.cpl,0"

#define CLASS_NAME          L"CEonPiVolTray"
#define MUTEX_NAME          L"CEonPiVolTrayInstance"

static HINSTANCE g_hInst;
static HWND      g_hwndMain;            // hidden window for tray messages
static HWND      g_hdlg;                // volume popup (modeless dialog)
static HICON     g_hIconOn;
static HICON     g_hIconMute;
static int       g_nLevel = VOL_MAX;    // 0..VOL_MAX
static BOOL      g_fMute;
static BOOL      g_fTrayAdded;
static DWORD     g_dwHiddenAt;          // tick count when the popup last closed
static int       g_nSoundLevel;         // level the feedback sound last played at
static UINT      g_nTrayRetries;
static UINT      g_nDeviceRetries;
static UINT      g_nUsbRetries;
static BOOL      g_fUsbConnected;
static DWORD     g_dwStartedAt;
static HANDLE    g_hUsbQueue;           // attach and detach messages of usbaudio.dll
static BOOL      g_fUsbQueueSet;        // it knows the queue
static WCHAR     g_szOther[MAXPNAMELEN];    // last default device that was not USB
static BOOL      g_fKeySavePending;
static int       g_idRepeatKey;         // HOTKEY_VOL_UP/DOWN while held, 0 otherwise

// ---------------------------------------------------------------------------
// Volume and registry
// ---------------------------------------------------------------------------

// Level 0..100 to a waveOutSetVolume value (low word left, high word right).
static DWORD LevelToVolume(int nLevel)
{
    DWORD w = (DWORD)nLevel * 0xFFFF / VOL_MAX;
    return w | (w << 16);
}

// waveOutSetVolume value to level 0..100 (the louder channel).
static int VolumeToLevel(DWORD dwVolume)
{
    DWORD l = LOWORD(dwVolume), r = HIWORD(dwVolume);
    DWORD w = (l > r) ? l : r;
    return (int)((w * VOL_MAX + 0x7FFF) / 0xFFFF);
}

static void ApplyVolume(void)
{
    waveOutSetVolume((HWAVEOUT)0, g_fMute ? 0 : LevelToVolume(g_nLevel));
}

static BOOL RegReadDword(HKEY hRoot, LPCWSTR pszKey, LPCWSTR pszValue, DWORD *pdw)
{
    HKEY hKey;
    DWORD dwType, dwSize = sizeof(DWORD);
    BOOL fOk = FALSE;

    if (RegOpenKeyEx(hRoot, pszKey, 0, 0, &hKey) == ERROR_SUCCESS) {
        fOk = RegQueryValueEx(hKey, pszValue, NULL, &dwType, (LPBYTE)pdw, &dwSize) ==
                  ERROR_SUCCESS && dwType == REG_DWORD;
        RegCloseKey(hKey);
    }
    return fOk;
}

static void RegWriteDword(HKEY hRoot, LPCWSTR pszKey, LPCWSTR pszValue, DWORD dw)
{
    HKEY hKey;
    DWORD dwDisp;

    if (RegCreateKeyEx(hRoot, pszKey, 0, NULL, 0, 0, NULL, &hKey, &dwDisp) == ERROR_SUCCESS) {
        RegSetValueEx(hKey, pszValue, 0, REG_DWORD, (const BYTE *)&dw, sizeof(dw));
        RegCloseKey(hKey);
    }
}

// Start-up state: the level from the control panel's registry value (or the
// device if it is missing), the mute flag from our own key.
static void LoadState(void)
{
    DWORD dw;

    if (RegReadDword(HKEY_CURRENT_USER, REG_CPL_KEY, REG_CPL_VOLUME, &dw))
        g_nLevel = VolumeToLevel(dw);
    else if (waveOutGetVolume((HWAVEOUT)0, &dw) == MMSYSERR_NOERROR)
        g_nLevel = VolumeToLevel(dw);

    g_fMute = RegReadDword(HKEY_CURRENT_USER, REG_APP_KEY, REG_APP_MUTE, &dw) && dw != 0;
}

static void SaveState(void)
{
    DWORD dwOld;
    DWORD dwNew = LevelToVolume(g_nLevel);

    // Only write what changed: the hive may be on the SD card.
    if (!RegReadDword(HKEY_CURRENT_USER, REG_CPL_KEY, REG_CPL_VOLUME, &dwOld) ||
        dwOld != dwNew)
        RegWriteDword(HKEY_CURRENT_USER, REG_CPL_KEY, REG_CPL_VOLUME, dwNew);

    if (!RegReadDword(HKEY_CURRENT_USER, REG_APP_KEY, REG_APP_MUTE, &dwOld) ||
        (dwOld != 0) != (g_fMute != 0))
        RegWriteDword(HKEY_CURRENT_USER, REG_APP_KEY, REG_APP_MUTE, g_fMute ? 1 : 0);
}

// ---------------------------------------------------------------------------
// Output devices
// ---------------------------------------------------------------------------
static BOOL RegReadString(HKEY hRoot, LPCWSTR pszKey, LPCWSTR pszValue, WCHAR *psz, DWORD cch)
{
    HKEY hKey;
    DWORD dwType, dwSize = (cch - 1) * sizeof(WCHAR);
    BOOL fOk = FALSE;

    memset(psz, 0, cch * sizeof(WCHAR));
    if (RegOpenKeyEx(hRoot, pszKey, 0, 0, &hKey) == ERROR_SUCCESS) {
        fOk = RegQueryValueEx(hKey, pszValue, NULL, &dwType, (LPBYTE)psz, &dwSize) ==
                  ERROR_SUCCESS && dwType == REG_SZ;
        RegCloseKey(hKey);
    }
    return fOk;
}

static void SaveDevice(LPCWSTR pszName)
{
    HKEY hKey;
    DWORD dwDisp;

    if (RegCreateKeyEx(HKEY_CURRENT_USER, REG_APP_KEY, 0, NULL, 0, 0, NULL, &hKey, &dwDisp) ==
        ERROR_SUCCESS) {
        RegSetValueEx(hKey, REG_APP_DEVICE, 0, REG_SZ, (const BYTE *)pszName,
                      (wcslen(pszName) + 1) * sizeof(WCHAR));
        RegCloseKey(hKey);
        RegFlushKey(HKEY_CURRENT_USER);
    }
}

static UINT GetDefaultDevice(void)
{
    DWORD dwId = 0, dwFlags = 0;

    if (waveOutMessage((HWAVEOUT)WAVE_MAPPER, DRVM_MAPPER_PREFERRED_GET, (DWORD)&dwId,
                       (DWORD)&dwFlags) != MMSYSERR_NOERROR)
        return 0;
    return dwId;
}

static BOOL SetDefaultDevice(UINT uDevice)
{
    if (waveOutMessage((HWAVEOUT)WAVE_MAPPER, DRVM_MAPPER_PREFERRED_SET, uDevice, 0) !=
        MMSYSERR_NOERROR)
        return FALSE;
    // Device 0 is another one now: give it our level and mute state
    ApplyVolume();
    return TRUE;
}

static BOOL IsUsbDevice(UINT uDevice)
{
    DTP_DEVICE_DESCRIPTOR desc;
    ULONG cb = 0;

    memset(&desc, 0, sizeof(desc));
    return waveOutGetProperty(uDevice, &MM_PROPSET_DEVTOPOLOGY, MM_PROP_DEVTOPOLOGY_DEVICE_DESCRIPTOR,
                              NULL, 0, &desc, sizeof(desc), &cb) == MMSYSERR_NOERROR &&
           IsEqualGUID(desc.guidDevClass, WAVE_DEVCLASS_USBAUDIO);
}

// The wave device of USB audio, attached or not. FALSE: none was attached yet.
static BOOL FindUsbDevice(UINT *puDevice)
{
    UINT i, n = waveOutGetNumDevs();

    for (i = 0; i < n; i++) {
        if (IsUsbDevice(i)) {
            *puDevice = i;
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL UsbConnected(void)
{
    DTP_ENDPOINT_DESCRIPTOR ep;
    DWORD dwIndex = 0;
    ULONG cb = 0;
    UINT uDevice;

    memset(&ep, 0, sizeof(ep));
    return FindUsbDevice(&uDevice) &&
           waveOutGetProperty(uDevice, &MM_PROPSET_DEVTOPOLOGY, MM_PROP_DEVTOPOLOGY_ENDPOINT_DESCRIPTOR,
                              &dwIndex, sizeof(dwIndex), &ep, sizeof(ep), &cb) == MMSYSERR_NOERROR &&
           ep.fAttached;
}

// Makes the USB device the default.
static void SwitchToUsb(void)
{
    WAVEOUTCAPS caps;
    UINT uUsb, uDefault = GetDefaultDevice();

    if (!FindUsbDevice(&uUsb))
        return;
    if (uUsb == uDefault) {
        ApplyVolume();              // the only device: it has not had our level yet
        return;
    }
    if (waveOutGetDevCaps(uDefault, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        wcscpy(g_szOther, caps.szPname);
    SetDefaultDevice(uUsb);
}

// The USB device is gone: if it was the default, take the one used before it,
// or the first other one.
static void SwitchFromUsb(void)
{
    WAVEOUTCAPS caps;
    UINT i, n = waveOutGetNumDevs(), uNew = n;

    if (!IsUsbDevice(GetDefaultDevice()))
        return;
    for (i = 0; i < n; i++) {
        if (IsUsbDevice(i) || waveOutGetDevCaps(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
            continue;
        if (uNew == n || wcscmp(caps.szPname, g_szOther) == 0)
            uNew = i;
    }
    if (uNew < n)
        SetDefaultDevice(uNew);
}

static BOOL HasSavedDevice(void)
{
    WCHAR sz[MAXPNAMELEN];

    return RegReadString(HKEY_CURRENT_USER, REG_APP_KEY, REG_APP_DEVICE, sz, MAXPNAMELEN) &&
           sz[0] != 0;
}

// A USB audio device may have come or gone. FALSE: usbaudio.dll has no wave
// device (yet).
static BOOL UsbChanged(void)
{
    UINT uDevice;
    BOOL fConnected;

    if (!FindUsbDevice(&uDevice))
        return FALSE;
    // Register before asking for the state, so that no change is missed. The
    // driver stays loaded: once is enough.
    if (!g_fUsbQueueSet && g_hUsbQueue)
        g_fUsbQueueSet = waveOutSetProperty(uDevice, &MM_PROPSET_DEVTOPOLOGY,
                                            MM_PROP_DEVTOPOLOGY_EVTMSG_REGISTER, NULL, 0, &g_hUsbQueue,
                                            sizeof(g_hUsbQueue)) == MMSYSERR_NOERROR;
    fConnected = UsbConnected();
    if (fConnected != g_fUsbConnected) {
        g_fUsbConnected = fConnected;
        if (!fConnected)
            SwitchFromUsb();
        else if (GetTickCount() - g_dwStartedAt >= USB_START_MS || !HasSavedDevice())
            SwitchToUsb();          // otherwise RestoreDevice decides
    }
    return TRUE;
}

static HANDLE CreateReadQueue(DWORD cbMessage)
{
    MSGQUEUEOPTIONS opt;

    memset(&opt, 0, sizeof(opt));
    opt.dwSize        = sizeof(opt);
    opt.dwMaxMessages = 8;
    opt.cbMaxMessage  = cbMessage;
    opt.bReadAccess   = TRUE;
    return CreateMsgQueue(NULL, &opt);
}

// The messages only say that something changed.
static void EmptyQueue(HANDLE hQueue)
{
    BYTE ab[sizeof(DEVDETAIL) + MAX_DEVCLASS_NAMELEN * sizeof(WCHAR) + DTP_EVTMSG_SIZE_MAX];
    DWORD cb, dwFlags;

    while (ReadMsgQueue(hQueue, ab, sizeof(ab), &cb, 0, &dwFlags))
        ;
}

// TRUE: done, or nothing to do. FALSE: the saved device is not there (yet).
static BOOL RestoreDevice(void)
{
    WAVEOUTCAPS caps;
    WCHAR szSaved[MAXPNAMELEN];
    UINT i, n = waveOutGetNumDevs();

    if (!RegReadString(HKEY_CURRENT_USER, REG_APP_KEY, REG_APP_DEVICE, szSaved, MAXPNAMELEN) ||
        szSaved[0] == 0)
        return TRUE;
    for (i = 0; i < n; i++) {
        if (waveOutGetDevCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR &&
            wcscmp(caps.szPname, szSaved) == 0) {
            if (IsUsbDevice(i) && !UsbConnected())
                return FALSE;           // unplugged
            if (i != GetDefaultDevice())
                SetDefaultDevice(i);
            return TRUE;
        }
    }
    return FALSE;
}

// The menu text of a device. FALSE if it is a USB device that is unplugged
// (CE keeps its wave device).
static BOOL DeviceLabel(UINT uDevice, const WAVEOUTCAPS *pCaps, WCHAR *pszLabel, DWORD cchLabel)
{
    LPCWSTR p = pCaps->szPname;
    BOOL fPresent = TRUE;
    DWORD i = 0;

    if (IsUsbDevice(uDevice)) {
        fPresent = UsbConnected();
        p = fPresent ? L"USB audio" : L"USB audio (not connected)";
    }
    for (; *p != 0 && i + 2 < cchLabel; p++) {
        if (*p == L'&')             // not a menu shortcut
            pszLabel[i++] = L'&';
        pszLabel[i++] = *p;
    }
    pszLabel[i] = 0;
    return fPresent;
}

// Puts the list on top of the menu, the default device marked.
static void AddDeviceMenu(HMENU hMenu)
{
    WAVEOUTCAPS caps;
    WCHAR szLabel[2 * MAXPNAMELEN];
    UINT i, n = waveOutGetNumDevs(), uDefault = GetDefaultDevice(), uPos = 0, uFlags;

    if (n > MAX_DEVICES)
        n = MAX_DEVICES;
    if (n == 0)
        return;
    InsertMenu(hMenu, uPos++, MF_BYPOSITION | MF_STRING | MF_GRAYED, 0, L"Audio Output Device:");
    for (i = 0; i < n; i++) {
        if (waveOutGetDevCaps(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
            continue;
        uFlags = MF_BYPOSITION | MF_STRING;
        if (!DeviceLabel(i, &caps, szLabel, sizeof(szLabel) / sizeof(szLabel[0])))
            uFlags |= MF_GRAYED;
        InsertMenu(hMenu, uPos++, uFlags, IDM_DEVICE + i, szLabel);
        if (i == uDefault)
            CheckMenuRadioItem(hMenu, uPos - 1, uPos - 1, uPos - 1, MF_BYPOSITION);
    }
    InsertMenu(hMenu, uPos, MF_BYPOSITION | MF_SEPARATOR, 0, NULL);
}

static void PickDevice(UINT uDevice)
{
    WAVEOUTCAPS caps;

    KillTimer(g_hwndMain, TIMER_DEVICE);    // the user has chosen
    KillTimer(g_hwndMain, TIMER_USB);
    if (waveOutGetDevCaps(uDevice, &caps, sizeof(caps)) != MMSYSERR_NOERROR)
        return;
    if (uDevice == GetDefaultDevice() || SetDefaultDevice(uDevice))
        SaveDevice(caps.szPname);
}

// ---------------------------------------------------------------------------
// Tray icon
// ---------------------------------------------------------------------------
// Adds or modifies the tray icon. uFlags selects what is set: NIF_ICON (the
// on/muted icon), NIF_TIP (the tooltip with the level), NIF_MESSAGE.
static BOOL TrayIcon(DWORD dwMessage, UINT uFlags)
{
    NOTIFYICONDATA nid;

    memset(&nid, 0, sizeof(nid));
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = g_hwndMain;
    nid.uID              = TRAY_ID;
    nid.uFlags           = uFlags;
    nid.uCallbackMessage = WM_TRAYNOTIFY;
    nid.hIcon            = g_fMute ? g_hIconMute : g_hIconOn;
    if (g_fMute)
        wsprintf(nid.szTip, L"Volume: muted (%d%%)", g_nLevel);
    else
        wsprintf(nid.szTip, L"Volume: %d%%", g_nLevel);
    return Shell_NotifyIcon(dwMessage, &nid);
}

// Mute changed: new icon and tooltip.
static void UpdateTrayIcon(void)
{
    if (g_fTrayAdded)
        TrayIcon(NIM_MODIFY, NIF_ICON | NIF_TIP);
}

// Level changed: the tooltip only, and only when the popup closes. Updating
// the tray on every slider move made the taskbar flicker.
static void UpdateTrayTip(void)
{
    if (g_fTrayAdded)
        TrayIcon(NIM_MODIFY, NIF_TIP);
}

// ---------------------------------------------------------------------------
// Volume popup
// ---------------------------------------------------------------------------
static void HidePopup(void)
{
    if (g_hdlg && IsWindowVisible(g_hdlg)) {
        ShowWindow(g_hdlg, SW_HIDE);
        g_dwHiddenAt = GetTickCount();
        SaveState();
        UpdateTrayTip();
    }
}

// xCenter: screen X coordinate the popup is centered on (the tray click).
static void ShowPopup(int xCenter)
{
    RECT rcWork, rcDlg;
    DWORD dw;
    int cx, cy, x;

    // Pick up changes made elsewhere (Volume & Sounds) while not muted.
    if (!g_fMute && waveOutGetVolume((HWAVEOUT)0, &dw) == MMSYSERR_NOERROR)
        g_nLevel = VolumeToLevel(dw);

    // Vertical trackbar: the top is the minimum, so invert.
    SendDlgItemMessage(g_hdlg, IDC_SLIDER, TBM_SETPOS, TRUE, VOL_MAX - g_nLevel);
    CheckDlgButton(g_hdlg, IDC_MUTE, g_fMute ? BST_CHECKED : BST_UNCHECKED);

    // Centered on the click horizontally (kept inside the work area), just
    // above the taskbar vertically.
    SystemParametersInfo(SPI_GETWORKAREA, 0, &rcWork, 0);
    GetWindowRect(g_hdlg, &rcDlg);
    cx = rcDlg.right - rcDlg.left;
    cy = rcDlg.bottom - rcDlg.top;
    x  = xCenter - cx / 2;
    if (x > rcWork.right - cx - 2)
        x = rcWork.right - cx - 2;
    if (x < rcWork.left + 2)
        x = rcWork.left + 2;
    SetWindowPos(g_hdlg, HWND_TOPMOST, x, rcWork.bottom - cy - 2, 0, 0, SWP_NOSIZE);
    g_nSoundLevel = g_nLevel;

    ShowWindow(g_hdlg, SW_SHOW);
    SetForegroundWindow(g_hdlg);
    SetFocus(GetDlgItem(g_hdlg, IDC_SLIDER));
}

static BOOL CALLBACK VolumeDlgProc(HWND hdlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg) {
    case WM_INITDIALOG:
        SendDlgItemMessage(hdlg, IDC_SLIDER, TBM_SETRANGE, FALSE, MAKELONG(0, VOL_MAX));
        SendDlgItemMessage(hdlg, IDC_SLIDER, TBM_SETTICFREQ, VOL_TICK_FREQ, 0);
        SendDlgItemMessage(hdlg, IDC_SLIDER, TBM_SETLINESIZE, 0, 1);
        SendDlgItemMessage(hdlg, IDC_SLIDER, TBM_SETPAGESIZE, 0, VOL_PAGE);
        return TRUE;

    case WM_VSCROLL:
        if ((HWND)lParam == GetDlgItem(hdlg, IDC_SLIDER)) {
            int nPos = (int)SendMessage((HWND)lParam, TBM_GETPOS, 0, 0);
            g_nLevel = VOL_MAX - nPos;
            if (!g_fMute)
                ApplyVolume();

            // Once the slider is released (mouse up or key up), play the
            // default sound at the new level, as Windows XP does. Not on
            // every step of a drag, which would stack dozens of sounds.
            if (LOWORD(wParam) == TB_ENDTRACK && g_nLevel != g_nSoundLevel) {
                g_nSoundLevel = g_nLevel;
                if (!g_fMute)
                    MessageBeep(MB_OK);
            }
        }
        return TRUE;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_MUTE:
            if (HIWORD(wParam) == BN_CLICKED) {
                g_fMute = IsDlgButtonChecked(hdlg, IDC_MUTE) == BST_CHECKED;
                ApplyVolume();
                UpdateTrayIcon();
            }
            return TRUE;
        case IDOK:
        case IDCANCEL:
            HidePopup();
            return TRUE;
        }
        break;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE)
            HidePopup();
        break;
    }
    return FALSE;
}

// ---------------------------------------------------------------------------
// Hidden main window
// ---------------------------------------------------------------------------
// Where the tray icon was clicked. The tray callback is sent by Explorer, so
// GetMessagePos() does not carry the click (it returned 0,0); GetCursorPos
// returns the last mouse/touch position. If it fails or gives 0,0 (an OS
// design without cursor support), use the right end of the taskbar, where
// the notification area is.
static POINT GetClickPoint(void)
{
    POINT pt;
    RECT rcWork;

    if (GetCursorPos(&pt) && (pt.x != 0 || pt.y != 0))
        return pt;

    SystemParametersInfo(SPI_GETWORKAREA, 0, &rcWork, 0);
    pt.x = rcWork.right;
    pt.y = rcWork.bottom;
    return pt;
}

static void OpenCpl(LPCWSTR pszParams)
{
    SHELLEXECUTEINFO sei;

    memset(&sei, 0, sizeof(sei));
    sei.cbSize       = sizeof(sei);
    sei.fMask        = SEE_MASK_FLAG_NO_UI;
    sei.hwnd         = g_hwndMain;
    sei.lpFile       = CPL_LAUNCHER;
    sei.lpParameters = pszParams;
    sei.nShow        = SW_SHOW;
    ShellExecuteEx(&sei);
}

static void ShowTrayMenu(void)
{
    HMENU hMenu = LoadMenu(g_hInst, MAKEINTRESOURCE(IDM_TRAY));
    POINT pt = GetClickPoint();

    if (!hMenu)
        return;
    if (GetFileAttributes(CPL_AUDIODEST_FILE) == 0xFFFFFFFF)
        DeleteMenu(GetSubMenu(hMenu, 0), IDM_AUDIODEST, MF_BYCOMMAND);
    AddDeviceMenu(GetSubMenu(hMenu, 0));
    SetForegroundWindow(g_hwndMain);
    TrackPopupMenu(GetSubMenu(hMenu, 0),TPM_RIGHTALIGN | TPM_BOTTOMALIGN,
                   pt.x, pt.y, 0, g_hwndMain, NULL);
    DestroyMenu(hMenu);
}

static void StopVolumeRepeat(HWND hwnd)
{
    if (g_idRepeatKey != 0) {
        KillTimer(hwnd, TIMER_KEY_REPEAT);
        g_idRepeatKey = 0;
    }
}

static void ApplyVolumeKeyAction(HWND hwnd, int idHotKey)
{
    DWORD dw;
    BOOL  fWasMute = g_fMute;

    // Pick up changes made elsewhere (Volume & Sounds) while not muted.
    if (!g_fMute && waveOutGetVolume((HWAVEOUT)0, &dw) == MMSYSERR_NOERROR)
        g_nLevel = VolumeToLevel(dw);

    switch (idHotKey) {
    case HOTKEY_VOL_MUTE:
        g_fMute = !g_fMute;
        break;
    case HOTKEY_VOL_DOWN:
        g_fMute = FALSE;
        g_nLevel -= VOL_KEY_STEP;
        if (g_nLevel < 0)
            g_nLevel = 0;
        break;
    case HOTKEY_VOL_UP:
        g_fMute = FALSE;
        g_nLevel += VOL_KEY_STEP;
        if (g_nLevel > VOL_MAX)
            g_nLevel = VOL_MAX;
        break;
    default:
        return;
    }

    ApplyVolume();

    if (g_hdlg && IsWindowVisible(g_hdlg)) {
        SendDlgItemMessage(g_hdlg, IDC_SLIDER, TBM_SETPOS, TRUE, VOL_MAX - g_nLevel);
        CheckDlgButton(g_hdlg, IDC_MUTE, g_fMute ? BST_CHECKED : BST_UNCHECKED);
        g_nSoundLevel = g_nLevel;
    }

    if (g_fMute != fWasMute)
        UpdateTrayIcon();

    // Debounce registry writes (hive may be on SD card) and tooltip updates.
    g_fKeySavePending = TRUE;
    SetTimer(hwnd, TIMER_KEY_SAVE, 1000, NULL);
}

static void HandleVolumeHotKey(HWND hwnd, int idHotKey, LPARAM lParam)
{
    if (idHotKey == HOTKEY_VOL_UP || idHotKey == HOTKEY_VOL_DOWN) {
        if ((LOWORD(lParam) & MOD_KEYUP) != 0) {
            if (g_idRepeatKey == idHotKey)
                StopVolumeRepeat(hwnd);
            return;
        }
        ApplyVolumeKeyAction(hwnd, idHotKey);
        if ((idHotKey == HOTKEY_VOL_UP && g_nLevel >= VOL_MAX) ||
            (idHotKey == HOTKEY_VOL_DOWN && g_nLevel <= 0)) {
            StopVolumeRepeat(hwnd);
        } else {
            g_idRepeatKey = idHotKey;
            SetTimer(hwnd, TIMER_KEY_REPEAT, VOL_REPEAT_DELAY_MS, NULL);
        }
        return;
    }

    if (idHotKey == HOTKEY_VOL_MUTE) {
        StopVolumeRepeat(hwnd);
        ApplyVolumeKeyAction(hwnd, idHotKey);
    }
}

static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg) {
    case WM_TRAYNOTIFY:
        if (wParam != TRAY_ID)
            break;
        switch (lParam) {
        case WM_LBUTTONUP:
            if (IsWindowVisible(g_hdlg)) {
                HidePopup();
            } else if (GetTickCount() - g_dwHiddenAt > 300) {
                // A click on the icon while the popup is open first takes
                // the focus away and closes it; do not reopen it at once.
                ShowPopup(GetClickPoint().x);
            }
            break;
        case WM_RBUTTONUP:
            HidePopup();
            ShowTrayMenu();
            break;
        }
        return 0;

    case WM_HOTKEY:
        HandleVolumeHotKey(hwnd, (int)wParam, lParam);
        return 0;

    case WM_TIMER:
        // The taskbar was not ready yet: try to add the icon again.
        if (wParam == TIMER_TRAY_RETRY) {
            g_fTrayAdded = TrayIcon(NIM_ADD, NIF_MESSAGE | NIF_ICON | NIF_TIP);
            g_nTrayRetries++;
            if (g_fTrayAdded || g_nTrayRetries >= 30)   // give up after a minute
                KillTimer(hwnd, TIMER_TRAY_RETRY);
        } else if (wParam == TIMER_DEVICE) {
            if (RestoreDevice() || ++g_nDeviceRetries >= DEVICE_RETRIES)
                KillTimer(hwnd, TIMER_DEVICE);
        } else if (wParam == TIMER_USB) {
            if (UsbChanged() || ++g_nUsbRetries >= USB_RETRIES)
                KillTimer(hwnd, TIMER_USB);
        } else if (wParam == TIMER_KEY_SAVE) {
            KillTimer(hwnd, TIMER_KEY_SAVE);
            g_fKeySavePending = FALSE;
            SaveState();
            UpdateTrayTip();
        } else if (wParam == TIMER_KEY_REPEAT) {
            if (g_idRepeatKey == 0) {
                KillTimer(hwnd, TIMER_KEY_REPEAT);
            } else {
                ApplyVolumeKeyAction(hwnd, g_idRepeatKey);
                if ((g_idRepeatKey == HOTKEY_VOL_UP && g_nLevel >= VOL_MAX) ||
                    (g_idRepeatKey == HOTKEY_VOL_DOWN && g_nLevel <= 0)) {
                    StopVolumeRepeat(hwnd);
                } else {
                    SetTimer(hwnd, TIMER_KEY_REPEAT, VOL_REPEAT_RATE_MS, NULL);
                }
            }
        }
        return 0;

    case WM_COMMAND:
        if (LOWORD(wParam) >= IDM_DEVICE && LOWORD(wParam) < IDM_DEVICE + MAX_DEVICES) {
            PickDevice(LOWORD(wParam) - IDM_DEVICE);
            return 0;
        }
        switch (LOWORD(wParam)) {
        case IDM_SETTINGS:
            OpenCpl(CPL_SOUNDS);
            break;
        case IDM_AUDIODEST:
            OpenCpl(CPL_AUDIODEST);
            break;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            break;
        }
        return 0;

    case WM_DESTROY:
        StopVolumeRepeat(hwnd);
        UnregisterHotKey(hwnd, HOTKEY_VOL_MUTE);
        UnregisterHotKey(hwnd, HOTKEY_VOL_DOWN);
        UnregisterHotKey(hwnd, HOTKEY_VOL_UP);
        if (g_fKeySavePending) {
            KillTimer(hwnd, TIMER_KEY_SAVE);
            g_fKeySavePending = FALSE;
            SaveState();
        }
        HidePopup();
        if (g_fTrayAdded)
            TrayIcon(NIM_DELETE, 0);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow)
{
    INITCOMMONCONTROLSEX icc;
    WNDCLASS wc;
    HANDLE hMutex, hNotify = NULL, ahQueue[2];
    const GUID guidWave = { 0xe92bc203, 0x8354, 0x4043,     // CE_DRIVER_WAVEDEV_GUID
                            { 0xa0, 0x6f, 0x2a, 0x17, 0x0b, 0xf6, 0xf2, 0x27 } };
    DWORD dwWait;
    BOOL fQuit = FALSE;
    MSG msg;

    // One instance only.
    hMutex = CreateMutex(NULL, FALSE, MUTEX_NAME);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return 0;
    }

    g_hInst = hInstance;
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    g_hIconOn   = (HICON)LoadImage(hInstance, MAKEINTRESOURCE(IDI_TRAY), IMAGE_ICON, 16, 16, 0);
    g_hIconMute = (HICON)LoadImage(hInstance, MAKEINTRESOURCE(IDI_TRAY_MUTE), IMAGE_ICON, 16, 16, 0);

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = CLASS_NAME;
    if (!RegisterClass(&wc))
        return 0;

    g_hwndMain = CreateWindow(CLASS_NAME, L"Volume", WS_POPUP, 0, 0, 0, 0,
                              NULL, NULL, hInstance, NULL);
    g_hdlg = CreateDialog(hInstance, MAKEINTRESOURCE(IDD_VOLUME), g_hwndMain, VolumeDlgProc);
    if (!g_hwndMain || !g_hdlg)
        return 0;

    LoadState();
    ApplyVolume();
    if (!RestoreDevice())
        SetTimer(g_hwndMain, TIMER_DEVICE, DEVICE_RETRY_MS, NULL);
    g_dwStartedAt = GetTickCount();
    // [0]: new wave devices (the first USB device), [1]: usbaudio.dll's messages
    ahQueue[0] = CreateReadQueue(sizeof(DEVDETAIL) + MAX_DEVCLASS_NAMELEN * sizeof(WCHAR));
    ahQueue[1] = g_hUsbQueue = CreateReadQueue(DTP_EVTMSG_SIZE_MAX);
    if (ahQueue[0])
        hNotify = RequestDeviceNotifications(&guidWave, ahQueue[0], FALSE);
    UsbChanged();

    RegisterHotKey(g_hwndMain, HOTKEY_VOL_MUTE, 0,         VK_VOLUME_MUTE);
    RegisterHotKey(g_hwndMain, HOTKEY_VOL_DOWN, MOD_KEYUP, VK_VOLUME_DOWN);
    RegisterHotKey(g_hwndMain, HOTKEY_VOL_UP,   MOD_KEYUP, VK_VOLUME_UP);

    g_fTrayAdded = TrayIcon(NIM_ADD, NIF_MESSAGE | NIF_ICON | NIF_TIP);
    if (!g_fTrayAdded)
        SetTimer(g_hwndMain, TIMER_TRAY_RETRY, 2000, NULL);

    while (!fQuit) {
        dwWait = MsgWaitForMultipleObjectsEx((ahQueue[0] && ahQueue[1]) ? 2 : 0, ahQueue, INFINITE,
                                             QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (ahQueue[0] && ahQueue[1] && dwWait <= WAIT_OBJECT_0 + 1) {
            EmptyQueue(ahQueue[dwWait - WAIT_OBJECT_0]);
            KillTimer(g_hwndMain, TIMER_USB);
            if (!UsbChanged()) {        // the wave API may see a new device later
                g_nUsbRetries = 0;
                SetTimer(g_hwndMain, TIMER_USB, USB_RETRY_MS, NULL);
            }
        }
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                fQuit = TRUE;
                break;
            }
            if (!IsDialogMessage(g_hdlg, &msg)) {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
        }
    }
    if (g_fUsbQueueSet) {
        UINT uDevice;
        if (FindUsbDevice(&uDevice))
            waveOutSetProperty(uDevice, &MM_PROPSET_DEVTOPOLOGY, MM_PROP_DEVTOPOLOGY_EVTMSG_UNREGISTER,
                               NULL, 0, &g_hUsbQueue, sizeof(g_hUsbQueue));
    }
    if (hNotify)
        StopDeviceNotifications(hNotify);
    if (ahQueue[0])
        CloseMsgQueue(ahQueue[0]);
    if (ahQueue[1])
        CloseMsgQueue(ahQueue[1]);

    if (g_hIconOn)
        DestroyIcon(g_hIconOn);
    if (g_hIconMute)
        DestroyIcon(g_hIconMute);
    if (hMutex)
        CloseHandle(hMutex);
    return 0;
}
