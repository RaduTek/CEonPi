//
// Copyright (c) Microsoft Corporation.  All rights reserved.
//
//
// Use of this sample source code is subject to the terms of the Microsoft
// license agreement under which you licensed this sample source code. If
// you did not accept the terms of the license agreement, you are not
// authorized to use this sample source code. For the terms of the license,
// please see the license agreement between you and Microsoft or, if applicable,
// see the LICENSE.RTF on your install media or the root of your tools installation.
// THE SAMPLE SOURCE CODE IS PROVIDED "AS IS", WITH NO WARRANTIES OR INDEMNITIES.
//
//------------------------------------------------------------------------------
//
//  File:  vc4prof.cpp
//
//  Blit profiler (registry BltProfile = reporting interval in seconds, 0 =
//  off). Every blit between BltPrepare and BltComplete is timed with the
//  BCM2835 1 MHz system timer and counted in a small table keyed by kind
//  (fill, copy, other ROP, transparent, constant alpha, per-pixel alpha),
//  stretch, source and destination depth, whether the destination is the
//  screen and whether one of vc4disp's own routines (DriverBlt, DriverAlpha,
//  DMA) or gpe.lib ran it. Once per interval the busiest entries go to the
//  debug output:
//
//    vc4disp: prof 10 s: 3412 blits, 2310 ms in blits (23%)
//    vc4disp: prof  alphaP 32->16 mem gpe rop cccc  n 120 px 4100k  1203 ms  3.4 Mpix/s
//
//  Pixels are counted after clipping: ProfBegin swaps pBlt for ProfBlt,
//  which GPE's ClipBlt calls once per clip rectangle with the clipped
//  destination (stretch blits get the clip rectangle instead and clip
//  themselves); ProfBlt adds that area and calls the real routine, and
//  ProfEnd puts the real routine back. The report itself
//  takes ~30 ms per line over KITL, inside a blit (GWES waits), once per
//  interval. Blits are serialized by GPE, so the state needs no lock.
//
#include <windows.h>
#include <types.h>
#include <winddi.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <ddrawi.h>
#include <ddgpe.h>
#include <ddhfuncs.h>
#include <image_cfg.h>
#include "vc4disp.h"

#define PROF_SYSTIMER_PA        (PERIPHERAL_PA_BASE + 0x00003000)
#define PROF_SYSTIMER_CLO       1           // DWORD index of CLO
#define PROF_REPORT_LINES       10

// Blit kinds
#define PROF_FILL       0
#define PROF_COPY       1
#define PROF_ROP        2
#define PROF_TRANS      3
#define PROF_ALPHAC     4
#define PROF_ALPHAP     5

static const WCHAR *s_kindName[] = {
    L"fill", L"copy", L"rop", L"trans", L"alphaC", L"alphaP"
};

//------------------------------------------------------------------------------
//
//  Method:  ProfInit
//
VOID Vc4GPE::ProfInit(DWORD dwIntervalSec)
{
    PHYSICAL_ADDRESS phys;

    m_dwProfIntervalUs = 0;
    m_pProfTimer = NULL;
    m_fProfTiming = FALSE;
    m_nProf = 0;
    if (dwIntervalSec == 0) return;

    phys.QuadPart = PROF_SYSTIMER_PA;
    m_pProfTimer = (volatile DWORD*)MmMapIoSpace(phys, PAGE_SIZE, FALSE);
    if (m_pProfTimer == NULL) {
        RETAILMSG(1, (L"vc4disp: blit profiler: cannot map the system timer\r\n"));
        return;
    }
    if (dwIntervalSec > 3600) dwIntervalSec = 3600;
    m_dwProfIntervalUs = dwIntervalSec * 1000000;
    m_dwProfPeriodStart = m_pProfTimer[PROF_SYSTIMER_CLO];
    RETAILMSG(1, (L"vc4disp: blit profiler on, report every %u s\r\n",
        dwIntervalSec));
}

//------------------------------------------------------------------------------
//
//  Method:  ProfDeinit
//
VOID Vc4GPE::ProfDeinit()
{
    if (m_pProfTimer != NULL) {
        MmUnmapIoSpace((PVOID)m_pProfTimer, PAGE_SIZE);
        m_pProfTimer = NULL;
    }
    m_dwProfIntervalUs = 0;
}

//------------------------------------------------------------------------------
//
//  Method:  ProfBegin
//
//  End of BltPrepare (the routine is chosen): classify and start the clock.
//
VOID Vc4GPE::ProfBegin(GPEBltParms *pParms)
{
    VC4_PROF_KEY *pKey = &m_profKey;

    if (m_dwProfIntervalUs == 0 || pParms->pBlt == NULL) return;

    memset(pKey, 0, sizeof(*pKey));
    if ((pParms->bltFlags & BLT_ALPHABLEND) &&
        memcmp(&pParms->blendFunction, &g_NullBlendFunction,
            sizeof(BLENDFUNCTION)) != 0) {
        pKey->kind = (pParms->blendFunction.AlphaFormat & AC_SRC_ALPHA) ?
            PROF_ALPHAP : PROF_ALPHAC;
    } else if (pParms->bltFlags & BLT_TRANSPARENT) {
        pKey->kind = PROF_TRANS;
    } else if (pParms->pSrc == NULL) {
        pKey->kind = PROF_FILL;
    } else if (pParms->rop4 == 0xCCCC) {
        pKey->kind = PROF_COPY;
    } else {
        pKey->kind = PROF_ROP;
    }
    pKey->rop = (WORD)pParms->rop4;
    pKey->fStretch = (pParms->bltFlags & BLT_STRETCH) ? 1 : 0;
    pKey->srcBpp = (pParms->pSrc != NULL) ?
        (BYTE)EGPEFormatToBpp[pParms->pSrc->Format()] : 0;
    pKey->dstBpp = (pParms->pDst != NULL) ?
        (BYTE)EGPEFormatToBpp[pParms->pDst->Format()] : 0;
    pKey->fScreen = (pParms->pDst == m_pPrimarySurface) ? 1 : 0;
    pKey->fDriver = (pParms->pBlt != &GPE::EmulatedBlt) ? 1 : 0;

    // ProfBlt counts the pixels of each clipped call
    m_dwProfPixels = 0;
    m_pfnProfBlt = pParms->pBlt;
    pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::ProfBlt;

    m_fProfTiming = TRUE;
    m_dwProfStart = m_pProfTimer[PROF_SYSTIMER_CLO];
}

//------------------------------------------------------------------------------
//
//  Method:  ProfEnd
//
//  BltComplete: stop the clock, add to the table, report once per interval.
//
VOID Vc4GPE::ProfEnd(GPEBltParms *pParms)
{
    DWORD now, us, i;
    VC4_PROF_ENTRY *pEntry = NULL;

    if (!m_fProfTiming) return;
    m_fProfTiming = FALSE;
    if (pParms->pBlt == (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::ProfBlt) {
        pParms->pBlt = m_pfnProfBlt;
    }

    now = m_pProfTimer[PROF_SYSTIMER_CLO];
    us = now - m_dwProfStart;

    for (i = 0; i < m_nProf; i++) {
        if (memcmp(&m_prof[i].key, &m_profKey, sizeof(m_profKey)) == 0) {
            pEntry = &m_prof[i];
            break;
        }
    }
    if (pEntry == NULL && m_nProf < VC4_PROF_MAX) {
        pEntry = &m_prof[m_nProf++];
        memset(pEntry, 0, sizeof(*pEntry));
        pEntry->key = m_profKey;
    }
    if (pEntry == NULL) {
        pEntry = &m_prof[VC4_PROF_MAX - 1];     // table full: lump into last
    }
    pEntry->count++;
    pEntry->pixels += m_dwProfPixels;
    pEntry->us += us;

    if (now - m_dwProfPeriodStart >= m_dwProfIntervalUs) {
        ProfReport(now - m_dwProfPeriodStart);
        m_nProf = 0;
        m_dwProfPeriodStart = m_pProfTimer[PROF_SYSTIMER_CLO];
    }
}

//------------------------------------------------------------------------------
//
//  Method:  ProfBlt
//
//  Stands in for the chosen routine while profiling: adds the pixels this
//  call draws (destination, cut by prclClip when GPE left one, i.e. stretch)
//  and calls the real routine.
//
SCODE Vc4GPE::ProfBlt(GPEBltParms *pParms)
{
    const RECTL *prc = pParms->prclDst;
    LONG l, t, r, b, tmp;

    if (prc != NULL) {
        l = prc->left; r = prc->right; t = prc->top; b = prc->bottom;
        if (l > r) { tmp = l; l = r; r = tmp; }
        if (t > b) { tmp = t; t = b; b = tmp; }
        if (pParms->prclClip != NULL) {
            if (l < pParms->prclClip->left) l = pParms->prclClip->left;
            if (t < pParms->prclClip->top) t = pParms->prclClip->top;
            if (r > pParms->prclClip->right) r = pParms->prclClip->right;
            if (b > pParms->prclClip->bottom) b = pParms->prclClip->bottom;
        }
        if (r > l && b > t) {
            m_dwProfPixels += (DWORD)((r - l) * (b - t));
        }
    }
    return (this->*m_pfnProfBlt)(pParms);
}

//------------------------------------------------------------------------------
//
//  Method:  ProfReport
//
//  The busiest entries of the period, most time first.
//
VOID Vc4GPE::ProfReport(DWORD dwPeriodUs)
{
    BOOL fDone[VC4_PROF_MAX];
    DWORD i, n, best, totalUs = 0, totalCount = 0;

    for (i = 0; i < m_nProf; i++) {
        totalUs += m_prof[i].us;
        totalCount += m_prof[i].count;
        fDone[i] = FALSE;
    }
    RETAILMSG(1, (L"vc4disp: prof %u s: %u blits, %u ms in blits (%u%%)\r\n",
        dwPeriodUs / 1000000, totalCount, totalUs / 1000,
        (dwPeriodUs != 0) ? (DWORD)(((ULONGLONG)totalUs * 100) / dwPeriodUs) : 0
    ));

    for (n = 0; n < PROF_REPORT_LINES && n < m_nProf; n++) {
        const VC4_PROF_ENTRY *p;

        best = (DWORD)-1;
        for (i = 0; i < m_nProf; i++) {
            if (!fDone[i] && (best == (DWORD)-1 || m_prof[i].us > m_prof[best].us)) {
                best = i;
            }
        }
        if (best == (DWORD)-1) break;
        fDone[best] = TRUE;
        p = &m_prof[best];

        // Mpix/s = pixels / us; shown with one decimal
        RETAILMSG(1, (L"vc4disp: prof  %s %u->%u%s %s %s rop %04x  n %u px %uk  %u ms  %u.%u Mpix/s\r\n",
            s_kindName[p->key.kind], p->key.srcBpp, p->key.dstBpp,
            p->key.fStretch ? L" stretch" : L"",
            p->key.fScreen ? L"screen" : L"mem",
            p->key.fDriver ? L"drv" : L"gpe",
            p->key.rop,
            p->count, (DWORD)(p->pixels / 1000), p->us / 1000,
            (p->us != 0) ? (DWORD)(p->pixels / p->us) : 0,
            (p->us != 0) ? (DWORD)(((p->pixels * 10) / p->us) % 10) : 0
        ));
    }
}
