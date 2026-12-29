//
// conn.c - scans and connections as Native Wi-Fi sees them, CEonPi
//
// The miniport turns the OS's scan, connect, disconnect and reset requests
// into requests for one thread (ConnThread). It tells the firmware what to do,
// follows its events, and makes the indications the OS expects: association
// start, association completion (with the beacon and the association request
// and response), connection completion, link state, disassociation.
//
// Open networks and WPA2-PSK with CCMP. For WPA2 the OS runs the 4-way
// handshake over the data path once associated and then sets the keys. The
// access point's first handshake message can arrive before the OS knows of the
// association; it is held back until then (csEapol).
//
#include "bcmwlan.h"
#include <ndis.h>

#define IE_SSID                 0
#define IE_RATES                1
#define IE_RSN                  48
#define IE_XRATES               50
#define CAP_ESS                 0x0001
#define CAP_PRIVACY             0x0010
#define CAP_SHORT_PREAMBLE      0x0020
#define CAP_SHORT_SLOT          0x0400
#define RSN_CCMP                4
#define RSN_PSK                 2
#define RSN_CAP_MFP_REQUIRED    0x0040

#define JOIN_MS                 6000
#define SCAN_MS                 8000
#define SCAN_HOLD_MS            5000    // no scan right after an association
#define RSSI_MS                 3000
#define REQUEST_MS              10000

static const UCHAR s_abOui[3] = { 0x00, 0x0F, 0xAC };
static const UCHAR s_abRates[] = { 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24 };
static const UCHAR s_abXRates[] = { 0x30, 0x48, 0x60, 0x6C };

// Connection thread only
static BW_BSS s_Bss;
static UCHAR s_abRequest[256], s_abResponse[600];
static DWORD s_cbRequest, s_cbResponse;
static UCHAR s_abInd[sizeof(DOT11_ASSOCIATION_COMPLETION_PARAMETERS) + sizeof(ULONG) + 12 +
                     BW_BSS_IE_MAX + sizeof(s_abRequest) + sizeof(s_abResponse)];

static WORD
Get16(const UCHAR *pb)
{
    return (WORD)(pb[0] | (pb[1] << 8));
}

static void
Put16(UCHAR *pb, WORD w)
{
    pb[0] = (UCHAR)w;
    pb[1] = (UCHAR)(w >> 8);
}

//------------------------------------------------------------------------------
// Indications
//
static void
InitHeader(NDIS_OBJECT_HEADER *pHeader, UCHAR bRevision, USHORT cb)
{
    pHeader->Type = NDIS_OBJECT_TYPE_DEFAULT;
    pHeader->Revision = bRevision;
    pHeader->Size = cb;
}

static void
IndicateConnection(PBW_ADAPTER pAd, ULONG ulStatus)
{
    DOT11_CONNECTION_COMPLETION_PARAMETERS p;

    memset(&p, 0, sizeof(p));
    InitHeader(&p.Header, DOT11_CONNECTION_COMPLETION_PARAMETERS_REVISION_1, sizeof(p));
    p.uStatus = ulStatus;
    pAd->fConnStarted = FALSE;
    BwNdisIndicate(pAd, NDIS_STATUS_DOT11_CONNECTION_COMPLETION, NULL, &p, sizeof(p));
    BWLOG((L"BCMWLAN: connection completion 0x%08x\r\n", ulStatus));
}

static void
IndicateAssocStart(PBW_ADAPTER pAd)
{
    DOT11_ASSOCIATION_START_PARAMETERS p;

    memset(&p, 0, sizeof(p));
    InitHeader(&p.Header, DOT11_ASSOCIATION_START_PARAMETERS_REVISION_1, sizeof(p));
    memcpy(p.MacAddr, pAd->abBssid, 6);
    p.SSID.uSSIDLength = pAd->cbDesiredSsid;
    memcpy(p.SSID.ucSSID, pAd->abDesiredSsid, pAd->cbDesiredSsid);
    BwNdisIndicate(pAd, NDIS_STATUS_DOT11_ASSOCIATION_START, NULL, &p, sizeof(p));
}

static ULONG
Append(ULONG *pulOffset, ULONG *pulSize, ULONG off, const void *pv, ULONG cb)
{
    *pulOffset = off;
    *pulSize = cb;
    memcpy(s_abInd + off, pv, cb);
    return off + cb;
}

static void
IndicateAssocDone(PBW_ADAPTER pAd, ULONG ulStatus)
{
    PDOT11_ASSOCIATION_COMPLETION_PARAMETERS p = (PDOT11_ASSOCIATION_COMPLETION_PARAMETERS)s_abInd;
    ULONG off = sizeof(*p), ulPhy = 0;

    memset(p, 0, sizeof(*p));
    InitHeader(&p->Header, DOT11_ASSOCIATION_COMPLETION_PARAMETERS_REVISION_1, sizeof(*p));
    memcpy(p->MacAddr, pAd->abBssid, 6);
    p->uStatus = ulStatus;
    if (ulStatus == DOT11_ASSOC_STATUS_SUCCESS) {
        p->AuthAlgo = (DOT11_AUTH_ALGORITHM)pAd->dwAuthAlgo;
        p->UnicastCipher = (DOT11_CIPHER_ALGORITHM)pAd->dwUcastCipher;
        p->MulticastCipher = (DOT11_CIPHER_ALGORITHM)pAd->dwMcastCipher;
        p->DSInfo = DOT11_DS_UNKNOWN;
        off = Append(&p->uActivePhyListOffset, &p->uActivePhyListSize, off, &ulPhy, sizeof(ulPhy));
        // Beacon body: timestamp (unknown), interval, capability, elements
        p->uBeaconOffset = off;
        p->uBeaconSize = 12 + s_Bss.cbIes;
        memset(s_abInd + off, 0, 8);
        Put16(s_abInd + off + 8, s_Bss.wBcnInt);
        Put16(s_abInd + off + 10, s_Bss.wCapInfo);
        memcpy(s_abInd + off + 12, s_Bss.abIes, s_Bss.cbIes);
        off += p->uBeaconSize;
        off = Append(&p->uAssocReqOffset, &p->uAssocReqSize, off, s_abRequest, s_cbRequest);
        off = Append(&p->uAssocRespOffset, &p->uAssocRespSize, off, s_abResponse, s_cbResponse);
    }
    BwNdisIndicate(pAd, NDIS_STATUS_DOT11_ASSOCIATION_COMPLETION, NULL, s_abInd, off);
    BWLOG((L"BCMWLAN: association completion 0x%08x\r\n", ulStatus));
}

static void
IndicateDisassoc(PBW_ADAPTER pAd, ULONG ulReason)
{
    DOT11_DISASSOCIATION_PARAMETERS p;

    memset(&p, 0, sizeof(p));
    InitHeader(&p.Header, DOT11_DISASSOCIATION_PARAMETERS_REVISION_1, sizeof(p));
    memcpy(p.MacAddr, pAd->abBssid, 6);
    p.uReason = ulReason;
    BwNdisIndicate(pAd, NDIS_STATUS_DOT11_DISASSOCIATION, NULL, &p, sizeof(p));
}

static void
IndicateLink(PBW_ADAPTER pAd, BOOL fUp)
{
    NDIS_LINK_STATE ls;

    memset(&ls, 0, sizeof(ls));
    InitHeader(&ls.Header, NDIS_LINK_STATE_REVISION_1, sizeof(ls));
    ls.MediaConnectState = fUp ? MediaConnectStateConnected : MediaConnectStateDisconnected;
    ls.MediaDuplexState = fUp ? MediaDuplexStateFull : MediaDuplexStateUnknown;
    ls.XmitLinkSpeed = fUp ? 54000000 : NDIS_LINK_SPEED_UNKNOWN;
    // CE's TCP sizes its receive window by this: 16 KB below 100 Mbit/s, 64 KB
    // from there (see "802.11n" in docs/rtwlanu.md)
    ls.RcvLinkSpeed = fUp ? 100000000 : NDIS_LINK_SPEED_UNKNOWN;
    BwNdisIndicate(pAd, NDIS_STATUS_LINK_STATE, NULL, &ls, sizeof(ls));
}

//------------------------------------------------------------------------------
// Received Ethernet frames (bus thread)
//
void
BwConnRxFrame(PBW_ADAPTER pAd, const UCHAR *pb, DWORD cb)
{
    BOOL fEapol = (pb[12] == 0x88 && pb[13] == 0x8E);

    if (!pAd->fRxOpen) {
        EnterCriticalSection(&pAd->csEapol);
        if (!pAd->fRxOpen) {
            if (fEapol && pAd->dwConnState != BW_CONN_IDLE && pAd->nEapol < BW_EAPOL_SLOTS &&
                cb <= sizeof(pAd->aabEapol[0])) {
                memcpy(pAd->aabEapol[pAd->nEapol], pb, cb);
                pAd->acbEapol[pAd->nEapol++] = cb;
            } else {
                pAd->dwRxDataDrop++;
            }
            LeaveCriticalSection(&pAd->csEapol);
            return;
        }
        LeaveCriticalSection(&pAd->csEapol);
    }
    // A protected link without its key carries only the handshake
    if (!fEapol && pAd->dwUcastCipher != DOT11_CIPHER_ALGO_NONE && !pAd->fPairKey) {
        pAd->dwRxDataDrop++;
        return;
    }
    BwNdisRxFrame(pAd, pb, cb);
}

static void
CloseReceive(PBW_ADAPTER pAd)
{
    EnterCriticalSection(&pAd->csEapol);
    pAd->fRxOpen = FALSE;
    pAd->nEapol = 0;
    LeaveCriticalSection(&pAd->csEapol);
}

static void
OpenReceive(PBW_ADAPTER pAd)
{
    DWORD i;

    EnterCriticalSection(&pAd->csEapol);
    for (i = 0; i < pAd->nEapol; i++) BwNdisRxFrame(pAd, pAd->aabEapol[i], pAd->acbEapol[i]);
    pAd->nEapol = 0;
    pAd->fRxOpen = TRUE;
    LeaveCriticalSection(&pAd->csEapol);
}

//------------------------------------------------------------------------------
// Scan
//
static void
ScanEnded(PBW_ADAPTER pAd, BOOL fOk)
{
    PVOID pvId = pAd->pvScanId;

    pAd->fScanning = FALSE;
    BWLOG((L"BCMWLAN: scan %s after %u ms, %u networks known\r\n", fOk ? L"done" : L"failed",
        GetTickCount() - pAd->dwScanStart, pAd->nBss));
    if (InterlockedExchange((LONG *)&pAd->lScanReq, 0) != 0) BwNdisScanDone(pAd, pvId, fOk);
}

static BOOL
ScanStart(PBW_ADAPTER pAd)
{
    pAd->dwScanStart = GetTickCount();
    pAd->fScanning = BwWlScan(pAd);
    return pAd->fScanning;
}

// Handles an event outside a join; FALSE if it is not about the scan.
static BOOL
ScanEvent(PBW_ADAPTER pAd, const BW_EVENT *pEvent)
{
    if (pEvent->dwType != BW_E_ESCAN_RESULT) return FALSE;
    if (pAd->fScanning) ScanEnded(pAd, pEvent->dwStatus == 0);
    return TRUE;
}

static void
ScanWait(PBW_ADAPTER pAd)
{
    BW_EVENT ev;

    while (pAd->fScanning && !pAd->fClosing) {
        if (GetTickCount() - pAd->dwScanStart > SCAN_MS) {
            ScanEnded(pAd, FALSE);
            break;
        }
        if (BwWlPopEvent(pAd, &ev)) {
            ScanEvent(pAd, &ev);
        } else {
            WaitForSingleObject(pAd->hConnEvent, 100);
        }
    }
}

//------------------------------------------------------------------------------
// Join
//

// What the access point's RSN element offers; FALSE if it does not fit.
static BOOL
CheckRsn(const UCHAR *pbIes, DWORD cbIes)
{
    const UCHAR *p = NULL;
    DWORD off = 0, cb = 0, n, i;
    BOOL fCcmp = FALSE, fPsk = FALSE;
    WORD wCaps = 0;

    while (off + 2 <= cbIes && off + 2 + pbIes[off + 1] <= cbIes) {
        if (pbIes[off] == IE_RSN) {
            p = pbIes + off + 2;
            cb = pbIes[off + 1];
            break;
        }
        off += 2 + pbIes[off + 1];
    }
    if (p == NULL || cb < 8 || Get16(p) != 1) return FALSE;
    if (memcmp(p + 2, s_abOui, 3) != 0 || p[5] != RSN_CCMP) return FALSE;       // group cipher
    n = Get16(p + 6);
    off = 8;
    if (off + 4 * n + 2 > cb) return FALSE;
    for (i = 0; i < n; i++, off += 4) {
        if (memcmp(p + off, s_abOui, 3) == 0 && p[off + 3] == RSN_CCMP) fCcmp = TRUE;
    }
    n = Get16(p + off);
    off += 2;
    if (off + 4 * n > cb) return FALSE;
    for (i = 0; i < n; i++, off += 4) {
        if (memcmp(p + off, s_abOui, 3) == 0 && p[off + 3] == RSN_PSK) fPsk = TRUE;
    }
    if (off + 2 <= cb) wCaps = Get16(p + off);
    return fCcmp && fPsk && !(wCaps & RSN_CAP_MFP_REQUIRED);
}

static BOOL
PickBss(PBW_ADAPTER pAd, BOOL fRsn)
{
    BW_BSS *pBss, *pBest = NULL;
    DWORD i, dwNow = GetTickCount();

    EnterCriticalSection(&pAd->csBss);
    for (i = 0; i < pAd->nBss; i++) {
        pBss = &pAd->pBss[i];
        if (dwNow - pBss->dwLastSeen > BW_BSS_EXPIRE_MS || pBss->cbSsid != pAd->cbDesiredSsid ||
            memcmp(pBss->abSsid, pAd->abDesiredSsid, pAd->cbDesiredSsid) != 0 ||
            !(pBss->wCapInfo & CAP_ESS) || ((pBss->wCapInfo & CAP_PRIVACY) != 0) != fRsn ||
            (fRsn && !CheckRsn(pBss->abIes, pBss->cbIes))) {
            continue;
        }
        if (pBest == NULL || pBss->iRssi > pBest->iRssi) pBest = pBss;
    }
    if (pBest != NULL) s_Bss = *pBest;
    LeaveCriticalSection(&pAd->csBss);
    return pBest != NULL;
}

// The body of the association request, as the OS reads it (the handshake
// repeats its RSN element, which must be the one the firmware sends).
// Returns the RSN element's place, or NULL.
static const UCHAR *
BuildRequest(PBW_ADAPTER pAd, BOOL fRsn)
{
    static const UCHAR abRsn[22] = {
        IE_RSN, 20, 1, 0, 0x00, 0x0F, 0xAC, RSN_CCMP, 1, 0, 0x00, 0x0F, 0xAC, RSN_CCMP,
        1, 0, 0x00, 0x0F, 0xAC, RSN_PSK, 0, 0
    };
    UCHAR *p = s_abRequest;
    const UCHAR *pbRsn = NULL;
    DWORD off = 4;

    Put16(p, (WORD)(CAP_ESS | (s_Bss.wCapInfo & (CAP_PRIVACY | CAP_SHORT_PREAMBLE | CAP_SHORT_SLOT))));
    Put16(p + 2, 10);
    p[off++] = IE_SSID;
    p[off++] = (UCHAR)pAd->cbDesiredSsid;
    memcpy(p + off, pAd->abDesiredSsid, pAd->cbDesiredSsid);
    off += pAd->cbDesiredSsid;
    p[off++] = IE_RATES;
    p[off++] = sizeof(s_abRates);
    memcpy(p + off, s_abRates, sizeof(s_abRates));
    off += sizeof(s_abRates);
    if (fRsn) {
        pbRsn = p + off;
        memcpy(p + off, abRsn, sizeof(abRsn));
        off += sizeof(abRsn);
    }
    p[off++] = IE_XRATES;
    p[off++] = sizeof(s_abXRates);
    memcpy(p + off, s_abXRates, sizeof(s_abXRates));
    s_cbRequest = off + sizeof(s_abXRates);
    return pbRsn;
}

// The body of the association response: capability, status, AID, elements
static void
BuildResponse(PBW_ADAPTER pAd)
{
    UCHAR abInfo[32], *p = s_abResponse;
    DWORD cbResp = 0;

    // lengths (request, response), flags, request (4), address (6), response (6)
    memset(abInfo, 0, sizeof(abInfo));
    if (BwVarGet(pAd, "assoc_info", abInfo, sizeof(abInfo)) == 0) {
        cbResp = *(DWORD *)&abInfo[4];
        pAd->wAid = (WORD)(Get16(abInfo + 26) & 0x3FFF);
    }
    if (pAd->wAid == 0) pAd->wAid = 1;
    Put16(p, s_Bss.wCapInfo);
    Put16(p + 2, 0);
    Put16(p + 4, (WORD)(pAd->wAid | 0xC000));
    s_cbResponse = 6;
    if (cbResp > 6 && cbResp - 6 <= sizeof(s_abResponse) - 6 &&
        BwVarGet(pAd, "assoc_resp_ies", p + 6, cbResp - 6) == 0) {
        s_cbResponse = cbResp;
    } else {
        p[6] = IE_RATES;
        p[7] = sizeof(s_abRates);
        memcpy(p + 8, s_abRates, sizeof(s_abRates));
        s_cbResponse = 8 + sizeof(s_abRates);
    }
}

static void
JoinFailed(PBW_ADAPTER pAd, ULONG ulStatus)
{
    BwWlLeave(pAd);
    pAd->dwConnState = BW_CONN_IDLE;
    CloseReceive(pAd);
    IndicateAssocDone(pAd, ulStatus);
    IndicateConnection(pAd, (ulStatus == DOT11_ASSOC_STATUS_CANCELLED) ?
        DOT11_CONNECTION_STATUS_CANCELLED : DOT11_CONNECTION_STATUS_FAILURE);
}

static void
Connect(PBW_ADAPTER pAd)
{
    TCHAR szMac[20];
    WCHAR szSsid[33];
    BW_EVENT ev;
    DWORD dwStart, i;
    const UCHAR *pbRsn;
    BOOL fRsn;
    ULONG ulFailed = 0;

    for (i = 0; i < pAd->cbDesiredSsid; i++) {
        UCHAR c = pAd->abDesiredSsid[i];
        szSsid[i] = (c >= 0x20 && c < 0x7F) ? c : L'?';
    }
    szSsid[i] = 0;
    fRsn = pAd->dwAuthAlgo == DOT11_AUTH_ALGO_RSNA_PSK && pAd->dwUcastCipher == DOT11_CIPHER_ALGO_CCMP;
    if (!fRsn && (pAd->dwAuthAlgo != DOT11_AUTH_ALGO_80211_OPEN ||
                  pAd->dwUcastCipher != DOT11_CIPHER_ALGO_NONE)) {
        BWERR((L"BCMWLAN: \"%s\": only open networks and WPA2-PSK with CCMP\r\n", szSsid));
        IndicateConnection(pAd, DOT11_CONNECTION_STATUS_CANDIDATE_LIST_EXHAUSTED);
        return;
    }
    ScanWait(pAd);
    if (pAd->cbDesiredSsid == 0 || !PickBss(pAd, fRsn)) {
        if (ScanStart(pAd)) ScanWait(pAd);
        if (pAd->cbDesiredSsid == 0 || !PickBss(pAd, fRsn)) {
            BWERR((L"BCMWLAN: no %s network \"%s\" in range\r\n", fRsn ? L"WPA2-PSK" : L"open", szSsid));
            IndicateConnection(pAd, DOT11_CONNECTION_STATUS_CANDIDATE_LIST_EXHAUSTED);
            return;
        }
    }
    if (fRsn) pAd->dwMcastCipher = DOT11_CIPHER_ALGO_CCMP;
    pAd->fPairKey = FALSE;
    pAd->fEapolSent = FALSE;
    memcpy(pAd->abBssid, s_Bss.abBssid, 6);
    pAd->bBssChan = s_Bss.bChan;
    pAd->wBssCapInfo = s_Bss.wCapInfo;
    pAd->iRssi = s_Bss.iRssi;
    pAd->wAid = 0;
    CloseReceive(pAd);
    while (BwWlPopEvent(pAd, &ev)) {}
    pAd->dwConnState = BW_CONN_JOINING;
    BwFormatMac(pAd->abBssid, szMac);
    BWLOG((L"BCMWLAN: joining \"%s\", %s, channel %u, %d dBm\r\n", szSsid, szMac, pAd->bBssChan, pAd->iRssi));

    IndicateAssocStart(pAd);
    pbRsn = BuildRequest(pAd, fRsn);
    dwStart = GetTickCount();
    if (BwWlJoin(pAd, &s_Bss, pbRsn, fRsn ? 22 : 0) != 0) {
        JoinFailed(pAd, DOT11_ASSOC_STATUS_SYSTEM_ERROR);
        return;
    }
    for (;;) {
        if (pAd->fClosing || pAd->lConnReq != BW_REQ_NONE) {
            JoinFailed(pAd, DOT11_ASSOC_STATUS_CANCELLED);
            return;
        }
        if (GetTickCount() - dwStart > JOIN_MS) ulFailed = DOT11_ASSOC_STATUS_UNREACHABLE;
        if (ulFailed != 0) {
            BWERR((L"BCMWLAN: joining \"%s\" failed after %u ms\r\n", szSsid, GetTickCount() - dwStart));
            JoinFailed(pAd, ulFailed);
            return;
        }
        if (!BwWlPopEvent(pAd, &ev)) {
            WaitForSingleObject(pAd->hConnEvent, 50);
            continue;
        }
        if (ev.dwType == BW_E_LINK && (ev.dwFlags & BW_EVENT_LINK_UP)) break;
        if ((ev.dwType == BW_E_SET_SSID || ev.dwType == BW_E_ASSOC) && ev.dwStatus != 0) {
            ulFailed = DOT11_ASSOC_STATUS_FAILURE;
        } else if (ev.dwType == BW_E_DEAUTH_IND || ev.dwType == BW_E_DISASSOC_IND) {
            ulFailed = DOT11_ASSOC_STATUS_PEER_DEAUTHENTICATED | (ev.dwReason & 0xFFFF);
        }
    }

    BuildResponse(pAd);
    pAd->dwAssocTick = GetTickCount();
    pAd->dwConnState = BW_CONN_RUN;
    BWLOG((L"BCMWLAN: associated with %s, AID %u, %u ms\r\n", szMac, pAd->wAid, GetTickCount() - dwStart));
    IndicateAssocDone(pAd, DOT11_ASSOC_STATUS_SUCCESS);
    IndicateConnection(pAd, DOT11_CONNECTION_STATUS_SUCCESS);
    IndicateLink(pAd, TRUE);
    OpenReceive(pAd);
}

static void
Disconnect(PBW_ADAPTER pAd, ULONG ulReason, BOOL fTell)
{
    if (pAd->dwConnState != BW_CONN_RUN) return;
    CloseReceive(pAd);
    pAd->dwConnState = BW_CONN_IDLE;
    if (fTell) BwWlLeave(pAd);
    pAd->fPairKey = FALSE;
    BWLOG((L"BCMWLAN: disconnected after %u s, reason 0x%08x\r\n",
        (GetTickCount() - pAd->dwAssocTick) / 1000, ulReason));
    IndicateDisassoc(pAd, ulReason);
    IndicateLink(pAd, FALSE);
}

static void
LinkEvent(PBW_ADAPTER pAd, const BW_EVENT *pEvent)
{
    if (pAd->dwConnState != BW_CONN_RUN) return;
    if (pEvent->dwType == BW_E_DEAUTH || pEvent->dwType == BW_E_DEAUTH_IND) {
        Disconnect(pAd, DOT11_ASSOC_STATUS_PEER_DEAUTHENTICATED | (pEvent->dwReason & 0xFFFF), TRUE);
    } else if (pEvent->dwType == BW_E_DISASSOC || pEvent->dwType == BW_E_DISASSOC_IND) {
        Disconnect(pAd, DOT11_ASSOC_STATUS_PEER_DISASSOCIATED | (pEvent->dwReason & 0xFFFF), TRUE);
    } else if (pEvent->dwType == BW_E_LINK && !(pEvent->dwFlags & BW_EVENT_LINK_UP)) {
        Disconnect(pAd, DOT11_ASSOC_STATUS_UNREACHABLE, TRUE);
    }
}

//------------------------------------------------------------------------------
static DWORD WINAPI
ConnThread(LPVOID pv)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)pv;
    HANDLE ah[2];
    BW_EVENT ev;
    LONG lReq;
    DWORD dwRssi = GetTickCount();

    ah[0] = pAd->hStopEvent;
    ah[1] = pAd->hConnEvent;
    while (!pAd->fClosing) {
        WaitForMultipleObjects(2, ah, FALSE, 500);
        if (pAd->fClosing) break;

        while (BwWlPopEvent(pAd, &ev)) {
            if (!ScanEvent(pAd, &ev)) LinkEvent(pAd, &ev);
        }
        lReq = InterlockedExchange((LONG *)&pAd->lConnReq, BW_REQ_NONE);
        if (lReq == BW_REQ_CONNECT) {
            Disconnect(pAd, DOT11_DISASSOC_REASON_OS, TRUE);
            Connect(pAd);
            SetEvent(pAd->hConnEvent);          // look again: more may wait
            continue;
        }
        if (lReq != BW_REQ_NONE) {
            if (pAd->fConnStarted && pAd->dwConnState == BW_CONN_IDLE) {
                IndicateConnection(pAd, DOT11_CONNECTION_STATUS_CANCELLED);
            }
            Disconnect(pAd, (lReq == BW_REQ_RESET) ? DOT11_ASSOC_STATUS_DISASSOCIATED_BY_RESET :
                DOT11_DISASSOC_REASON_OS, TRUE);
            SetEvent(pAd->hConnDoneEvent);
        }

        if (pAd->fScanning) {
            if (GetTickCount() - pAd->dwScanStart > SCAN_MS) ScanEnded(pAd, FALSE);
        } else if (pAd->lScanReq != 0 &&
                   (pAd->dwConnState != BW_CONN_RUN || GetTickCount() - pAd->dwAssocTick > SCAN_HOLD_MS)) {
            if (!ScanStart(pAd)) ScanEnded(pAd, FALSE);
        }
        if (pAd->dwConnState == BW_CONN_RUN && GetTickCount() - dwRssi > RSSI_MS) {
            DWORD adw[3];
            dwRssi = GetTickCount();
            memset(adw, 0, sizeof(adw));
            if (BwIoctl(pAd, FALSE, 127, adw, sizeof(adw)) == 0 && (int)adw[0] < 0) pAd->iRssi = (int)adw[0];
        }
    }
    return 0;
}

BOOL
BwConnStart(PBW_ADAPTER pAd)
{
    pAd->hConnThread = CreateThread(NULL, 0, ConnThread, pAd, 0, NULL);
    return pAd->hConnThread != NULL;
}

void
BwConnStop(PBW_ADAPTER pAd)
{
    if (pAd->hConnThread != NULL) {
        WaitForSingleObject(pAd->hConnThread, 15000);
        CloseHandle(pAd->hConnThread);
        pAd->hConnThread = NULL;
    }
}

// Miniport side: a disconnect or reset waits until it is done.
BOOL
BwConnRequest(PBW_ADAPTER pAd, LONG lReq)
{
    if (pAd->hConnThread == NULL || pAd->fClosing) return FALSE;
    if (lReq != BW_REQ_CONNECT) {
        if (pAd->dwConnState == BW_CONN_IDLE && !pAd->fConnStarted && pAd->lConnReq == BW_REQ_NONE) {
            return TRUE;
        }
        ResetEvent(pAd->hConnDoneEvent);
    }
    InterlockedExchange((LONG *)&pAd->lConnReq, lReq);
    SetEvent(pAd->hConnEvent);
    if (lReq == BW_REQ_CONNECT) return TRUE;
    if (WaitForSingleObject(pAd->hConnDoneEvent, REQUEST_MS) != WAIT_OBJECT_0) {
        BWERR((L"BCMWLAN: disconnect not done after %u ms\r\n", REQUEST_MS));
        return FALSE;
    }
    return TRUE;
}

BOOL
BwConnRequestScan(PBW_ADAPTER pAd, PVOID pvRequestId)
{
    if (pAd->hConnThread == NULL || pAd->fClosing || pAd->lScanReq != 0) return FALSE;
    pAd->pvScanId = pvRequestId;
    InterlockedExchange((LONG *)&pAd->lScanReq, 1);
    SetEvent(pAd->hConnEvent);
    return TRUE;
}
