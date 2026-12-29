//
// rtwlanukey.c
//
// WPA2 (RSNA-PSK with CCMP) for the Realtek RTL8188EU / RTL8188FTV USB Wi-Fi
// driver.
//
// Native Wi-Fi runs the 4-way handshake itself (EAPOL frames travel through
// the data path) and hands the miniport the keys: the pairwise key with
// OID_DOT11_CIPHER_KEY_MAPPING_KEY, group keys with
// OID_DOT11_CIPHER_DEFAULT_KEY (rtwlanundis.c parses both and calls
// RtwnKeySet). The chip encrypts and decrypts with CCMP itself, using its
// key table (CAM): entries 0-3 hold the group keys by key index, entry 4 the
// pairwise key with the AP's address (OpenBSD rtwn_set_key; SECCFG is set
// once in rtwlanuinit.c).
//
// The driver's part:
// - transmit: the 8-byte CCMP header (packet number, key index 0, ExtIV)
//   goes between the 802.11 header and the body and the descriptor asks for
//   AES (RtwnKeyTxHeader, rtwlanutx.c); the chip appends the MIC;
// - receive: a decrypted frame still carries the CCMP header and the MIC;
//   RtwnKeyRxCheck checks the header (ExtIV, key installed) and the packet
//   number against the last one accepted (replay), and the miniport strips
//   both and clears the Protected bit before the indication, as Microsoft's
//   own Realtek Native Wi-Fi miniport (rtlnwifi.lib) does;
// - unencrypted frames are dropped while the OS excludes them, except the
//   EtherTypes on the privacy exemption list (EAPOL during the handshake).
//
// Key table access after OpenBSD rtwn.c (ISC licence):
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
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
#include <string.h>
#include "rtwlanu.h"

#define RTWN_ETHERTYPE_EAPOL    0x888E
#define RTWN_CCMP_EXTIV         0x20

// Exemption actions and packet types (windot11.h DOT11_EXEMPT_*)
#define RTWN_EXEMPT_ALWAYS      1
#define RTWN_EXEMPT_NO_PAIRKEY  2       // ON_KEY_MAPPING_KEY_UNAVAILABLE
#define RTWN_EXEMPT_UNICAST     1
#define RTWN_EXEMPT_MULTICAST   2

static DWORD RtwnGetLe32(const UCHAR *p)
{
    return (DWORD)p[0] | ((DWORD)p[1] << 8) | ((DWORD)p[2] << 16) | ((DWORD)p[3] << 24);
}

// One key table dword: data register, then the command with the address.
static BOOL RtwnCamWrite(PRTWN_ADAPTER pAd, DWORD dwAddr, DWORD dwData)
{
    return RtwnWrite4(pAd, R92C_CAMWRITE, dwData) &&
           RtwnWrite4(pAd, R92C_CAMCMD, R92C_CAMCMD_POLLING | R92C_CAMCMD_WRITE |
                                       (dwAddr & R92C_CAMCMD_ADDR_M));
}

static void RtwnKeyResetState(PRTWN_ADAPTER pAd)
{
    pAd->fPairKey = FALSE;
    pAd->dwGroupKeys = 0;
    pAd->ullTxPn = 0;
    memset(pAd->aullRxPnPair, 0, sizeof(pAd->aullRxPnPair));
    memset(pAd->aullRxPnGroup, 0, sizeof(pAd->aullRxPnGroup));
}

void RtwnKeyInit(PRTWN_ADAPTER pAd)
{
    InitializeCriticalSection(&pAd->csKey);
    RtwnKeyResetState(pAd);
    pAd->nExempt = 0;
}

void RtwnKeyDeinit(PRTWN_ADAPTER pAd)
{
    DeleteCriticalSection(&pAd->csKey);
}

// Every key gone (link up or down, reset): the whole key table invalidated.
void RtwnKeyClearAll(PRTWN_ADAPTER pAd)
{
    BOOL fHad;

    EnterCriticalSection(&pAd->csKey);
    fHad = pAd->fPairKey || pAd->dwGroupKeys != 0;
    RtwnKeyResetState(pAd);
    if (pAd->fHwReady && !pAd->fClosing)
        RtwnWrite4(pAd, R92C_CAMCMD, R92C_CAMCMD_POLLING | R92C_CAMCMD_CLR);
    LeaveCriticalSection(&pAd->csKey);
    if (fHad)
        RTWNINIT((TEXT("RTWLANU: keys cleared\r\n")));
}

// Install (pbKey = 16-byte CCMP key) or delete (pbKey = NULL) a key: slot
// 0-3 = group key index, RTWN_KEY_PAIR_SLOT = pairwise key of pbMac.
BOOL RtwnKeySet(PRTWN_ADAPTER pAd, DWORD dwSlot, const UCHAR *pbMac, const UCHAR *pbKey)
{
    static const UCHAR abZero[6] = { 0, 0, 0, 0, 0, 0 };
    DWORD i, dwKeyId;
    BOOL fOk = TRUE;
    TCHAR szMac[20];

    if (dwSlot > RTWN_KEY_PAIR_SLOT || !pAd->fHwReady)
        return FALSE;
    if (pbMac == NULL || dwSlot != RTWN_KEY_PAIR_SLOT)
        pbMac = abZero;
    dwKeyId = (dwSlot == RTWN_KEY_PAIR_SLOT) ? 0 : dwSlot;

    EnterCriticalSection(&pAd->csKey);
    if (pbKey == NULL)
    {
        fOk = RtwnCamWrite(pAd, R92C_CAM_CTL0(dwSlot), 0) &&
              RtwnCamWrite(pAd, R92C_CAM_CTL1(dwSlot), 0);
        for (i = 0; i < 4 && fOk; i++)
            fOk = RtwnCamWrite(pAd, R92C_CAM_KEY(dwSlot, i), 0);
        if (dwSlot == RTWN_KEY_PAIR_SLOT)
            pAd->fPairKey = FALSE;
        else
            pAd->dwGroupKeys &= ~(1 << dwSlot);
    }
    else
    {
        // CTL0 last: it validates the entry.
        fOk = RtwnCamWrite(pAd, R92C_CAM_CTL6(dwSlot), 0) &&
              RtwnCamWrite(pAd, R92C_CAM_CTL7(dwSlot), 0);
        for (i = 0; i < 4 && fOk; i++)
            fOk = RtwnCamWrite(pAd, R92C_CAM_KEY(dwSlot, i), RtwnGetLe32(pbKey + 4 * i));
        fOk = fOk &&
              RtwnCamWrite(pAd, R92C_CAM_CTL1(dwSlot), RtwnGetLe32(pbMac + 2)) &&
              RtwnCamWrite(pAd, R92C_CAM_CTL0(dwSlot),
                           (R92C_CAM_ALGO_AES << R92C_CAM_ALGO_S) |
                           (dwKeyId << R92C_CAM_KEYID_S) |
                           ((DWORD)(pbMac[0] | (pbMac[1] << 8)) << R92C_CAM_MACLO_S) |
                           R92C_CAM_VALID);
        if (dwSlot == RTWN_KEY_PAIR_SLOT)
        {
            pAd->fPairKey = fOk;
            pAd->ullTxPn = 0;
            memset(pAd->aullRxPnPair, 0, sizeof(pAd->aullRxPnPair));
        }
        else
        {
            if (fOk)
                pAd->dwGroupKeys |= (1 << dwSlot);
            else
                pAd->dwGroupKeys &= ~(1 << dwSlot);
            pAd->aullRxPnGroup[dwSlot] = 0;
        }
    }
    LeaveCriticalSection(&pAd->csKey);

    RtwnFormatMac(pbMac, szMac);
    if (dwSlot == RTWN_KEY_PAIR_SLOT)
        RTWNINIT((TEXT("RTWLANU: pairwise key (CCMP, %s) %s%s\r\n"), szMac,
                  pbKey ? TEXT("installed") : TEXT("deleted"), fOk ? TEXT("") : TEXT(" FAILED")));
    else
        RTWNINIT((TEXT("RTWLANU: group key %u (CCMP) %s%s\r\n"), dwSlot,
                  pbKey ? TEXT("installed") : TEXT("deleted"), fOk ? TEXT("") : TEXT(" FAILED")));
    return fOk;
}

BOOL RtwnKeyHavePair(PRTWN_ADAPTER pAd)
{
    return pAd->fPairKey;
}

// Transmit: the CCMP header for the next frame under the pairwise key
// (packet number incremented, key index 0, ExtIV). FALSE if there is none.
// Called with csTxData held, so packet numbers go out in order.
BOOL RtwnKeyTxHeader(PRTWN_ADAPTER pAd, UCHAR *pbCcmp)
{
    ULONGLONG ullPn;

    EnterCriticalSection(&pAd->csKey);
    if (!pAd->fPairKey)
    {
        LeaveCriticalSection(&pAd->csKey);
        return FALSE;
    }
    ullPn = ++pAd->ullTxPn;
    LeaveCriticalSection(&pAd->csKey);

    pbCcmp[0] = (UCHAR)ullPn;
    pbCcmp[1] = (UCHAR)(ullPn >> 8);
    pbCcmp[2] = 0;
    pbCcmp[3] = RTWN_CCMP_EXTIV;                // key index 0
    pbCcmp[4] = (UCHAR)(ullPn >> 16);
    pbCcmp[5] = (UCHAR)(ullPn >> 24);
    pbCcmp[6] = (UCHAR)(ullPn >> 32);
    pbCcmp[7] = (UCHAR)(ullPn >> 40);
    pAd->dwTxEncrypted++;
    return TRUE;
}

// Receive: a protected data frame (decrypted by the chip; pbCcmp = its CCMP
// header). Checks ExtIV, that the key is installed and the packet number
// (per TID for the pairwise key, per key index for group keys). The packet
// number is taken as the new floor only for RTWN_RXKEY_OK.
DWORD RtwnKeyRxCheck(PRTWN_ADAPTER pAd, BOOL fGroup, const UCHAR *pbCcmp, DWORD dwTid,
                     ULONGLONG *pullPn)
{
    ULONGLONG ullPn, *pullLast;
    DWORD dwKeyId, dwRes;

    ullPn = (ULONGLONG)pbCcmp[0] | ((ULONGLONG)pbCcmp[1] << 8) |
            ((ULONGLONG)pbCcmp[4] << 16) | ((ULONGLONG)pbCcmp[5] << 24) |
            ((ULONGLONG)pbCcmp[6] << 32) | ((ULONGLONG)pbCcmp[7] << 40);
    *pullPn = ullPn;
    if ((pbCcmp[3] & RTWN_CCMP_EXTIV) == 0)
    {
        pAd->dwRxKeyBad++;
        return RTWN_RXKEY_BAD;
    }
    dwKeyId = pbCcmp[3] >> 6;

    EnterCriticalSection(&pAd->csKey);
    if (fGroup)
        pullLast = (pAd->dwGroupKeys & (1 << dwKeyId)) ? &pAd->aullRxPnGroup[dwKeyId] : NULL;
    else
        pullLast = pAd->fPairKey ? &pAd->aullRxPnPair[dwTid & (RTWN_TIDS - 1)] : NULL;
    if (pullLast == NULL)
    {
        dwRes = RTWN_RXKEY_NOKEY;
        pAd->dwRxNoKey++;
    }
    else if (ullPn <= *pullLast)
    {
        dwRes = RTWN_RXKEY_REPLAY;
        pAd->dwRxReplay++;
    }
    else
    {
        *pullLast = ullPn;
        dwRes = RTWN_RXKEY_OK;
        pAd->dwRxDecrypted++;
    }
    LeaveCriticalSection(&pAd->csKey);
    return dwRes;
}

// OID_DOT11_PRIVACY_EXEMPTION_LIST: n entries of three USHORTs (EtherType,
// action, packet type), as in DOT11_PRIVACY_EXEMPTION.
void RtwnKeySetExemptions(PRTWN_ADAPTER pAd, const USHORT *pw, DWORD n)
{
    DWORD i;

    if (n > RTWN_EXEMPT_MAX)
        n = RTWN_EXEMPT_MAX;
    EnterCriticalSection(&pAd->csKey);
    for (i = 0; i < n; i++)
    {
        pAd->awExemptType[i] = pw[3 * i];
        pAd->awExemptAction[i] = pw[3 * i + 1];
        pAd->awExemptPkt[i] = pw[3 * i + 2];
    }
    pAd->nExempt = n;
    LeaveCriticalSection(&pAd->csKey);
    for (i = 0; i < n && i < 4; i++)
        RTWNINIT((TEXT("RTWLANU: privacy exemption %u of %u: EtherType field 0x%04x, action %u, packets %u\r\n"),
                  i + 1, n, pw[3 * i], pw[3 * i + 1], pw[3 * i + 2]));
}

// Receive: may an unencrypted frame with this EtherType pass while the OS
// excludes unencrypted frames? The list's byte order is not documented in
// the headers, so both orders match. EAPOL always passes while there is no
// pairwise key (the handshake needs it, whatever the list says).
BOOL RtwnKeyRxExempt(PRTWN_ADAPTER pAd, WORD wType, BOOL fGroup)
{
    WORD wSwapped = (WORD)((wType >> 8) | (wType << 8));
    USHORT usPkt = fGroup ? RTWN_EXEMPT_MULTICAST : RTWN_EXEMPT_UNICAST;
    BOOL fPass = FALSE;
    DWORD i;

    EnterCriticalSection(&pAd->csKey);
    if (wType == RTWN_ETHERTYPE_EAPOL && !pAd->fPairKey)
        fPass = TRUE;
    for (i = 0; i < pAd->nExempt && !fPass; i++)
    {
        if ((pAd->awExemptType[i] != wType && pAd->awExemptType[i] != wSwapped) ||
            (pAd->awExemptPkt[i] & usPkt) == 0)
            continue;
        if (pAd->awExemptAction[i] == RTWN_EXEMPT_ALWAYS ||
            (pAd->awExemptAction[i] == RTWN_EXEMPT_NO_PAIRKEY && !pAd->fPairKey))
            fPass = TRUE;
    }
    LeaveCriticalSection(&pAd->csKey);
    return fPass;
}

// Scan thread, every RTWN_DATA_STATS_MS while connected: the WPA2 counters,
// once any key or protected frame has been seen.
void RtwnKeyLogStats(PRTWN_ADAPTER pAd)
{
    if (!pAd->fPairKey && pAd->dwGroupKeys == 0 && pAd->dwRxDecrypted == 0 &&
        pAd->dwRxNoKey == 0 && pAd->dwRxUnencDrop == 0 && pAd->dwTxNoKey == 0)
        return;
    RTWNINIT((TEXT("RTWLANU: keys: pairwise %s, group 0x%x; TX %u encrypted, %u refused (no key); RX %u decrypted, %u replays, %u without key, %u bad header, %u ICV/MIC errors, %u unencrypted dropped, %u not decrypted (SWDEC)\r\n"),
              pAd->fPairKey ? TEXT("yes") : TEXT("no"), pAd->dwGroupKeys, pAd->dwTxEncrypted,
              pAd->dwTxNoKey, pAd->dwRxDecrypted, pAd->dwRxReplay, pAd->dwRxNoKey,
              pAd->dwRxKeyBad, pAd->dwRxIcvErr, pAd->dwRxUnencDrop, pAd->dwRxSwDec));
}
