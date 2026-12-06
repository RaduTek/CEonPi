//
// sdhcbcm.cpp
//
// BCM2835 PDD for the CE standard SD host controller MDD. See sdhcbcm.h.
//
// The MDD (sdhc*.cpp, a copy of the SDHCBase sources) provides the SHC_*
// stream entry points, the DllEntry, and the CSDHCBase / CSDHCSlotBase engine. This file provides only the
// platform specifics: the synthesized capabilities and the create/destroy
// factory, the SD pin routing and the base clock lookup. Register window
// (PERIPHERAL_PA_BASE + 0x300000), SysIntr (SYSINTR_SDHC) and the timeout clock
// arrive through the device registry key; see files\platform.reg.
//
#include "sdhcbcm.h"
#include <nkintr.h>
#include <pkfuncs.h>
#include <image_cfg.h>
#include <BCM2835.h>

// GPIO function select values and register indexes (DWORDs from GPIO_BASEOFF)
#define SDHCBCM_FSEL_INPUT      0
#define SDHCBCM_FSEL_ALT3       7
#define SDHCBCM_GPPUD           (GPPUD_OFFSET / 4)
#define SDHCBCM_GPPUDCLK1       (GPPUDCLK1_OFFSET / 4)
#define SDHCBCM_GPIO_MAP_SIZE   0xA0

static DWORD
GetPinFunction(volatile DWORD *pGpio, DWORD dwPin)
{
    return (pGpio[dwPin / 10] >> ((dwPin % 10) * 3)) & 7;
}

static VOID
SetPinFunction(volatile DWORD *pGpio, DWORD dwPin, DWORD dwFunc)
{
    DWORD dwShift = (dwPin % 10) * 3;
    pGpio[dwPin / 10] = (pGpio[dwPin / 10] & ~(7 << dwShift)) | (dwFunc << dwShift);
}

// ---------------------------------------------------------------------------
// RouteSdPins
//
// The SD card slot is wired to GPIO48-53 (CLK, CMD, DAT0-3). In ALT3 they go
// to the Arasan eMMC, in ALT0 to the Broadcom SDHOST controller. The Pi 1
// firmware leaves them in ALT3 (verified). Linux on the Pi 3 runs the card on
// the SDHOST and the Arasan on GPIO34-39 (ALT3, the Wi-Fi chip), so the
// firmware may leave other functions there. When GPIO48-53 are not all ALT3:
// pull-ups on CMD and DAT0-3 (none on CLK, as Linux's "mmc" overlay), then
// ALT3. GPIO34-39 in ALT3 would also drive the Arasan's CMD/DAT inputs, so
// they become inputs. Nothing changes on a board where the pins are already
// routed. One line in the debug log shows what was found.
//
static VOID
RouteSdPins()
{
    PHYSICAL_ADDRESS pa;
    volatile DWORD *pGpio;
    DWORD dwPin;
    DWORD adwOld[6], adwWifi[6];
    BOOL fRoute = FALSE;
    BOOL fWifi = FALSE;

    pa.QuadPart = PERIPHERAL_PA_BASE + GPIO_BASEOFF;
    pGpio = (volatile DWORD *)MmMapIoSpace(pa, SDHCBCM_GPIO_MAP_SIZE, FALSE);
    if (pGpio == NULL) {
        RETAILMSG(1, (L"SDHC: cannot map the GPIO registers; SD pins not checked\r\n"));
        return;
    }

    for (dwPin = 0; dwPin < 6; dwPin++) {
        adwOld[dwPin] = GetPinFunction(pGpio, 48 + dwPin);
        if (adwOld[dwPin] != SDHCBCM_FSEL_ALT3) {
            fRoute = TRUE;
        }
        adwWifi[dwPin] = GetPinFunction(pGpio, 34 + dwPin);
        if (adwWifi[dwPin] == SDHCBCM_FSEL_ALT3) {
            fWifi = TRUE;
        }
    }

    if (fWifi) {
        for (dwPin = 34; dwPin <= 39; dwPin++) {
            if (GetPinFunction(pGpio, dwPin) == SDHCBCM_FSEL_ALT3) {
                SetPinFunction(pGpio, dwPin, SDHCBCM_FSEL_INPUT);
            }
        }
    }

    if (fRoute) {
        // Pull-up (GPPUD = 2) on GPIO49-53 (GPPUDCLK1 bits 17-21); the
        // control signal needs 150 cycles of setup and hold around the clock.
        pGpio[SDHCBCM_GPPUD] = 2;
        Sleep(1);
        pGpio[SDHCBCM_GPPUDCLK1] = 0x1F << 17;
        Sleep(1);
        pGpio[SDHCBCM_GPPUD] = 0;
        pGpio[SDHCBCM_GPPUDCLK1] = 0;

        for (dwPin = 48; dwPin <= 53; dwPin++) {
            SetPinFunction(pGpio, dwPin, SDHCBCM_FSEL_ALT3);
        }
    }

    RETAILMSG(1, (L"SDHC: GPIO48-53 function %x%x%x%x%x%x (7 = ALT3)%s, GPIO34-39 %x%x%x%x%x%x%s\r\n",
        adwOld[0], adwOld[1], adwOld[2], adwOld[3], adwOld[4], adwOld[5],
        fRoute ? L", routed to the Arasan" : L"",
        adwWifi[0], adwWifi[1], adwWifi[2], adwWifi[3], adwWifi[4], adwWifi[5],
        fWifi ? L", ALT3 pins set to input" : L""));

    MmUnmapIoSpace((PVOID)pGpio, SDHCBCM_GPIO_MAP_SIZE);
}

// ---------------------------------------------------------------------------
// Register write delay
//
// The Arasan on the BCM2835/7 can lose a register write that comes within
// about two SD clock cycles of the previous one (clock domain crossing;
// documented by the Linux and FreeBSD drivers, which wait after every
// write). At the 781 kHz identification clock two cycles are 2.6 us. The
// MDD's WriteReg (sdhcslot.h) calls SdhcBcmWriteDelay after each write; it
// waits WriteDelayUs (device registry, default 0 = no wait) on the 1 MHz
// system timer.
//
static volatile DWORD *s_pdwTimerClo = NULL;
static DWORD s_dwWriteDelayUs = 0;

extern "C" VOID
SdhcBcmWriteDelay()
{
    DWORD dwStart;

    if (s_dwWriteDelayUs == 0 || s_pdwTimerClo == NULL) {
        return;
    }
    // More than WriteDelayUs ticks: the first tick may come at once.
    dwStart = *s_pdwTimerClo;
    while ((DWORD)(*s_pdwTimerClo - dwStart) <= s_dwWriteDelayUs) {
    }
}

static VOID
SetupWriteDelay(CReg *pregDevice)
{
    PHYSICAL_ADDRESS pa;
    DWORD dwDelay = 0;

    if (pregDevice) {
        dwDelay = pregDevice->ValueDW(SDHCBCM_WRITE_DELAY_KEY, 0);
    }
    if (dwDelay != 0 && s_pdwTimerClo == NULL) {
        // System timer CLO (free-running 1 MHz counter) at offset 4
        pa.QuadPart = PERIPHERAL_PA_BASE + SYSTEM_TIMER_BASEOFF;
        volatile DWORD *pdwTimer = (volatile DWORD *)MmMapIoSpace(pa, 8, FALSE);
        if (pdwTimer != NULL) {
            s_pdwTimerClo = pdwTimer + 1;
        } else {
            dwDelay = 0;
        }
    }
    s_dwWriteDelayUs = dwDelay;
    RETAILMSG(1, (L"SDHC: register write delay %u us\r\n", s_dwWriteDelayUs));
}

// ---------------------------------------------------------------------------
// CSDHCSlotBcm2835::Init
//
BOOL
CSDHCSlotBcm2835::Init(
    DWORD dwSlot,
    volatile BYTE *pbRegisters,
    PSDCARD_HC_CONTEXT pHCDContext,
    DWORD dwSysIntr,
    HANDLE hBusAccess,
    INTERFACE_TYPE interfaceType,
    DWORD dwBusNumber,
    CReg *pregDevice
    )
{
    BOOL fOk;

    RouteSdPins();
    SetupWriteDelay(pregDevice);
    fOk = CSDHCSlotBase::Init(dwSlot, pbRegisters, pHCDContext, dwSysIntr,
        hBusAccess, interfaceType, dwBusNumber, pregDevice);
    return fOk;
}

// ---------------------------------------------------------------------------
// CSDHCSlotBcm2835::DetermineMaxClockRate
//
// The Arasan CAPABILITIES register has no base clock (it reads 0). A
// registry BaseClockFrequency wins (raspi1: 200 MHz, measured on a Pi 1);
// without it the EMMC clock comes from the firmware, as it differs between
// boards and firmware versions.
//
DWORD
CSDHCSlotBcm2835::DetermineMaxClockRate()
{
    DWORD dwRate = 0;
    DWORD dwOut = 0;
    const WCHAR *pszFrom = L"registry";

    if (m_pregDevice) {
        dwRate = m_pregDevice->ValueDW(SDHC_FREQUENCY_KEY, 0);
    }
    if (dwRate == 0) {
        pszFrom = L"firmware";
        if (!KernelIoControl(IOCTL_HAL_MY_GET_EMMC_CLOCK, NULL, 0,
                             &dwRate, sizeof(dwRate), &dwOut)) {
            dwRate = 0;
        }
    }
    if (dwRate == 0) {
        pszFrom = L"MDD default";
        dwRate = CSDHCSlotBase::DetermineMaxClockRate();
    }
    RETAILMSG(1, (L"SDHC: base clock %u Hz (%s)\r\n", dwRate, pszFrom));
    return dwRate;
}


// ---------------------------------------------------------------------------
// CSDHCSlotBcm2835::GetCapabilities
//
// The Arasan eMMC CAPABILITIES register reads 0 on the BCM2835 (verified at
// M0), so synthesize the fields the MDD relies on. ClkFreq / TOFreq are left 0
// because DetermineMaxClockRate / DetermineTimeoutControl take them from the
// registry (BaseClockFrequency / TimeoutClockFrequency) when non-zero, which
// lets us express the real 200 MHz base clock (the 6-bit ClkFreq field maxes
// at 63 MHz). ADMA2 is left 0 so the MDD selects SDMA when DMA is enabled.
//
SSDHC_CAPABILITIES
CSDHCSlotBcm2835::GetCapabilities()
{
    SSDHC_CAPABILITIES caps;

    caps.dw = 0;
    caps.bits.MaxBlockLen = 0;      // 0 => 512-byte maximum block length
    caps.bits.HighSpeed   = 1;      // core supports high speed
    caps.bits.SDMA        = 1;      // single-operation DMA (used in M2+)
    caps.bits.Voltage33   = 1;      // 3.3 V only

    // Registry "DisableHighSpeed"=1: do not advertise high speed, so sdbus
    // never switches the card to 50 MHz and it stays at 25 MHz.
    if (m_pregDevice &&
        m_pregDevice->ValueDW(SDHCBCM_DISABLE_HIGH_SPEED_KEY, 0) != 0) {
        caps.bits.HighSpeed = 0;
    }

    return caps;
}


// ---------------------------------------------------------------------------
// CSDHCSlotBcm2835::SetInterface
//
// The MDD sets HOSTCTL_HIGH_SPEED in Host Control when sdbus has switched the
// card to high speed. On the BCM2835 Arasan that bit must stay clear
// (FreeBSD bcm2835_sdhci.c: SDHCI_QUIRK_DONT_SET_HISPD_BIT); the 50 MHz clock
// is still used. Observed: two older 2 GB / 512 MB cards (SD 1.x, no CMD8
// response) failed the first command after the switch (CMD16, "Timeout
// waiting for CMD Inhibit") with the bit set, while a newer card worked.
//
VOID
CSDHCSlotBcm2835::SetInterface(
    PSD_CARD_INTERFACE_EX pInterface
    )
{
    if (pInterface == NULL) {
        CSDHCSlotBase::SetInterface(pInterface);
        return;
    }

    // Clear the bit only for the MDD call; sdbus keeps its own view.
    DWORD dwHighSpeed = pInterface->InterfaceModeEx.bit.sdHighSpeed;
    pInterface->InterfaceModeEx.bit.sdHighSpeed = 0;
    CSDHCSlotBase::SetInterface(pInterface);
    pInterface->InterfaceModeEx.bit.sdHighSpeed = dwHighSpeed;
}


// ---------------------------------------------------------------------------
// Create/destroy factory. CreateSDHCBcmObject is exported and named by the
// registry "ObjectCreationProc" value.
//
extern "C"
PCSDHCBase
CreateSDHCBcmObject()
{
    return new CSDHCBcm2835;
}

VOID
CSDHCBcm2835::DestroySDHCBcmObject(
    PCSDHCBase pSDHC
    )
{
    if (pSDHC) {
        delete pSDHC;
    }
}
