//
// rtwlanurate.c
//
// Transmit rate control (W7b) of the Realtek RTL8188EU / RTL8188FTV USB
// Wi-Fi driver: AMRR on the 802.11b/g rates the AP supports, fed by the
// chip's per-frame TX reports, as OpenBSD urtwn does for these chips.
//
// - At association RtwnRateInit takes the AP's rates from the association
//   response (or the beacon), picks the rate table (RAID: 802.11b only when
//   the AP has no OFDM rate, rtwn_r88e_ra_init) and the first rate.
// - Every unicast data frame asks for a TX report (TXDW2 CCX_RPT); the RX
//   path hands the reports to RtwnRateRxReport: RTL8188E "TX1" reports
//   (r88e_tx_rpt_ccx), RTL8188F C2H TX_REPORT events (r92e_c2h_tx_rpt).
// - RtwnRateUpdate runs every RTWN_DIG_PERIOD_MS (2 s) while connected:
//   ieee80211_amrr_choose, thresholds 1 / 10 as in urtwn_attach.
// One difference from OpenBSD: every report counts as a frame sent, and a
// frame that failed counts as retried (OpenBSD counts sent frames only on
// success, so a rate where every frame fails would never be left).
//
// After ieee80211_amrr.c (sys/net80211), urtwn_rxeof and rtwn_ra_init
// (OpenBSD), ISC licence:
//
// Copyright (c) 2006 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2014 Kevin Lo <kevlo@FreeBSD.org>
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
#include "rtwlanu.h"

// Hardware rate index -> rate in 500 kbit/s units (CCK 1, 2, 5.5, 11,
// OFDM 6..54), and the indexes in order of speed (11M sits between 9M and
// 12M).
static const UCHAR s_abRateVal[RTWN_RATE_COUNT] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
static const UCHAR s_abRateOrder[RTWN_RATE_COUNT] = { 0, 1, 2, 4, 5, 3, 6, 7, 8, 9, 10, 11 };
// With 802.11n: MCS 0-7 (indexes 12-19), and below them the slow CCK rates,
// which reach further than MCS 0.
static const UCHAR s_abRateOrderHt[] = { 0, 1, 2, 12, 13, 14, 15, 16, 17, 18, 19 };
#define RTWN_HT_ORDER_COUNT     (sizeof(s_abRateOrderHt) / sizeof(s_abRateOrderHt[0]))
static const LPCTSTR s_apszRate[RTWN_RATE_MCS0 + RTWN_MCS_COUNT] =
{
    TEXT("1M"), TEXT("2M"), TEXT("5.5M"), TEXT("11M"), TEXT("6M"), TEXT("9M"),
    TEXT("12M"), TEXT("18M"), TEXT("24M"), TEXT("36M"), TEXT("48M"), TEXT("54M"),
    TEXT("MCS0"), TEXT("MCS1"), TEXT("MCS2"), TEXT("MCS3"),
    TEXT("MCS4"), TEXT("MCS5"), TEXT("MCS6"), TEXT("MCS7")
};

LPCTSTR RtwnRateText(UCHAR bRate)
{
    return (bRate < RTWN_RATE_MCS0 + RTWN_MCS_COUNT) ? s_apszRate[bRate] : TEXT("?");
}

// Supported Rates (1) and Extended Supported Rates (50) of an IE list ->
// mask of hardware rate indexes; *pdwBasic gets the basic rates.
static DWORD RtwnRateMaskFromIes(const UCHAR *pIes, DWORD cbIes, DWORD *pdwBasic)
{
    DWORD off = 0, i, j, dwMask = 0;
    UCHAR bVal;

    *pdwBasic = 0;
    while (off + 2 <= cbIes && off + 2 + pIes[off + 1] <= cbIes)
    {
        if (pIes[off] == 1 || pIes[off] == 50)
        {
            for (i = 0; i < pIes[off + 1]; i++)
            {
                bVal = (UCHAR)(pIes[off + 2 + i] & 0x7F);
                for (j = 0; j < RTWN_RATE_COUNT; j++)
                {
                    if (s_abRateVal[j] == bVal)
                    {
                        dwMask |= 1 << j;
                        if (pIes[off + 2 + i] & 0x80)
                            *pdwBasic |= 1 << j;
                    }
                }
            }
        }
        off += 2 + pIes[off + 1];
    }
    return dwMask;
}

// The rates of this connection in order of speed
static const UCHAR *RtwnRateOrder(PRTWN_ADAPTER pAd, int *pn)
{
    *pn = pAd->fHtTx ? RTWN_HT_ORDER_COUNT : RTWN_RATE_COUNT;
    return pAd->fHtTx ? s_abRateOrderHt : s_abRateOrder;
}

// Position of a rate index in that order
static int RtwnRatePos(PRTWN_ADAPTER pAd, UCHAR bRate)
{
    int i, n;
    const UCHAR *pOrder = RtwnRateOrder(pAd, &n);

    for (i = 0; i < n; i++)
        if (pOrder[i] == bRate)
            return i;
    return 0;
}

// Next faster (iDir 1) or slower (-1) rate the AP supports; bRate if none.
static UCHAR RtwnRateStep(PRTWN_ADAPTER pAd, UCHAR bRate, int iDir)
{
    int i, n;
    const UCHAR *pOrder = RtwnRateOrder(pAd, &n);

    for (i = RtwnRatePos(pAd, bRate) + iDir; i >= 0 && i < n; i += iDir)
        if (pAd->dwRateMask & (1 << pOrder[i]))
            return pOrder[i];
    return bRate;
}

// Scan thread, at association. pIes: the association response's IEs;
// pBcnIes: the beacon's, used when the response has no rate element.
void RtwnRateInit(PRTWN_ADAPTER pAd, const UCHAR *pIes, DWORD cbIes,
                  const UCHAR *pBcnIes, DWORD cbBcnIes)
{
    DWORD dwBasic = 0, dwMask;
    const UCHAR *pOrder;
    int i;

    dwMask = RtwnRateMaskFromIes(pIes, cbIes, &dwBasic);
    if (dwMask == 0)
        dwMask = RtwnRateMaskFromIes(pBcnIes, cbBcnIes, &dwBasic);
    if (dwMask == 0)
        dwMask = 0x0F;                  // no rate element at all: 802.11b rates
    if (pAd->fHtTx)
        dwMask |= (DWORD)pAd->bHtMcs << RTWN_RATE_MCS0;
    pAd->dwRateMask = dwMask;

    // AP without OFDM rates: the 802.11b rate table, so the chip's own
    // fallback never picks an OFDM rate (rtwn_r88e_ra_init).
    pAd->fRate11b = (dwMask & ~0x0F) == 0;
    pOrder = RtwnRateOrder(pAd, &i);

    // First rate: MCS 3 with 802.11n, else CCK 11M (the fixed rate used before rate control) or the
    // fastest supported rate below it, else the slowest supported one.
    pAd->bTxRate = 0xFF;
    for (i = RtwnRatePos(pAd, pAd->fHtTx ? RTWN_TX_HT_RATE : RTWN_TX_DATA_RATE); i >= 0; i--)
    {
        if (dwMask & (1 << pOrder[i]))
        {
            pAd->bTxRate = pOrder[i];
            break;
        }
    }
    if (pAd->bTxRate == 0xFF)
        pAd->bTxRate = RtwnRateStep(pAd, 0, 1);     // 1M is not in the mask here

    // AMRR node init
    pAd->dwAmrrSuccess = 0;
    pAd->dwAmrrThreshold = RTWN_AMRR_MIN_SUCCESS;
    pAd->fAmrrRecovery = FALSE;
    InterlockedExchange(&pAd->lRptTx, 0);
    InterlockedExchange(&pAd->lRptRetry, 0);
    pAd->dwRateUp = 0;
    pAd->dwRateDown = 0;

    RTWNINIT((TEXT("RTWLANU: rates 0x%03x (basic 0x%03x), %s table, first TX rate %s\r\n"),
              dwMask, dwBasic, pAd->fHtTx ? TEXT("802.11n") :
              pAd->fRate11b ? TEXT("802.11b") : TEXT("802.11b/g"),
              RtwnRateText(pAd->bTxRate)));
}

// RX thread: a receive transfer that is a report (descriptor at p, cb
// bytes in all). TX reports update the AMRR counters.
void RtwnRateRxReport(PRTWN_ADAPTER pAd, const UCHAR *p, DWORD cb)
{
    const UCHAR *pRpt = p + RTWN_RX_DESC_SIZE;
    DWORD dw3 = p[12] | (p[13] << 8) | (p[14] << 16) | ((DWORD)p[15] << 24);
    DWORD dwRetries = 0;
    BOOL fFail = FALSE, fTx = FALSE;
    DWORD i, cbLog;
    TCHAR szHex[3 * 16 + 1];

    if (pAd->dwChip == RTWN_CHIP_88F)
    {
        // C2H event: id, sequence, then r92e_c2h_tx_rpt.
        if (cb >= RTWN_RX_DESC_SIZE + 2 + 3 && pRpt[0] == R92C_C2HEVT_TX_REPORT)
        {
            fTx = TRUE;
            dwRetries = pRpt[2 + 2] & R92E_RPTB2_RETRY_CNT_M;
            fFail = (pRpt[2] & (R92E_RPTB0_RETRY_OVER | R92E_RPTB0_LIFE_EXPIRE)) != 0;
        }
    }
    else if (((dw3 & R88E_RXDW3_RPT_M) >> R88E_RXDW3_RPT_S) == R88E_RXDW3_RPT_TX1 &&
             cb >= RTWN_RX_DESC_SIZE + 3)
    {
        fTx = TRUE;
        dwRetries = pRpt[2] & R88E_RPTB2_RETRY_CNT_M;
        fFail = (pRpt[1] & R88E_RPTB1_PKT_OK) == 0;
    }

    if (!fTx)
    {
        pAd->dwRptOther++;
        return;
    }
    pAd->dwRptTotal++;
    InterlockedIncrement(&pAd->lRptTx);
    if (fFail)
        pAd->dwRptFailed++;
    if (dwRetries > 0)
        pAd->dwRptRetried++;
    if (fFail || dwRetries > 0)
        InterlockedIncrement(&pAd->lRptRetry);

    // The first few reports, raw (the layout is OpenBSD's, check it here).
    if (pAd->dwRptTotal <= RTWN_RPT_LOG_MAX)
    {
        cbLog = cb - RTWN_RX_DESC_SIZE;
        if (cbLog > 16)
            cbLog = 16;
        for (i = 0; i < cbLog; i++)
            wsprintf(szHex + 3 * i, TEXT("%02x "), pRpt[i]);
        szHex[3 * cbLog] = 0;
        RTWNINIT((TEXT("RTWLANU: TX report %u: %u bytes, %u retries, %s: %s\r\n"),
                  pAd->dwRptTotal, cb - RTWN_RX_DESC_SIZE, dwRetries,
                  fFail ? TEXT("failed") : TEXT("ok"), szHex));
    }
}

// Scan thread, every RTWN_DIG_PERIOD_MS while connected
// (ieee80211_amrr_choose).
void RtwnRateUpdate(PRTWN_ADAPTER pAd)
{
    DWORD dwTx, dwRetry;
    UCHAR bOld = pAd->bTxRate, bNew;

    dwTx = (DWORD)pAd->lRptTx;
    dwRetry = (DWORD)pAd->lRptRetry;
    if (dwTx <= RTWN_AMRR_MIN_FRAMES)       // is_enough
        return;
    InterlockedExchangeAdd(&pAd->lRptTx, -(LONG)dwTx);
    InterlockedExchangeAdd(&pAd->lRptRetry, -(LONG)dwRetry);

    if (dwRetry < dwTx / 10)                // is_success
    {
        pAd->dwAmrrSuccess++;
        bNew = RtwnRateStep(pAd, bOld, 1);
        if (pAd->dwAmrrSuccess >= pAd->dwAmrrThreshold && bNew != bOld)
        {
            pAd->fAmrrRecovery = TRUE;
            pAd->dwAmrrSuccess = 0;
            pAd->bTxRate = bNew;
            pAd->dwRateUp++;
        }
        else
        {
            pAd->fAmrrRecovery = FALSE;
        }
    }
    else if (dwRetry > dwTx / 3)            // is_failure
    {
        pAd->dwAmrrSuccess = 0;
        bNew = RtwnRateStep(pAd, bOld, -1);
        if (bNew != bOld)
        {
            if (pAd->fAmrrRecovery)
            {
                // The rate just tried failed: wait longer before the next try.
                pAd->dwAmrrThreshold *= 2;
                if (pAd->dwAmrrThreshold > RTWN_AMRR_MAX_SUCCESS)
                    pAd->dwAmrrThreshold = RTWN_AMRR_MAX_SUCCESS;
            }
            else
            {
                pAd->dwAmrrThreshold = RTWN_AMRR_MIN_SUCCESS;
            }
            pAd->bTxRate = bNew;
            pAd->dwRateDown++;
        }
        pAd->fAmrrRecovery = FALSE;
    }

    if (pAd->bTxRate != bOld && (pAd->dwRateUp + pAd->dwRateDown) <= RTWN_RATE_LOG_MAX)
        RTWNINIT((TEXT("RTWLANU: TX rate %s -> %s (%u reports, %u retried or failed)\r\n"),
                  RtwnRateText(bOld), RtwnRateText(pAd->bTxRate), dwTx, dwRetry));
}

// With the data counters (every RTWN_DATA_STATS_MS)
void RtwnRateLogStats(PRTWN_ADAPTER pAd)
{
    RTWNINIT((TEXT("RTWLANU: rate: TX %s, %u up, %u down; TX reports %u (%u retried, %u failed), %u other reports\r\n"),
              RtwnRateText(pAd->bTxRate), pAd->dwRateUp, pAd->dwRateDown, pAd->dwRptTotal,
              pAd->dwRptRetried, pAd->dwRptFailed, pAd->dwRptOther));
}
