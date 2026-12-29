//
// cirkeys.c - IR remote key injection for cir.dll, CEonPi
//
// Turns decoded frames into keyboard input with keybd_event, as CE's
// consumer-control HID driver (conshid) does for media keys. Only Windows
// Media Center remotes (RC6 MCE, address 0x800F04) have a key map, built in
// below; registry MceKeymap=0 turns it off. Other remotes only show up in the
// log, in irtest and through IOCTL_CIR_GET_FRAME.
//
// Key state: a frame without CIR_FLAG_REPEAT presses its key (releasing the
// previous one first). Repeat frames keep it down; from RepeatDelayMs after
// the press each one also sends another key down (auto-repeat at the
// remote's frame rate, ~9.5/s for MCE). The key goes up KeyUpMs after the
// last frame (the IST calls CirKeysPoll when that time comes).
//
// MCE remotes have no keys for many buttons in CE 7 (no WM_APPCOMMAND, no
// fast forward / rewind / record virtual keys): those buttons send the
// otherwise unused function keys F13..F24, which applications can bind.
// Power is not mapped: VK_OFF would suspend, which halts this BSP.
//
#include <windows.h>
#include <pkfuncs.h>
#include <cirapi.h>
#include "cirkeys.h"

#define MCE_ADDRESS         0x800F04    // dwAddress of an MCE remote's buttons

typedef struct {
    BYTE bCommand;          // RC6 MCE command byte
    BYTE bVk;               // virtual key
    WORD wScan;             // PC scan code set 1; 0xE0xx = extended
} MCE_KEY;

// Command codes: 0x01..0x06, 0x0D and 0x1E..0x22 verified on the test
// remote; the others are the usual MCE remote codes, not yet verified.
static const MCE_KEY s_aMceKeys[] = {
    { 0x00, '0',                    0x000B },
    { 0x01, '1',                    0x0002 },
    { 0x02, '2',                    0x0003 },
    { 0x03, '3',                    0x0004 },
    { 0x04, '4',                    0x0005 },
    { 0x05, '5',                    0x0006 },
    { 0x06, '6',                    0x0007 },
    { 0x07, '7',                    0x0008 },
    { 0x08, '8',                    0x0009 },
    { 0x09, '9',                    0x000A },
    { 0x0A, VK_ESCAPE,              0x0001 },   // Clear
    { 0x0B, VK_RETURN,              0x001C },   // Enter
    { 0x0D, VK_LWIN,                0xE05B },   // Windows (green) button: Start
    { 0x0E, VK_VOLUME_MUTE,         0xE020 },
    { 0x0F, VK_APPS,                0xE05D },   // More info: context menu
    { 0x10, VK_VOLUME_UP,           0xE030 },
    { 0x11, VK_VOLUME_DOWN,         0xE02E },
    { 0x12, VK_PRIOR,               0xE049 },   // Channel / page up
    { 0x13, VK_NEXT,                0xE051 },   // Channel / page down
    { 0x14, VK_F14,                 0x0065 },   // Fast forward
    { 0x15, VK_F13,                 0x0064 },   // Rewind
    { 0x16, VK_MEDIA_PLAY_PAUSE,    0xE022 },   // Play
    { 0x17, VK_F15,                 0x0066 },   // Record
    { 0x18, VK_MEDIA_PLAY_PAUSE,    0xE022 },   // Pause
    { 0x19, VK_MEDIA_STOP,          0xE024 },
    { 0x1A, VK_MEDIA_NEXT_TRACK,    0xE019 },   // Skip
    { 0x1B, VK_MEDIA_PREV_TRACK,    0xE010 },   // Replay
    { 0x1D, VK_MULTIPLY,            0x0037 },   // *
    { 0x1E, VK_UP,                  0xE048 },
    { 0x1F, VK_DOWN,                0xE050 },
    { 0x20, VK_LEFT,                0xE04B },
    { 0x21, VK_RIGHT,               0xE04D },
    { 0x22, VK_RETURN,              0x001C },   // OK
    { 0x23, VK_BACK,                0x000E },   // Back
    { 0x24, VK_F18,                 0x0069 },   // DVD menu
    { 0x25, VK_F17,                 0x0068 },   // Live TV
    { 0x26, VK_F16,                 0x0067 },   // Guide
    { 0x27, VK_ZOOM,                0x0000 },   // Zoom / aspect
    { 0x48, VK_F19,                 0x006A },   // Recorded TV
    { 0x5A, VK_F20,                 0x006B },   // Teletext
    { 0x5B, VK_F21,                 0x006C },   // Red
    { 0x5C, VK_F22,                 0x006D },   // Green
    { 0x5D, VK_F23,                 0x006E },   // Yellow
    { 0x5E, VK_F24,                 0x0076 },   // Blue
    { 0x6E, VK_MEDIA_PLAY_PAUSE,    0xE022 },   // Play/Pause - from small HP remote
};

static struct {
    BOOL fMce;
    DWORD dwKeyUpMs;
    DWORD dwRepeatDelayMs;
    DWORD dwLog;
    BOOL fWmgrWarned;

    BYTE bVk;               // key held down (0 = none)
    WORD wScan;
    DWORD dwDownTick;       // when it was pressed
    DWORD dwLastTick;       // last frame for it
} k;

void CirKeysInit(BOOL fMceKeymap, DWORD dwKeyUpMs, DWORD dwRepeatDelayMs, DWORD dwLog)
{
    memset(&k, 0, sizeof(k));
    k.fMce = fMceKeymap;
    k.dwKeyUpMs = dwKeyUpMs;
    k.dwRepeatDelayMs = dwRepeatDelayMs;
    k.dwLog = dwLog;
}

static BOOL Lookup(const CIR_FRAME *pf, BYTE *pbVk, WORD *pwScan)
{
    int i;

    if (k.fMce && pf->dwProtocol == CIR_PROTO_RC6_MCE && pf->dwAddress == MCE_ADDRESS) {
        for (i = 0; i < (int)(sizeof(s_aMceKeys) / sizeof(s_aMceKeys[0])); i++) {
            if (s_aMceKeys[i].bCommand == pf->dwCommand) {
                *pbVk = s_aMceKeys[i].bVk;
                *pwScan = s_aMceKeys[i].wScan;
                return TRUE;
            }
        }
    }
    return FALSE;
}

static void SendKey(BYTE bVk, WORD wScan, BOOL fUp)
{
    DWORD dwFlags = 0;

    if ((wScan & 0xFF00) == 0xE000) dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (fUp) dwFlags |= KEYEVENTF_KEYUP;
    keybd_event(bVk, (BYTE)wScan, dwFlags, 0);
}

static void Release(void)
{
    if (k.bVk == 0) return;
    SendKey(k.bVk, k.wScan, TRUE);
    if (k.dwLog) RETAILMSG(1, (L"cir: key 0x%02X up\r\n", k.bVk));
    k.bVk = 0;
}

void CirKeysFrame(const CIR_FRAME *pf)
{
    BYTE bVk;
    WORD wScan;
    DWORD dwNow = GetTickCount();

    if (pf->dwProtocol == CIR_PROTO_NONE) return;       // noise
    if (!Lookup(pf, &bVk, &wScan)) {
        // Another button or remote: let go of the held key
        Release();
        return;
    }
    if (!IsAPIReady(SH_WMGR)) {
        if (!k.fWmgrWarned) {
            RETAILMSG(1, (L"cir: window manager not ready, key dropped\r\n"));
            k.fWmgrWarned = TRUE;
        }
        return;
    }

    if (k.bVk == bVk && (pf->dwFlags & CIR_FLAG_REPEAT)) {
        // Button held
        k.dwLastTick = dwNow;
        if (dwNow - k.dwDownTick >= k.dwRepeatDelayMs) SendKey(bVk, wScan, FALSE);
        return;
    }

    // New press (or a repeat after the key already timed out)
    Release();
    SendKey(bVk, wScan, FALSE);
    k.bVk = bVk;
    k.wScan = wScan;
    k.dwDownTick = dwNow;
    k.dwLastTick = dwNow;
    if (k.dwLog) RETAILMSG(1, (L"cir: key 0x%02X down\r\n", bVk));
}

DWORD CirKeysPoll(void)
{
    DWORD dwElapsed;

    if (k.bVk == 0) return INFINITE;
    dwElapsed = GetTickCount() - k.dwLastTick;
    if (dwElapsed >= k.dwKeyUpMs) {
        Release();
        return INFINITE;
    }
    return k.dwKeyUpMs - dwElapsed;
}

void CirKeysReleaseAll(void)
{
    Release();
}
