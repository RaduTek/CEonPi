//
// rtwlanuconn.c
//
// Connecting to an access point (Native 802.11 ExtSTA infrastructure mode),
// for the Realtek RTL8188EU / RTL8188FTV USB Wi-Fi driver.
//
// The miniport (rtwlanundis.c) turns OID_DOT11_CONNECT_REQUEST,
// OID_DOT11_DISCONNECT_REQUEST and OID_DOT11_RESET_REQUEST into requests
// for the scan thread (RtwnConnRequest), which owns the radio channel and
// runs them in RtwnConnRun:
// - connect: pick the strongest network heard with the desired SSID (one
//   passive sweep first if none), tune its channel, open system
//   authentication, association, then program the MAC for the link
//   (BSSID, MSR infrastructure, data frames from our BSSID only). The OS
//   sees NDIS_STATUS_DOT11_CONNECTION_START (indicated by the miniport),
//   ASSOCIATION_START, ASSOCIATION_COMPLETION and CONNECTION_COMPLETION,
//   then a link state "connected";
// - disconnect / reset: deauthenticate, indicate the disassociation.
// While connected, the AP's deauthentication or disassociation, or no
// beacon for RTWN_BEACON_LOSS_MS, ends the link (disassociation indicated).
//
// Open networks and WPA2-PSK with CCMP: for WPA2 the association request
// carries our RSN element (the AP's group cipher, pairwise CCMP, PSK) and
// the OS runs the 4-way handshake over the data path once associated, then
// sets the keys (rtwlanukey.c, cleared again whenever the link goes down).
// The RX thread passes the management frames addressed to us by the AP
// through a small queue (RtwnConnRxMgmt).
//
// Our own code, after IEEE 802.11-2007 clause 7 (frame formats) and the
// documented Native 802.11 indications (windot11.h).
//
#include <windows.h>
#include <string.h>
#include <ndis.h>
#include "rtwlanu.h"

// 802.11 management frames
#define WLAN_HDR_LEN            24
#define WLAN_SUB_ASSOC_REQ      0
#define WLAN_SUB_ASSOC_RESP     1
#define WLAN_SUB_REASSOC_RESP   3
#define WLAN_SUB_DISASSOC       10
#define WLAN_SUB_AUTH           11
#define WLAN_SUB_DEAUTH         12
#define WLAN_SUB_ACTION         13
#define WLAN_CAP_ESS            0x0001
#define WLAN_CAP_PRIVACY        0x0010
#define WLAN_CAP_SHORT_PREAMBLE 0x0020
#define WLAN_CAP_SHORT_SLOT     0x0400
#define WLAN_IE_SSID            0
#define WLAN_IE_RATES           1
#define WLAN_IE_RSN             48
#define WLAN_IE_XRATES          50

// RSN element suites (OUI 00-0F-AC + type)
#define WLAN_RSN_CIPHER_TKIP    2
#define WLAN_RSN_CIPHER_CCMP    4
#define WLAN_RSN_AKM_PSK        2
#define WLAN_RSN_CAP_MFPR       0x0040  // management frame protection required
static const UCHAR s_abRsnOui[3] = { 0x00, 0x0F, 0xAC };
#define WLAN_AUTH_OPEN          0
#define WLAN_REASON_LEAVING     3       // deauthenticated: station is leaving

// Rates offered in the association request (500 kbit/s units): CCK 1, 2,
// 5.5, 11 and OFDM 6, 9, 12, 18, then OFDM 24, 36, 48, 54.
static const UCHAR s_abRates[] = { 0x02, 0x04, 0x0B, 0x16, 0x0C, 0x12, 0x18, 0x24 };
static const UCHAR s_abXRates[] = { 0x30, 0x48, 0x60, 0x6C };

// Frame results of RtwnMgmtWait
#define RTWN_WAIT_TIMEOUT       0
#define RTWN_WAIT_FRAME         1
#define RTWN_WAIT_DEAUTH        2       // the AP deauthenticated / disassociated us
#define RTWN_WAIT_CANCEL        3       // new request or stopping

// Scan-thread-only buffers: the beacon body, the association request and
// response, and the association completion indication built from them.
static UCHAR s_abBeacon[12 + RTWN_BSS_IE_MAX];
static DWORD s_cbBeacon;
static UCHAR s_abAssocReq[RTWN_MGMT_MAX];
static DWORD s_cbAssocReq;
static UCHAR s_abFrame[RTWN_MGMT_MAX];
static UCHAR s_abInd[sizeof(DOT11_ASSOCIATION_COMPLETION_PARAMETERS) + sizeof(ULONG) +
                     sizeof(s_abBeacon) + 2 * RTWN_MGMT_MAX];
static UCHAR s_bGroupSuite;     // AP's group cipher (RSN suite type), WPA2 joins

// What the AP's RSN element offers (RtwnParseRsn)
typedef struct
{
    UCHAR   bGroup;             // group cipher suite type (00-0F-AC-n), 0 = other OUI
    BOOL    fCcmp;              // CCMP among the pairwise ciphers
    BOOL    fPsk;               // PSK among the key management suites
    WORD    wCaps;              // RSN capabilities
} RTWN_RSN_INFO;

static WORD RtwnGet16(const UCHAR *p)
{
    return (WORD)(p[0] | (p[1] << 8));
}

static void RtwnPut16(UCHAR *p, WORD w)
{
    p[0] = (UCHAR)w;
    p[1] = (UCHAR)(w >> 8);
}

static void RtwnSsidToText(const UCHAR *pb, DWORD cb, WCHAR *psz)
{
    DWORD i;

    for (i = 0; i < cb && i < 32; i++)
        psz[i] = (pb[i] >= 0x20 && pb[i] < 0x7F) ? (WCHAR)pb[i] : L'?';
    psz[i] = 0;
}

//------------------------------------------------------------------------------
// Indications to the OS
//------------------------------------------------------------------------------
static void RtwnIndConnComplete(PRTWN_ADAPTER pAd, ULONG ulStatus)
{
    DOT11_CONNECTION_COMPLETION_PARAMETERS p;

    memset(&p, 0, sizeof(p));
    p.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p.Header.Revision = DOT11_CONNECTION_COMPLETION_PARAMETERS_REVISION_1;
    p.Header.Size = sizeof(p);
    p.uStatus = ulStatus;
    pAd->fConnStarted = FALSE;
    RtwnNdisIndicate(pAd, NDIS_STATUS_DOT11_CONNECTION_COMPLETION, NULL, &p, sizeof(p));
    RTWNINIT((TEXT("RTWLANU: connection completion 0x%08x\r\n"), ulStatus));
}

static void RtwnIndAssocStart(PRTWN_ADAPTER pAd)
{
    DOT11_ASSOCIATION_START_PARAMETERS p;

    memset(&p, 0, sizeof(p));
    p.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p.Header.Revision = DOT11_ASSOCIATION_START_PARAMETERS_REVISION_1;
    p.Header.Size = sizeof(p);
    memcpy(p.MacAddr, pAd->abBssid, 6);
    p.SSID.uSSIDLength = pAd->cbDesiredSsid;
    memcpy(p.SSID.ucSSID, pAd->abDesiredSsid, pAd->cbDesiredSsid);
    RtwnNdisIndicate(pAd, NDIS_STATUS_DOT11_ASSOCIATION_START, NULL, &p, sizeof(p));
}

// On success the indication carries the active PHY ID, then the beacon,
// association request and response bodies (no MAC headers).
static void RtwnIndAssocComplete(PRTWN_ADAPTER pAd, ULONG ulStatus, const UCHAR *pResp,
                                 DWORD cbResp)
{
    PDOT11_ASSOCIATION_COMPLETION_PARAMETERS p = (PDOT11_ASSOCIATION_COMPLETION_PARAMETERS)s_abInd;
    ULONG off = sizeof(*p), ulPhy = 0;

    memset(p, 0, sizeof(*p));
    p->Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p->Header.Revision = DOT11_ASSOCIATION_COMPLETION_PARAMETERS_REVISION_1;
    p->Header.Size = sizeof(*p);
    memcpy(p->MacAddr, pAd->abBssid, 6);
    p->uStatus = ulStatus;
    if (ulStatus == DOT11_ASSOC_STATUS_SUCCESS)
    {
        p->AuthAlgo = (DOT11_AUTH_ALGORITHM)pAd->dwAuthAlgo;
        p->UnicastCipher = (DOT11_CIPHER_ALGORITHM)pAd->dwUcastCipher;
        p->MulticastCipher = (DOT11_CIPHER_ALGORITHM)pAd->dwMcastCipher;
        p->bFourAddressSupported = FALSE;
        p->bPortAuthorized = FALSE;
        p->ucActiveQoSProtocol = 0;
        p->DSInfo = DOT11_DS_UNKNOWN;

        p->uActivePhyListOffset = off;
        p->uActivePhyListSize = sizeof(ULONG);
        memcpy(s_abInd + off, &ulPhy, sizeof(ULONG));
        off += sizeof(ULONG);

        p->uBeaconOffset = off;
        p->uBeaconSize = s_cbBeacon;
        memcpy(s_abInd + off, s_abBeacon, s_cbBeacon);
        off += s_cbBeacon;

        p->uAssocReqOffset = off;
        p->uAssocReqSize = s_cbAssocReq - WLAN_HDR_LEN;
        memcpy(s_abInd + off, s_abAssocReq + WLAN_HDR_LEN, p->uAssocReqSize);
        off += p->uAssocReqSize;

        p->uAssocRespOffset = off;
        p->uAssocRespSize = cbResp - WLAN_HDR_LEN;
        memcpy(s_abInd + off, pResp + WLAN_HDR_LEN, p->uAssocRespSize);
        off += p->uAssocRespSize;
    }
    RtwnNdisIndicate(pAd, NDIS_STATUS_DOT11_ASSOCIATION_COMPLETION, NULL, s_abInd, off);
    RTWNINIT((TEXT("RTWLANU: association completion 0x%08x (%u bytes)\r\n"), ulStatus, off));
}

static void RtwnIndDisassoc(PRTWN_ADAPTER pAd, ULONG ulReason)
{
    DOT11_DISASSOCIATION_PARAMETERS p;

    memset(&p, 0, sizeof(p));
    p.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p.Header.Revision = DOT11_DISASSOCIATION_PARAMETERS_REVISION_1;
    p.Header.Size = sizeof(p);
    memcpy(p.MacAddr, pAd->abBssid, 6);
    p.uReason = ulReason;
    RtwnNdisIndicate(pAd, NDIS_STATUS_DOT11_DISASSOCIATION, NULL, &p, sizeof(p));
}

static void RtwnIndLinkState(PRTWN_ADAPTER pAd, BOOL fUp)
{
    NDIS_LINK_STATE ls;

    memset(&ls, 0, sizeof(ls));
    ls.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    ls.Header.Revision = NDIS_LINK_STATE_REVISION_1;
    ls.Header.Size = sizeof(ls);
    ls.MediaConnectState = fUp ? MediaConnectStateConnected : MediaConnectStateDisconnected;
    ls.MediaDuplexState = fUp ? MediaDuplexStateFull : MediaDuplexStateUnknown;
    ls.XmitLinkSpeed = !fUp ? NDIS_LINK_SPEED_UNKNOWN :
                       !pAd->fHtTx ? 54000000 : pAd->fHtSgi ? 72200000 : 65000000;
    // CE's TCP sizes its receive window by this: 16 KB below 100 Mbit/s, 64 KB
    // from there (TcpAdjustDefaultTcbRcvWnd in tcpip.dll). With 16 KB we receive
    // at 8 Mbit/s once sending has raised the round trip time to 17 ms.
    ls.RcvLinkSpeed = fUp ? 100000000 : NDIS_LINK_SPEED_UNKNOWN;
    RtwnNdisIndicate(pAd, NDIS_STATUS_LINK_STATE, NULL, &ls, sizeof(ls));
}

//------------------------------------------------------------------------------
// Management frames from the AP (RX thread -> scan thread)
//------------------------------------------------------------------------------

// RX thread: a management frame with our address in addr1. Queued only
// while joining or connected, and only from the AP in question.
void RtwnConnRxMgmt(PRTWN_ADAPTER pAd, const UCHAR *pWh, DWORD cb)
{
    UCHAR bSub = (UCHAR)(pWh[0] >> 4);
    DWORD i;
    BOOL fQueued = FALSE;

    pAd->dwRxToUs++;
    if (cb < WLAN_HDR_LEN + 2 || pAd->dwConnState == RTWN_CONN_IDLE)
        return;
    if (bSub != WLAN_SUB_AUTH && bSub != WLAN_SUB_ASSOC_RESP && bSub != WLAN_SUB_REASSOC_RESP &&
        bSub != WLAN_SUB_DEAUTH && bSub != WLAN_SUB_DISASSOC && bSub != WLAN_SUB_ACTION)
        return;
    if (memcmp(pWh + 10, pAd->abBssid, 6) != 0)
        return;
    if (cb > RTWN_MGMT_MAX)
        cb = RTWN_MGMT_MAX;

    EnterCriticalSection(&pAd->csConn);
    if (pAd->nMgmtRx < RTWN_MGMT_SLOTS)
    {
        i = (pAd->iMgmtRx + pAd->nMgmtRx) % RTWN_MGMT_SLOTS;
        memcpy(pAd->aabMgmtRx[i], pWh, cb);
        pAd->acbMgmtRx[i] = cb;
        pAd->nMgmtRx++;
        fQueued = TRUE;
    }
    LeaveCriticalSection(&pAd->csConn);
    if (fQueued)
        SetEvent(pAd->hConnEvent);
}

// Scan thread: take the oldest queued frame into s_abFrame (0 = none).
static DWORD RtwnMgmtPop(PRTWN_ADAPTER pAd)
{
    DWORD cb = 0;

    EnterCriticalSection(&pAd->csConn);
    if (pAd->nMgmtRx > 0)
    {
        cb = pAd->acbMgmtRx[pAd->iMgmtRx];
        memcpy(s_abFrame, pAd->aabMgmtRx[pAd->iMgmtRx], cb);
        pAd->iMgmtRx = (pAd->iMgmtRx + 1) % RTWN_MGMT_SLOTS;
        pAd->nMgmtRx--;
    }
    LeaveCriticalSection(&pAd->csConn);
    return cb;
}

static void RtwnMgmtFlush(PRTWN_ADAPTER pAd)
{
    EnterCriticalSection(&pAd->csConn);
    pAd->nMgmtRx = 0;
    LeaveCriticalSection(&pAd->csConn);
}

// Wait up to dwMs for a frame of subtype bSub (left in s_abFrame, length in
// *pcb). Deauthentication / disassociation ends the wait (reason code in
// *pcb); other frames are dropped. A new request from the miniport cancels.
static DWORD RtwnMgmtWait(PRTWN_ADAPTER pAd, UCHAR bSub, DWORD dwMs, DWORD *pcb)
{
    HANDLE ah[2];
    DWORD dwStart = GetTickCount(), dwNow, cb;
    UCHAR bGot;

    ah[0] = pAd->hStopEvent;
    ah[1] = pAd->hConnEvent;
    for (;;)
    {
        while ((cb = RtwnMgmtPop(pAd)) != 0)
        {
            bGot = (UCHAR)(s_abFrame[0] >> 4);
            if (bGot == bSub)
            {
                *pcb = cb;
                return RTWN_WAIT_FRAME;
            }
            if (bGot == WLAN_SUB_DEAUTH || bGot == WLAN_SUB_DISASSOC)
            {
                *pcb = RtwnGet16(s_abFrame + WLAN_HDR_LEN);
                RTWNWARN((TEXT("RTWLANU: %s by the AP while joining, reason %u\r\n"),
                          (bGot == WLAN_SUB_DEAUTH) ? TEXT("deauthenticated") :
                          TEXT("disassociated"), *pcb));
                return RTWN_WAIT_DEAUTH;
            }
        }
        if (pAd->lConnReq != RTWN_REQ_NONE || pAd->fClosing)
            return RTWN_WAIT_CANCEL;
        dwNow = GetTickCount();
        if (dwNow - dwStart >= dwMs)
            return RTWN_WAIT_TIMEOUT;
        if (WaitForMultipleObjects(2, ah, FALSE, dwMs - (dwNow - dwStart)) == WAIT_OBJECT_0)
            return RTWN_WAIT_CANCEL;
    }
}

//------------------------------------------------------------------------------
// Frames we send
//------------------------------------------------------------------------------
static DWORD RtwnMgmtHeader(PRTWN_ADAPTER pAd, UCHAR *p, UCHAR bSub)
{
    memset(p, 0, WLAN_HDR_LEN);
    p[0] = (UCHAR)(bSub << 4);              // type management, no flags
    memcpy(p + 4, pAd->abBssid, 6);         // addr1: receiver (AP)
    memcpy(p + 10, pAd->abMac, 6);          // addr2: transmitter (us)
    memcpy(p + 16, pAd->abBssid, 6);        // addr3: BSSID
    return WLAN_HDR_LEN;                    // duration 0, hardware sequence
}

static BOOL RtwnSendAuth(PRTWN_ADAPTER pAd)
{
    UCHAR ab[WLAN_HDR_LEN + 6];
    DWORD off = RtwnMgmtHeader(pAd, ab, WLAN_SUB_AUTH);

    RtwnPut16(ab + off, WLAN_AUTH_OPEN);
    RtwnPut16(ab + off + 2, 1);             // transaction sequence 1
    RtwnPut16(ab + off + 4, 0);             // status
    return RtwnTxMgmt(pAd, ab, off + 6);
}

static BOOL RtwnSendDeauth(PRTWN_ADAPTER pAd, WORD wReason)
{
    UCHAR ab[WLAN_HDR_LEN + 2];
    DWORD off = RtwnMgmtHeader(pAd, ab, WLAN_SUB_DEAUTH);

    RtwnPut16(ab + off, wReason);
    return RtwnTxMgmt(pAd, ab, off + 2);
}

// The AP's RSN element (IEEE 802.11-2007 7.3.2.25) from its beacon IEs.
// Absent trailing fields take the standard defaults (CCMP group and
// pairwise, 802.1X key management). FALSE if there is no RSN element or
// it is malformed.
static BOOL RtwnParseRsn(const UCHAR *pIes, DWORD cbIes, RTWN_RSN_INFO *pInfo)
{
    const UCHAR *p = NULL;
    DWORD off = 0, cb = 0, n, i;

    while (off + 2 <= cbIes && off + 2 + pIes[off + 1] <= cbIes)
    {
        if (pIes[off] == WLAN_IE_RSN)
        {
            p = pIes + off + 2;
            cb = pIes[off + 1];
            break;
        }
        off += 2 + pIes[off + 1];
    }
    if (p == NULL || cb < 2 || RtwnGet16(p) != 1)
        return FALSE;

    pInfo->bGroup = WLAN_RSN_CIPHER_CCMP;
    pInfo->fCcmp = TRUE;
    pInfo->fPsk = FALSE;
    pInfo->wCaps = 0;
    off = 2;
    if (off + 4 > cb)
        return TRUE;
    pInfo->bGroup = (memcmp(p + off, s_abRsnOui, 3) == 0) ? p[off + 3] : 0;
    off += 4;
    if (off + 2 > cb)
        return TRUE;
    n = RtwnGet16(p + off);
    off += 2;
    if (off + 4 * n > cb)
        return FALSE;
    pInfo->fCcmp = FALSE;
    for (i = 0; i < n; i++)
        if (memcmp(p + off + 4 * i, s_abRsnOui, 3) == 0 && p[off + 4 * i + 3] == WLAN_RSN_CIPHER_CCMP)
            pInfo->fCcmp = TRUE;
    off += 4 * n;
    if (off + 2 > cb)
        return TRUE;
    n = RtwnGet16(p + off);
    off += 2;
    if (off + 4 * n > cb)
        return FALSE;
    for (i = 0; i < n; i++)
        if (memcmp(p + off + 4 * i, s_abRsnOui, 3) == 0 && p[off + 4 * i + 3] == WLAN_RSN_AKM_PSK)
            pInfo->fPsk = TRUE;
    off += 4 * n;
    if (off + 2 <= cb)
        pInfo->wCaps = RtwnGet16(p + off);
    return TRUE;
}

// Built once per join into s_abAssocReq (kept for the completion indication).
static void RtwnBuildAssocReq(PRTWN_ADAPTER pAd)
{
    UCHAR *p = s_abAssocReq;
    DWORD off = RtwnMgmtHeader(pAd, p, WLAN_SUB_ASSOC_REQ);
    WORD wCap = WLAN_CAP_ESS | (pAd->wBssCapInfo & (WLAN_CAP_SHORT_PREAMBLE | WLAN_CAP_SHORT_SLOT));

    RtwnPut16(p + off, wCap);
    RtwnPut16(p + off + 2, RTWN_LISTEN_INTERVAL);
    off += 4;
    p[off++] = WLAN_IE_SSID;
    p[off++] = (UCHAR)pAd->cbDesiredSsid;
    memcpy(p + off, pAd->abDesiredSsid, pAd->cbDesiredSsid);
    off += pAd->cbDesiredSsid;
    p[off++] = WLAN_IE_RATES;
    p[off++] = sizeof(s_abRates);
    memcpy(p + off, s_abRates, sizeof(s_abRates));
    off += sizeof(s_abRates);
    if (pAd->dwAuthAlgo == DOT11_AUTH_ALGO_RSNA_PSK)
    {
        // RSN: version 1, the AP's group cipher, pairwise CCMP, PSK, no
        // capabilities, no PMKID (the OS reads it back from the association
        // completion for its handshake message 2).
        p[off++] = WLAN_IE_RSN;
        p[off++] = 20;
        RtwnPut16(p + off, 1);
        off += 2;
        memcpy(p + off, s_abRsnOui, 3);
        p[off + 3] = s_bGroupSuite;
        off += 4;
        RtwnPut16(p + off, 1);
        memcpy(p + off + 2, s_abRsnOui, 3);
        p[off + 5] = WLAN_RSN_CIPHER_CCMP;
        off += 6;
        RtwnPut16(p + off, 1);
        memcpy(p + off + 2, s_abRsnOui, 3);
        p[off + 5] = WLAN_RSN_AKM_PSK;
        off += 6;
        RtwnPut16(p + off, 0);
        off += 2;
    }
    p[off++] = WLAN_IE_XRATES;
    p[off++] = sizeof(s_abXRates);
    memcpy(p + off, s_abXRates, sizeof(s_abXRates));
    off += sizeof(s_abXRates);
    off += RtwnHtAssocIes(pAd, p + off);
    s_cbAssocReq = off;
}

//------------------------------------------------------------------------------
// MAC state for the link
//------------------------------------------------------------------------------
static BOOL RtwnHwLinkUp(PRTWN_ADAPTER pAd, WORD wBcnInt)
{
    return RtwnWriteRegion(pAd, R92C_BSSID, pAd->abBssid, 6) &&
           RtwnWrite2(pAd, R92C_BCN_INTERVAL, wBcnInt ? wBcnInt : 100) &&
           RtwnWrite1(pAd, R92C_SLOT, (pAd->wBssCapInfo & WLAN_CAP_SHORT_SLOT) ? 9 : 20) &&
           RtwnSetBits1(pAd, R92C_MSR, R92C_MSR_NETTYPE_MASK, R92C_MSR_NETTYPE_INFRA) &&
           RtwnWrite2(pAd, R92C_RXFLTMAP1, pAd->fHt ? R92C_RXFLTMAP1_BAR : 0) &&
           RtwnSetBits4(pAd, R92C_RCR, 0, R92C_RCR_CBSSID_DATA);
}

static void RtwnHwLinkDown(PRTWN_ADAPTER pAd)
{
    RtwnSetBits1(pAd, R92C_MSR, R92C_MSR_NETTYPE_MASK, R92C_MSR_NETTYPE_NOLINK);
    RtwnSetBits4(pAd, R92C_RCR, R92C_RCR_CBSSID_DATA, 0);
    RtwnWrite2(pAd, R92C_RXFLTMAP1, 0);
    RtwnBaStopAll(pAd);
    RtwnTxFlush(pAd);
    RtwnKeyClearAll(pAd);
}

//------------------------------------------------------------------------------
// Join
//------------------------------------------------------------------------------

// The strongest network heard recently with the desired SSID, privacy as
// required. Copies what the join needs. FALSE if none.
static BOOL RtwnPickBss(PRTWN_ADAPTER pAd, BOOL fPrivacy, RTWN_BSS *pOut)
{
    RTWN_BSS *pBss, *pBest = NULL;
    DWORD i, dwNow = GetTickCount();

    EnterCriticalSection(&pAd->csBss);
    for (i = 0; i < pAd->nBss; i++)
    {
        pBss = &pAd->aBss[i];
        if (dwNow - pBss->dwLastSeen > RTWN_BSS_EXPIRE_MS ||
            pBss->cbSsid != pAd->cbDesiredSsid ||
            memcmp(pBss->szSsid, pAd->abDesiredSsid, pAd->cbDesiredSsid) != 0 ||
            (pBss->wCapInfo & WLAN_CAP_ESS) == 0 ||
            ((pBss->wCapInfo & WLAN_CAP_PRIVACY) != 0) != fPrivacy)
            continue;
        if (pBest == NULL || pBss->iRssiLast > pBest->iRssiLast)
            pBest = pBss;
    }
    if (pBest != NULL)
        *pOut = *pBest;
    LeaveCriticalSection(&pAd->csBss);
    return pBest != NULL;
}

// Failure after the association start: completion indications, idle.
static void RtwnJoinFailed(PRTWN_ADAPTER pAd, ULONG ulAssocStatus)
{
    pAd->dwConnState = RTWN_CONN_IDLE;
    RtwnIndAssocComplete(pAd, ulAssocStatus, NULL, 0);
    RtwnIndConnComplete(pAd, (ulAssocStatus == DOT11_ASSOC_STATUS_CANCELLED) ?
                             DOT11_CONNECTION_STATUS_CANCELLED : DOT11_CONNECTION_STATUS_FAILURE);
    RtwnMgmtFlush(pAd);
}

static void RtwnConnect(PRTWN_ADAPTER pAd)
{
    static RTWN_BSS bss;        // scan thread only (large)
    TCHAR szMac[20];
    WCHAR szSsid[33];
    DWORD dwTry, dwRes, cb = 0, dwStart = GetTickCount();
    WORD wStatus;
    BOOL fRsn;
    RTWN_RSN_INFO rsn;

    RtwnSsidToText(pAd->abDesiredSsid, pAd->cbDesiredSsid, szSsid);
    fRsn = (pAd->dwAuthAlgo == DOT11_AUTH_ALGO_RSNA_PSK &&
            pAd->dwUcastCipher == DOT11_CIPHER_ALGO_CCMP);
    if (!fRsn && (pAd->dwAuthAlgo != DOT11_AUTH_ALGO_80211_OPEN ||
                  pAd->dwUcastCipher != DOT11_CIPHER_ALGO_NONE))
    {
        RTWNWARN((TEXT("RTWLANU: connect to \"%s\": authentication %u / cipher 0x%x not supported (open or WPA2-PSK with CCMP only)\r\n"),
                  szSsid, pAd->dwAuthAlgo, pAd->dwUcastCipher));
        RtwnIndConnComplete(pAd, DOT11_CONNECTION_STATUS_CANDIDATE_LIST_EXHAUSTED);
        return;
    }

    if (pAd->cbDesiredSsid == 0 || !RtwnPickBss(pAd, fRsn, &bss))
    {
        RTWNINIT((TEXT("RTWLANU: connect to \"%s\": not in the list, scanning\r\n"), szSsid));
        if (pAd->cbDesiredSsid == 0 || !RtwnSweep(pAd) || !RtwnPickBss(pAd, fRsn, &bss))
        {
            RTWNWARN((TEXT("RTWLANU: connect to \"%s\": no %s network with this SSID heard\r\n"),
                      szSsid, fRsn ? TEXT("protected") : TEXT("open")));
            RtwnIndConnComplete(pAd, DOT11_CONNECTION_STATUS_CANDIDATE_LIST_EXHAUSTED);
            return;
        }
    }

    // WPA2: the AP must offer CCMP and PSK, with a CCMP group cipher (TKIP
    // group keys would need software Michael MIC) and without requiring
    // management frame protection.
    if (fRsn)
    {
        memset(&rsn, 0, sizeof(rsn));
        if (!RtwnParseRsn(bss.abIes, bss.cbIes, &rsn) || !rsn.fCcmp || !rsn.fPsk ||
            rsn.bGroup != WLAN_RSN_CIPHER_CCMP || (rsn.wCaps & WLAN_RSN_CAP_MFPR))
        {
            RTWNWARN((TEXT("RTWLANU: connect to \"%s\": the AP's RSN element does not fit (CCMP %u, PSK %u, group cipher %u, capabilities 0x%04x); only WPA2-PSK with CCMP\r\n"),
                      szSsid, rsn.fCcmp, rsn.fPsk, rsn.bGroup, rsn.wCaps));
            RtwnIndConnComplete(pAd, DOT11_CONNECTION_STATUS_CANDIDATE_LIST_EXHAUSTED);
            return;
        }
        s_bGroupSuite = rsn.bGroup;
        pAd->dwMcastCipher = DOT11_CIPHER_ALGO_CCMP;
    }
    RtwnKeyClearAll(pAd);

    // Beacon body for the completion: timestamp, interval, capability, IEs.
    memcpy(s_abBeacon, &bss.ullTimestamp, 8);
    RtwnPut16(s_abBeacon + 8, bss.wBcnInt);
    RtwnPut16(s_abBeacon + 10, bss.wCapInfo);
    memcpy(s_abBeacon + 12, bss.abIes, bss.cbIes);
    s_cbBeacon = 12 + bss.cbIes;

    RtwnMgmtFlush(pAd);
    memcpy(pAd->abBssid, bss.abBssid, 6);
    pAd->bBssChan = bss.bChan ? bss.bChan : bss.bTunedChan;
    pAd->wBssCapInfo = bss.wCapInfo;
    pAd->wAid = 0;
    pAd->dwConnState = RTWN_CONN_JOINING;
    RtwnFormatMac(pAd->abBssid, szMac);
    RTWNINIT((TEXT("RTWLANU: connect to \"%s\": %s ch %u %d dBm, capability 0x%04x\r\n"),
              szSsid, szMac, pAd->bBssChan, bss.iRssiLast, bss.wCapInfo));

    RtwnIndAssocStart(pAd);
    if (!RtwnSetChannel(pAd, pAd->bBssChan) || !RtwnWrite1(pAd, R92C_TXPAUSE, 0))
    {
        RtwnJoinFailed(pAd, DOT11_ASSOC_STATUS_SYSTEM_ERROR);
        return;
    }

    // Open system authentication
    dwRes = RTWN_WAIT_TIMEOUT;
    for (dwTry = 1; dwTry <= RTWN_AUTH_TRIES; dwTry++)
    {
        if (!RtwnSendAuth(pAd))
            continue;
        do
        {
            dwRes = RtwnMgmtWait(pAd, WLAN_SUB_AUTH, RTWN_AUTH_WAIT_MS, &cb);
        } while (dwRes == RTWN_WAIT_FRAME &&
                 (cb < WLAN_HDR_LEN + 6 || RtwnGet16(s_abFrame + WLAN_HDR_LEN + 2) != 2));
        if (dwRes != RTWN_WAIT_TIMEOUT)
            break;
        RTWNWARN((TEXT("RTWLANU: authentication try %u: no answer (TX %u ok %u failed, %u frames to us)\r\n"),
                  dwTry, pAd->dwTxMgmt, pAd->dwTxErrors, pAd->dwRxToUs));
    }
    if (dwRes != RTWN_WAIT_FRAME)
    {
        RtwnJoinFailed(pAd, (dwRes == RTWN_WAIT_CANCEL) ? DOT11_ASSOC_STATUS_CANCELLED :
                            (dwRes == RTWN_WAIT_DEAUTH) ? (DOT11_ASSOC_STATUS_PEER_DEAUTHENTICATED | cb) :
                            DOT11_ASSOC_STATUS_UNREACHABLE);
        return;
    }
    wStatus = RtwnGet16(s_abFrame + WLAN_HDR_LEN + 4);
    if (wStatus != 0)
    {
        RTWNWARN((TEXT("RTWLANU: authentication refused, status %u\r\n"), wStatus));
        RtwnJoinFailed(pAd, DOT11_ASSOC_STATUS_FAILURE);
        return;
    }
    RTWNINIT((TEXT("RTWLANU: authenticated (try %u, %u ms)\r\n"), dwTry, GetTickCount() - dwStart));

    // Association
    RtwnBaStopAll(pAd);
    RtwnHtJoin(pAd, bss.abIes, bss.cbIes);
    RtwnBuildAssocReq(pAd);
    dwRes = RTWN_WAIT_TIMEOUT;
    for (dwTry = 1; dwTry <= RTWN_ASSOC_TRIES; dwTry++)
    {
        if (!RtwnTxMgmt(pAd, s_abAssocReq, s_cbAssocReq))
            continue;
        dwRes = RtwnMgmtWait(pAd, WLAN_SUB_ASSOC_RESP, RTWN_ASSOC_WAIT_MS, &cb);
        if (dwRes != RTWN_WAIT_TIMEOUT)
            break;
        RTWNWARN((TEXT("RTWLANU: association try %u: no answer\r\n"), dwTry));
    }
    if (dwRes != RTWN_WAIT_FRAME || cb < WLAN_HDR_LEN + 6)
    {
        RtwnSendDeauth(pAd, WLAN_REASON_LEAVING);
        RtwnJoinFailed(pAd, (dwRes == RTWN_WAIT_CANCEL) ? DOT11_ASSOC_STATUS_CANCELLED :
                            (dwRes == RTWN_WAIT_DEAUTH) ? (DOT11_ASSOC_STATUS_PEER_DEAUTHENTICATED | cb) :
                            DOT11_ASSOC_STATUS_UNREACHABLE);
        return;
    }
    wStatus = RtwnGet16(s_abFrame + WLAN_HDR_LEN + 2);
    if (wStatus != 0)
    {
        RTWNWARN((TEXT("RTWLANU: association refused, status %u\r\n"), wStatus));
        RtwnJoinFailed(pAd, DOT11_ASSOC_STATUS_ASSOCIATION_RESPONSE | wStatus);
        return;
    }
    pAd->wAid = (WORD)(RtwnGet16(s_abFrame + WLAN_HDR_LEN + 4) & 0x3FFF);
    RtwnHtAssocDone(pAd, s_abFrame + WLAN_HDR_LEN + 6, cb - (WLAN_HDR_LEN + 6));
    RtwnRateInit(pAd, s_abFrame + WLAN_HDR_LEN + 6, cb - (WLAN_HDR_LEN + 6),
                 bss.abIes, bss.cbIes);

    if (!RtwnHwLinkUp(pAd, bss.wBcnInt))
    {
        RtwnSendDeauth(pAd, WLAN_REASON_LEAVING);
        RtwnHwLinkDown(pAd);
        RtwnJoinFailed(pAd, DOT11_ASSOC_STATUS_SYSTEM_ERROR);
        return;
    }
    pAd->dwLastBeacon = GetTickCount();
    pAd->dwAssocTick = pAd->dwLastBeacon;
    pAd->dwConnState = RTWN_CONN_RUN;
    RTWNINIT((TEXT("RTWLANU: associated with %s, AID %u (%u ms, TX %u frames)\r\n"),
              szMac, pAd->wAid, GetTickCount() - dwStart, pAd->dwTxMgmt));

    RtwnIndAssocComplete(pAd, DOT11_ASSOC_STATUS_SUCCESS, s_abFrame, cb);
    RtwnIndConnComplete(pAd, DOT11_CONNECTION_STATUS_SUCCESS);
    RtwnIndLinkState(pAd, TRUE);
}

// End a link: tell the AP (fDeauth) and the OS.
static void RtwnDisconnect(PRTWN_ADAPTER pAd, ULONG ulReason, BOOL fDeauth)
{
    TCHAR szMac[20];

    if (pAd->dwConnState != RTWN_CONN_RUN)
        return;
    if (fDeauth)
        RtwnSendDeauth(pAd, WLAN_REASON_LEAVING);
    pAd->dwConnState = RTWN_CONN_IDLE;
    RtwnHwLinkDown(pAd);
    RtwnMgmtFlush(pAd);
    RtwnFormatMac(pAd->abBssid, szMac);
    RTWNINIT((TEXT("RTWLANU: disconnected from %s after %u s, reason 0x%08x (data TX %u, RX %u)\r\n"),
              szMac, (GetTickCount() - pAd->dwAssocTick) / 1000, ulReason, pAd->dwTxData,
              pAd->dwRxDataInd));
    RtwnIndDisassoc(pAd, ulReason);
    RtwnIndLinkState(pAd, FALSE);
}

//------------------------------------------------------------------------------
// Scan thread: requests, frames from the AP and beacon loss
//------------------------------------------------------------------------------
void RtwnConnRun(PRTWN_ADAPTER pAd)
{
    LONG lReq;
    DWORD cb;
    UCHAR bSub;
    WORD wReason;

    while (!pAd->fClosing)
    {
        lReq = InterlockedExchange((LONG volatile *)&pAd->lConnReq, RTWN_REQ_NONE);
        if (lReq == RTWN_REQ_NONE)
            break;
        if (lReq == RTWN_REQ_CONNECT)
        {
            RtwnDisconnect(pAd, DOT11_DISASSOC_REASON_OS, TRUE);
            RtwnConnect(pAd);
            continue;
        }
        // Disconnect or reset. A connect that was overtaken before it ran
        // still owes the OS its completion.
        if (pAd->fConnStarted && pAd->dwConnState == RTWN_CONN_IDLE)
            RtwnIndConnComplete(pAd, DOT11_CONNECTION_STATUS_CANCELLED);
        RtwnDisconnect(pAd, (lReq == RTWN_REQ_RESET) ? DOT11_ASSOC_STATUS_DISASSOCIATED_BY_RESET :
                            DOT11_DISASSOC_REASON_OS, TRUE);
        SetEvent(pAd->hConnDoneEvent);
    }

    if (pAd->dwConnState != RTWN_CONN_RUN)
    {
        RtwnMgmtFlush(pAd);
        return;
    }

    while ((cb = RtwnMgmtPop(pAd)) != 0)
    {
        bSub = (UCHAR)(s_abFrame[0] >> 4);
        if (bSub == WLAN_SUB_ACTION)
            RtwnHtRxAction(pAd, s_abFrame, cb);
        if (bSub != WLAN_SUB_DEAUTH && bSub != WLAN_SUB_DISASSOC)
            continue;
        wReason = RtwnGet16(s_abFrame + WLAN_HDR_LEN);
        RTWNWARN((TEXT("RTWLANU: %s by the AP, reason %u\r\n"),
                  (bSub == WLAN_SUB_DEAUTH) ? TEXT("deauthenticated") : TEXT("disassociated"),
                  wReason));
        RtwnDisconnect(pAd, ((bSub == WLAN_SUB_DEAUTH) ? DOT11_ASSOC_STATUS_PEER_DEAUTHENTICATED :
                             DOT11_ASSOC_STATUS_PEER_DISASSOCIATED) | wReason, FALSE);
        return;
    }

    if (GetTickCount() - pAd->dwLastBeacon > RTWN_BEACON_LOSS_MS)
    {
        RTWNWARN((TEXT("RTWLANU: no beacon from the AP for %u ms\r\n"), RTWN_BEACON_LOSS_MS));
        RtwnDisconnect(pAd, DOT11_ASSOC_STATUS_UNREACHABLE, FALSE);
    }
}

//------------------------------------------------------------------------------
// Miniport side (OID handler): hand a request to the scan thread. A
// disconnect or reset waits until it is done (needed only while a link or
// a join exists).
//------------------------------------------------------------------------------
BOOL RtwnConnRequest(PRTWN_ADAPTER pAd, LONG lReq)
{
    if (pAd->hConnEvent == NULL || pAd->hScanThread == NULL || pAd->fClosing)
        return FALSE;

    if (lReq == RTWN_REQ_CONNECT)
    {
        InterlockedExchange((LONG volatile *)&pAd->lConnReq, lReq);
        SetEvent(pAd->hConnEvent);
        return TRUE;
    }

    if (pAd->dwConnState == RTWN_CONN_IDLE && !pAd->fConnStarted &&
        pAd->lConnReq == RTWN_REQ_NONE)
        return TRUE;

    ResetEvent(pAd->hConnDoneEvent);
    InterlockedExchange((LONG volatile *)&pAd->lConnReq, lReq);
    SetEvent(pAd->hConnEvent);
    if (WaitForSingleObject(pAd->hConnDoneEvent, RTWN_REQ_WAIT_MS) != WAIT_OBJECT_0)
    {
        RTWNWARN((TEXT("RTWLANU: %s request not done after %u ms\r\n"),
                  (lReq == RTWN_REQ_RESET) ? TEXT("reset") : TEXT("disconnect"), RTWN_REQ_WAIT_MS));
        return FALSE;
    }
    return TRUE;
}
