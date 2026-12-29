//
// wl.c - BCM43430 firmware commands: start-up, scan, join, keys, events
//
// The firmware does the 802.11 work itself (scanning, authentication,
// association, encryption); the driver sets named variables and sends
// numbered commands, and gets events back.
//
// Register sequences and structures after OpenBSD bwfm.c / if_bwfm_sdio.c
// (ISC licence):
//
// Copyright (c) 2010-2016 Broadcom Corporation
// Copyright (c) 2016,2017 Patrick Wildt <patrick@blueri.se>
//
// Permission to use, copy, modify, and/or distribute this software for any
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
#include "bcmwlan.h"

#define FILE_CLM                L"\\Windows\\cyfmac43430-sdio.clm_blob"

// Commands
#define WLC_GET_VERSION         1
#define WLC_UP                  2
#define WLC_SET_INFRA           20
#define WLC_SET_AUTH            22
#define WLC_SET_SSID            26
#define WLC_DISASSOC            52
#define WLC_SET_PM              86
#define WLC_SET_AP              118
#define WLC_GET_BANDLIST        140
#define WLC_SET_SCAN_CHANNEL_TIME 185
#define WLC_SET_SCAN_UNASSOC_TIME 187
#define WLC_SET_SCAN_PASSIVE_TIME 258
#define WLC_GET_VAR             262
#define WLC_SET_VAR             263

#define BAND_5G                 1
#define BAND_2G                 2

#define WSEC_NONE               0
#define WSEC_AES                4
#define WPA_AUTH_DISABLED       0
#define WPA_AUTH_WPA2_PSK       0x80
#define CRYPTO_ALGO_AES_CCM     4
#define KEY_PRIMARY             2

#define CLM_CHUNK               1400

// Events: Ethernet header 14, Broadcom header 10, message 48, then the data.
// The message is big endian.
#define EVENT_MSG               24
#define EVENT_DATA              72
#define ESCAN_PARTIAL           8

// Offsets in the firmware's description of a network (bss_info)
#define BI_LENGTH               4
#define BI_BSSID                8
#define BI_BEACON_PERIOD        14
#define BI_CAPABILITY           16
#define BI_SSID_LEN             18
#define BI_SSID                 19
#define BI_CHANSPEC             72
#define BI_RSSI                 78
#define BI_N_CAP                81
#define BI_CTL_CH               88
#define BI_IE_OFFSET            116
#define BI_IE_LENGTH            120
#define BI_SIZE                 126

static WORD
Get16(const UCHAR *pb)
{
    return (WORD)(pb[0] | (pb[1] << 8));
}

static DWORD
Get32(const UCHAR *pb)
{
    return pb[0] | (pb[1] << 8) | (pb[2] << 16) | ((DWORD)pb[3] << 24);
}

static DWORD
GetBe32(const UCHAR *pb)
{
    return pb[3] | (pb[2] << 8) | (pb[1] << 16) | ((DWORD)pb[0] << 24);
}

void
BwFormatMac(const UCHAR *pb, TCHAR *psz)
{
    wsprintf(psz, L"%02x:%02x:%02x:%02x:%02x:%02x", pb[0], pb[1], pb[2], pb[3], pb[4], pb[5]);
}

//------------------------------------------------------------------------------
// Variables: the name with its zero, then the value
//
int
BwVarGet(PBW_ADAPTER pAd, const char *pszName, void *pv, DWORD cb)
{
    DWORD cbName = strlen(pszName) + 1, cbBuf = max(cbName, cb);
    UCHAR *pb = (UCHAR *)LocalAlloc(LMEM_ZEROINIT, cbBuf);
    int iResult;

    if (pb == NULL) return BW_ERR_PARAM;
    memcpy(pb, pszName, cbName);
    iResult = BwIoctl(pAd, FALSE, WLC_GET_VAR, pb, cbBuf);
    if (iResult == 0) memcpy(pv, pb, cb);
    LocalFree(pb);
    return iResult;
}

int
BwVarSet(PBW_ADAPTER pAd, const char *pszName, const void *pv, DWORD cb)
{
    DWORD cbName = strlen(pszName) + 1;
    UCHAR *pb = (UCHAR *)LocalAlloc(LMEM_FIXED, cbName + cb);
    int iResult;

    if (pb == NULL) return BW_ERR_PARAM;
    memcpy(pb, pszName, cbName);
    if (cb != 0) memcpy(pb + cbName, pv, cb);
    iResult = BwIoctl(pAd, TRUE, WLC_SET_VAR, pb, cbName + cb);
    if (iResult != 0) {
        BWLOG((L"BCMWLAN: set \"%S\" failed (%d)\r\n", pszName, iResult));
    }
    LocalFree(pb);
    return iResult;
}

int
BwVarSetInt(PBW_ADAPTER pAd, const char *pszName, DWORD dw)
{
    return BwVarSet(pAd, pszName, &dw, sizeof(dw));
}

static int
SetInt(PBW_ADAPTER pAd, DWORD dwCmd, DWORD dw)
{
    int iResult = BwIoctl(pAd, TRUE, dwCmd, &dw, sizeof(dw));

    if (iResult != 0) BWLOG((L"BCMWLAN: command %u = %u failed (%d)\r\n", dwCmd, dw, iResult));
    return iResult;
}

//------------------------------------------------------------------------------
// The regulatory table ("CLM"), in pieces. The firmware runs without it, but
// then allows only few channels.
//
static void
LoadClm(PBW_ADAPTER pAd)
{
    DWORD cb = 0, dwOffset = 0, cbPart, dw = 0;
    BYTE *pb = BwLoadFile(FILE_CLM, &cb);
    BYTE *pbReq = (BYTE *)LocalAlloc(LMEM_ZEROINIT, 12 + CLM_CHUNK);
    WORD wFlags = (WORD)((1 << 12) | 2);
    int iResult = 0;

    if (pb == NULL || pbReq == NULL) goto done;
    while (dwOffset < cb && iResult == 0) {
        cbPart = min(cb - dwOffset, CLM_CHUNK);
        if (dwOffset + cbPart == cb) wFlags |= 4;
        ((WORD *)pbReq)[0] = wFlags;
        ((WORD *)pbReq)[1] = 2;
        ((DWORD *)pbReq)[1] = cbPart;
        ((DWORD *)pbReq)[2] = 0;
        memcpy(pbReq + 12, pb + dwOffset, cbPart);
        iResult = BwVarSet(pAd, "clmload", pbReq, 12 + cbPart);
        wFlags &= ~2;
        dwOffset += cbPart;
    }
    BwVarGet(pAd, "clmload_status", &dw, sizeof(dw));
    BWLOG((L"BCMWLAN: channel table loaded, %u bytes, result %d, status %u\r\n", cb, iResult, dw));
done:
    if (pb != NULL) LocalFree(pb);
    if (pbReq != NULL) LocalFree(pbReq);
}

BOOL
BwWlStart(PBW_ADAPTER pAd)
{
    CHAR szVersion[256];
    UCHAR abMask[16];
    DWORD adwBand[3], i;
    TCHAR szMac[20];

    if (BwIoctl(pAd, FALSE, WLC_GET_VERSION, &pAd->dwIoType, sizeof(DWORD)) != 0) {
        BWERR((L"BCMWLAN: the firmware does not answer\r\n"));
        BwChipConsole(pAd);
        return FALSE;
    }
    pAd->fFirmwareUp = TRUE;
    memset(szVersion, 0, sizeof(szVersion));
    if (BwVarGet(pAd, "ver", szVersion, sizeof(szVersion) - 1) == 0) {
        for (i = 0; szVersion[i] != 0; i++) {
            if (szVersion[i] == '\n' || szVersion[i] == '\r') szVersion[i] = 0;
        }
        BWLOG((L"BCMWLAN: %S\r\n", szVersion));
    }
    if (BwVarGet(pAd, "cur_etheraddr", pAd->abMac, 6) != 0) {
        BWERR((L"BCMWLAN: no MAC address\r\n"));
        return FALSE;
    }
    BwFormatMac(pAd->abMac, szMac);
    LoadClm(pAd);

    memset(adwBand, 0, sizeof(adwBand));
    BwIoctl(pAd, FALSE, WLC_GET_BANDLIST, adwBand, sizeof(adwBand));
    for (i = 1; i <= adwBand[0] && i < 3; i++) {
        if (adwBand[i] == BAND_5G) pAd->fBand5 = TRUE;
    }
    BWLOG((L"BCMWLAN: MAC %s, interface version %u, %u band(s): %u %u (1 = 5 GHz, 2 = 2.4 GHz)\r\n",
        szMac, pAd->dwIoType, adwBand[0], adwBand[1], adwBand[2]));

    if (pAd->szCountry[0] != 0) {
        UCHAR ab[12];
        memset(ab, 0, sizeof(ab));
        ab[0] = ab[8] = pAd->szCountry[0];
        ab[1] = ab[9] = pAd->szCountry[1];
        *(DWORD *)&ab[4] = 0xFFFFFFFF;          // any revision
        BwVarSet(pAd, "country", ab, sizeof(ab));
    }

    // One frame per transfer in both directions, no bundles
    BwVarSetInt(pAd, "bus:txglom", 0);
    BwVarSetInt(pAd, "mpc", 1);

    memset(abMask, 0, sizeof(abMask));
#define WANT(e) abMask[(e) / 8] |= 1 << ((e) % 8)
    WANT(BW_E_SET_SSID);
    WANT(BW_E_AUTH);
    WANT(BW_E_DEAUTH);
    WANT(BW_E_DEAUTH_IND);
    WANT(BW_E_ASSOC);
    WANT(BW_E_DISASSOC);
    WANT(BW_E_DISASSOC_IND);
    WANT(BW_E_LINK);
    WANT(BW_E_ESCAN_RESULT);
    if (BwVarSet(pAd, "event_msgs", abMask, sizeof(abMask)) != 0) return FALSE;

    SetInt(pAd, WLC_SET_SCAN_CHANNEL_TIME, 40);
    SetInt(pAd, WLC_SET_SCAN_UNASSOC_TIME, 40);
    SetInt(pAd, WLC_SET_SCAN_PASSIVE_TIME, 120);
    SetInt(pAd, WLC_SET_PM, 0);                 // radio always on
    if (SetInt(pAd, WLC_UP, 0) != 0) return FALSE;
    SetInt(pAd, WLC_SET_INFRA, 1);
    SetInt(pAd, WLC_SET_AP, 0);
    // The OS does ARP and the WPA2 handshake itself
    BwVarSetInt(pAd, "arp_ol", 0);
    BwVarSetInt(pAd, "arpoe", 0);
    BwVarSetInt(pAd, "sup_wpa", 0);
    BwVarSetInt(pAd, "allmulti", 1);
    return TRUE;
}

//------------------------------------------------------------------------------
// Scan: all channels, with probe requests. Results come as events.
//
BOOL
BwWlScan(PBW_ADAPTER pAd)
{
    UCHAR ab[8 + 64];
    UCHAR *pbScan = ab + 8;

    memset(ab, 0, sizeof(ab));
    *(DWORD *)&ab[0] = 1;                       // version
    *(WORD *)&ab[4] = 1;                        // start
    *(WORD *)&ab[6] = 0x1234;
    // ssid (36 bytes, none), bssid, bss type, scan type, then five numbers
    memset(pbScan + 36, 0xFF, 6);
    pbScan[42] = 2;                             // any kind of network
    pbScan[43] = 0;                             // active
    memset(pbScan + 44, 0xFF, 16);              // probes and times: defaults
    *(DWORD *)&pbScan[60] = 0;                  // all channels
    return BwVarSet(pAd, "escan", ab, sizeof(ab)) == 0;
}

void
BwWlFlushBss(PBW_ADAPTER pAd)
{
    EnterCriticalSection(&pAd->csBss);
    pAd->nBss = 0;
    LeaveCriticalSection(&pAd->csBss);
}

static void
AddBss(PBW_ADAPTER pAd, const UCHAR *pb, DWORD cb)
{
    BW_BSS *pBss = NULL;
    DWORD i, dwIes, cbIes, iOldest = 0;
    FILETIME ft;
    SYSTEMTIME st;

    if (cb < BI_SIZE) return;
    dwIes = Get16(pb + BI_IE_OFFSET);
    cbIes = Get32(pb + BI_IE_LENGTH);
    if (dwIes > cb || cbIes > cb - dwIes || pb[BI_SSID_LEN] > 32) return;
    if (cbIes > BW_BSS_IE_MAX) cbIes = BW_BSS_IE_MAX;

    EnterCriticalSection(&pAd->csBss);
    for (i = 0; i < pAd->nBss; i++) {
        if (memcmp(pAd->pBss[i].abBssid, pb + BI_BSSID, 6) == 0) {
            pBss = &pAd->pBss[i];
            break;
        }
        if (pAd->pBss[i].dwLastSeen - pAd->pBss[iOldest].dwLastSeen > 0x80000000) iOldest = i;
    }
    if (pBss == NULL) {
        pBss = (pAd->nBss < BW_BSS_MAX) ? &pAd->pBss[pAd->nBss++] : &pAd->pBss[iOldest];
    }
    memcpy(pBss->abBssid, pb + BI_BSSID, 6);
    pBss->wBcnInt = Get16(pb + BI_BEACON_PERIOD);
    pBss->wCapInfo = Get16(pb + BI_CAPABILITY);
    pBss->wChanspec = Get16(pb + BI_CHANSPEC);
    pBss->bChan = (pb[BI_N_CAP] && pb[BI_CTL_CH]) ? pb[BI_CTL_CH] : (UCHAR)pBss->wChanspec;
    pBss->cbSsid = pb[BI_SSID_LEN];
    memcpy(pBss->abSsid, pb + BI_SSID, 32);
    pBss->iRssi = (short)Get16(pb + BI_RSSI);
    pBss->dwLastSeen = GetTickCount();
    GetSystemTime(&st);
    SystemTimeToFileTime(&st, &ft);
    pBss->ullHostTime = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    pBss->cbIes = cbIes;
    memcpy(pBss->abIes, pb + dwIes, cbIes);
    LeaveCriticalSection(&pAd->csBss);
}

//------------------------------------------------------------------------------
// Events (bus thread)
//
void
BwWlRxEvent(PBW_ADAPTER pAd, const UCHAR *pb, DWORD cb)
{
    BW_EVENT ev;
    const UCHAR *pbMsg = pb + EVENT_MSG;
    DWORD cbData;

    if (cb < EVENT_DATA || pb[12] != 0x88 || pb[13] != 0x6C ||
        pb[19] != 0x00 || pb[20] != 0x10 || pb[21] != 0x18) {
        return;
    }
    ev.dwFlags = (pbMsg[2] << 8) | pbMsg[3];
    ev.dwType = GetBe32(pbMsg + 4);
    ev.dwStatus = GetBe32(pbMsg + 8);
    ev.dwReason = GetBe32(pbMsg + 12);
    cbData = GetBe32(pbMsg + 20);
    memcpy(ev.abAddr, pbMsg + 24, 6);
    if (cbData > cb - EVENT_DATA) cbData = cb - EVENT_DATA;

    if (ev.dwType == BW_E_ESCAN_RESULT && ev.dwStatus == ESCAN_PARTIAL) {
        // buffer length, version, sync id, count, then the network
        if (cbData > 12) AddBss(pAd, pb + EVENT_DATA + 12, cbData - 12);
        return;
    }
    if (pAd->fVerbose || ev.dwType != BW_E_ESCAN_RESULT) {
        BWLOG((L"BCMWLAN: event %u, status %u, reason %u, flags 0x%x\r\n",
            ev.dwType, ev.dwStatus, ev.dwReason, ev.dwFlags));
    }
    EnterCriticalSection(&pAd->csEvent);
    if (pAd->nEvent < BW_EVENT_SLOTS) {
        pAd->aEvent[(pAd->iEvent + pAd->nEvent) % BW_EVENT_SLOTS] = ev;
        pAd->nEvent++;
    }
    LeaveCriticalSection(&pAd->csEvent);
    SetEvent(pAd->hConnEvent);
}

BOOL
BwWlPopEvent(PBW_ADAPTER pAd, BW_EVENT *pEvent)
{
    BOOL fGot = FALSE;

    EnterCriticalSection(&pAd->csEvent);
    if (pAd->nEvent != 0) {
        *pEvent = pAd->aEvent[pAd->iEvent];
        pAd->iEvent = (pAd->iEvent + 1) % BW_EVENT_SLOTS;
        pAd->nEvent--;
        fGot = TRUE;
    }
    LeaveCriticalSection(&pAd->csEvent);
    return fGot;
}

//------------------------------------------------------------------------------
// Join one access point. pbRsn: our RSN element (WPA2-PSK), or NULL (open).
//
int
BwWlJoin(PBW_ADAPTER pAd, const BW_BSS *pBss, const UCHAR *pbRsn, DWORD cbRsn)
{
    UCHAR ab[36 + 20 + 16];
    int iResult;
    WORD wChanspec;

    if (pbRsn != NULL) {
        BwVarSet(pAd, "wpaie", pbRsn, cbRsn);
        BwVarSetInt(pAd, "wpa_auth", WPA_AUTH_WPA2_PSK);
        BwVarSetInt(pAd, "wsec", WSEC_AES);
    } else {
        BwVarSetInt(pAd, "wpa_auth", WPA_AUTH_DISABLED);
        BwVarSetInt(pAd, "wsec", WSEC_NONE);
    }
    BwVarSetInt(pAd, "auth", 0);
    BwVarSetInt(pAd, "mfp", 0);

    // The access point's own channel, 20 MHz wide
    if (pAd->dwIoType == 1) {
        wChanspec = (WORD)(pBss->bChan | 0x0B00 | ((pBss->bChan > 14) ? 0x1000 : 0x2000));
    } else {
        wChanspec = (WORD)(pBss->bChan | 0x1000 | ((pBss->bChan > 14) ? 0xC000 : 0));
    }

    memset(ab, 0, sizeof(ab));
    *(DWORD *)&ab[0] = pBss->cbSsid;
    memcpy(ab + 4, pBss->abSsid, pBss->cbSsid);
    ab[36] = 0xFF;                              // scan type: default
    *(DWORD *)&ab[40] = 16;                     // probes
    *(DWORD *)&ab[44] = 320;                    // active time, ms
    *(DWORD *)&ab[48] = 400;                    // passive time
    *(DWORD *)&ab[52] = 0xFFFFFFFF;             // home time
    memcpy(ab + 56, pBss->abBssid, 6);
    *(DWORD *)&ab[64] = 1;                      // one channel
    *(WORD *)&ab[68] = wChanspec;
    iResult = BwVarSet(pAd, "join", ab, sizeof(ab));
    if (iResult != 0) {
        UCHAR abJoin[36 + 16];
        memcpy(abJoin, ab, 36);
        memcpy(abJoin + 36, ab + 56, 16);
        iResult = BwIoctl(pAd, TRUE, WLC_SET_SSID, abJoin, sizeof(abJoin));
    }
    return iResult;
}

void
BwWlLeave(PBW_ADAPTER pAd)
{
    UCHAR ab[12];                               // reason, address

    memset(ab, 0, sizeof(ab));
    *(DWORD *)&ab[0] = 3;                       // station is leaving
    memcpy(ab + 4, pAd->abBssid, 6);
    BwIoctl(pAd, TRUE, WLC_DISASSOC, ab, sizeof(ab));
}

//------------------------------------------------------------------------------
// WPA2 keys from the OS. pbKey NULL: forget the key (the firmware drops its
// keys with the link, so only the driver's note changes).
//
BOOL
BwWlSetKey(PBW_ADAPTER pAd, DWORD dwSlot, const UCHAR *pbMac, const UCHAR *pbKey)
{
    DWORD adw[41];                              // 164 bytes
    UCHAR *pb = (UCHAR *)adw;
    int iResult;

    if (pbKey == NULL) {
        if (dwSlot == BW_KEY_PAIR_SLOT) pAd->fPairKey = FALSE;
        return TRUE;
    }
    // The last handshake message must leave unencrypted, before the key
    if (pAd->fEapolSent) {
        BwChipWaitTxEmpty(pAd, 100);
        Sleep(20);
        pAd->fEapolSent = FALSE;
    }
    memset(adw, 0, sizeof(adw));
    adw[0] = (dwSlot == BW_KEY_PAIR_SLOT) ? 0 : dwSlot;
    adw[1] = BW_KEY_LEN;
    memcpy(pb + 8, pbKey, BW_KEY_LEN);
    adw[28] = CRYPTO_ALGO_AES_CCM;              // offset 112
    if (dwSlot == BW_KEY_PAIR_SLOT) {
        memcpy(pb + 156, pbMac, 6);
    } else {
        adw[29] = KEY_PRIMARY;
    }
    iResult = BwVarSet(pAd, "wsec_key", adw, sizeof(adw));
    BWLOG((L"BCMWLAN: %s key set, result %d\r\n",
        (dwSlot == BW_KEY_PAIR_SLOT) ? L"pairwise" : L"group", iResult));
    if (iResult == 0 && dwSlot == BW_KEY_PAIR_SLOT) pAd->fPairKey = TRUE;
    return iResult == 0;
}
