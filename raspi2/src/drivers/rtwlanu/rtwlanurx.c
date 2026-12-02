//
// rtwlanurx.c
//
// Receive path and the W3 test scan. A thread keeps RTWN_RX_BUFFERS bulk IN
// transfers queued and parses each completed one: a USB transfer carries
// one or more frames, each behind a 24-byte RX descriptor and the PHY
// status, padded to 128 bytes (RTL8188EU). Transfers whose first
// descriptor is a report (TX report, interrupt status) are counted and
// skipped.
//
// The scan thread tunes channels 1..13 in turn (RTWN_SCAN_DWELL_MS each,
// RTWN_SCAN_SWEEPS sweeps). Beacons and probe responses go into a small
// table; each new network is logged once, and the table is logged after
// the last sweep. Then it stays on the strongest network's channel for
// RTWN_DWELL_MS and logs the beacon rate per network (RtwnDwellTest).
// Nothing is transmitted (passive scan).
//
// Descriptor layout and the RTL8188E RSSI formula follow OpenBSD
// urtwn_rxeof / urtwn_rx_frame (if_urtwn.c) and rtwn_r88e_get_rssi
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

// rtwn_r88e_get_rssi: CCK rates (0..3) from the AGC report, OFDM/HT from
// the signal quality report.
static int RtwnRssi(PRTWN_ADAPTER pAd, DWORD dwRate, const UCHAR *pPhy)
{
    static const signed char acCckOff[8] = { 20, 14, 10, -4, -16, -22, -38, -40 };
    UCHAR bAgc = pPhy[R88E_PHYST_AGC_RPT];
    int iRpt, iRaw;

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

static void RtwnFormatMac(const UCHAR *pb, TCHAR *psz)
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
    const UCHAR *pIe, *pEnd, *pSsid = NULL;
    UCHAR cbSsid = 0, bDsChan = 0;
    RTWN_BSS *pBss = NULL;
    RTWN_BSS bssLog;
    BOOL fNew = FALSE;
    DWORD i;

    if (cb < WLAN_HDR_LEN + WLAN_BCN_FIXED_LEN)
        return;

    pEnd = pWh + cb;
    for (pIe = pWh + WLAN_HDR_LEN + WLAN_BCN_FIXED_LEN; pIe + 2 <= pEnd; pIe += 2 + pIe[1])
    {
        if (pIe + 2 + pIe[1] > pEnd)
            break;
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
        pBss->wBcnInt = (WORD)(pWh[WLAN_HDR_LEN + 8] | (pWh[WLAN_HDR_LEN + 9] << 8));
        pBss->wCapInfo = (WORD)(pWh[WLAN_HDR_LEN + 10] | (pWh[WLAN_HDR_LEN + 11] << 8));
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
        if (fNew)
            bssLog = *pBss;
    }
    LeaveCriticalSection(&pAd->csBss);

    if (fNew)
        RtwnLogBss(&bssLog, TEXT("new BSS"));
}

static void RtwnRxParse(PRTWN_ADAPTER pAd, const UCHAR *p, DWORD cb)
{
    DWORD dw0, dw3, dwPkts, dwPktLen, dwInfoSz, dwTot, dwRate, dwClass;
    const UCHAR *pWh;
    int iRssi;

    if (cb < RTWN_RX_DESC_SIZE)
    {
        pAd->dwRxBad++;
        return;
    }

    dw3 = RtwnGet32(p + 12);
    if (((dw3 & R88E_RXDW3_RPT_M) >> R88E_RXDW3_RPT_S) != R88E_RXDW3_RPT_RX)
    {
        pAd->dwRxReports++;
        return;
    }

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

        dwRate = dw3 & R92C_RXDW3_RATE_M;
        dwClass = ((dw3 & R92C_RXDW3_HT) || dwRate >= 12) ? RTWN_RATE_HT :
                  (dwRate >= 4) ? RTWN_RATE_OFDM : RTWN_RATE_CCK;

        if (dw0 & (R92C_RXDW0_CRCERR | R92C_RXDW0_ICVERR))
        {
            pAd->dwRxBad++;
            if (dw0 & R92C_RXDW0_CRCERR)
                pAd->adwRxCrc[dwClass]++;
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
            if (dwPktLen >= WLAN_HDR_LEN &&
                (pWh[0] & WLAN_FC0_TYPE_M) == WLAN_FC0_TYPE_MGMT &&
                ((pWh[0] >> WLAN_FC0_SUBTYPE_S) == WLAN_SUBTYPE_BEACON ||
                 (pWh[0] >> WLAN_FC0_SUBTYPE_S) == WLAN_SUBTYPE_PROBE_RESP))
            {
                pAd->dwRxBeacons++;
                iRssi = (dwInfoSz != 0 && (dw0 & R92C_RXDW0_PHYST)) ?
                        RtwnRssi(pAd, dwRate, p + RTWN_RX_DESC_SIZE) : 0;
                RtwnRxBeacon(pAd, pWh, dwPktLen, iRssi, (UCHAR)dwRate, (UCHAR)dwClass);
            }
        }

        dwTot = (dwTot + R88E_RX_ALIGN - 1) & ~(R88E_RX_ALIGN - 1);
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
        dwWait = WaitForMultipleObjects(2, ah, FALSE, INFINITE);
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

//------------------------------------------------------------------------------
// Beacon-rate check: stay RTWN_DWELL_MS on one channel, then compare each
// network's beacons with what its interval predicts. Frames with CRC errors
// are let through (RCR ACRC32) during the dwell and counted by modulation:
// many CRC errors mean frames are detected but decoded badly, few mean they
// are not detected at all. Also logs the interrupt status registers (RX FIFO
// overflow is HISRE bit 8) and how the frames arrived over USB.
//------------------------------------------------------------------------------
#define RTWN_ARRAY_LEN(a)   (sizeof(a) / sizeof((a)[0]))

// OFDM initial gain values tried during each dwell (0x20 = BB table value)
static const UCHAR g_abDwellIgi[] = { 0x20, 0x26, 0x2C, 0x32, 0x38 };

static void RtwnDwellTest(PRTWN_ADAPTER pAd, UCHAR bChan)
{
    DWORD i, nBss, dwRcr = 0, dwHisr = 0, dwHisre = 0, dwExpect;
    DWORD dwXfers, dwBytes, dwFrames, dwBeacons, dwMgmt, dwCtrl, dwData, dwBad, dwReports;
    DWORD adwGood[RTWN_RATE_CLASSES], adwCrc[RTWN_RATE_CLASSES];
    DWORD adwStepGood[RTWN_RATE_CLASSES], adwStepCrc[RTWN_RATE_CLASSES];
    DWORD adwStepBase[RTWN_MAX_BSS];
    DWORD dwStart, dwMs, dwStep, dwAgc = 0;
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

    // The dwell is split into steps, each with a higher OFDM initial gain
    // index (IGI, AGCCORE1 bits 0-6; higher = less sensitive).
    RtwnRead4(pAd, R92C_OFDM0_AGCCORE1(0), &dwAgc);
    for (dwStep = 0; dwStep < RTWN_ARRAY_LEN(g_abDwellIgi); dwStep++)
    {
        RtwnSetBits4(pAd, R92C_OFDM0_AGCCORE1(0), R92C_OFDM0_AGCCORE1_IGI_M,
                     g_abDwellIgi[dwStep]);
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

        if (WaitForSingleObject(pAd->hStopEvent,
                                RTWN_DWELL_MS / RTWN_ARRAY_LEN(g_abDwellIgi)) == WAIT_OBJECT_0)
        {
            RtwnWrite4(pAd, R92C_OFDM0_AGCCORE1(0), dwAgc);
            RtwnWrite4(pAd, R92C_RCR, dwRcr);
            return;
        }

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
        RTWNINIT((TEXT("RTWLANU:   IGI 0x%02x: OFDM good %u CRC %u, CCK good %u CRC %u, beacons:%s\r\n"),
                  g_abDwellIgi[dwStep],
                  pAd->adwRxGood[RTWN_RATE_OFDM] - adwStepGood[RTWN_RATE_OFDM],
                  pAd->adwRxCrc[RTWN_RATE_OFDM] - adwStepCrc[RTWN_RATE_OFDM],
                  pAd->adwRxGood[RTWN_RATE_CCK] - adwStepGood[RTWN_RATE_CCK],
                  pAd->adwRxCrc[RTWN_RATE_CCK] - adwStepCrc[RTWN_RATE_CCK], szList));
    }
    dwMs = GetTickCount() - dwStart;
    RtwnWrite4(pAd, R92C_OFDM0_AGCCORE1(0), dwAgc);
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

//------------------------------------------------------------------------------
// Scan thread (W3 test)
//------------------------------------------------------------------------------
static DWORD WINAPI RtwnScanThread(LPVOID lpv)
{
    PRTWN_ADAPTER pAd = (PRTWN_ADAPTER)lpv;
    DWORD dwSweep, i, j, nBss, nChans;
    UCHAR bChan, abChans[RTWN_DWELL_MAX_CHANS];
    RTWN_BSS bss;

    for (dwSweep = 1; dwSweep <= RTWN_SCAN_SWEEPS && !pAd->fClosing; dwSweep++)
    {
        for (bChan = RTWN_SCAN_FIRST_CHAN; bChan <= RTWN_SCAN_LAST_CHAN; bChan++)
        {
            if (pAd->fClosing)
                return 0;
            if (!RtwnSetChannel(pAd, bChan))
            {
                RTWNERR((TEXT("RTWLANU: cannot tune channel %u\r\n"), bChan));
                return 0;
            }
            if (WaitForSingleObject(pAd->hStopEvent, RTWN_SCAN_DWELL_MS) == WAIT_OBJECT_0)
                return 0;
        }

        RTWNINIT((TEXT("RTWLANU: sweep %u: %u transfers (%u failed), %u frames, %u beacons, %u reports, %u bad, %u networks\r\n"),
                  dwSweep, pAd->dwRxXfers, pAd->dwRxXferErrors, pAd->dwRxFrames,
                  pAd->dwRxBeacons, pAd->dwRxReports, pAd->dwRxBad, pAd->nBss));
    }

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

    // Dwell on each channel a network was heard on, in order of discovery.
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
    return 0;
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
    if (pAd->hStopEvent == NULL)
        return FALSE;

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

    RTWNINIT((TEXT("RTWLANU: receiving; passive scan of channels %u-%u, %u ms each, %u sweeps\r\n"),
              RTWN_SCAN_FIRST_CHAN, RTWN_SCAN_LAST_CHAN, RTWN_SCAN_DWELL_MS, RTWN_SCAN_SWEEPS));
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
}
