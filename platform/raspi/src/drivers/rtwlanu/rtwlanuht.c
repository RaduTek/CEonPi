//
// rtwlanuht.c
//
// 802.11n of the Realtek RTL8188EU / RTL8188FTV USB Wi-Fi driver
// (20 MHz, one stream: MCS 0-7).
//
// - Joining: when the AP offers HT and WMM, the association request carries
//   our HT capabilities and a WMM element (RtwnHtJoin, RtwnHtAssocIes); the
//   association response decides (RtwnHtAssocDone).
// - Block ack: the AP asks for a session per traffic ID with an ADDBA
//   request (action frame) before it sends A-MPDUs. The chip acknowledges
//   the frames of an A-MPDU by itself; frames that had to be repeated then
//   arrive out of order. The reorder window here restores the order before
//   the CCMP replay check (rtwlanukey.c), which would drop the late ones.
// - A frame that never comes: the window moves on when the AP says so
//   (block ack request, BAR), when newer frames push it, or after
//   RTWN_BA_GAP_MS.
//
// - Sending (RTL8188EU only so far): once the link is up RtwnHtTxPoll asks
//   the AP for a session for TID 0, the only one we use; with it the chip may
//   put our frames together in A-MPDUs (rtwlanutx.c).
//
// Written from IEEE 802.11-2012 (8.5.5 block ack action frames, 9.21.7
// receive reorder buffer, 8.4.2.58 HT capabilities).
//
// Locking: csBa guards the sessions. The RX thread holds it while it hands
// frames up; the scan thread starts and stops sessions. Never taken with
// csNdis, csTx or csKey held.
//
#include <windows.h>
#include <string.h>
#include "rtwlanu.h"

#define WLAN_HDR_LEN            24
#define WLAN_IE_HT_CAP          45
#define WLAN_IE_HT_OP           61
#define WLAN_IE_VENDOR          221

// HT capabilities info: SM power save disabled, short guard interval at
// 20 MHz, A-MSDU up to 3839 bytes (bit 11 clear)
#define WLAN_HTCAP_SMPS_OFF     0x000C
#define WLAN_HTCAP_SGI20        0x0020
// A-MPDU parameters: up to 64 KB, at least 16 us between frame starts
#define WLAN_AMPDU_64K          0x03
#define WLAN_AMPDU_DENSITY_16   (7 << 2)

// Block ack action frames
#define WLAN_CAT_BLOCK_ACK      3
#define WLAN_BA_ADDBA_REQ       0
#define WLAN_BA_ADDBA_RESP      1
#define WLAN_BA_DELBA           2
#define WLAN_BA_IMMEDIATE       0x0002
#define WLAN_BA_TID_S           2
#define WLAN_BA_BUFSIZE_S       6
#define WLAN_STATUS_DECLINED    37
#define WLAN_DELBA_INITIATOR    0x0800
#define WLAN_DELBA_TID_S        12

#define WLAN_SEQ_M              0x0FFF

static const UCHAR s_abWmmOui[4] = { 0x00, 0x50, 0xF2, 0x02 };

static WORD RtwnLe16(const UCHAR *p)
{
    return (WORD)(p[0] | (p[1] << 8));
}

static void RtwnPutLe16(UCHAR *p, DWORD dw)
{
    p[0] = (UCHAR)dw;
    p[1] = (UCHAR)(dw >> 8);
}

// The element with this ID (vendor elements: with the WMM OUI and type), at
// least cbMin bytes long. NULL if there is none.
static const UCHAR *RtwnFindIe(const UCHAR *pIes, DWORD cbIes, UCHAR bId, DWORD cbMin)
{
    DWORD off = 0;

    while (off + 2 <= cbIes && off + 2 + pIes[off + 1] <= cbIes)
    {
        if (pIes[off] == bId && pIes[off + 1] >= cbMin &&
            (bId != WLAN_IE_VENDOR || memcmp(pIes + off + 2, s_abWmmOui, 4) == 0))
            return pIes + off;
        off += 2 + pIes[off + 1];
    }
    return NULL;
}

// Registry switch HKLM\Comm\RTWLANU1\Parms "HT" (0 = 802.11b/g only).
static BOOL RtwnHtEnabled(void)
{
    HKEY hKey;
    DWORD dwVal = 1, dwType = 0, cb = sizeof(dwVal);

    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, TEXT("Comm\\RTWLANU1\\Parms"), 0, 0, &hKey) == ERROR_SUCCESS)
    {
        if (RegQueryValueEx(hKey, TEXT("HT"), NULL, &dwType, (LPBYTE)&dwVal, &cb) != ERROR_SUCCESS ||
            dwType != REG_DWORD)
            dwVal = 1;
        RegCloseKey(hKey);
    }
    return dwVal != 0;
}

//------------------------------------------------------------------------------
// Joining (scan thread)
//------------------------------------------------------------------------------

// Before the association request: offer HT if the AP has it, with WMM (HT
// needs QoS frames). The encryption is always fine: only open and CCMP
// networks are joined.
void RtwnHtJoin(PRTWN_ADAPTER pAd, const UCHAR *pBcnIes, DWORD cbBcnIes)
{
    pAd->fHt = RtwnFindIe(pBcnIes, cbBcnIes, WLAN_IE_HT_CAP, 26) != NULL &&
               RtwnFindIe(pBcnIes, cbBcnIes, WLAN_IE_HT_OP, 22) != NULL &&
               RtwnFindIe(pBcnIes, cbBcnIes, WLAN_IE_VENDOR, 6) != NULL &&
               RtwnHtEnabled();
}

// HT capabilities and WMM elements of the association request, at p.
// Returns their length (0 without HT).
DWORD RtwnHtAssocIes(PRTWN_ADAPTER pAd, UCHAR *p)
{
    if (!pAd->fHt)
        return 0;

    memset(p, 0, 2 + 26);
    p[0] = WLAN_IE_HT_CAP;
    p[1] = 26;
    RtwnPutLe16(p + 2, WLAN_HTCAP_SMPS_OFF | WLAN_HTCAP_SGI20);
    p[4] = WLAN_AMPDU_64K | WLAN_AMPDU_DENSITY_16;
    p[5] = 0xFF;                            // receive MCS 0-7
    p += 2 + 26;

    p[0] = WLAN_IE_VENDOR;                  // WMM information element
    p[1] = 7;
    memcpy(p + 2, s_abWmmOui, 4);
    p[6] = 0;                               // subtype: information
    p[7] = 1;                               // version
    p[8] = 0;                               // no U-APSD
    return 2 + 26 + 2 + 7;
}

// The association response: HT is on if the AP answered with both elements.
void RtwnHtAssocDone(PRTWN_ADAPTER pAd, const UCHAR *pIes, DWORD cbIes)
{
    const UCHAR *pCap = RtwnFindIe(pIes, cbIes, WLAN_IE_HT_CAP, 26);
    BOOL fOffered = pAd->fHt;

    pAd->fHt = fOffered && pCap != NULL && RtwnFindIe(pIes, cbIes, WLAN_IE_VENDOR, 6) != NULL;
    memset(pAd->adwRxMcs, 0, sizeof(pAd->adwRxMcs));
    pAd->dwBaReordered = 0;
    pAd->dwBaOld = 0;
    pAd->dwBaGaps = 0;
    pAd->dwBaBars = 0;
    pAd->dwRxAmsdu = 0;
    pAd->dwTxFull = 0;
    pAd->dwTxAgg = 0;
    pAd->dwTxAcks = 0;
    pAd->dwTxRxFull = 0;
    pAd->fTxAgg = FALSE;
    pAd->dwTxBaTries = 0;
    pAd->fHtTx = pAd->fHt && pAd->dwChip == RTWN_CHIP_88E && pCap[5] != 0;
    if (pAd->fHtTx)
    {
        pAd->fHtSgi = (RtwnLe16(pCap + 2) & WLAN_HTCAP_SGI20) != 0;
        pAd->bHtMcs = pCap[5];
        pAd->bHtDensity = (UCHAR)((pCap[4] >> 2) & 7);
    }
    if (pAd->fHt)
        RTWNINIT((TEXT("RTWLANU: 802.11n on (%s): AP capabilities 0x%04x, A-MPDU 0x%02x, MCS 0x%02x\r\n"),
                  pAd->fHtTx ? TEXT("both ways") : TEXT("receive"), RtwnLe16(pCap + 2), pCap[4], pCap[5]));
    else
        RTWNINIT((TEXT("RTWLANU: 802.11n off (%s)\r\n"),
                  fOffered ? TEXT("not in the AP's answer") : TEXT("AP without it, or registry HT=0")));
}

//------------------------------------------------------------------------------
// Reorder window (csBa held)
//------------------------------------------------------------------------------
static void RtwnBaDeliver(PRTWN_ADAPTER pAd, RTWN_RX_BA *pBa, DWORD i)
{
    RTWN_BA_SLOT *pSlot = &pBa->aSlot[i];

    RtwnNdisRxData(pAd, pBa->pData + i * RTWN_BA_FRAME_MAX, pSlot->cb, pSlot->iRssi,
                   pSlot->bRate, pSlot->dwRxDw0);
    pSlot->cb = 0;
    pBa->nStored--;
}

// Frames that are next in order now
static void RtwnBaRun(PRTWN_ADAPTER pAd, RTWN_RX_BA *pBa)
{
    DWORD i;

    while (pBa->nStored > 0)
    {
        i = pBa->wStart % RTWN_BA_WINDOW;
        if (pBa->aSlot[i].cb == 0)
            break;
        RtwnBaDeliver(pAd, pBa, i);
        pBa->wStart = (WORD)((pBa->wStart + 1) & WLAN_SEQ_M);
    }
    pBa->dwGapTick = GetTickCount();
}

// The window starts at wNew now: hand up what is stored before it.
static void RtwnBaMoveTo(PRTWN_ADAPTER pAd, RTWN_RX_BA *pBa, WORD wNew)
{
    DWORD i;

    while (pBa->wStart != wNew && pBa->nStored > 0)
    {
        i = pBa->wStart % RTWN_BA_WINDOW;
        if (pBa->aSlot[i].cb != 0)
            RtwnBaDeliver(pAd, pBa, i);
        else
            pAd->dwBaGaps++;
        pBa->wStart = (WORD)((pBa->wStart + 1) & WLAN_SEQ_M);
    }
    pBa->wStart = wNew;
    RtwnBaRun(pAd, pBa);
}

// Waited long enough for a missing frame: go on with the first stored one.
static void RtwnBaCheckGap(PRTWN_ADAPTER pAd, RTWN_RX_BA *pBa)
{
    WORD wNew;
    DWORD i;

    if (!pBa->fActive || pBa->nStored == 0 || GetTickCount() - pBa->dwGapTick < RTWN_BA_GAP_MS)
        return;
    wNew = pBa->wStart;
    for (i = 0; i < RTWN_BA_WINDOW && pBa->aSlot[wNew % RTWN_BA_WINDOW].cb == 0; i++)
        wNew = (WORD)((wNew + 1) & WLAN_SEQ_M);
    RtwnBaMoveTo(pAd, pBa, wNew);
}

static void RtwnBaStop(PRTWN_ADAPTER pAd, RTWN_RX_BA *pBa)
{
    DWORD i;

    UNREFERENCED_PARAMETER(pAd);
    pBa->fActive = FALSE;
    pBa->nStored = 0;
    for (i = 0; i < RTWN_BA_WINDOW; i++)
        pBa->aSlot[i].cb = 0;
    if (pBa->pData != NULL)
        LocalFree(pBa->pData);
    pBa->pData = NULL;
}

// Link up or down, driver stop: no sessions.
void RtwnBaStopAll(PRTWN_ADAPTER pAd)
{
    DWORD i;

    EnterCriticalSection(&pAd->csBa);
    for (i = 0; i < RTWN_BA_TIDS; i++)
        RtwnBaStop(pAd, &pAd->aBa[i]);
    LeaveCriticalSection(&pAd->csBa);
}

//------------------------------------------------------------------------------
// Receive (RX thread)
//------------------------------------------------------------------------------

// A data frame while associated: through the reorder window of its traffic
// ID if there is a session, else straight up.
void RtwnHtRxData(PRTWN_ADAPTER pAd, const UCHAR *pWh, DWORD cb, int iRssi, UCHAR bRate,
                  DWORD dwRxDw0)
{
    RTWN_RX_BA *pBa;
    RTWN_BA_SLOT *pSlot;
    WORD wSeq, wDelta;
    DWORD i;

    if (bRate >= RTWN_RATE_MCS0 && bRate < RTWN_RATE_MCS0 + RTWN_MCS_COUNT)
        pAd->adwRxMcs[bRate - RTWN_RATE_MCS0]++;

    // Only unicast QoS data with a body, unfragmented, from the AP to us
    if (!pAd->fHt || cb < WLAN_HDR_LEN + 2 || (pWh[0] & 0xCC) != 0x88 ||
        (pWh[1] & 0x07) != 0x02 || (pWh[22] & 0x0F) != 0 || (pWh[4] & 0x01) != 0 ||
        memcmp(pWh + 4, pAd->abMac, 6) != 0 || memcmp(pWh + 10, pAd->abBssid, 6) != 0 ||
        (pWh[WLAN_HDR_LEN] & 0x0F) >= RTWN_BA_TIDS)
    {
        RtwnNdisRxData(pAd, pWh, cb, iRssi, bRate, dwRxDw0);
        return;
    }

    EnterCriticalSection(&pAd->csBa);
    pBa = &pAd->aBa[pWh[WLAN_HDR_LEN] & 0x0F];
    if (!pBa->fActive)
    {
        LeaveCriticalSection(&pAd->csBa);
        RtwnNdisRxData(pAd, pWh, cb, iRssi, bRate, dwRxDw0);
        return;
    }

    wSeq = (WORD)(RtwnLe16(pWh + 22) >> 4);
    wDelta = (WORD)((wSeq - pBa->wStart) & WLAN_SEQ_M);
    if (wDelta >= (WLAN_SEQ_M + 1) / 2)
    {
        pAd->dwBaOld++;                     // already handed up, or given up
        LeaveCriticalSection(&pAd->csBa);
        return;
    }
    if (wDelta >= pBa->wWindow)
        RtwnBaMoveTo(pAd, pBa, (WORD)((wSeq - pBa->wWindow + 1) & WLAN_SEQ_M));

    i = wSeq % RTWN_BA_WINDOW;
    pSlot = &pBa->aSlot[i];
    if (wSeq == pBa->wStart)
    {
        RtwnNdisRxData(pAd, pWh, cb, iRssi, bRate, dwRxDw0);
        pBa->wStart = (WORD)((pBa->wStart + 1) & WLAN_SEQ_M);
        RtwnBaRun(pAd, pBa);
    }
    else if (pSlot->cb != 0)
    {
        pAd->dwBaOld++;                     // received twice
    }
    else if (cb <= RTWN_BA_FRAME_MAX)
    {
        if (pBa->nStored == 0)
            pBa->dwGapTick = GetTickCount();
        memcpy(pBa->pData + i * RTWN_BA_FRAME_MAX, pWh, cb);
        pSlot->cb = cb;
        pSlot->iRssi = iRssi;
        pSlot->bRate = bRate;
        pSlot->dwRxDw0 = dwRxDw0;
        pBa->nStored++;
        pAd->dwBaReordered++;
        RtwnBaCheckGap(pAd, pBa);
    }
    else
    {
        // Larger than any frame an AP may send in a session without A-MSDU
        pAd->dwRxDataDrop++;
    }
    LeaveCriticalSection(&pAd->csBa);
}

// A block ack request: the AP has given up on everything before its
// starting sequence number.
void RtwnHtRxBar(PRTWN_ADAPTER pAd, const UCHAR *p, DWORD cb)
{
    RTWN_RX_BA *pBa;
    DWORD dwTid;
    WORD wStart;

    if (cb < 20 || !pAd->fHt || memcmp(p + 4, pAd->abMac, 6) != 0 ||
        memcmp(p + 10, pAd->abBssid, 6) != 0)
        return;
    dwTid = RtwnLe16(p + 16) >> 12;
    wStart = (WORD)(RtwnLe16(p + 18) >> 4);
    if (dwTid >= RTWN_BA_TIDS)
        return;

    EnterCriticalSection(&pAd->csBa);
    pBa = &pAd->aBa[dwTid];
    pAd->dwBaBars++;
    if (pBa->fActive && ((wStart - pBa->wStart) & WLAN_SEQ_M) < (WLAN_SEQ_M + 1) / 2)
        RtwnBaMoveTo(pAd, pBa, wStart);
    LeaveCriticalSection(&pAd->csBa);
}

// How long the RX thread may wait for the next transfer
DWORD RtwnHtRxWait(PRTWN_ADAPTER pAd)
{
    DWORD i;

    // Only the RX thread stores frames, so nStored needs no lock here
    for (i = 0; i < RTWN_BA_TIDS; i++)
        if (pAd->aBa[i].nStored != 0)
            return RTWN_BA_GAP_MS / 2;
    return INFINITE;
}

void RtwnHtRxTimeout(PRTWN_ADAPTER pAd)
{
    DWORD i;

    EnterCriticalSection(&pAd->csBa);
    for (i = 0; i < RTWN_BA_TIDS; i++)
        RtwnBaCheckGap(pAd, &pAd->aBa[i]);
    LeaveCriticalSection(&pAd->csBa);
}

//------------------------------------------------------------------------------
// Block ack action frames (scan thread, while associated)
//------------------------------------------------------------------------------

// The AP's answer to our block ack request
static void RtwnHtTxBaResp(PRTWN_ADAPTER pAd, const UCHAR *p)
{
    DWORD dwParam = RtwnLe16(p + 5), dwWin = dwParam >> WLAN_BA_BUFSIZE_S;
    WORD wStatus = RtwnLe16(p + 3);

    if (!pAd->fHtTx || pAd->dwTxBaTries == 0 || p[2] != pAd->bTxBaToken ||
        ((dwParam >> WLAN_BA_TID_S) & 0x0F) != 0)
        return;
    if (wStatus == 0)
    {
        // Half the window at most; the field counts pairs of frames
        dwWin = (dwWin == 0 || dwWin > 64) ? 31 : dwWin / 2;
        pAd->bTxAggMax = (UCHAR)((dwWin == 0) ? 1 : (dwWin > 31) ? 31 : dwWin);
        pAd->fTxAgg = TRUE;
    }
    RTWNINIT((TEXT("RTWLANU: our block ack request: status %u, window %u\r\n"),
              wStatus, dwParam >> WLAN_BA_BUFSIZE_S));
}

// Scan thread, every RTWN_DIG_PERIOD_MS while connected: ask for the block
// ack session, once the keys are there.
void RtwnHtTxPoll(PRTWN_ADAPTER pAd)
{
    UCHAR ab[WLAN_HDR_LEN + 9];
    WORD wSeq;

    if (!pAd->fHtTx || pAd->fTxAgg || pAd->dwTxBaTries >= RTWN_TXBA_TRIES ||
        (pAd->dwUcastCipher != 0 && !RtwnKeyHavePair(pAd)))     // 0: DOT11_CIPHER_ALGO_NONE
        return;

    pAd->dwTxBaTries++;
    pAd->bTxBaToken++;
    EnterCriticalSection(&pAd->csTxData);
    wSeq = pAd->wTxSeq;
    LeaveCriticalSection(&pAd->csTxData);

    memset(ab, 0, sizeof(ab));
    ab[0] = 0xD0;                           // management, action
    memcpy(ab + 4, pAd->abBssid, 6);
    memcpy(ab + 10, pAd->abMac, 6);
    memcpy(ab + 16, pAd->abBssid, 6);
    ab[WLAN_HDR_LEN + 0] = WLAN_CAT_BLOCK_ACK;
    ab[WLAN_HDR_LEN + 1] = WLAN_BA_ADDBA_REQ;
    ab[WLAN_HDR_LEN + 2] = pAd->bTxBaToken;
    RtwnPutLe16(ab + WLAN_HDR_LEN + 3, WLAN_BA_IMMEDIATE | (64 << WLAN_BA_BUFSIZE_S));  // TID 0
    RtwnPutLe16(ab + WLAN_HDR_LEN + 5, 0);  // no timeout
    RtwnPutLe16(ab + WLAN_HDR_LEN + 7, (DWORD)wSeq << 4);
    RtwnTxMgmt(pAd, ab, sizeof(ab));
}

void RtwnHtRxAction(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb)
{
    const UCHAR *p = pFrame + WLAN_HDR_LEN;
    UCHAR ab[WLAN_HDR_LEN + 9];
    RTWN_RX_BA *pBa;
    DWORD dwTid, dwWin, dwParam;
    WORD wStatus = 0;
    BOOL fSent;

    if (!pAd->fHt || cb < WLAN_HDR_LEN + 2 || p[0] != WLAN_CAT_BLOCK_ACK)
        return;

    if (p[1] == WLAN_BA_DELBA && cb >= WLAN_HDR_LEN + 6)
    {
        dwParam = RtwnLe16(p + 2);
        dwTid = dwParam >> WLAN_DELBA_TID_S;
        if ((dwParam & WLAN_DELBA_INITIATOR) && dwTid < RTWN_BA_TIDS)
        {
            EnterCriticalSection(&pAd->csBa);
            RtwnBaStop(pAd, &pAd->aBa[dwTid]);
            LeaveCriticalSection(&pAd->csBa);
            RTWNINIT((TEXT("RTWLANU: block ack session of TID %u ended by the AP, reason %u\r\n"),
                      dwTid, RtwnLe16(p + 4)));
        }
        else if (!(dwParam & WLAN_DELBA_INITIATOR) && dwTid == 0 && pAd->fTxAgg)
        {
            pAd->fTxAgg = FALSE;            // RtwnHtTxPoll asks again
            RTWNINIT((TEXT("RTWLANU: our block ack session ended by the AP, reason %u\r\n"),
                      RtwnLe16(p + 4)));
        }
        return;
    }
    if (p[1] == WLAN_BA_ADDBA_RESP && cb >= WLAN_HDR_LEN + 9)
    {
        RtwnHtTxBaResp(pAd, p);
        return;
    }
    if (p[1] != WLAN_BA_ADDBA_REQ || cb < WLAN_HDR_LEN + 9)
        return;

    dwParam = RtwnLe16(p + 3);
    dwTid = (dwParam >> WLAN_BA_TID_S) & 0x0F;
    dwWin = dwParam >> WLAN_BA_BUFSIZE_S;
    if (dwWin == 0 || dwWin > RTWN_BA_WINDOW)
        dwWin = RTWN_BA_WINDOW;

    if (dwTid >= RTWN_BA_TIDS || (dwParam & WLAN_BA_IMMEDIATE) == 0)
    {
        wStatus = WLAN_STATUS_DECLINED;
    }
    else
    {
        // The session must stand before the AP gets the answer
        EnterCriticalSection(&pAd->csBa);
        pBa = &pAd->aBa[dwTid];
        RtwnBaStop(pAd, pBa);
        pBa->pData = (UCHAR *)LocalAlloc(LMEM_FIXED, RTWN_BA_WINDOW * RTWN_BA_FRAME_MAX);
        if (pBa->pData != NULL)
        {
            pBa->wStart = (WORD)(RtwnLe16(p + 7) >> 4);
            pBa->wWindow = (WORD)dwWin;
            pBa->dwGapTick = GetTickCount();
            pBa->fActive = TRUE;
        }
        else
        {
            wStatus = WLAN_STATUS_DECLINED;
        }
        LeaveCriticalSection(&pAd->csBa);
    }

    memset(ab, 0, sizeof(ab));
    ab[0] = 0xD0;                           // management, action
    memcpy(ab + 4, pAd->abBssid, 6);
    memcpy(ab + 10, pAd->abMac, 6);
    memcpy(ab + 16, pAd->abBssid, 6);
    ab[WLAN_HDR_LEN + 0] = WLAN_CAT_BLOCK_ACK;
    ab[WLAN_HDR_LEN + 1] = WLAN_BA_ADDBA_RESP;
    ab[WLAN_HDR_LEN + 2] = p[2];            // dialog token
    RtwnPutLe16(ab + WLAN_HDR_LEN + 3, wStatus);
    // Immediate, no A-MSDU inside A-MPDUs, no inactivity timeout
    RtwnPutLe16(ab + WLAN_HDR_LEN + 5, WLAN_BA_IMMEDIATE | (dwTid << WLAN_BA_TID_S) |
                                       (dwWin << WLAN_BA_BUFSIZE_S));
    RtwnPutLe16(ab + WLAN_HDR_LEN + 7, 0);
    fSent = RtwnTxMgmt(pAd, ab, sizeof(ab));
    RTWNINIT((TEXT("RTWLANU: block ack request for TID %u (window %u, start %u): %s%s\r\n"),
              dwTid, dwParam >> WLAN_BA_BUFSIZE_S, RtwnLe16(p + 7) >> 4,
              wStatus ? TEXT("declined") : TEXT("accepted"),
              fSent ? TEXT("") : TEXT(", answer NOT sent")));
}

// With the data counters (every RTWN_DATA_STATS_MS)
void RtwnHtLogStats(PRTWN_ADAPTER pAd)
{
    const DWORD *p = pAd->adwRxMcs;

    if (!pAd->fHt)
        return;
    RTWNINIT((TEXT("RTWLANU: 802.11n RX: MCS0-7 %u %u %u %u %u %u %u %u; %u out of order, %u given up, %u old, %u BAR, %u A-MSDU\r\n"),
              p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], pAd->dwBaReordered,
              pAd->dwBaGaps, pAd->dwBaOld, pAd->dwBaBars, pAd->dwRxAmsdu));
    if (pAd->fHtTx)
        RTWNINIT((TEXT("RTWLANU: 802.11n TX: aggregation %s, %u frames with it, %u waits for a free slot (%u of the RX thread), %u TCP acknowledgements first\r\n"),
                  pAd->fTxAgg ? TEXT("on") : TEXT("off"), pAd->dwTxAgg, pAd->dwTxFull,
                  pAd->dwTxRxFull, pAd->dwTxAcks));
}
