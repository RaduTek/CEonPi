//
// sdio.c - the Arasan SD controller as an SDIO host, CEonPi
//
// The Wi-Fi chip of the Pi 3 Model B and the Zero W is soldered to GPIO34-39, which are the
// Arasan controller's pins in ALT3. Only this chip is on the bus, so the
// driver talks to the controller itself instead of going through the CE SD bus
// driver: commands and data are polled, only the card's interrupt is used
// (SYSINTR_SDHC). The SD card must be on the other controller (bcmsdhost).
//
// Facts about the controller (docs\sdhost.md): a register write that follows
// another within two SD clocks can be lost, hence the gap in RegWrite; the
// "high speed" bit of the host control register must stay clear.
//
#include "bcmwlan.h"

// Registers, as DWORD indexes
#define EM_BLKSIZECNT           (0x04 / 4)
#define EM_ARG1                 (0x08 / 4)
#define EM_CMDTM                (0x0C / 4)
#define EM_RESP0                (0x10 / 4)
#define EM_DATA                 (0x20 / 4)
#define EM_STATUS               (0x24 / 4)
#define EM_CONTROL0             (0x28 / 4)
#define EM_CONTROL1             (0x2C / 4)
#define EM_INTERRUPT            (0x30 / 4)
#define EM_IRPT_MASK            (0x34 / 4)
#define EM_IRPT_EN              (0x38 / 4)
#define EM_CONTROL2             (0x3C / 4)

#define EM_ST_CMD_INHIBIT       (1 << 0)
#define EM_ST_DAT_INHIBIT       (1 << 1)

#define EM_C0_4BIT              (1 << 1)
#define EM_C0_POWER_33          (0xF << 8)

#define EM_C1_CLK_INTLEN        (1 << 0)
#define EM_C1_CLK_STABLE        (1 << 1)
#define EM_C1_CLK_EN            (1 << 2)
#define EM_C1_TIMEOUT_MAX       (0xE << 16)
#define EM_C1_SRST_HC           (1 << 24)
#define EM_C1_SRST_CMD          (1 << 25)
#define EM_C1_SRST_DATA         (1 << 26)

#define EM_INT_CMD_DONE         (1 << 0)
#define EM_INT_DATA_DONE        (1 << 1)
#define EM_INT_WRITE_RDY        (1 << 4)
#define EM_INT_READ_RDY         (1 << 5)
#define EM_INT_CARD             (1 << 8)
#define EM_INT_ERROR            (1 << 15)
#define EM_INT_ALL              0xFFFFFEFF      // all but the card interrupt
#define EM_INT_STATUS_MASK      0x017F01FF

#define EM_CMD_BLKCNT_EN        (1 << 1)
#define EM_CMD_READ             (1 << 4)
#define EM_CMD_MULTI            (1 << 5)
#define EM_CMD_RSP_48           (2 << 16)
#define EM_CMD_RSP_48_BUSY      (3 << 16)
#define EM_CMD_CRC              (1 << 19)
#define EM_CMD_INDEX            (1 << 20)
#define EM_CMD_DATA             (1 << 21)

#define EM_SIZE                 0x100
#define EM_BASEOFF              0x00300000

// SDIO card registers (function 0)
#define CCCR_IO_ENABLE          0x02
#define CCCR_IO_READY           0x03
#define CCCR_BUS_INTERFACE      0x07
#define CCCR_SPEED              0x13
#define FBR_BLOCK_SIZE(f)       (0x100 * (f) + 0x10)

#define R5_ERRORS               0xCB00

#define TAG_SET_GPIO_STATE      0x00038041
#define EXPANDER_GPIO           128             // first GPIO of the firmware's expander
#define CM_GP2CTL_OFFSET        0x0080
#define CM_GP2DIV_OFFSET        0x0084
#define SPIN_US                 100
#define MAX_ERRORS_LOGGED       30

DWORD
BwMicros(PBW_ADAPTER pAd)
{
    return pAd->pTimer[1];
}

void
BwDelayUs(PBW_ADAPTER pAd, DWORD us)
{
    DWORD usStart = BwMicros(pAd);

    while (BwMicros(pAd) - usStart < us) {}
}

static void
RegWrite(PBW_ADAPTER pAd, DWORD iReg, DWORD dw)
{
    while (BwMicros(pAd) - pAd->usLast < pAd->usGap) {}
    pAd->pRegs[iReg] = dw;
    pAd->usLast = BwMicros(pAd);
}

static volatile DWORD *
MapRegisters(DWORD dwOffset, DWORD cb)
{
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = PERIPHERAL_PA_BASE + dwOffset;
    return (volatile DWORD *)MmMapIoSpace(pa, cb, FALSE);
}

BOOL
BwSdioMap(PBW_ADAPTER pAd)
{
    pAd->pRegs = MapRegisters(EM_BASEOFF, EM_SIZE);
    pAd->pGpio = MapRegisters(GPIO_BASEOFF, 0xA0);
    pAd->pTimer = MapRegisters(SYSTEM_TIMER_BASEOFF, 8);
    pAd->pCm = MapRegisters(CM_BASEOFF, 0x100);
    pAd->usGap = 10;
    return pAd->pRegs != NULL && pAd->pGpio != NULL && pAd->pTimer != NULL && pAd->pCm != NULL;
}

void
BwSdioUnmap(PBW_ADAPTER pAd)
{
    if (pAd->pRegs != NULL) MmUnmapIoSpace((PVOID)pAd->pRegs, EM_SIZE);
    if (pAd->pGpio != NULL) MmUnmapIoSpace((PVOID)pAd->pGpio, 0xA0);
    if (pAd->pTimer != NULL) MmUnmapIoSpace((PVOID)pAd->pTimer, 8);
    if (pAd->pCm != NULL) MmUnmapIoSpace((PVOID)pAd->pCm, 0x100);
    pAd->pRegs = pAd->pGpio = pAd->pTimer = pAd->pCm = NULL;
}

//------------------------------------------------------------------------------
static void
SetPinFunction(PBW_ADAPTER pAd, DWORD dwPin, DWORD dwFunction)
{
    DWORD dwShift = (dwPin % 10) * 3;

    pAd->pGpio[dwPin / 10] = (pAd->pGpio[dwPin / 10] & ~(7 << dwShift)) | (dwFunction << dwShift);
}

// The chip's power pin WL_ON is a GPIO of the SoC (Zero W) or on the firmware's
// GPIO expander (Pi 3 B). The firmware answers this tag without the response
// bit, so only the call counts.
//
static BOOL
SetPower(PBW_ADAPTER pAd, BOOL fOn)
{
    DWORD adw[5];
    DWORD dwOut = 0, dwPin = pAd->dwWlOnPin;

    if (dwPin < EXPANDER_GPIO) {
        pAd->pGpio[(fOn ? GPSET0_OFFSET : GPCLR0_OFFSET) / 4 + dwPin / 32] = 1 << (dwPin % 32);
        SetPinFunction(pAd, dwPin, 1);                          // output
        return TRUE;
    }

    adw[0] = TAG_SET_GPIO_STATE;
    adw[1] = 2 * sizeof(DWORD);
    adw[2] = 0;
    adw[3] = dwPin;
    adw[4] = fOn ? 1 : 0;
    return KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, adw, sizeof(adw), adw, sizeof(adw), &dwOut);
}

void
BwSdioPowerOff(PBW_ADAPTER pAd)
{
    pAd->pRegs[EM_IRPT_EN] = 0;
    SetPower(pAd, FALSE);
}

// GPIO34-39 (CLK, CMD, DAT0-3) to the Arasan, pull-ups on all but the clock;
// 32.768 kHz sleep clock for the chip on GPIO43 (GPCLK2).
static void
RoutePins(PBW_ADAPTER pAd)
{
    DWORD i, dwOld = 0, dwCtl, dwDiv;

    for (i = 34; i <= 39; i++) {
        dwOld = (dwOld << 4) | ((pAd->pGpio[i / 10] >> ((i % 10) * 3)) & 7);
    }
    pAd->pGpio[GPPUD_OFFSET / 4] = 0;
    Sleep(1);
    pAd->pGpio[GPPUDCLK1_OFFSET / 4] = 1 << (34 - 32);
    Sleep(1);
    pAd->pGpio[GPPUDCLK1_OFFSET / 4] = 0;
    pAd->pGpio[GPPUD_OFFSET / 4] = 2;
    Sleep(1);
    pAd->pGpio[GPPUDCLK1_OFFSET / 4] = 0x1F << (35 - 32);
    Sleep(1);
    pAd->pGpio[GPPUD_OFFSET / 4] = 0;
    pAd->pGpio[GPPUDCLK1_OFFSET / 4] = 0;
    for (i = 34; i <= 39; i++) SetPinFunction(pAd, i, 7);       // ALT3

    dwCtl = pAd->pCm[CM_GP2CTL_OFFSET / 4];
    dwDiv = pAd->pCm[CM_GP2DIV_OFFSET / 4];
    BWLOG((L"BCMWLAN: GPIO34-39 were function %06x, GPIO43 %u, GPCLK2 control 0x%x divisor 0x%x\r\n",
        dwOld, (pAd->pGpio[4] >> 9) & 7, dwCtl, dwDiv));
    if (!(dwCtl & CM_CTL_BUSY)) {
        // 19.2 MHz / 585.9375, fractional divider
        pAd->pCm[CM_GP2DIV_OFFSET / 4] = CM_PASSWORD | CM_DIV_DIVI(585) | 3840;
        pAd->pCm[CM_GP2CTL_OFFSET / 4] = CM_PASSWORD | (1 << 9) | CM_CTL_SRC_OSC;
        Sleep(1);
        pAd->pCm[CM_GP2CTL_OFFSET / 4] = CM_PASSWORD | (1 << 9) | CM_CTL_SRC_OSC | CM_CTL_ENAB;
    }
    SetPinFunction(pAd, 43, 4);                                 // ALT0
}

//------------------------------------------------------------------------------
static BOOL
SetClock(PBW_ADAPTER pAd, DWORD dwHz)
{
    DWORD dwDiv, dwC1, dwTick;

    // SD clock = base clock / (2 * divider); the 10 bit divider is split
    dwDiv = (pAd->dwBaseClock + 2 * dwHz - 1) / (2 * dwHz);
    if (dwDiv > 0x3FF) dwDiv = 0x3FF;
    if (dwDiv < 1) dwDiv = 1;
    dwC1 = EM_C1_TIMEOUT_MAX | EM_C1_CLK_INTLEN | ((dwDiv & 0xFF) << 8) | ((dwDiv >> 8) << 6);

    RegWrite(pAd, EM_CONTROL1, pAd->pRegs[EM_CONTROL1] & ~EM_C1_CLK_EN);
    BwDelayUs(pAd, 20);
    RegWrite(pAd, EM_CONTROL1, dwC1);
    dwTick = GetTickCount();
    while (!(pAd->pRegs[EM_CONTROL1] & EM_C1_CLK_STABLE)) {
        if (GetTickCount() - dwTick > 100) {
            BWERR((L"BCMWLAN: SD clock not stable\r\n"));
            return FALSE;
        }
    }
    RegWrite(pAd, EM_CONTROL1, dwC1 | EM_C1_CLK_EN);
    BwDelayUs(pAd, 20);
    pAd->dwClock = pAd->dwBaseClock / (2 * dwDiv);
    pAd->usGap = 2000000 / pAd->dwClock + 2;
    return TRUE;
}

static void
ResetLines(PBW_ADAPTER pAd, DWORD dwBits)
{
    DWORD usStart = BwMicros(pAd);

    RegWrite(pAd, EM_CONTROL1, pAd->pRegs[EM_CONTROL1] | dwBits);
    while ((pAd->pRegs[EM_CONTROL1] & dwBits) && BwMicros(pAd) - usStart < 100000) {}
    RegWrite(pAd, EM_INTERRUPT, EM_INT_ALL);
}

// Waits for one of the interrupt bits; FALSE on an error or after dwMs.
static BOOL
WaitInterrupt(PBW_ADAPTER pAd, DWORD dwBits, DWORD dwMs, DWORD *pdwStatus)
{
    DWORD usStart = BwMicros(pAd);
    DWORD dw;

    for (;;) {
        dw = pAd->pRegs[EM_INTERRUPT];
        if ((dw & EM_INT_ERROR) || (dw & 0xFFFF0000)) break;
        if (dw & dwBits) {
            *pdwStatus = dw;
            return TRUE;
        }
        if (BwMicros(pAd) - usStart > dwMs * 1000) break;
        if (BwMicros(pAd) - usStart > 2000) Sleep(1);
    }
    *pdwStatus = dw;
    return FALSE;
}

static BOOL
Command(PBW_ADAPTER pAd, DWORD dwIndex, DWORD dwArg, DWORD dwFlags, DWORD *pdwResponse, BOOL fQuiet)
{
    DWORD dwInhibit = EM_ST_CMD_INHIBIT | ((dwFlags & EM_CMD_DATA) ? EM_ST_DAT_INHIBIT : 0);
    DWORD usStart = BwMicros(pAd);
    DWORD dwStatus = 0;

    while (pAd->pRegs[EM_STATUS] & dwInhibit) {
        if (BwMicros(pAd) - usStart > 100000) {
            BWERR((L"BCMWLAN: CMD%u: controller busy, status 0x%x\r\n", dwIndex, pAd->pRegs[EM_STATUS]));
            ResetLines(pAd, EM_C1_SRST_CMD | EM_C1_SRST_DATA);
            return FALSE;
        }
    }
    RegWrite(pAd, EM_INTERRUPT, EM_INT_ALL);
    RegWrite(pAd, EM_ARG1, dwArg);
    RegWrite(pAd, EM_CMDTM, (dwIndex << 24) | dwFlags);
    if (!WaitInterrupt(pAd, EM_INT_CMD_DONE, 100, &dwStatus)) {
        if (!fQuiet && pAd->dwSdioErrors++ < MAX_ERRORS_LOGGED) {
            BWERR((L"BCMWLAN: CMD%u arg 0x%08x failed, interrupt 0x%x status 0x%x\r\n",
                dwIndex, dwArg, dwStatus, pAd->pRegs[EM_STATUS]));
        }
        ResetLines(pAd, EM_C1_SRST_CMD | ((dwFlags & EM_CMD_DATA) ? EM_C1_SRST_DATA : 0));
        return FALSE;
    }
    RegWrite(pAd, EM_INTERRUPT, EM_INT_CMD_DONE);
    if (pdwResponse != NULL) *pdwResponse = pAd->pRegs[EM_RESP0];
    return TRUE;
}

#define FLAGS_R5                (EM_CMD_RSP_48 | EM_CMD_CRC | EM_CMD_INDEX)

static BOOL
Cmd52(PBW_ADAPTER pAd, DWORD dwFunc, DWORD dwAddr, BOOL fWrite, BYTE *pb)
{
    DWORD dwArg = (fWrite ? 0x80000000 : 0) | (dwFunc << 28) | ((dwAddr & 0x1FFFF) << 9);
    DWORD dwResponse = 0, i;

    if (fWrite) dwArg |= *pb;
    for (i = 0; i < 3; i++) {
        if (Command(pAd, 52, dwArg, FLAGS_R5, &dwResponse, FALSE)) {
            if (dwResponse & R5_ERRORS) {
                if (pAd->dwSdioErrors++ < MAX_ERRORS_LOGGED) {
                    BWERR((L"BCMWLAN: CMD52 function %u address 0x%x: response 0x%x\r\n",
                        dwFunc, dwAddr, dwResponse));
                }
                return FALSE;
            }
            if (!fWrite) *pb = (BYTE)dwResponse;
            return TRUE;
        }
    }
    return FALSE;
}

BOOL
BwSdioReadByte(PBW_ADAPTER pAd, DWORD dwFunc, DWORD dwAddr, BYTE *pb)
{
    return Cmd52(pAd, dwFunc, dwAddr, FALSE, pb);
}

BOOL
BwSdioWriteByte(PBW_ADAPTER pAd, DWORD dwFunc, DWORD dwAddr, BYTE b)
{
    return Cmd52(pAd, dwFunc, dwAddr, TRUE, &b);
}

//------------------------------------------------------------------------------
// One CMD53: cBlocks blocks of cbBlock bytes, or (cBlocks 0) cbBlock bytes.
//
static BOOL
Cmd53(PBW_ADAPTER pAd, BOOL fWrite, DWORD dwFunc, DWORD dwAddr, BOOL fInc, DWORD *pdw,
      DWORD cbBlock, DWORD cBlocks)
{
    DWORD dwArg = (fWrite ? 0x80000000 : 0) | (dwFunc << 28) | (fInc ? (1 << 26) : 0) |
                  ((dwAddr & 0x1FFFF) << 9);
    DWORD dwFlags = FLAGS_R5 | EM_CMD_DATA | (fWrite ? 0 : EM_CMD_READ);
    DWORD dwReady = fWrite ? EM_INT_WRITE_RDY : EM_INT_READ_RDY;
    DWORD dwStatus = 0, dwResponse = 0, n = cBlocks ? cBlocks : 1, i;
    volatile DWORD *pData = &pAd->pRegs[EM_DATA];

    if (cBlocks != 0) {
        dwArg |= (1 << 27) | cBlocks;
        dwFlags |= EM_CMD_BLKCNT_EN | EM_CMD_MULTI;
    } else {
        dwArg |= cbBlock & 0x1FF;
    }
    RegWrite(pAd, EM_BLKSIZECNT, (n << 16) | cbBlock);
    if (!Command(pAd, 53, dwArg, dwFlags, &dwResponse, FALSE)) return FALSE;
    if (dwResponse & R5_ERRORS) {
        if (pAd->dwSdioErrors++ < MAX_ERRORS_LOGGED) {
            BWERR((L"BCMWLAN: CMD53 arg 0x%08x: response 0x%x\r\n", dwArg, dwResponse));
        }
        ResetLines(pAd, EM_C1_SRST_CMD | EM_C1_SRST_DATA);
        return FALSE;
    }
    while (n--) {
        if (!WaitInterrupt(pAd, dwReady, 500, &dwStatus)) goto failed;
        RegWrite(pAd, EM_INTERRUPT, dwReady);
        if (fWrite) {
            for (i = cbBlock / 4; i != 0; i--) *pData = *pdw++;
        } else {
            for (i = cbBlock / 4; i != 0; i--) *pdw++ = *pData;
        }
    }
    if (!WaitInterrupt(pAd, EM_INT_DATA_DONE, 500, &dwStatus)) goto failed;
    RegWrite(pAd, EM_INTERRUPT, EM_INT_DATA_DONE);
    return TRUE;

failed:
    if (pAd->dwSdioErrors++ < MAX_ERRORS_LOGGED) {
        BWERR((L"BCMWLAN: CMD53 arg 0x%08x, %u x %u: interrupt 0x%x status 0x%x, %u blocks left\r\n",
            dwArg, cBlocks, cbBlock, dwStatus, pAd->pRegs[EM_STATUS], n));
    }
    ResetLines(pAd, EM_C1_SRST_CMD | EM_C1_SRST_DATA);
    return FALSE;
}

BOOL
BwSdioTransfer(PBW_ADAPTER pAd, BOOL fWrite, DWORD dwFunc, DWORD dwAddr, BOOL fInc,
               void *pv, DWORD cb)
{
    DWORD cbBlock = (dwFunc == 2) ? 512 : 64;
    DWORD *pdw = (DWORD *)pv;
    DWORD n, cbPart;

    while (cb != 0) {
        n = cb / cbBlock;
        if (n > 0) {
            if (n > 511) n = 511;
            cbPart = n * cbBlock;
            if (!Cmd53(pAd, fWrite, dwFunc, dwAddr, fInc, pdw, cbBlock, n)) return FALSE;
        } else {
            cbPart = cb;
            if (!Cmd53(pAd, fWrite, dwFunc, dwAddr, fInc, pdw, cbPart, 0)) return FALSE;
        }
        pdw += cbPart / 4;
        cb -= cbPart;
        if (fInc) dwAddr += cbPart;
    }
    return TRUE;
}

BOOL
BwSdioEnableFunction(PBW_ADAPTER pAd, DWORD dwFunc, BOOL fOn)
{
    BYTE b = 0;
    DWORD dwTick;

    if (!BwSdioReadByte(pAd, 0, CCCR_IO_ENABLE, &b)) return FALSE;
    b = (BYTE)(fOn ? (b | (1 << dwFunc)) : (b & ~(1 << dwFunc)));
    if (!BwSdioWriteByte(pAd, 0, CCCR_IO_ENABLE, b)) return FALSE;
    if (!fOn) return TRUE;
    dwTick = GetTickCount();
    do {
        if (BwSdioReadByte(pAd, 0, CCCR_IO_READY, &b) && (b & (1 << dwFunc))) return TRUE;
        Sleep(1);
    } while (GetTickCount() - dwTick < 3000);
    BWERR((L"BCMWLAN: SDIO function %u does not get ready (0x%x)\r\n", dwFunc, b));
    return FALSE;
}

// The controller latches the card's interrupt: it only looks at the line again
// after the status bit has been disabled and cleared. Without that the
// interrupt never ends.
void
BwSdioCardInterrupt(PBW_ADAPTER pAd, BOOL fOn)
{
    if (fOn) {
        RegWrite(pAd, EM_IRPT_MASK, EM_INT_STATUS_MASK);
        RegWrite(pAd, EM_IRPT_EN, EM_INT_CARD);
    } else {
        RegWrite(pAd, EM_IRPT_EN, 0);
        RegWrite(pAd, EM_IRPT_MASK, EM_INT_STATUS_MASK & ~EM_INT_CARD);
        RegWrite(pAd, EM_INTERRUPT, EM_INT_CARD);
    }
}

BOOL
BwSdioInterruptPending(PBW_ADAPTER pAd)
{
    return (pAd->pRegs[EM_INTERRUPT] & EM_INT_CARD) != 0;
}

//------------------------------------------------------------------------------
BOOL
BwSdioStart(PBW_ADAPTER pAd)
{
    DWORD dwOut = 0, dwOcr = 0, dwResponse = 0, dwRca, dwTick, i;
    BYTE b = 0;

    if (!KernelIoControl(IOCTL_HAL_MY_GET_EMMC_CLOCK, NULL, 0, &pAd->dwBaseClock,
                         sizeof(DWORD), &dwOut) || pAd->dwBaseClock == 0) {
        pAd->dwBaseClock = 200000000;
    }
    if (!SetPower(pAd, FALSE)) {
        BWERR((L"BCMWLAN: the OAL refuses the WL_ON pin (%u), OAL too old?\r\n", GetLastError()));
        return FALSE;
    }
    RoutePins(pAd);

    RegWrite(pAd, EM_CONTROL1, EM_C1_SRST_HC);
    dwTick = GetTickCount();
    while (pAd->pRegs[EM_CONTROL1] & EM_C1_SRST_HC) {
        if (GetTickCount() - dwTick > 100) {
            BWERR((L"BCMWLAN: the SD controller does not reset\r\n"));
            return FALSE;
        }
    }
    RegWrite(pAd, EM_CONTROL2, 0);
    RegWrite(pAd, EM_CONTROL0, EM_C0_POWER_33);
    RegWrite(pAd, EM_IRPT_EN, 0);
    RegWrite(pAd, EM_IRPT_MASK, EM_INT_STATUS_MASK);
    if (!SetClock(pAd, 400000)) return FALSE;

    Sleep(20);
    SetPower(pAd, TRUE);
    Sleep(200);

    Command(pAd, 0, 0, 0, NULL, TRUE);
    for (i = 0; i < 5; i++) {
        if (Command(pAd, 5, 0, EM_CMD_RSP_48, &dwOcr, i < 4)) break;
        Sleep(50);
    }
    if (i == 5) {
        BWERR((L"BCMWLAN: no SDIO chip answers\r\n"));
        return FALSE;
    }
    dwTick = GetTickCount();
    do {
        if (!Command(pAd, 5, dwOcr & 0x00FFFF00, EM_CMD_RSP_48, &dwResponse, FALSE)) return FALSE;
        if (dwResponse & 0x80000000) break;
        Sleep(5);
    } while (GetTickCount() - dwTick < 1000);
    if (!Command(pAd, 3, 0, EM_CMD_RSP_48 | EM_CMD_CRC | EM_CMD_INDEX, &dwRca, FALSE)) return FALSE;
    if (!Command(pAd, 7, dwRca & 0xFFFF0000, EM_CMD_RSP_48_BUSY | EM_CMD_CRC | EM_CMD_INDEX,
                 &dwResponse, FALSE)) return FALSE;
    BWLOG((L"BCMWLAN: SDIO chip found: OCR 0x%08x, %u functions, RCA 0x%04x, base clock %u Hz\r\n",
        dwOcr, (dwOcr >> 28) & 7, dwRca >> 16, pAd->dwBaseClock));

    // 4 bit bus (without the card detect pull-up), high speed, block sizes
    if (!BwSdioReadByte(pAd, 0, CCCR_BUS_INTERFACE, &b) ||
        !BwSdioWriteByte(pAd, 0, CCCR_BUS_INTERFACE, (BYTE)((b & ~3) | 0x82))) return FALSE;
    RegWrite(pAd, EM_CONTROL0, EM_C0_POWER_33 | EM_C0_4BIT);
    dwOut = 25000000;
    if (BwSdioReadByte(pAd, 0, CCCR_SPEED, &b) && (b & 1) && pAd->dwMaxClock > 25000000 &&
        BwSdioWriteByte(pAd, 0, CCCR_SPEED, (BYTE)(b | 2))) {
        dwOut = 50000000;
    }
    if (dwOut > pAd->dwMaxClock) dwOut = pAd->dwMaxClock;
    if (!SetClock(pAd, dwOut)) return FALSE;
    if (!BwSdioWriteByte(pAd, 0, FBR_BLOCK_SIZE(1), 64) ||
        !BwSdioWriteByte(pAd, 0, FBR_BLOCK_SIZE(1) + 1, 0) ||
        !BwSdioWriteByte(pAd, 0, FBR_BLOCK_SIZE(2), 0) ||
        !BwSdioWriteByte(pAd, 0, FBR_BLOCK_SIZE(2) + 1, 2)) return FALSE;
    BWLOG((L"BCMWLAN: 4 bit bus, %u Hz\r\n", pAd->dwClock));
    return TRUE;
}
