//
// CEonPi BSP: the board's status (ACT) LED as a heartbeat.
//
// The LED differs per board, so OALLedInit asks the firmware for the board
// revision and picks it from the table in LedForRevision. Pins and
// polarities come from the Linux device trees (bcm2835-rpi-*.dts,
// bcm2836-rpi-2-b.dts, bcm2837-rpi-3-*.dts); only the Pi 1 Model B and the
// Pi 3 Model B have been tried with this BSP.
//
// - On an ARM GPIO (Pi 1, Pi 2, Zero, Pi 3 B+/A+) the 1 ms tick ISR toggles
//   it every second (OALLedTick): on for a second, off for a second while the
//   kernel runs; it stops when the system hangs with interrupts off.
// - On the Pi 3 Model B it sits on the firmware's GPIO expander, reachable
//   only through a mailbox property call, which the ISR cannot make. The
//   statusled driver (src\drivers\statusled) toggles it from a thread through
//   IOCTL_HAL_MY_STATUS_LED instead.
//
// OEMWriteDebugLED (debug.c, used by KITL's LED debug zone) drives the same
// GPIO LED.
//
#include <windows.h>
#include <oemglobal.h>
#include <nkintr.h>
#include <oal.h>
#include <bsp.h>
#include <image_cfg.h>

extern PBYTE g_p2835Regs;
BOOL OALMailboxPropertyTag(DWORD dwTag, DWORD *pdwValues, DWORD nWords);
extern DWORD g_adwPropLastAnswer[3];    // ioctl.c: codes of the last answer

#define LED_PROPTAG_GET_BOARD_REV   0x00010002
#define LED_PROPTAG_SET_GPIO_STATE  0x00038041  // expander GPIO, state

#define LED_TOGGLE_MS               1000

#define GPIO_FSEL_OUTPUT            1

static DWORD g_dwLedKind = RASPI_LED_NONE;  // RASPI_LED_xxx
static DWORD g_dwLedPin;                    // GPIO, or expander GPIO number
static BOOL  g_fLedActiveLow;
static BOOL  g_fLedOn;
static DWORD g_dwLedNextMs;

//------------------------------------------------------------------------------
// LedForRevision: fills the LED of the board with this revision code.
// Returns FALSE if the board has no LED we know of (Compute Modules, newer
// boards).
//
static BOOL LedForRevision(DWORD dwRev, DWORD *pdwKind, DWORD *pdwPin, BOOL *pfActiveLow)
{
    DWORD dwType;

    *pdwKind = RASPI_LED_GPIO;
    *pfActiveLow = FALSE;

    if ((dwRev & 0x00800000) == 0)
    {
        // Old-style revision codes (Pi 1 only); bit 24 = warranty void.
        dwRev &= 0x00FFFFFF;
        if (dwRev >= 0x02 && dwRev <= 0x0F)
        {
            *pdwPin = 16;                   // Pi 1 A/B: "OK" LED
            *pfActiveLow = TRUE;
            return TRUE;
        }
        if (dwRev == 0x10 || dwRev == 0x12 || dwRev == 0x13 || dwRev == 0x15)
        {
            *pdwPin = 47;                   // Pi 1 B+/A+
            return TRUE;
        }
        return FALSE;                       // 0x11, 0x14: Compute Module 1
    }

    // New-style codes: bits 4-11 = board type.
    dwType = (dwRev >> 4) & 0xFF;
    switch (dwType)
    {
    case 0x00:                              // Pi 1 A
    case 0x01:                              // Pi 1 B
        *pdwPin = 16;
        *pfActiveLow = TRUE;
        return TRUE;
    case 0x02:                              // Pi 1 A+
    case 0x03:                              // Pi 1 B+
    case 0x04:                              // Pi 2 B
        *pdwPin = 47;
        return TRUE;
    case 0x09:                              // Zero
    case 0x0C:                              // Zero W
        *pdwPin = 47;
        *pfActiveLow = TRUE;
        return TRUE;
    case 0x08:                              // Pi 3 B: firmware GPIO expander 2
        *pdwKind = RASPI_LED_FIRMWARE;
        *pdwPin = 128 + 2;
        return TRUE;
    case 0x0D:                              // Pi 3 B+
    case 0x0E:                              // Pi 3 A+
        *pdwPin = 29;
        return TRUE;
    default:
        return FALSE;
    }
}

//------------------------------------------------------------------------------
// LedGpioWrite: GPIO LEDs only.
//
static void LedGpioWrite(BOOL fOn)
{
    volatile DWORD *pReg;
    DWORD dwBank = g_dwLedPin / 32;
    DWORD dwBit = 1 << (g_dwLedPin % 32);

    if (g_dwLedKind != RASPI_LED_GPIO || g_p2835Regs == 0)
        return;

    // Lit = high, or low for an active-low LED.
    if (fOn != g_fLedActiveLow)
        pReg = (volatile DWORD *)(g_p2835Regs + GPIO_BASEOFF + GPSET0_OFFSET + dwBank * 4);
    else
        pReg = (volatile DWORD *)(g_p2835Regs + GPIO_BASEOFF + GPCLR0_OFFSET + dwBank * 4);
    *pReg = dwBit;
}

//------------------------------------------------------------------------------
// LedFirmwareWrite: the firmware's GPIO expander (mailbox; not from the ISR).
//
// The Pi 3 B firmware answers this tag with the buffer code OK (0x80000000)
// but leaves the tag's response word 0 (no response bit, no length), which
// OALMailboxPropertyTag counts as a failure; the LED changes all the same
// (verified). So that answer counts as success here. Callers are serialized
// (OEMInit, or the IOCTL critical section), so g_adwPropLastAnswer is ours.
//
static BOOL LedFirmwareWrite(BOOL fOn)
{
    DWORD adw[2];

    adw[0] = g_dwLedPin;
    adw[1] = (fOn != g_fLedActiveLow) ? 1 : 0;
    if (OALMailboxPropertyTag(LED_PROPTAG_SET_GPIO_STATE, adw, 2))
        return TRUE;
    return (g_adwPropLastAnswer[0] == 0x80000000) && (g_adwPropLastAnswer[1] == 0);
}

//------------------------------------------------------------------------------
// OALLedInit: from OEMInit, once the mailbox works. Picks the LED and lights
// it (GPIO LEDs; the firmware's LED is already lit).
//
void OALLedInit(void)
{
    DWORD adwRev[1] = { 0 };
    DWORD dwKind, dwPin;
    BOOL fActiveLow;
    BOOL fSetOk;
    volatile DWORD *pFsel;
    DWORD dwShift;

    if (g_p2835Regs == 0)
        return;

    if (!OALMailboxPropertyTag(LED_PROPTAG_GET_BOARD_REV, adwRev, 1))
    {
        OALLogSerial(L"[OAL] Status LED: board revision query failed, no LED\r\n");
        return;
    }
    if (!LedForRevision(adwRev[0], &dwKind, &dwPin, &fActiveLow))
    {
        OALLogSerial(L"[OAL] Status LED: board revision %08X has no known LED\r\n", adwRev[0]);
        return;
    }

    g_dwLedPin = dwPin;
    g_fLedActiveLow = fActiveLow;

    if (dwKind == RASPI_LED_GPIO)
    {
        pFsel = (volatile DWORD *)(g_p2835Regs + GPIO_BASEOFF + GPFSEL0_OFFSET + (dwPin / 10) * 4);
        dwShift = (dwPin % 10) * 3;
        *pFsel = (*pFsel & ~(7 << dwShift)) | (GPIO_FSEL_OUTPUT << dwShift);
        g_dwLedKind = RASPI_LED_GPIO;
        LedGpioWrite(TRUE);
        g_fLedOn = TRUE;
        OALLogSerial(L"[OAL] Status LED: board rev %08X, GPIO%d%s, lit\r\n",
            adwRev[0], dwPin, fActiveLow ? L" (active low)" : L"");
    }
    else
    {
        // Lit until statusled.dll blinks it (the firmware leaves it off).
        g_dwLedKind = RASPI_LED_FIRMWARE;
        g_fLedOn = TRUE;
        fSetOk = LedFirmwareWrite(TRUE);
        OALLogSerial(L"[OAL] Status LED: board rev %08X, firmware GPIO %d, lit\r\n", adwRev[0], dwPin);
        if (!fSetOk)
            OALLogSerial(L"[OAL] Status LED: ***set failed***, answer %08X %08X %08X\r\n",
                g_adwPropLastAnswer[0], g_adwPropLastAnswer[1], g_adwPropLastAnswer[2]);
    }
}

//------------------------------------------------------------------------------
// OALLedTick: from the 1 ms tick ISR (core 0) with the new tick count.
//
void OALLedTick(DWORD dwMs)
{
    if (g_dwLedKind != RASPI_LED_GPIO)
        return;
    if (g_dwLedNextMs == 0)
    {
        // First tick after OALLedInit lit it: keep it lit for a period.
        g_dwLedNextMs = dwMs + LED_TOGGLE_MS;
        return;
    }
    if ((LONG)(dwMs - g_dwLedNextMs) < 0)
        return;

    g_dwLedNextMs = dwMs + LED_TOGGLE_MS;
    g_fLedOn = !g_fLedOn;
    LedGpioWrite(g_fLedOn);
}

//------------------------------------------------------------------------------
// OALLedWriteGpio: OEMWriteDebugLED (debug.c).
//
void OALLedWriteGpio(BOOL fOn)
{
    LedGpioWrite(fOn);
}

//------------------------------------------------------------------------------
// OALIoCtlHalStatusLed: IOCTL_HAL_MY_STATUS_LED (raspi_ioctl.h).
//
BOOL OALIoCtlHalStatusLed(UINT32 code, VOID *pInpBuffer, UINT32 inpSize,
                          VOID *pOutBuffer, UINT32 outSize, UINT32 *pOutSize)
{
    RASPI_STATUS_LED_REQ *pReq = (RASPI_STATUS_LED_REQ *)pInpBuffer;

    UNREFERENCED_PARAMETER(code);

    if (pOutSize != NULL)
        *pOutSize = 0;
    if (pReq == NULL || inpSize < sizeof(*pReq))
    {
        NKSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    switch (pReq->dwCommand)
    {
    case RASPI_STATUS_LED_GET_INFO:
        if (pOutBuffer == NULL || outSize < sizeof(DWORD))
        {
            NKSetLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        *(DWORD *)pOutBuffer = g_dwLedKind;
        if (pOutSize != NULL)
            *pOutSize = sizeof(DWORD);
        return TRUE;

    case RASPI_STATUS_LED_SET:
        if (g_dwLedKind == RASPI_LED_FIRMWARE)
        {
            if (LedFirmwareWrite(pReq->dwOn != 0))
                return TRUE;
            NKSetLastError(ERROR_GEN_FAILURE);
            return FALSE;
        }
        if (g_dwLedKind == RASPI_LED_GPIO)
        {
            LedGpioWrite(pReq->dwOn != 0);
            return TRUE;
        }
        NKSetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;

    default:
        NKSetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
}
