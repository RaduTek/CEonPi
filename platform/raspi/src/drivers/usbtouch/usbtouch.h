//
// usbtouch.h - USB HID multitouch screen driver (src\drivers\usbtouch,
// usbtouch.dll). See docs\usbtouch.md.
//
// One DLL with two halves that share g_tp:
//   hidtouch.cpp  HID client, loaded by usbhid.dll for each touch screen
//                 collection (Drivers\HID\LoadClients\...\13_4)
//   tchpdd.cpp    PDD under the CE 7 touch stream MDD, loaded by tchproxy
//                 from Drivers\Touch, with or without a monitor attached
//
#ifndef _USBTOUCH_H_
#define _USBTOUCH_H_

#include <windows.h>
#include <types.h>
#include <ceddk.h>
#include <devload.h>
#include <pkfuncs.h>
#include <pm.h>
#include <tchstream.h>
#include <tchstreamddsi.h>

#define UT_MAX_CONTACTS         CETOUCHINPUT_MAX_SIMULTANEOUS   // 16

// LogTouches (registry): retail messages
#define UT_LOG_TOUCH            1       // one line per finger down / up
#define UT_LOG_RAW              2       // also the descriptor and raw reports

// One finger, kept from down to up
typedef struct {
    BOOL    fUsed;
    BOOL    fDown;                      // DOWN has been reported
    BOOL    fSeen;                      // touching in the current frame
    BOOL    fMoved;
    DWORD   dwHidId;                    // the device's contact identifier
    INT     x;                          // quarter pixels
    INT     y;
} UT_CONTACT;

// State shared by the two halves, guarded by cs
class CTouchPanel
{
public:
    CTouchPanel();
    ~CTouchPanel();

    CRITICAL_SECTION cs;

    // Registry
    DWORD   dwMaxContacts;
    DWORD   fSwapXY;
    DWORD   fFlipX;
    DWORD   fFlipY;
    DWORD   dwPriority;
    DWORD   dwLog;

    DWORD   dwRotation;                 // the picture's turn, 90 degree steps clockwise
    DWORD   dwScreenWidth;
    DWORD   dwScreenHeight;

    // Touch half
    DWORD   hMddContext;                // 0 = not loaded
    PFN_TCH_MDD_REPORTSAMPLESET pfnReport;
    BOOL    fEnabled;
    BOOL    fPaused;                    // D3/D4

    UT_CONTACT aContacts[UT_MAX_CONTACTS];  // the index is the CE touch ID
};

extern CTouchPanel g_tp;

void TpReadRegistry(void);

// A frame: TpFrameBegin, TpFrameContact for each touching finger, then
// TpFrameEnd reports it (fingers not seen in it have lifted). nx of dx and
// ny of dy: position in the device's range, 0 <= n < d.
void TpFrameBegin(void);
void TpFrameContact(DWORD dwHidId, DWORD nx, DWORD dx, DWORD ny, DWORD dy);
void TpFrameEnd(void);

// Lifts all fingers (device gone, driver paused)
void TpReleaseAll(void);

#endif // _USBTOUCH_H_
