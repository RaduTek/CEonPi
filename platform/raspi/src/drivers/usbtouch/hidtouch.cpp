//
// hidtouch.cpp - the HID half of usbtouch.dll: client of usbhid.dll for touch
// screen collections (usage page 0x0D, usage 0x04) and for the device
// configuration collection (usage 0x0E) that holds the Device Mode.
//
// Everything comes from the report descriptor, through CE's HID parser
// (hidparse.lib). A touch report has a logical collection for each finger it
// can hold: tip switch, contact identifier, X, Y. The contact count tells how
// many fingers the frame has; when they do not fit in one report, the next
// reports carry the rest (with contact count 0, or the same count again).
//
#include "usbtouch.h"
#include <hidpi.h>
#include <hiddi.h>

// Digitizer page (HID Usage Tables, chapter 16)
#define DIG_TOUCH_SCREEN        0x04
#define DIG_DEVICE_CONFIG       0x0E
#define DIG_TIP_SWITCH          0x42
#define DIG_CONFIDENCE          0x47
#define DIG_CONTACT_ID          0x51
#define DIG_DEVICE_MODE         0x52
#define DIG_CONTACT_COUNT       0x54
#define DIG_CONTACT_COUNT_MAX   0x55
#define DIG_SCAN_TIME           0x56
#define DEVICE_MODE_MULTITOUCH  2

#define REPORT_QUEUE            32
#define CONTROL_TIMEOUT_MS      1000
#define MAX_BUTTONS             32
#define RAW_REPORTS             3       // logged after each contact count change

#define HID_OK(s)               ((s) >= 0)

typedef struct {
    USHORT  usLink;                     // link collection
    UCHAR   bReportId;
    BOOL    fConfidence;                // has the confidence bit
    LONG    lMinX, lMinY;
    DWORD   dwRangeX, dwRangeY;         // number of positions
    USHORT  cBitsX, cBitsY;
} FINGER;

typedef struct {
    HID_HANDLE  hDevice;
    PCHID_FUNCS pFuncs;
    PHIDP_PREPARSED_DATA pPpd;
    HIDP_CAPS   caps;
    HANDLE      hThread;

    FINGER      aFingers[UT_MAX_CONTACTS];
    DWORD       cFingers;

    // Frame being put together
    DWORD       dwRemaining;            // fingers still to come
    ULONG       ulScanTime;

    // Raw log
    ULONG       ulLogCount;
    DWORD       cLogLeft;
} HIDTOUCH;

// The device that feeds the touch driver; one at a time
static HIDTOUCH *volatile s_pActive;

//------------------------------------------------------------------------------
// Logging
//
static void LogBytes(LPCWSTR pszWhat, const BYTE *pb, DWORD cb)
{
    static const WCHAR szHex[] = L"0123456789ABCDEF";
    WCHAR sz[32 * 3 + 1];
    DWORD i, n, off;

    for (off = 0; off < cb; off += n) {
        n = min(cb - off, 32);
        for (i = 0; i < n; i++) {
            sz[i * 3] = szHex[pb[off + i] >> 4];
            sz[i * 3 + 1] = szHex[pb[off + i] & 15];
            sz[i * 3 + 2] = L' ';
        }
        sz[n * 3] = 0;
        RETAILMSG(1, (L"USBTOUCH: %s %s\r\n", pszWhat, sz));
    }
}

static void LogCaps(HIDTOUCH *pDev, HIDP_REPORT_TYPE type, USHORT cValues, USHORT cButtons)
{
    LPCWSTR pszType = (type == HidP_Input) ? L"in" : L"feature";
    HIDP_VALUE_CAPS *pv;
    HIDP_BUTTON_CAPS *pb;
    USHORT i;

    if (cValues != 0) {
        pv = (HIDP_VALUE_CAPS *)LocalAlloc(LPTR, cValues * sizeof(*pv));
        if ((pv != NULL) && HID_OK(HidP_GetValueCaps(type, pv, &cValues, pDev->pPpd))) {
            for (i = 0; i < cValues; i++)
                RETAILMSG(1, (L"USBTOUCH: %s report %u link %u value %02X:%02X bits %u x%u range %d..%d\r\n",
                              pszType, pv[i].ReportID, pv[i].LinkCollection, pv[i].UsagePage,
                              pv[i].NotRange.Usage, pv[i].BitSize, pv[i].ReportCount,
                              pv[i].LogicalMin, pv[i].LogicalMax));
        }
        LocalFree(pv);
    }
    if (cButtons != 0) {
        pb = (HIDP_BUTTON_CAPS *)LocalAlloc(LPTR, cButtons * sizeof(*pb));
        if ((pb != NULL) && HID_OK(HidP_GetButtonCaps(type, pb, &cButtons, pDev->pPpd))) {
            for (i = 0; i < cButtons; i++)
                RETAILMSG(1, (L"USBTOUCH: %s report %u link %u button %02X:%02X\r\n",
                              pszType, pb[i].ReportID, pb[i].LinkCollection, pb[i].UsagePage,
                              pb[i].NotRange.Usage));
        }
        LocalFree(pb);
    }
}

static void LogDevice(HIDTOUCH *pDev)
{
    WCHAR sz[64];
    DWORD cch = 0;

    sz[0] = 0;
    pDev->pFuncs->lpGetString(pDev->hDevice, HID_STRING_ID_IPRODUCT, 0, sz, 64, &cch);
    sz[63] = 0;
    RETAILMSG(1, (L"USBTOUCH: '%s' collection %02X:%02X, report bytes in %u feature %u, links %u\r\n",
                  sz, pDev->caps.UsagePage, pDev->caps.Usage, pDev->caps.InputReportByteLength,
                  pDev->caps.FeatureReportByteLength, pDev->caps.NumberLinkCollectionNodes));
    LogCaps(pDev, HidP_Input, pDev->caps.NumberInputValueCaps, pDev->caps.NumberInputButtonCaps);
    LogCaps(pDev, HidP_Feature, pDev->caps.NumberFeatureValueCaps, pDev->caps.NumberFeatureButtonCaps);
}

//------------------------------------------------------------------------------
// Feature reports
//
// usbhid.dll takes the report ID from the first byte and sends or receives the
// bytes after it. On the wire a numbered report starts with its ID as well, so
// it needs the ID twice: pb[0] for usbhid.dll and the report itself at pb + 1.
//
static BYTE *FeatureAlloc(HIDTOUCH *pDev, UCHAR bId, PCHAR *ppReport)
{
    BYTE *pb = (BYTE *)LocalAlloc(LPTR, pDev->caps.FeatureReportByteLength + 1);

    if (pb != NULL) {
        pb[0] = bId;
        *ppReport = (PCHAR)((bId != 0) ? pb + 1 : pb);
        **ppReport = (CHAR)bId;
    }
    return pb;
}

static DWORD FeatureTransferSize(HIDTOUCH *pDev, UCHAR bId)
{
    return pDev->caps.FeatureReportByteLength + ((bId != 0) ? 1 : 0);
}

static BOOL FindFeature(HIDTOUCH *pDev, USAGE usage, HIDP_VALUE_CAPS *pvc)
{
    USHORT c = 1;

    // BUFFER_TOO_SMALL (more than one match) still fills in the first
    memset(pvc, 0, sizeof(*pvc));
    HidP_GetSpecificValueCaps(HidP_Feature, HID_USAGE_PAGE_DIGITIZER, 0, usage, pvc, &c, pDev->pPpd);
    return pvc->UsagePage == HID_USAGE_PAGE_DIGITIZER;
}

// Reads the maximum number of contacts. Windows does so as well, and some
// controllers only report more than one finger after it.
static void ReadContactMax(HIDTOUCH *pDev)
{
    HIDP_VALUE_CAPS vc;
    BYTE *pb;
    PCHAR pReport;
    DWORD cb = 0, dwErr;
    ULONG ul = 0;

    if (!FindFeature(pDev, DIG_CONTACT_COUNT_MAX, &vc))
        return;
    pb = FeatureAlloc(pDev, vc.ReportID, &pReport);
    if (pb == NULL)
        return;
    dwErr = pDev->pFuncs->lpGetReport(pDev->hDevice, HidP_Feature, (PCHAR)pb,
                                      FeatureTransferSize(pDev, vc.ReportID), &cb, CONTROL_TIMEOUT_MS);
    if (g_tp.dwLog >= UT_LOG_RAW)
        LogBytes(L"contact count max report", pb, min(cb + 1, FeatureTransferSize(pDev, vc.ReportID)));
    if ((dwErr == ERROR_SUCCESS) &&
        HID_OK(HidP_GetUsageValue(HidP_Feature, HID_USAGE_PAGE_DIGITIZER, 0, DIG_CONTACT_COUNT_MAX, &ul,
                                  pDev->pPpd, pReport, pDev->caps.FeatureReportByteLength)))
        RETAILMSG(1, (L"USBTOUCH: the device reports up to %u contacts\r\n", ul));
    else
        RETAILMSG(1, (L"USBTOUCH: reading the maximum contact count failed (%u)\r\n", dwErr));
    LocalFree(pb);
}

// Digitizers can start in mouse mode; Device Mode 2 is multitouch.
static void SetDeviceMode(HIDTOUCH *pDev)
{
    HIDP_VALUE_CAPS vc;
    BYTE *pb;
    PCHAR pReport;
    DWORD cb = 0, dwErr;
    NTSTATUS st;

    if (!FindFeature(pDev, DIG_DEVICE_MODE, &vc))
        return;
    pb = FeatureAlloc(pDev, vc.ReportID, &pReport);
    if (pb == NULL)
        return;

    // Keep the other fields of the report, if the device lets us read it
    dwErr = pDev->pFuncs->lpGetReport(pDev->hDevice, HidP_Feature, (PCHAR)pb,
                                      FeatureTransferSize(pDev, vc.ReportID), &cb, CONTROL_TIMEOUT_MS);
    if (dwErr != ERROR_SUCCESS)
        memset(pb + 1, 0, pDev->caps.FeatureReportByteLength);
    if (g_tp.dwLog >= UT_LOG_RAW)
        LogBytes(L"device mode report", pb, FeatureTransferSize(pDev, vc.ReportID));
    pb[0] = vc.ReportID;
    *pReport = (CHAR)vc.ReportID;

    st = HidP_SetUsageValue(HidP_Feature, HID_USAGE_PAGE_DIGITIZER, vc.LinkCollection, DIG_DEVICE_MODE,
                            DEVICE_MODE_MULTITOUCH, pDev->pPpd, pReport,
                            pDev->caps.FeatureReportByteLength);
    if (HID_OK(st))
        dwErr = pDev->pFuncs->lpSetReport(pDev->hDevice, HidP_Feature, (PCHAR)pb,
                                          FeatureTransferSize(pDev, vc.ReportID), CONTROL_TIMEOUT_MS);
    RETAILMSG(1, (L"USBTOUCH: set device mode multitouch: parser %08X, transfer %u\r\n", st, dwErr));
    LocalFree(pb);
}

//------------------------------------------------------------------------------
// Report descriptor: the finger collections
//
static BOOL GetAxis(HIDTOUCH *pDev, USHORT usLink, USAGE usage, HIDP_VALUE_CAPS *pvc)
{
    USHORT c = 1;

    memset(pvc, 0, sizeof(*pvc));
    HidP_GetSpecificValueCaps(HidP_Input, HID_USAGE_PAGE_GENERIC, usLink, usage, pvc, &c, pDev->pPpd);
    return pvc->UsagePage == HID_USAGE_PAGE_GENERIC;
}

static DWORD AxisRange(const HIDP_VALUE_CAPS *pvc)
{
    if (pvc->LogicalMax > pvc->LogicalMin)
        return (DWORD)(pvc->LogicalMax - pvc->LogicalMin) + 1;
    // Unusable range (such as 0..0xFFFF declared as -1): the field's size
    return (pvc->BitSize < 31) ? (1UL << pvc->BitSize) : 0x7FFFFFFF;
}

static BOOL HasButton(HIDTOUCH *pDev, USHORT usLink, USAGE usage)
{
    HIDP_BUTTON_CAPS bc;
    USHORT c = 1;

    memset(&bc, 0, sizeof(bc));
    HidP_GetSpecificButtonCaps(HidP_Input, HID_USAGE_PAGE_DIGITIZER, usLink, usage, &bc, &c, pDev->pPpd);
    return bc.UsagePage == HID_USAGE_PAGE_DIGITIZER;
}

static BOOL FindFingers(HIDTOUCH *pDev)
{
    HIDP_VALUE_CAPS vx, vy;
    USHORT usLink;
    FINGER *pf;

    for (usLink = 0; usLink < pDev->caps.NumberLinkCollectionNodes; usLink++) {
        if (pDev->cFingers >= UT_MAX_CONTACTS)
            break;
        // 0 means "any collection" to the parser: skip it unless it is the only one
        if ((usLink == 0) && (pDev->caps.NumberLinkCollectionNodes > 1))
            continue;
        if (!GetAxis(pDev, usLink, HID_USAGE_GENERIC_X, &vx) ||
            !GetAxis(pDev, usLink, HID_USAGE_GENERIC_Y, &vy) ||
            !HasButton(pDev, usLink, DIG_TIP_SWITCH))
            continue;
        pf = &pDev->aFingers[pDev->cFingers++];
        pf->usLink = usLink;
        pf->bReportId = vx.ReportID;
        pf->fConfidence = HasButton(pDev, usLink, DIG_CONFIDENCE);
        pf->lMinX = (vx.LogicalMax > vx.LogicalMin) ? vx.LogicalMin : 0;
        pf->lMinY = (vy.LogicalMax > vy.LogicalMin) ? vy.LogicalMin : 0;
        pf->dwRangeX = AxisRange(&vx);
        pf->dwRangeY = AxisRange(&vy);
        pf->cBitsX = vx.BitSize;
        pf->cBitsY = vy.BitSize;
    }
    return pDev->cFingers != 0;
}

//------------------------------------------------------------------------------
// Reports
//
static BOOL GetValue(HIDTOUCH *pDev, PCHAR pReport, USAGE page, USHORT usLink, USAGE usage, ULONG *pul)
{
    return HID_OK(HidP_GetUsageValue(HidP_Input, page, usLink, usage, pul, pDev->pPpd, pReport,
                                     pDev->caps.InputReportByteLength));
}

// Raw field value -> 0 .. range-1
static DWORD Position(ULONG ul, USHORT cBits, LONG lMin, DWORD dwRange)
{
    LONG l = (LONG)ul;

    if ((lMin < 0) && (cBits < 32) && (ul & (1UL << (cBits - 1))))
        l = (LONG)(ul | (0xFFFFFFFFUL << cBits));
    if (l < lMin)
        return 0;
    ul = (ULONG)(l - lMin);
    return (ul >= dwRange) ? dwRange - 1 : ul;
}

static void ProcessFinger(HIDTOUCH *pDev, DWORD iFinger, PCHAR pReport)
{
    const FINGER *pf = &pDev->aFingers[iFinger];
    USAGE aUsages[MAX_BUTTONS];
    ULONG cUsages = MAX_BUTTONS, i, ulId, ulX, ulY;
    BOOL fTip = FALSE, fConfident = !pf->fConfidence;

    if (!HID_OK(HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_DIGITIZER, pf->usLink, aUsages, &cUsages,
                               pDev->pPpd, pReport, pDev->caps.InputReportByteLength)))
        return;
    for (i = 0; i < cUsages; i++) {
        if (aUsages[i] == DIG_TIP_SWITCH)
            fTip = TRUE;
        else if (aUsages[i] == DIG_CONFIDENCE)
            fConfident = TRUE;
    }
    // Lifted (missing from the frame = up), or a palm
    if (!fTip || !fConfident)
        return;

    if (!GetValue(pDev, pReport, HID_USAGE_PAGE_GENERIC, pf->usLink, HID_USAGE_GENERIC_X, &ulX) ||
        !GetValue(pDev, pReport, HID_USAGE_PAGE_GENERIC, pf->usLink, HID_USAGE_GENERIC_Y, &ulY))
        return;
    if (!GetValue(pDev, pReport, HID_USAGE_PAGE_DIGITIZER, pf->usLink, DIG_CONTACT_ID, &ulId))
        ulId = iFinger;

    TpFrameContact(ulId, Position(ulX, pf->cBitsX, pf->lMinX, pf->dwRangeX), pf->dwRangeX,
                   Position(ulY, pf->cBitsY, pf->lMinY, pf->dwRangeY), pf->dwRangeY);
}

static void ProcessReport(HIDTOUCH *pDev, PCHAR pReport, DWORD cbReport)
{
    ULONG ulCount = 0, ulScan = 0;
    BOOL fCount, fScan;
    DWORD i, cInReport = 0;

    for (i = 0; i < pDev->cFingers; i++) {
        if (pDev->aFingers[i].bReportId == (UCHAR)pReport[0])
            cInReport++;
    }
    if (cInReport == 0)
        return;                         // some other report of this collection

    fCount = GetValue(pDev, pReport, HID_USAGE_PAGE_DIGITIZER, 0, DIG_CONTACT_COUNT, &ulCount);
    fScan = GetValue(pDev, pReport, HID_USAGE_PAGE_DIGITIZER, 0, DIG_SCAN_TIME, &ulScan);

    if (g_tp.dwLog >= UT_LOG_RAW) {
        if (ulCount != pDev->ulLogCount) {
            pDev->ulLogCount = ulCount;
            pDev->cLogLeft = RAW_REPORTS;
        }
        if (pDev->cLogLeft != 0) {
            pDev->cLogLeft--;
            LogBytes(L"report", (const BYTE *)pReport, cbReport);
        }
    }

    // A report was lost: drop the unfinished frame (nothing of it was reported)
    if ((pDev->dwRemaining != 0) &&
        (fScan ? (ulScan != pDev->ulScanTime) : ((cInReport > 1) && (ulCount != 0))))
        pDev->dwRemaining = 0;

    if (pDev->dwRemaining == 0) {
        TpFrameBegin();
        // Without a contact count every report is a frame
        pDev->dwRemaining = fCount ? ulCount : cInReport;
        pDev->ulScanTime = ulScan;
    }

    for (i = 0; (i < pDev->cFingers) && (pDev->dwRemaining != 0); i++) {
        if (pDev->aFingers[i].bReportId != (UCHAR)pReport[0])
            continue;
        ProcessFinger(pDev, i, pReport);
        pDev->dwRemaining--;
    }

    if (pDev->dwRemaining == 0)
        TpFrameEnd();
}

static DWORD WINAPI ReportThread(LPVOID pv)
{
    HIDTOUCH *pDev = (HIDTOUCH *)pv;
    DWORD cbMax = pDev->caps.InputReportByteLength, cb;
    PCHAR pReport = (PCHAR)LocalAlloc(LPTR, cbMax);
    DWORD dwErr = ERROR_OUTOFMEMORY;

    CeSetThreadPriority(GetCurrentThread(), (int)g_tp.dwPriority);

    while (pReport != NULL) {
        // The parser wants the full length, also for a shorter report
        memset(pReport, 0, cbMax);
        dwErr = pDev->pFuncs->lpGetInterruptReport(pDev->hDevice, pReport, cbMax, &cb, NULL, INFINITE);
        if (dwErr != ERROR_SUCCESS)
            break;
        ProcessReport(pDev, pReport, cb);
    }

    RETAILMSG((dwErr != ERROR_DEVICE_REMOVED) && (dwErr != ERROR_CANCELLED),
              (L"USBTOUCH: report thread ended with error %u\r\n", dwErr));
    if (pReport != NULL)
        LocalFree(pReport);
    return 0;
}

//------------------------------------------------------------------------------
// HID client entry points
//
extern "C" BOOL WINAPI HIDDeviceAttach(HID_HANDLE hDevice, PCHID_FUNCS pHidFuncs,
                                       const HID_DRIVER_SETTINGS *pDriverSettings,
                                       PHIDP_PREPARSED_DATA phidpPreparsedData,
                                       PVOID *ppvNotifyParameter, DWORD dwUnused)
{
    HIDTOUCH *pDev;

    UNREFERENCED_PARAMETER(pDriverSettings);
    UNREFERENCED_PARAMETER(dwUnused);

    TpReadRegistry();

    pDev = (HIDTOUCH *)LocalAlloc(LPTR, sizeof(*pDev));
    if (pDev == NULL)
        return FALSE;
    pDev->hDevice = hDevice;
    pDev->pFuncs = pHidFuncs;
    pDev->pPpd = phidpPreparsedData;
    if (!HID_OK(HidP_GetCaps(phidpPreparsedData, &pDev->caps)))
        goto fail;

    if (g_tp.dwLog >= UT_LOG_RAW)
        LogDevice(pDev);

    SetDeviceMode(pDev);
    if (pDev->caps.Usage == DIG_DEVICE_CONFIG)
        goto fail;                      // done with it: it sends no reports

    if (!FindFingers(pDev)) {
        RETAILMSG(1, (L"USBTOUCH: no fingers with tip switch, X and Y in the report descriptor\r\n"));
        goto fail;
    }
    ReadContactMax(pDev);
    pHidFuncs->lpSetQueueSize(hDevice, REPORT_QUEUE);

    if (InterlockedCompareExchangePointer((PVOID *)&s_pActive, pDev, NULL) != NULL) {
        RETAILMSG(1, (L"USBTOUCH: a touch screen is already in use, ignoring this one\r\n"));
        goto fail;
    }

    pDev->hThread = CreateThread(NULL, 0, ReportThread, pDev, 0, NULL);
    if (pDev->hThread == NULL) {
        s_pActive = NULL;
        goto fail;
    }

    RETAILMSG(1, (L"USBTOUCH: touch screen attached, %u fingers per report, range %ux%u (%08X)\r\n",
                  pDev->cFingers, pDev->aFingers[0].dwRangeX, pDev->aFingers[0].dwRangeY, &g_tp));
    *ppvNotifyParameter = pDev;
    return TRUE;

fail:
    LocalFree(pDev);
    return FALSE;
}

extern "C" BOOL WINAPI HIDDeviceNotifications(DWORD dwMsg, WPARAM wParam, PVOID pvNotifyParameter)
{
    HIDTOUCH *pDev = (HIDTOUCH *)pvNotifyParameter;

    UNREFERENCED_PARAMETER(wParam);

    if ((dwMsg != HID_CLOSE_DEVICE) || (pDev == NULL))
        return FALSE;

    // usbhid.dll has closed the report queue, which ends the thread
    WaitForSingleObject(pDev->hThread, INFINITE);
    CloseHandle(pDev->hThread);
    TpReleaseAll();
    s_pActive = NULL;
    LocalFree(pDev);
    RETAILMSG(1, (L"USBTOUCH: touch screen removed\r\n"));
    return TRUE;
}
