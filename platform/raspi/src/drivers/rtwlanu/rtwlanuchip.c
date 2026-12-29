//
// rtwlanuchip.c
//
// Chip identification and eFuse map for the Realtek RTL8188EU / RTL8188FTV
// USB Wi-Fi driver (W1). Read only apart from the eFuse loader enables
// (EFUSE_ACCESS, SYS_FUNC_EN.ELDR, SYS_CLKR loader clock, and on the
// RTL8188EU SYS_ISO_CTRL.PWC_EV12V), which the BSD drivers set the same way
// before reading the eFuse at attach.
//
// The eFuse procedure follows OpenBSD rtwn.c (rtwn_efuse_read_1,
// rtwn_efuse_read, rtwn_efuse_switch_power), ISC licence:
//
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2015 Stefan Sperling <stsp@openbsd.org>
// Copyright (c) 2016 Nathanial Sloss <nathanialsloss@yahoo.com.au>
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

#define ROM16(p, off)   ((WORD)((p)[off] | ((p)[(off) + 1] << 8)))

//------------------------------------------------------------------------------
// eFuse
//------------------------------------------------------------------------------

// Read one physical eFuse byte.
static BOOL RtwnEfuseRead1(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR *pbVal)
{
    DWORD dwReg, i;

    *pbVal = 0xFF;
    if (!RtwnRead4(pAd, R92C_EFUSE_CTRL, &dwReg))
        return FALSE;
    dwReg &= ~(R92C_EFUSE_CTRL_ADDR_M | R92C_EFUSE_CTRL_VALID);
    dwReg |= ((DWORD)wAddr << R92C_EFUSE_CTRL_ADDR_S) & R92C_EFUSE_CTRL_ADDR_M;
    if (!RtwnWrite4(pAd, R92C_EFUSE_CTRL, dwReg))
        return FALSE;

    // Each poll is a USB control transfer, far longer than the BSD drivers'
    // 5-10 us delay, so poll without sleeping.
    for (i = 0; i < RTWN_EFUSE_POLLS; i++)
    {
        if (!RtwnRead4(pAd, R92C_EFUSE_CTRL, &dwReg))
            return FALSE;
        if (dwReg & R92C_EFUSE_CTRL_VALID)
        {
            *pbVal = (UCHAR)(dwReg & R92C_EFUSE_CTRL_DATA_M);
            return TRUE;
        }
    }
    RTWNERR((TEXT("RTWLANU: eFuse byte 0x%03x not ready (EFUSE_CTRL 0x%08x)\r\n"),
             wAddr, dwReg));
    return FALSE;
}

// Power the eFuse loader up.
static BOOL RtwnEfuseSwitchPower(PRTWN_ADAPTER pAd)
{
    WORD wReg;

    if (pAd->dwChip == RTWN_CHIP_88E)
    {
        if (!RtwnRead2(pAd, R92C_SYS_ISO_CTRL, &wReg))
            return FALSE;
        if (!(wReg & R92C_SYS_ISO_CTRL_PWC_EV12V) &&
            !RtwnWrite2(pAd, R92C_SYS_ISO_CTRL, (WORD)(wReg | R92C_SYS_ISO_CTRL_PWC_EV12V)))
            return FALSE;
    }

    if (!RtwnRead2(pAd, R92C_SYS_FUNC_EN, &wReg))
        return FALSE;
    if (!(wReg & R92C_SYS_FUNC_EN_ELDR) &&
        !RtwnWrite2(pAd, R92C_SYS_FUNC_EN, (WORD)(wReg | R92C_SYS_FUNC_EN_ELDR)))
        return FALSE;

    if (!RtwnRead2(pAd, R92C_SYS_CLKR, &wReg))
        return FALSE;
    if ((wReg & (R92C_SYS_CLKR_LOADER_EN | R92C_SYS_CLKR_ANA8M)) !=
        (R92C_SYS_CLKR_LOADER_EN | R92C_SYS_CLKR_ANA8M) &&
        !RtwnWrite2(pAd, R92C_SYS_CLKR,
                    (WORD)(wReg | R92C_SYS_CLKR_LOADER_EN | R92C_SYS_CLKR_ANA8M)))
        return FALSE;

    return TRUE;
}

// Build the logical map (pAd->abRom) from the physical eFuse packets. Both
// chips use extended headers.
static BOOL RtwnEfuseReadMap(PRTWN_ADAPTER pAd)
{
    WORD wAddr = 0, wPhysLen;
    UCHAR bHdr, bExt, bOff, bMask, bLo, bHi;
    DWORD dwReg, i, dwIdx;
    BOOL fOk = FALSE;

    memset(pAd->abRom, 0xFF, sizeof(pAd->abRom));
    wPhysLen = (pAd->dwChip == RTWN_CHIP_88E) ? R88E_EFUSE_PHYS_LEN : R88F_EFUSE_PHYS_LEN;

    if (!RtwnWrite1(pAd, R92C_EFUSE_ACCESS, R92C_EFUSE_ACCESS_ON))
        return FALSE;
    if (!RtwnEfuseSwitchPower(pAd))
        goto done;

    // RTL8188F: select eFuse bank 0 (Wi-Fi).
    if (pAd->dwChip == RTWN_CHIP_88F)
    {
        if (!RtwnRead4(pAd, R92C_EFUSE_TEST, &dwReg) ||
            !RtwnWrite4(pAd, R92C_EFUSE_TEST, dwReg & ~R92C_EFUSE_TEST_SEL_M))
            goto done;
    }

    while (wAddr < wPhysLen)
    {
        if (!RtwnEfuseRead1(pAd, wAddr, &bHdr))
            goto done;
        if (bHdr == 0xFF)
            break;
        wAddr++;

        if ((bHdr & 0x1F) == 0x0F)
        {
            // Extended header: section offset spans both bytes.
            if (!RtwnEfuseRead1(pAd, wAddr, &bExt))
                goto done;
            wAddr++;
            if ((bExt & 0x0F) == 0x0F)
                continue;
            bOff = (UCHAR)(((bExt & 0xF0) >> 1) | ((bHdr & 0xE0) >> 5));
            bMask = (UCHAR)(bExt & 0x0F);
        }
        else
        {
            bOff = (UCHAR)(bHdr >> 4);
            bMask = (UCHAR)(bHdr & 0x0F);
        }

        for (i = 0; i < 4; i++)
        {
            if (bMask & (1 << i))
                continue;           // word not present
            if (!RtwnEfuseRead1(pAd, wAddr, &bLo) ||
                !RtwnEfuseRead1(pAd, (WORD)(wAddr + 1), &bHi))
                goto done;
            wAddr += 2;
            dwIdx = (DWORD)bOff * 8 + i * 2;
            if (dwIdx + 1 < RTWN_EFUSE_MAP_LEN)
            {
                pAd->abRom[dwIdx] = bLo;
                pAd->abRom[dwIdx + 1] = bHi;
            }
            else
            {
                RTWNWARN((TEXT("RTWLANU: eFuse section 0x%02x beyond the map, ignored\r\n"), bOff));
            }
        }
    }
    pAd->dwEfuseUsed = wAddr;
    fOk = TRUE;

done:
    RtwnWrite1(pAd, R92C_EFUSE_ACCESS, R92C_EFUSE_ACCESS_OFF);
    return fOk;
}

#ifdef DEBUG
// Info zone: the non-empty 32-byte lines of the logical map.
static void RtwnDumpRom(PRTWN_ADAPTER pAd)
{
    TCHAR szLine[100];
    DWORD dwLine, i, n;
    BOOL fEmpty;

    for (dwLine = 0; dwLine < RTWN_EFUSE_MAP_LEN; dwLine += 32)
    {
        fEmpty = TRUE;
        for (i = 0; i < 32; i++)
        {
            if (pAd->abRom[dwLine + i] != 0xFF)
            {
                fEmpty = FALSE;
                break;
            }
        }
        if (fEmpty)
            continue;

        n = wsprintf(szLine, TEXT("%03x:"), dwLine);
        for (i = 0; i < 32; i++)
            n += wsprintf(szLine + n, (i % 4) ? TEXT("%02x") : TEXT(" %02x"),
                          pAd->abRom[dwLine + i]);
        RTWNINFO((TEXT("RTWLANU:   rom %s\r\n"), szLine));
    }
}
#endif

//------------------------------------------------------------------------------
// Identification
//------------------------------------------------------------------------------
BOOL RtwnIdentify(PRTWN_ADAPTER pAd)
{
    const UCHAR *pRom = pAd->abRom;
    const UCHAR *pMac;
    DWORD dwStart;
    UCHAR bFwdl;

    if (!RtwnRead4(pAd, R92C_SYS_CFG, &pAd->dwSysCfg))
        return FALSE;

    RTWNINIT((TEXT("RTWLANU: SYS_CFG 0x%08x: cut %u, %s%s\r\n"),
              pAd->dwSysCfg,
              (pAd->dwSysCfg & R92C_SYS_CFG_CHIP_VER_RTL_M) >> R92C_SYS_CFG_CHIP_VER_RTL_S,
              (pAd->dwSysCfg & R92C_SYS_CFG_VENDOR_UMC) ? TEXT("UMC") : TEXT("TSMC"),
              (pAd->dwSysCfg & R92C_SYS_CFG_TRP_VAUX_EN) ? TEXT(", TEST CHIP") : TEXT("")));

    // Whether the 8051 is already running firmware (it should not be on a
    // fresh plug-in; useful for W2).
    if (RtwnRead1(pAd, R92C_MCUFWDL, &bFwdl))
        RTWNINFO((TEXT("RTWLANU: MCUFWDL 0x%02x\r\n"), bFwdl));

    dwStart = GetTickCount();
    if (!RtwnEfuseReadMap(pAd))
    {
        RTWNERR((TEXT("RTWLANU: eFuse read failed\r\n")));
        return FALSE;
    }

    RTWNINIT((TEXT("RTWLANU: eFuse %u of %u bytes used (%u ms): id 0x%04x, %04x:%04x, version %u, customer %u, channel plan 0x%02x, xtal 0x%02x, thermal 0x%02x, board 0x%02x\r\n"),
              pAd->dwEfuseUsed,
              (pAd->dwChip == RTWN_CHIP_88E) ? R88E_EFUSE_PHYS_LEN : R88F_EFUSE_PHYS_LEN,
              GetTickCount() - dwStart,
              ROM16(pRom, RTWN_ROM_ID),
              ROM16(pRom, RTWN_ROM_VID), ROM16(pRom, RTWN_ROM_PID),
              pRom[RTWN_ROM_VERSION], pRom[RTWN_ROM_CUSTOMER_ID],
              pRom[RTWN_ROM_CHANNEL_PLAN], pRom[RTWN_ROM_XTAL],
              pRom[RTWN_ROM_THERMAL], pRom[RTWN_ROM_RF_BOARD_OPT]));

    if (ROM16(pRom, RTWN_ROM_ID) != RTWN_ROM_ID_VALUE)
        RTWNWARN((TEXT("RTWLANU: eFuse id is not 0x%04x\r\n"), RTWN_ROM_ID_VALUE));
    if (ROM16(pRom, RTWN_ROM_VID) != RTWN_VID_REALTEK ||
        ROM16(pRom, RTWN_ROM_PID) != pAd->idProduct)
        RTWNWARN((TEXT("RTWLANU: eFuse VID:PID does not match the USB descriptor (%04x:%04x)\r\n"),
                  RTWN_VID_REALTEK, pAd->idProduct));

#ifdef DEBUG
    if (DEBUGZONE(ZONEID_INFO))
        RtwnDumpRom(pAd);
#endif

    pMac = pRom + RTWN_ROM_MACADDR;
    memcpy(pAd->abMac, pMac, 6);
    if ((pMac[0] & 0x01) ||
        (pMac[0] | pMac[1] | pMac[2] | pMac[3] | pMac[4] | pMac[5]) == 0)
    {
        RTWNWARN((TEXT("RTWLANU: eFuse MAC %02x:%02x:%02x:%02x:%02x:%02x is not a valid unicast address\r\n"),
                  pMac[0], pMac[1], pMac[2], pMac[3], pMac[4], pMac[5]));
    }
    else
    {
        RTWNINIT((TEXT("RTWLANU: %s MAC %02x:%02x:%02x:%02x:%02x:%02x (eFuse)\r\n"),
                  pAd->pszChip, pMac[0], pMac[1], pMac[2], pMac[3], pMac[4], pMac[5]));
    }
    return TRUE;
}
