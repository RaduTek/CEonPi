//
// CEonPi BSP: multi-core support (BCM2836/2837, raspi2 only).
//
// The CE 7 kernel runs on several cores when the OAL sets fMPEnable and the
// MP hooks (oemglobal.h). The switch is fOalMpEnable below, a FIXUPVAR that
// raspi2 files\config.bib sets to 1 with the catalog item "Multi-core (4
// CPUs)" (BSP_SMP); makeimg patches it, so no OAL rebuild is needed to turn
// it on or off. The BCM2835 (raspi1) has one core and no ARM local block:
// there OALMpInit does nothing.
//
// State (phase M1 of the SMP plan): the ARM local block is mapped and, with
// BSP_SMP, OEMStartAllCPUs logs its registers and reports one CPU; cores 1-3
// stay parked in the firmware's ARM stub.
//
#include <windows.h>
#include <pkfuncs.h>
#include <oemglobal.h>
#include <bsp.h>
#include <image_cfg.h>

#ifdef ARM_LOCAL_PA_BASE

#include <armlocal.h>

#define RASPI_MAX_CPUS          4

// startup.s (raspi2): CP15 MPIDR (bits 1:0 = core number).
DWORD RaspiReadMpidr(void);

// FIXUPVAR: nk.exe:fOalMpEnable in config.bib (IF BSP_SMP). volatile keeps
// the compiler from folding the FALSE default into the code.
const volatile BOOL fOalMpEnable = FALSE;

// ARM local block (uncached static mapping).
static volatile BYTE *g_pArmLocal;

#define ARMLOCAL_REG(off)   (*(volatile DWORD *)(g_pArmLocal + (off)))

//------------------------------------------------------------------------------
// OEMStartAllCPUs (pfnStartAllCpus): called by the kernel during its
// initialisation (kernel\arm\mdarm.c InitAllOtherCPUs) when fMPEnable is set.
// Must start the other cores at pfnContinue (NKMpStart) and return the number
// of running cores. M1: report the local block and stay on one core.
//
static BOOL OEMStartAllCPUs(PLONG pnCpus, FARPROC pfnContinue)
{
    DWORD n;

    UNREFERENCED_PARAMETER(pfnContinue);

    OALLogSerial(L"[SMP] OEMStartAllCPUs: MPIDR %08X\r\n", RaspiReadMpidr());
    OALLogSerial(L"[SMP] local block: control %08X, prescaler %08X, GPU IRQ routing %08X\r\n",
        ARMLOCAL_REG(ARMLOCAL_CONTROL), ARMLOCAL_REG(ARMLOCAL_PRESCALER),
        ARMLOCAL_REG(ARMLOCAL_GPU_INT_ROUTING));
    for (n = 0; n < RASPI_MAX_CPUS; n++)
    {
        OALLogSerial(L"[SMP] core %u: mailbox IRQ enable %08X, IRQ source %08X, mailbox 3 %08X\r\n",
            n, ARMLOCAL_REG(ARMLOCAL_MBOX_INT_CTRL(n)), ARMLOCAL_REG(ARMLOCAL_IRQ_SOURCE(n)),
            ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, ARMLOCAL_START_MBOX)));
    }
    OALLogSerial(L"[SMP] M1: cores 1-3 are not started yet, running on one core\r\n");

    *pnCpus = 1;
    return FALSE;
}

//------------------------------------------------------------------------------
// OALMpInit: called from OEMInit. Maps the ARM local block and installs the
// MP hooks when the image has BSP_SMP.
//
void OALMpInit(void)
{
    g_pArmLocal = (volatile BYTE *)NKCreateStaticMapping(ARM_LOCAL_PA_BASE >> 8, ARM_LOCAL_PA_SIZE);
    OALLogSerial(L"[SMP] ARM local block %08X at VA %08X, multi-core %s\r\n",
        ARM_LOCAL_PA_BASE, (DWORD)g_pArmLocal,
        fOalMpEnable ? L"on (BSP_SMP)" : L"off");

    if ((g_pArmLocal == NULL) || !fOalMpEnable)
        return;

    g_pOemGlobal->fMPEnable = TRUE;
    g_pOemGlobal->pfnStartAllCpus = OEMStartAllCPUs;
}

#else // no ARM local block (BCM2835): one core

void OALMpInit(void)
{
}

#endif // ARM_LOCAL_PA_BASE
