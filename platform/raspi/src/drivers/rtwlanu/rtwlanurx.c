//
// rtwlanurx.c
//
// Receive path and the passive scan. A thread keeps RTWN_RX_BUFFERS bulk IN
// transfers queued and parses each completed one: a USB transfer carries
// one or more frames, each behind a 24-byte RX descriptor and the PHY
// status, padded to 128 bytes (RTL8188EU) or 8 bytes (RTL8188FTV).
// Transfers whose first descriptor is a report (TX report, interrupt
// status, C2H event) are counted and skipped.
//
// Beacons and probe responses go into a table of networks (RTWN_MAX_BSS,
// with their IEs), which the miniport reports to the OS (rtwlanundis.c,
// OID_DOT11_ENUM_BSS_LIST). While associated, data frames go to the
// miniport (RtwnNdisRxData), which indicates those from the AP to us; the
// data counters are logged every RTWN_DATA_STATS_MS when they move. The
// scan thread tunes channels 1..13 in turn
// (RTWN_SCAN_DWELL_MS each): one sweep at start (each new network and then
// the table are logged), then one sweep per OS scan request, confirmed to
// the OS when it ends. Between sweeps it runs DIG every RTWN_DIG_PERIOD_MS
// on the channel it stays on, and the connection logic (rtwlanuconn.c),
// which gets the management frames the AP addresses to us. The scan
// itself is passive. RTWN_DWELL_TEST adds the beacon-rate check after the
// first sweep.
//
// Descriptor layout and the RSSI formulas follow OpenBSD urtwn_rxeof /
// urtwn_rx_frame (if_urtwn.c) and rtwn_r88e_get_rssi / rtwn_r88f_get_rssi
// (rtwn.c), ISC licence:
//
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2014 Kevin Lo <kevlo@FreeBSD.org>
// Copyright (c) 2015 Stefan Sperling <stsp@openbsd.org>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
//
#include <windows.h>
#include <usbdi.h>
#include "rtwlanu.h"

// 802.11 management frame: 24-byte header, then for beacons and probe
// responses 8 bytes timestamp, 2 interval, 2 capability, then the IEs.
#define WLAN_HDR_LEN            24
#define WLAN_FC0_TYPE_M         0x0C
#define WLAN_FC0_TYPE_MGMT      0x00
#define WLAN_FC0_TYPE_DATA      0x08
#define WLAN_FC0_SUBTYPE_S      4
#define WLAN_SUBTYPE_PROBE_RESP 5
#define WLAN_SUBTYPE_BEACON     8
#define WLAN_BCN_FIXED_LEN      12
#define WLAN_CAP_PRIVACY        0x0010
#define WLAN_IE_SSID            0
#define WLAN_IE_DS_PARAMS       3

static DWORD RtwnGet32(const UCHAR *p)
{
    return (DWORD)p[0] | ((DWORD)p[1] << 8) | ((DWORD)p[2] << 16) | ((DWORD)p[3] << 24);
}

// rtwn_r88e_get_rssi / rtwn_r88f_get_rssi: CCK rates (0..3) from the AGC
// report (LNA and VGA index), OFDM/HT from the signal quality report.
static int RtwnRssi(PRTWN_ADAPTER pAd, DWORD dwRate, const UCHAR *pPhy)
{
    static const signed char acCckOff[8] = { 20, 14, 10, -4, -16, -22, -38, -40 };
    UCHAR bAgc = pPhy[R88E_PHYST_AGC_RPT];
    int iRpt, iRaw;

    if (dwRate <= 3 && pAd->dwChip == RTWN_CHIP_88F)
    {
        iRaw = -2 * (bAgc & 0x1F);
        switch (bAgc >> 5)
        {
        case 7:  return ((bAgc & 0x1F) > 27) ? -100 : iRaw - 46;
        case 5:  return iRaw - 32;
        case 3:  return iRaw - 20;
        case 1:  return iRaw - 6;
        default: return 0;
        }
    }
    if (dwRate <= 3)
    {
        iRpt = (bAgc >> 5) & 7;
        iRaw = (bAgc & 0x1F) << 1;
        if (pAd->fCckHiPwr && iRpt == 2)
            iRaw -= 6;
        return ((bAgc & 0x1F) > 27) ? -94 : acCckOff[iRpt] - iRaw;
    }
    return ((pPhy[R88E_PHYST_SQ_RPT] >> 1) & 0x7F) - 110;
}

void RtwnFormatMac(const UCHAR *pb, TCHAR *psz)
{
    wsprintf(psz, TEXT("%02x:%02x:%02x:%02x:%02x:%02x"),
             pb[0], pb[1], pb[2], pb[3], pb[4], pb[5]);
}

// SSID bytes to a printable wide string (other bytes become '?').
static void RtwnFormatSsid(const RTWN_BSS *pBss, WCHAR *psz)
{
    DWORD i;
    CHAR c;

    for (i = 0; i < pBss->cbSsid; i++)
    {
        c = pBss->szSsid[i];
        psz[i] = (c >= 0x20 && c < 0x7F) ? (WCHAR)c : L'?';
    }
    psz[i] = 0;
}

static LPCTSTR RtwnRateName(UCHAR bRate, UCHAR bClass)
{
    static const LPCTSTR apszLegacy[12] =
    {
        TEXT("CCK 1M"), TEXT("CCK 2M"), TEXT("CCK 5.5M"), TEXT("CCK 11M"),
        TEXT("OFDM 6M"), TEXT("OFDM 9M"), TEXT("OFDM 12M"), TEXT("OFDM 18M"),
        TEXT("OFDM 24M"), TEXT("OFDM 36M"), TEXT("OFDM 48M"), TEXT("OFDM 54M")
    };

    if (bClass == RTWN_RATE_HT || bRate >= 12)
        return TEXT("HT");
    return apszLegacy[bRate];
}

static void RtwnLogBss(const RTWN_BSS *pBss, LPCTSTR pszWhat)
{
    TCHAR szMac[20];
    WCHAR szSsid[33];

    RtwnFormatMac(pBss->abBssid, szMac);
    RtwnFormatSsid(pBss, szSsid);
    RTWNINIT((TEXT("RTWLANU: %s %s ch %2u (tuned %2u) %4d dBm %s %u beacons, %s \"%s\"%s\r\n"),
              pszWhat, szMac, pBss->bChan, pBss->bTunedChan, pBss->iRssi,
              (pBss->wCapInfo & WLAN_CAP_PRIVACY) ? TEXT("secured") : TEXT("open   "),
              pBss->dwBeacons, RtwnRateName(pBss->bRate, pBss->bRateClass), szSsid,
              pBss->cbSsid ? TEXT("") : TEXT(" (hidden)")));
}

// One beacon or probe response.
static void RtwnRxBeacon(PRTWN_ADAPTER pAd, const UCHAR *pWh, DWORD cb, int iRssi,
                         UCHAR bRate, UCHAR bRateClass)
{
    const UCHAR *pIe, *pIes, *pEnd, *pSsid = NULL;
    UCHAR cbSsid = 0, bDsChan = 0;
    RTWN_BSS *pBss = NULL;
    RTWN_BSS bssLog;
    BOOL fNew = FALSE, fIesFit = TRUE;
    DWORD i, dwNow, dwOldest, cbIes = 0, cbIeEnd;
    FILETIME ft;

    if (cb < WLAN_HDR_LEN + WLAN_BCN_FIXED_LEN)
        return;

    // The IEs kept for the OS: the longest run of whole IEs that fits.
    pIes = pWh + WLAN_HDR_LEN + WLAN_BCN_FIXED_LEN;
    pEnd = pWh + cb;
    for (pIe = pIes; pIe + 2 <= pEnd; pIe += 2 + pIe[1])
    {
        if (pIe + 2 + pIe[1] > pEnd)
            break;
        cbIeEnd = (DWORD)(pIe + 2 + pIe[1] - pIes);
        if (fIesFit && cbIeEnd <= RTWN_BSS_IE_MAX)
            cbIes = cbIeEnd;
        else
            fIesFit = FALSE;
        if (pIe[0] == WLAN_IE_SSID && pSsid == NULL && pIe[1] <= 32)
        {
            pSsid = pIe + 2;
            cbSsid = pIe[1];
        }
        else if (pIe[0] == WLAN_IE_DS_PARAMS && pIe[1] >= 1 && bDsChan == 0)
        {
            bDsChan = pIe[2];
        }
    }

    // An all-zero SSID is a hidden network too.
    if (pSsid != NULL)
    {
        for (i = 0; i < cbSsid && pSsid[i] == 0; i++)
            ;
        if (i == cbSsid)
            cbSsid = 0;
    }

    GetSystemTimeAsFileTime(&ft);
    dwNow = GetTickCount();

    EnterCriticalSection(&pAd->csBss);
    for (i = 0; i < pAd->nBss; i++)
    {
        if (memcmp(pAd->aBss[i].abBssid, pWh + 16, 6) == 0)
        {
            pBss = &pAd->aBss[i];
            break;
        }
    }
    if (pBss == NULL && pAd->nBss < RTWN_MAX_BSS)
    {
        pBss = &pAd->aBss[pAd->nBss++];
        fNew = TRUE;
    }
    else if (pBss == NULL)
    {
        // Table full: reuse the network heard least recently, if expired.
        dwOldest = 0;
        for (i = 1; i < pAd->nBss; i++)
        {
            if (dwNow - pAd->aBss[i].dwLastSeen > dwNow - pAd->aBss[dwOldest].dwLastSeen)
                dwOldest = i;
        }
        if (dwNow - pAd->aBss[dwOldest].dwLastSeen > RTWN_BSS_EXPIRE_MS)
        {
            pBss = &pAd->aBss[dwOldest];
            fNew = TRUE;
        }
    }
    if (fNew)
    {
        memset(pBss, 0, sizeof(*pBss));
        memcpy(pBss->abBssid, pWh + 16, 6);
        pBss->iRssi = -127;
        fNew = TRUE;
    }
    if (pBss != NULL)
    {
        pBss->dwBeacons++;
        pBss->bRate = bRate;
        pBss->bRateClass = bRateClass;
        pBss->dwLastSeen = dwNow;
        pBss->ullHostTime = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        pBss->ullTimestamp = ((ULONGLONG)RtwnGet32(pWh + WLAN_HDR_LEN + 4) << 32) |
                             RtwnGet32(pWh + WLAN_HDR_LEN);
        pBss->wBcnInt = (WORD)(pWh[WLAN_HDR_LEN + 8] | (pWh[WLAN_HDR_LEN + 9] << 8));
        pBss->wCapInfo = (WORD)(pWh[WLAN_HDR_LEN + 10] | (pWh[WLAN_HDR_LEN + 11] << 8));
        pBss->iRssiLast = iRssi;
        pBss->cbIes = (WORD)cbIes;
        memcpy(pBss->abIes, pIes, cbIes);
        if (iRssi > pBss->iRssi)
        {
            pBss->iRssi = iRssi;
            pBss->bTunedChan = pAd->bChan;
        }
        if (bDsChan != 0)
            pBss->bChan = bDsChan;
        if (cbSsid > 0 && pBss->cbSsid == 0)
        {
            memcpy(pBss->szSsid, pSsid, cbSsid);
            pBss->szSsid[cbSsid] = 0;
            pBss->cbSsid = cbSsid;
        }
        // Only the first sweep logs each network (OS scans would repeat it
        // after every OID_DOT11_FLUSH_BSS_LIST).
        fNew = fNew && pAd->dwSweeps == 0;
        if (fNew)
            bssLog = *pBss;
    }
    LeaveCriticalSection(&pAd->csBss);

    if (fNew)
        RtwnLogBss(&bssLog, TEXT("new BSS"));
}

static void RtwnRxParse(PRTWN_ADAPTER pAd, const UCHAR *p, DWORD cb)
{
    DWORD dw0, dw3, dwPkts, dwPktLen, dwInfoSz, dwTot, dwRate, dwClass, dwAlign;
    BOOL f88f = (pAd->dwChip == RTWN_CHIP_88F);
    const UCHAR *pWh;
    int iRssi;

    if (cb < RTWN_RX_DESC_SIZE)
    {
        pAd->dwRxBad++;
        return;
    }

    // Reports: RTL8188E by the RPT field of dword 3, RTL8188F by the C2H
    // flag of dword 2 (urtwn_rxeof).
    dw3 = RtwnGet32(p + 12);
    if (f88f ? (RtwnGet32(p + 8) & R92E_RXDW2_RPT_C2H) != 0 :
               ((dw3 & R88E_RXDW3_RPT_M) >> R88E_RXDW3_RPT_S) != R88E_RXDW3_RPT_RX)
    {
        pAd->dwRxReports++;
        RtwnRateRxReport(pAd, p, cb);
        return;
    }
    dwAlign = f88f ? R88F_RX_ALIGN : R88E_RX_ALIGN;

    dwPkts = (RtwnGet32(p + 8) & R92C_RXDW2_PKTCNT_M) >> R92C_RXDW2_PKTCNT_S;
    if (dwPkts == 0)
        dwPkts = 1;
    if (dwPkts > pAd->dwRxMaxPkts)
        pAd->dwRxMaxPkts = dwPkts;

    while (dwPkts-- > 0 && cb >= RTWN_RX_DESC_SIZE)
    {
        dw0 = RtwnGet32(p);
        dw3 = RtwnGet32(p + 12);
        dwPktLen = dw0 & R92C_RXDW0_PKTLEN_M;
        if (dwPktLen == 0)
            break;
        dwInfoSz = ((dw0 & R92C_RXDW0_INFOSZ_M) >> R92C_RXDW0_INFOSZ_S) * 8;
        dwTot = RTWN_RX_DESC_SIZE + dwInfoSz + dwPktLen;
        if (dwTot > cb)
        {
            pAd->dwRxBad++;
            break;
        }

        // RTL8188F: 7-bit rate, MCS from 12 up (no separate HT flag).
        if (f88f)
            dwRate = dw3 & R92E_RXDW3_RATE_M;
        else
            dwRate = dw3 & R92C_RXDW3_RATE_M;
        dwClass = ((!f88f && (dw3 & R92C_RXDW3_HT)) || dwRate >= 12) ? RTWN_RATE_HT :
                  (dwRate >= 4) ? RTWN_RATE_OFDM : RTWN_RATE_CCK;

        if (dw0 & (R92C_RXDW0_CRCERR | R92C_RXDW0_ICVERR))
        {
            pAd->dwRxBad++;
            if (dw0 & R92C_RXDW0_CRCERR)
                pAd->adwRxCrc[dwClass]++;
            else
                pAd->dwRxIcvErr++;              // decryption failed
        }
        else
        {
            pAd->dwRxFrames++;
            pAd->adwRxGood[dwClass]++;
            pWh = p + RTWN_RX_DESC_SIZE + dwInfoSz;
            switch ((pWh[0] & WLAN_FC0_TYPE_M) >> 2)
            {
            case 0:  pAd->dwRxMgmt++; break;
            case 1:  pAd->dwRxCtrl++; break;
            case 2:  pAd->dwRxData++; break;
            }
            if (pWh[0] == 0x84)                     // block ack request
            {
                RtwnHtRxBar(pAd, pWh, dwPktLen);
            }
            else if (dwPktLen >= WLAN_HDR_LEN &&
                (pWh[0] & WLAN_FC0_TYPE_M) == WLAN_FC0_TYPE_MGMT &&
                ((pWh[0] >> WLAN_FC0_SUBTYPE_S) == WLAN_SUBTYPE_BEACON ||
                 (pWh[0] >> WLAN_FC0_SUBTYPE_S) == WLAN_SUBTYPE_PROBE_RESP))
            {
                pAd->dwRxBeacons++;
                iRssi = (dwInfoSz != 0 && (dw0 & R92C_RXDW0_PHYST)) ?
                        RtwnRssi(pAd, dwRate, p + RTWN_RX_DESC_SIZE) : 0;
                RtwnRxBeacon(pAd, pWh, dwPktLen, iRssi, (UCHAR)dwRate, (UCHAR)dwClass);
                if (pAd->dwConnState == RTWN_CONN_RUN &&
                    memcmp(pWh + 16, pAd->abBssid, 6) == 0)
                    pAd->dwLastBeacon = GetTickCount();
            }
            else if (dwPktLen >= WLAN_HDR_LEN &&
                     (pWh[0] & WLAN_FC0_TYPE_M) == WLAN_FC0_TYPE_MGMT &&
                     memcmp(pWh + 4, pAd->abMac, 6) == 0)
            {
                RtwnConnRxMgmt(pAd, pWh, dwPktLen);
            }
            else if (dwPktLen >= WLAN_HDR_LEN &&
                     (pWh[0] & WLAN_FC0_TYPE_M) == WLAN_FC0_TYPE_DATA &&
                     pAd->dwConnState == RTWN_CONN_RUN)
            {
                if (dwInfoSz != 0 && (dw0 & R92C_RXDW0_PHYST))
                    pAd->iRssiData = RtwnRssi(pAd, dwRate, p + RTWN_RX_DESC_SIZE);
                RtwnHtRxData(pAd, pWh, dwPktLen, pAd->iRssiData, (UCHAR)dwRate, dw0);
            }
        }

        dwTot = (dwTot + dwAlign - 1) & ~(dwAlign - 1);
        if (dwTot >= cb)
            break;
        p += dwTot;
        cb -= dwTot;
    }
}

//------------------------------------------------------------------------------
// RX thread
//------------------------------------------------------------------------------
static DWORD WINAPI RtwnXferSignal(LPVOID lpvNotifyParameter)
{
    SetEvent((HANDLE)lpvNotifyParameter);
    return 0;
}

static BOOL RtwnRxQueue(PRTWN_ADAPTER pAd, DWORD i)
{
    RTWN_RX_BUF *pRx = &pAd->aRx[i];

    ResetEvent(pRx->hEvent);
    pRx->hXfer = pAd->pUsbFuncs->lpIssueBulkTransfer(pAd->hPipeIn, RtwnXferSignal, pRx->hEvent,
                                                      USB_IN_TRANSFER | USB_SHORT_TRANSFER_OK,
                                                      RTWN_RX_BUF_SIZE, pRx->pData, pRx->paData);
    return pRx->hXfer != NULL;
}

// The HCD completes the transfers of one pipe in order, so the thread waits
// on the buffers round-robin.
static DWORD WINAPI RtwnRxThread(LPVOID lpv)
{
    PRTWN_ADAPTER pAd = (PRTWN_ADAPTER)lpv;
    RTWN_RX_BUF *pRx;
    HANDLE ah[2];
    DWORD i, idx = 0, dwWait, dwBytes, dwUsbErr;
    BOOL fHalted;

    for (i = 0; i < RTWN_RX_BUFFERS; i++)
    {
        if (!RtwnRxQueue(pAd, i))
            RTWNERR((TEXT("RTWLANU: RX transfer %u not issued\r\n"), i));
    }

    pAd->dwRxThreadId = GetCurrentThreadId();
    ah[0] = pAd->hStopEvent;
    while (!pAd->fClosing)
    {
        pRx = &pAd->aRx[idx];
        if (pRx->hXfer == NULL)
        {
            if (WaitForSingleObject(pAd->hStopEvent, 100) == WAIT_OBJECT_0)
                break;
            RtwnRxQueue(pAd, idx);
            idx = (idx + 1) % RTWN_RX_BUFFERS;
            continue;
        }

        ah[1] = pRx->hEvent;
        dwWait = WaitForMultipleObjects(2, ah, FALSE, RtwnHtRxWait(pAd));
        if (dwWait == WAIT_TIMEOUT)
        {
            RtwnHtRxTimeout(pAd);           // frames wait for a missing one
            continue;
        }
        if (dwWait != WAIT_OBJECT_0 + 1)
            break;

        dwBytes = 0;
        dwUsbErr = USB_NO_ERROR;
        pAd->pUsbFuncs->lpGetTransferStatus(pRx->hXfer, &dwBytes, &dwUsbErr);
        pAd->pUsbFuncs->lpCloseTransfer(pRx->hXfer);
        pRx->hXfer = NULL;

        if (dwUsbErr == USB_NO_ERROR)
        {
            pAd->dwRxXfers++;
            pAd->dwRxBytes += dwBytes;
            RtwnRxParse(pAd, pRx->pData, dwBytes);
        }
        else if (!pAd->fClosing)
        {
            pAd->dwRxXferErrors++;
            if (pAd->dwRxXferErrors <= 5 || (pAd->dwRxXferErrors % 100) == 0)
                RTWNWARN((TEXT("RTWLANU: RX transfer failed, usberr=0x%x (%u so far)\r\n"),
                          dwUsbErr, pAd->dwRxXferErrors));
            fHalted = FALSE;
            if (pAd->pUsbFuncs->lpIsPipeHalted(pAd->hPipeIn, &fHalted) && fHalted)
                pAd->pUsbFuncs->lpResetPipe(pAd->hPipeIn);
            Sleep(10);
        }

        if (!pAd->fClosing)
            RtwnRxQueue(pAd, idx);
        idx = (idx + 1) % RTWN_RX_BUFFERS;
    }

    for (i = 0; i < RTWN_RX_BUFFERS; i++)
    {
        pRx = &pAd->aRx[i];
        if (pRx->hXfer != NULL)
        {
            pAd->pUsbFuncs->lpAbortTransfer(pRx->hXfer, 0);
            WaitForSingleObject(pRx->hEvent, 500);
            pAd->pUsbFuncs->lpCloseTransfer(pRx->hXfer);
            pRx->hXfer = NULL;
        }
    }
    return 0;
}

#if RTWN_DWELL_TEST
//------------------------------------------------------------------------------
// Beacon-rate check: stay RTWN_DWELL_MS on one channel, then compare each
// network's beacons with what its interval predicts. Frames with CRC errors
// are let through (RCR ACRC32) during the dwell and counted by modulation:
// many CRC errors mean frames are detected but decoded badly, few mean they
// are not detected at all. DIG runs every RTWN_DIG_PERIOD_MS, with one log
// line per period. Also logs the interrupt status registers (RX FIFO
// overflow is HISRE bit 8) and how the frames arrived over USB.
//------------------------------------------------------------------------------
static void RtwnDwellTest(PRTWN_ADAPTER pAd, UCHAR bChan)
{
    DWORD i, nBss, dwRcr = 0, dwHisr = 0, dwHisre = 0, dwExpect;
    DWORD dwXfers, dwBytes, dwFrames, dwBeacons, dwMgmt, dwCtrl, dwData, dwBad, dwReports;
    DWORD adwGood[RTWN_RATE_CLASSES], adwCrc[RTWN_RATE_CLASSES];
    DWORD adwStepGood[RTWN_RATE_CLASSES], adwStepCrc[RTWN_RATE_CLASSES];
    DWORD adwStepBase[RTWN_MAX_BSS];
    DWORD dwStart, dwMs, dwStep, dwFaOfdm, dwFaCck;
    UCHAR bIgi;
    int cchList;
    RTWN_BSS bss;
    WCHAR szSsid[33];
    TCHAR szList[200];

    if (!RtwnSetChannel(pAd, bChan))
        return;

    // Read, then clear (write 1s) the interrupt status before the dwell.
    RtwnRead4(pAd, R92C_RCR, &dwRcr);
    RtwnRead4(pAd, R88E_HISR, &dwHisr);
    RtwnRead4(pAd, R88E_HISRE, &dwHisre);
    RtwnWrite4(pAd, R88E_HISR, 0xFFFFFFFF);
    RtwnWrite4(pAd, R88E_HISRE, 0xFFFFFFFF);
    RtwnWrite4(pAd, R92C_RCR, dwRcr | R92C_RCR_ACRC32);
    RTWNINIT((TEXT("RTWLANU: dwell on channel %u for %u ms (RCR 0x%08x + CRC errors, HISR 0x%08x, HISRE 0x%08x before)\r\n"),
              bChan, RTWN_DWELL_MS, dwRcr, dwHisr, dwHisre));

    EnterCriticalSection(&pAd->csBss);
    for (i = 0; i < pAd->nBss; i++)
        pAd->aBss[i].dwDwellBase = pAd->aBss[i].dwBeacons;
    LeaveCriticalSection(&pAd->csBss);
    dwXfers = pAd->dwRxXfers;
    dwBytes = pAd->dwRxBytes;
    dwFrames = pAd->dwRxFrames;
    dwBeacons = pAd->dwRxBeacons;
    dwMgmt = pAd->dwRxMgmt;
    dwCtrl = pAd->dwRxCtrl;
    dwData = pAd->dwRxData;
    dwBad = pAd->dwRxBad;
    dwReports = pAd->dwRxReports;
    for (i = 0; i < RTWN_RATE_CLASSES; i++)
    {
        adwGood[i] = pAd->adwRxGood[i];
        adwCrc[i] = pAd->adwRxCrc[i];
    }
    pAd->dwRxMaxPkts = 0;
    dwStart = GetTickCount();

    // The dwell is split into DIG periods; each one logs the IGI it ran
    // with, the false alarms the baseband counted and what was received.
    for (dwStep = 0; dwStep < RTWN_DWELL_MS / RTWN_DIG_PERIOD_MS; dwStep++)
    {
        bIgi = pAd->bIgi;
        for (i = 0; i < RTWN_RATE_CLASSES; i++)
        {
            adwStepGood[i] = pAd->adwRxGood[i];
            adwStepCrc[i] = pAd->adwRxCrc[i];
        }
        EnterCriticalSection(&pAd->csBss);
        nBss = pAd->nBss;
        for (i = 0; i < nBss; i++)
            adwStepBase[i] = pAd->aBss[i].dwBeacons;
        LeaveCriticalSection(&pAd->csBss);

        if (WaitForSingleObject(pAd->hStopEvent, RTWN_DIG_PERIOD_MS) == WAIT_OBJECT_0)
        {
            RtwnWrite4(pAd, R92C_RCR, dwRcr);
            return;
        }
        RtwnDigUpdate(pAd, &dwFaOfdm, &dwFaCck);

        // Beacons per network on this channel in this step
        szList[0] = 0;
        cchList = 0;
        EnterCriticalSection(&pAd->csBss);
        for (i = 0; i < nBss && cchList < 160; i++)
        {
            if (pAd->aBss[i].bChan != bChan)
                continue;
            RtwnFormatSsid(&pAd->aBss[i], szSsid);
            szSsid[16] = 0;
            cchList += wsprintf(szList + cchList, TEXT(" %s %u"), szSsid,
                                pAd->aBss[i].dwBeacons - adwStepBase[i]);
        }
        LeaveCriticalSection(&pAd->csBss);
        RTWNINIT((TEXT("RTWLANU:   IGI 0x%02x: FA OFDM %u CCK %u -> IGI 0x%02x (floor 0x%02x); OFDM good %u CRC %u, CCK good %u CRC %u, beacons:%s\r\n"),
                  bIgi, dwFaOfdm, dwFaCck, pAd->bIgi, pAd->bIgiFloor,
                  pAd->adwRxGood[RTWN_RATE_OFDM] - adwStepGood[RTWN_RATE_OFDM],
                  pAd->adwRxCrc[RTWN_RATE_OFDM] - adwStepCrc[RTWN_RATE_OFDM],
                  pAd->adwRxGood[RTWN_RATE_CCK] - adwStepGood[RTWN_RATE_CCK],
                  pAd->adwRxCrc[RTWN_RATE_CCK] - adwStepCrc[RTWN_RATE_CCK], szList));
    }
    dwMs = GetTickCount() - dwStart;
    RtwnWrite4(pAd, R92C_RCR, dwRcr);

    RtwnRead4(pAd, R88E_HISR, &dwHisr);
    RtwnRead4(pAd, R88E_HISRE, &dwHisre);
    RTWNINIT((TEXT("RTWLANU: dwell %u ms: %u transfers, %u bytes, %u frames (mgmt %u ctrl %u data %u), %u beacons, %u bad, %u reports, max %u frames/transfer\r\n"),
              dwMs, pAd->dwRxXfers - dwXfers, pAd->dwRxBytes - dwBytes,
              pAd->dwRxFrames - dwFrames, pAd->dwRxMgmt - dwMgmt, pAd->dwRxCtrl - dwCtrl,
              pAd->dwRxData - dwData, pAd->dwRxBeacons - dwBeacons, pAd->dwRxBad - dwBad,
              pAd->dwRxReports - dwReports, pAd->dwRxMaxPkts));
    RTWNINIT((TEXT("RTWLANU: dwell: good frames CCK %u OFDM %u HT %u; CRC errors CCK %u OFDM %u HT %u\r\n"),
              pAd->adwRxGood[RTWN_RATE_CCK] - adwGood[RTWN_RATE_CCK],
              pAd->adwRxGood[RTWN_RATE_OFDM] - adwGood[RTWN_RATE_OFDM],
              pAd->adwRxGood[RTWN_RATE_HT] - adwGood[RTWN_RATE_HT],
              pAd->adwRxCrc[RTWN_RATE_CCK] - adwCrc[RTWN_RATE_CCK],
              pAd->adwRxCrc[RTWN_RATE_OFDM] - adwCrc[RTWN_RATE_OFDM],
              pAd->adwRxCrc[RTWN_RATE_HT] - adwCrc[RTWN_RATE_HT]));
    RTWNINIT((TEXT("RTWLANU: dwell: HISR 0x%08x, HISRE 0x%08x after (HISRE 0x100 = RX FIFO overflow)\r\n"),
              dwHisr, dwHisre));

    EnterCriticalSection(&pAd->csBss);
    nBss = pAd->nBss;
    LeaveCriticalSection(&pAd->csBss);
    for (i = 0; i < nBss && !pAd->fClosing; i++)
    {
        EnterCriticalSection(&pAd->csBss);
        bss = pAd->aBss[i];
        LeaveCriticalSection(&pAd->csBss);
        if (bss.dwBeacons == bss.dwDwellBase && bss.bChan != bChan)
            continue;   // another channel, not heard here
        RtwnFormatSsid(&bss, szSsid);
        // Beacons expected = dwell / (interval * 1.024 ms)
        dwExpect = bss.wBcnInt ? (dwMs * 1000) / ((DWORD)bss.wBcnInt * 1024) : 0;
        RTWNINIT((TEXT("RTWLANU:   \"%s\" ch %u %d dBm: %u beacons (%s), interval %u TU, expected ~%u\r\n"),
                  szSsid, bss.bChan, bss.iRssi, bss.dwBeacons - bss.dwDwellBase,
                  RtwnRateName(bss.bRate, bss.bRateClass), bss.wBcnInt, dwExpect));
    }
}

// Dwell on each channel a network was heard on, in order of discovery.
static void RtwnDwellChannels(PRTWN_ADAPTER pAd)
{
    DWORD i, j, nChans;
    UCHAR bChan, abChans[RTWN_DWELL_MAX_CHANS];

    nChans = 0;
    EnterCriticalSection(&pAd->csBss);
    for (i = 0; i < pAd->nBss && nChans < RTWN_DWELL_MAX_CHANS; i++)
    {
        bChan = pAd->aBss[i].bChan ? pAd->aBss[i].bChan : pAd->aBss[i].bTunedChan;
        for (j = 0; j < nChans && abChans[j] != bChan; j++)
            ;
        if (j == nChans && bChan >= RTWN_SCAN_FIRST_CHAN && bChan <= RTWN_SCAN_LAST_CHAN)
            abChans[nChans++] = bChan;
    }
    LeaveCriticalSection(&pAd->csBss);
    if (nChans == 0)
        RTWNWARN((TEXT("RTWLANU: dwell test skipped, no network heard\r\n")));
    for (j = 0; j < nChans && !pAd->fClosing; j++)
        RtwnDwellTest(pAd, abChans[j]);
}
#endif // RTWN_DWELL_TEST

//------------------------------------------------------------------------------
// Scan thread
//------------------------------------------------------------------------------

// One passive sweep of all channels, then one DIG step (a sweep takes
// ~2.6 s). FALSE if stopped or a channel could not be tuned. Scan thread
// only (also from the connect logic).
BOOL RtwnSweep(PRTWN_ADAPTER pAd)
{
    DWORD dwFaOfdm, dwFaCck, dwStart;
    UCHAR bChan, bIgi;

    dwStart = GetTickCount();
    for (bChan = RTWN_SCAN_FIRST_CHAN; bChan <= RTWN_SCAN_LAST_CHAN; bChan++)
    {
        if (pAd->fClosing)
            return FALSE;
        if (!RtwnSetChannel(pAd, bChan))
        {
            RTWNERR((TEXT("RTWLANU: cannot tune channel %u\r\n"), bChan));
            return FALSE;
        }
        if (WaitForSingleObject(pAd->hStopEvent, RTWN_SCAN_DWELL_MS) == WAIT_OBJECT_0)
            return FALSE;
    }

    bIgi = pAd->bIgi;
    RtwnDigUpdate(pAd, &dwFaOfdm, &dwFaCck);
    pAd->dwSweeps++;
    RTWNINIT((TEXT("RTWLANU: sweep %u (%u ms): %u transfers (%u failed), %u frames, %u beacons, %u reports, %u bad, %u networks; IGI 0x%02x FA OFDM %u CCK %u -> IGI 0x%02x\r\n"),
              pAd->dwSweeps, GetTickCount() - dwStart, pAd->dwRxXfers, pAd->dwRxXferErrors,
              pAd->dwRxFrames, pAd->dwRxBeacons, pAd->dwRxReports, pAd->dwRxBad, pAd->nBss,
              bIgi, dwFaOfdm, dwFaCck, pAd->bIgi));
    return TRUE;
}

static DWORD WINAPI RtwnScanThread(LPVOID lpv)
{
    PRTWN_ADAPTER pAd = (PRTWN_ADAPTER)lpv;
    HANDLE ahWait[3];
    DWORD i, nBss, dwWait, dwFaOfdm, dwFaCck, dwLastDig, dwNow, dwLeft;
    DWORD dwScansSkipped = 0, dwLastStats, dwStatsTx = 0, dwStatsRx = 0;
    PVOID pvRequestId;
    BOOL fOk;
    RTWN_BSS bss;

    // First sweep: log what was heard.
    if (!RtwnSweep(pAd))
        return 0;
    EnterCriticalSection(&pAd->csBss);
    nBss = pAd->nBss;
    LeaveCriticalSection(&pAd->csBss);
    RTWNINIT((TEXT("RTWLANU: scan done, %u networks:\r\n"), nBss));
    for (i = 0; i < nBss && !pAd->fClosing; i++)
    {
        EnterCriticalSection(&pAd->csBss);
        bss = pAd->aBss[i];
        LeaveCriticalSection(&pAd->csBss);
        RtwnLogBss(&bss, TEXT("  "));
    }
#if RTWN_DWELL_TEST
    RtwnDwellChannels(pAd);
#endif

    // Then: connection requests and frames from the AP (rtwlanuconn.c), a
    // sweep per OS scan request, DIG every RTWN_DIG_PERIOD_MS. While joined
    // to a network a scan request is confirmed without a sweep (leaving the
    // channel would lose the link); the list then holds what was heard
    // before plus the networks on our channel.
    ahWait[0] = pAd->hStopEvent;
    ahWait[1] = pAd->hScanReqEvent;
    ahWait[2] = pAd->hConnEvent;
    dwLastDig = GetTickCount();
    dwLastStats = dwLastDig;
    while (!pAd->fClosing)
    {
        dwNow = GetTickCount();
        dwLeft = (dwNow - dwLastDig >= RTWN_DIG_PERIOD_MS) ? 0 :
                 RTWN_DIG_PERIOD_MS - (dwNow - dwLastDig);
        dwWait = WaitForMultipleObjects(3, ahWait, FALSE, dwLeft);
        if (dwWait == WAIT_OBJECT_0 || pAd->fClosing)
            break;

        RtwnConnRun(pAd);

        if (dwWait == WAIT_OBJECT_0 + 1)
        {
            pvRequestId = pAd->pvScanRequestId;
            if (pAd->dwConnState == RTWN_CONN_IDLE)
            {
                fOk = RtwnSweep(pAd);
                dwLastDig = GetTickCount();
            }
            else
            {
                fOk = TRUE;
                if (dwScansSkipped++ == 0)
                    RTWNINIT((TEXT("RTWLANU: connected: scan requests confirmed without a sweep\r\n")));
            }
            // Clear before the confirm, so the OS may ask again from it.
            pAd->fScanPending = FALSE;
            RtwnNdisScanDone(pAd, pvRequestId, fOk);
        }
        if (GetTickCount() - dwLastDig >= RTWN_DIG_PERIOD_MS)
        {
            RtwnDigUpdate(pAd, &dwFaOfdm, &dwFaCck);
            dwLastDig = GetTickCount();
            if (pAd->dwConnState == RTWN_CONN_RUN)
            {
                RtwnRateUpdate(pAd);
                RtwnHtTxPoll(pAd);
            }
            RtwnConnRun(pAd);       // beacon loss check
        }
        // Data counters while connected, when they moved
        if (pAd->dwConnState == RTWN_CONN_RUN &&
            GetTickCount() - dwLastStats >= RTWN_DATA_STATS_MS)
        {
            dwLastStats = GetTickCount();
            if (pAd->dwTxData != dwStatsTx || pAd->dwRxDataInd != dwStatsRx)
            {
                dwStatsTx = pAd->dwTxData;
                dwStatsRx = pAd->dwRxDataInd;
                RTWNINIT((TEXT("RTWLANU: data: TX %u (%u failed sends, %u USB errors, %u ZLP), RX %u indicated, %u dropped; IGI 0x%02x\r\n"),
                          pAd->dwTxData, pAd->dwTxDataFail, pAd->dwTxErrors, pAd->dwTxZlp,
                          pAd->dwRxDataInd, pAd->dwRxDataDrop, pAd->bIgi));
                RtwnKeyLogStats(pAd);
                RtwnRateLogStats(pAd);
                RtwnHtLogStats(pAd);
            }
        }
    }
    return 0;
}

// From the miniport (OID_DOT11_SCAN_REQUEST): start a sweep. FALSE if one
// is already pending or the receive path is not running.
BOOL RtwnRequestScan(PRTWN_ADAPTER pAd, PVOID pvRequestId)
{
    if (pAd->hScanReqEvent == NULL || pAd->hScanThread == NULL || pAd->fClosing)
        return FALSE;
    if (InterlockedExchange((LONG volatile *)&pAd->fScanPending, TRUE))
        return FALSE;
    pAd->pvScanRequestId = pvRequestId;
    SetEvent(pAd->hScanReqEvent);
    return TRUE;
}

// From the miniport (OID_DOT11_FLUSH_BSS_LIST): forget all networks.
void RtwnFlushBss(PRTWN_ADAPTER pAd)
{
    EnterCriticalSection(&pAd->csBss);
    pAd->nBss = 0;
    LeaveCriticalSection(&pAd->csBss);
}

//------------------------------------------------------------------------------
// Start / stop
//------------------------------------------------------------------------------
BOOL RtwnRxStart(PRTWN_ADAPTER pAd)
{
    LPCUSB_ENDPOINT_DESCRIPTOR pEpIn = NULL;
    LPCUSB_INTERFACE pIf = pAd->pInterface;
    DWORD i;

    for (i = 0; i < pIf->Descriptor.bNumEndpoints; i++)
    {
        if (pIf->lpEndpoints[i].Descriptor.bEndpointAddress == pAd->bBulkIn)
        {
            pEpIn = &pIf->lpEndpoints[i].Descriptor;
            break;
        }
    }
    if (pEpIn == NULL)
        return FALSE;

    pAd->hStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    pAd->hScanReqEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    pAd->hConnEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    pAd->hConnDoneEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (pAd->hStopEvent == NULL || pAd->hScanReqEvent == NULL ||
        pAd->hConnEvent == NULL || pAd->hConnDoneEvent == NULL)
        return FALSE;
    if (!RtwnTxStart(pAd))
    {
        RTWNERR((TEXT("RTWLANU: transmit start failed\r\n")));
        return FALSE;
    }

    for (i = 0; i < RTWN_RX_BUFFERS; i++)
    {
        pAd->aRx[i].hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        pAd->aRx[i].pData = (UCHAR *)AllocPhysMem(RTWN_RX_BUF_SIZE, PAGE_READWRITE, 0, 0,
                                                  &pAd->aRx[i].paData);
        if (pAd->aRx[i].hEvent == NULL || pAd->aRx[i].pData == NULL)
        {
            RTWNERR((TEXT("RTWLANU: cannot allocate RX buffers\r\n")));
            return FALSE;
        }
    }

    pAd->hPipeIn = pAd->pUsbFuncs->lpOpenPipe(pAd->hDevice, pEpIn);
    if (pAd->hPipeIn == NULL)
    {
        RTWNERR((TEXT("RTWLANU: cannot open the bulk IN pipe\r\n")));
        return FALSE;
    }

    pAd->hRxThread = CreateThread(NULL, 0, RtwnRxThread, pAd, 0, NULL);
    if (pAd->hRxThread == NULL)
        return FALSE;
    pAd->hScanThread = CreateThread(NULL, 0, RtwnScanThread, pAd, 0, NULL);
    if (pAd->hScanThread == NULL)
        return FALSE;

    RTWNINIT((TEXT("RTWLANU: receiving; passive scan of channels %u-%u, %u ms each\r\n"),
              RTWN_SCAN_FIRST_CHAN, RTWN_SCAN_LAST_CHAN, RTWN_SCAN_DWELL_MS));
    return TRUE;
}

static void RtwnCloseThread(HANDLE *phThread, LPCTSTR pszName)
{
    if (*phThread == NULL)
        return;
    if (WaitForSingleObject(*phThread, 5000) != WAIT_OBJECT_0)
        RTWNERR((TEXT("RTWLANU: %s thread did not stop\r\n"), pszName));
    CloseHandle(*phThread);
    *phThread = NULL;
}

// Safe on a partially started receive path. Sets fClosing.
void RtwnRxStop(PRTWN_ADAPTER pAd)
{
    DWORD i;

    pAd->fClosing = TRUE;
    if (pAd->hStopEvent != NULL)
        SetEvent(pAd->hStopEvent);
    if (pAd->hPipeIn != NULL)
        pAd->pUsbFuncs->lpAbortPipeTransfers(pAd->hPipeIn, 0);

    RtwnCloseThread(&pAd->hScanThread, TEXT("scan"));
    RtwnCloseThread(&pAd->hRxThread, TEXT("RX"));
    RtwnTxStop(pAd);

    if (pAd->hPipeIn != NULL)
        pAd->pUsbFuncs->lpClosePipe(pAd->hPipeIn);
    pAd->hPipeIn = NULL;

    for (i = 0; i < RTWN_RX_BUFFERS; i++)
    {
        if (pAd->aRx[i].hEvent != NULL)
            CloseHandle(pAd->aRx[i].hEvent);
        if (pAd->aRx[i].pData != NULL)
            FreePhysMem(pAd->aRx[i].pData);
        pAd->aRx[i].hEvent = NULL;
        pAd->aRx[i].pData = NULL;
    }
    if (pAd->hStopEvent != NULL)
        CloseHandle(pAd->hStopEvent);
    pAd->hStopEvent = NULL;
    if (pAd->hScanReqEvent != NULL)
        CloseHandle(pAd->hScanReqEvent);
    pAd->hScanReqEvent = NULL;
    if (pAd->hConnEvent != NULL)
        CloseHandle(pAd->hConnEvent);
    pAd->hConnEvent = NULL;
    if (pAd->hConnDoneEvent != NULL)
        CloseHandle(pAd->hConnDoneEvent);
    pAd->hConnDoneEvent = NULL;
}
