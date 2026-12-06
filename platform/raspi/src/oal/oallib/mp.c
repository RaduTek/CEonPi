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
// Starting a core (raspi2 startup.s RaspiSecondaryStart): the firmware stub
// parks cores 1-3 polling their mailbox 3 (armlocal.h); writing a physical
// entry address there and SEV starts the core at that address with the MMU
// off. It must copy core 0's MMU setup, but ARMv7 does not allow switching
// the MMU on from code whose virtual address differs from its physical one,
// so for that step TTBR0 points to a temporary table (TTBCR.N = 1: 8 KB,
// covering 0-2 GB) with one section that maps the megabyte holding the entry
// code at its physical address. TTBR1 is the kernel's table (2-4 GB), so the
// core can jump to the code's kernel address and switch TTBR0 back.
//
// State (phase M2 of the SMP plan): with BSP_SMP, OEMStartAllCPUs starts
// cores 1-3 one after the other, each runs up to its kernel virtual address,
// reports its MPIDR and parks (WFE loop) without entering the kernel; the
// system runs on one core.
//
#include <windows.h>
#include <pkfuncs.h>
#include <oemglobal.h>
#include <bsp.h>
#include <image_cfg.h>

#ifdef ARM_LOCAL_PA_BASE

#include <armlocal.h>

#define RASPI_MAX_CPUS          4

// Static map (OEMAddrTable.inc): VA 0x80000000 cached / 0xA0000000 uncached
// = physical 0, 512 MB.
#define STATIC_CACHED_BASE      0x80000000
#define STATIC_UNCACHED_OFS     0x20000000
#define STATIC_SIZE             0x20000000

// How long to wait for a core to report (system timer, 1 us counts).
#define CORE_START_TIMEOUT_US   1000000

// Boot block read by the starting cores (offsets: MPB_ in startup.s).
typedef struct
{
    DWORD dwSctlr;          // 0x00 core 0's registers (RaspiMpSaveRegs)
    DWORD dwTtbcr;          // 0x04
    DWORD dwTtbr0;          // 0x08
    DWORD dwTtbr1;          // 0x0C
    DWORD dwDacr;           // 0x10
    DWORD dwPrrr;           // 0x14
    DWORD dwNmrr;           // 0x18
    DWORD dwCpacr;          // 0x1C
    DWORD dwTempTtbr0;      // 0x20 temporary identity table | walk attributes
    DWORD dwReserved[3];    // 0x24
    DWORD adwStage[RASPI_MAX_CPUS];     // 0x30 progress, written by each core
    DWORD adwAlive[RASPI_MAX_CPUS];     // 0x40 MPIDR once running virtual
} RASPI_MP_BOOT;

// startup.s (raspi2)
DWORD RaspiReadMpidr(void);
void RaspiMpSaveRegs(DWORD *pRegs);
void RaspiMpKick(volatile DWORD *pMailbox, DWORD dwEntryPA);
void RaspiSecondaryStart(void);

// timer.c: system timer counter low word (1 MHz).
extern volatile PDWORD pTimerCntLowReg;

// FIXUPVAR: nk.exe:fOalMpEnable in config.bib (IF BSP_SMP). volatile keeps
// the compiler from folding the FALSE default into the code.
const volatile BOOL fOalMpEnable = FALSE;

// Physical address of the boot block; RaspiSecondaryStart reads it with the
// MMU off (cleaned to memory before a core is started).
DWORD g_dwRaspiMpBootPA;

// 8 KB-aligned temporary TTBR0 table followed by the boot block, carved from
// this array (the compiler cannot align statics to 8 KB).
static BYTE g_abMpArea[0x2000 + 0x2000 + sizeof(RASPI_MP_BOOT)];

// ARM local block (uncached static mapping).
static volatile BYTE *g_pArmLocal;

#define ARMLOCAL_REG(off)   (*(volatile DWORD *)(g_pArmLocal + (off)))

static BOOL IsStaticVA(DWORD dwVA)
{
    return (dwVA >= STATIC_CACHED_BASE) && (dwVA < STATIC_CACHED_BASE + STATIC_SIZE);
}

//------------------------------------------------------------------------------
// Builds the temporary table and the boot block. Returns the physical entry
// address of RaspiSecondaryStart, or 0 on an error (logged).
//
static DWORD PrepareBoot(RASPI_MP_BOOT **ppBoot)
{
    DWORD dwArea = ((DWORD)g_abMpArea + 0x1FFF) & ~0x1FFF;
    DWORD *pTempL1 = (DWORD *)dwArea;
    RASPI_MP_BOOT *pBoot = (RASPI_MP_BOOT *)(dwArea + 0x2000);
    DWORD dwEntryVA = (DWORD)RaspiSecondaryStart;
    DWORD dwEntryPA, dwKernelL1PA, dwSection;
    const DWORD *pKernelL1;

    if (!IsStaticVA(dwArea) || !IsStaticVA(dwEntryVA))
    {
        OALLogSerial(L"[SMP] ***ERROR*** boot area %08X or entry %08X outside the static map\r\n",
            dwArea, dwEntryVA);
        return 0;
    }
    dwEntryPA = dwEntryVA - STATIC_CACHED_BASE;

    memset(pTempL1, 0, 0x2000);
    memset(pBoot, 0, sizeof(*pBoot));
    RaspiMpSaveRegs(&pBoot->dwSctlr);

    // The kernel's first-level descriptor for the entry code's static
    // address is a 1 MB section on the same physical megabyte; the same
    // descriptor in the temporary table maps that megabyte at its physical
    // address (VA = PA).
    dwKernelL1PA = pBoot->dwTtbr1 & ~0x3FFF;
    if (dwKernelL1PA >= STATIC_SIZE)
    {
        OALLogSerial(L"[SMP] ***ERROR*** kernel page directory at PA %08X outside the static map\r\n",
            dwKernelL1PA);
        return 0;
    }
    pKernelL1 = (const DWORD *)(dwKernelL1PA + STATIC_CACHED_BASE);
    dwSection = pKernelL1[dwEntryVA >> 20];
    if (((dwSection & 3) != 2) || ((dwSection & 0xFFF00000) != (dwEntryPA & 0xFFF00000)))
    {
        OALLogSerial(L"[SMP] ***ERROR*** unexpected kernel descriptor %08X for VA %08X\r\n",
            dwSection, dwEntryVA);
        return 0;
    }
    pTempL1[dwEntryPA >> 20] = dwSection;
    pBoot->dwTempTtbr0 = (dwArea - STATIC_CACHED_BASE) | (pBoot->dwTtbr0 & 0x7F);

    g_dwRaspiMpBootPA = (DWORD)pBoot - STATIC_CACHED_BASE;

    OALLogSerial(L"[SMP] SCTLR %08X TTBCR %08X TTBR0 %08X TTBR1 %08X DACR %08X CPACR %08X\r\n",
        pBoot->dwSctlr, pBoot->dwTtbcr, pBoot->dwTtbr0, pBoot->dwTtbr1, pBoot->dwDacr, pBoot->dwCpacr);
    OALLogSerial(L"[SMP] entry PA %08X, temp TTBR0 %08X [%u] = %08X, boot block PA %08X\r\n",
        dwEntryPA, pBoot->dwTempTtbr0, dwEntryPA >> 20, dwSection, g_dwRaspiMpBootPA);

    // The starting cores read all of this with the MMU (and caches) off.
    OEMCacheRangeFlush(pTempL1, 0x2000, CACHE_SYNC_DISCARD);
    OEMCacheRangeFlush(pBoot, sizeof(*pBoot), CACHE_SYNC_DISCARD);
    OEMCacheRangeFlush(&g_dwRaspiMpBootPA, sizeof(g_dwRaspiMpBootPA), CACHE_SYNC_DISCARD);

    *ppBoot = pBoot;
    return dwEntryPA;
}

//------------------------------------------------------------------------------
// OEMStartAllCPUs (pfnStartAllCpus): called by the kernel during its
// initialisation (kernel\arm\mdarm.c InitAllOtherCPUs) when fMPEnable is set.
// Must start the other cores at pfnContinue (NKMpStart) and return the number
// of running cores. M2: start cores 1-3 into the parking loop, report, and
// stay on one core.
//
static BOOL OEMStartAllCPUs(PLONG pnCpus, FARPROC pfnContinue)
{
    RASPI_MP_BOOT *pBoot = NULL;
    volatile RASPI_MP_BOOT *pBootU;
    DWORD dwEntryPA;
    DWORD n;

    UNREFERENCED_PARAMETER(pfnContinue);
    *pnCpus = 1;

    OALLogSerial(L"[SMP] OEMStartAllCPUs: MPIDR %08X\r\n", RaspiReadMpidr());

    dwEntryPA = PrepareBoot(&pBoot);
    if ((dwEntryPA == 0) || (pTimerCntLowReg == NULL))
        return FALSE;

    // The cores write their progress with the MMU off or through the
    // uncached view: read it uncached too.
    pBootU = (volatile RASPI_MP_BOOT *)((DWORD)pBoot + STATIC_UNCACHED_OFS);

    for (n = 1; n < RASPI_MAX_CPUS; n++)
    {
        DWORD dwStart, dwWaited;

        RaspiMpKick((volatile DWORD *)(g_pArmLocal + ARMLOCAL_MBOX_SET(n, ARMLOCAL_START_MBOX)), dwEntryPA);

        dwStart = *pTimerCntLowReg;
        do
        {
            dwWaited = *pTimerCntLowReg - dwStart;
            if (pBootU->adwAlive[n] != 0)
                break;
        } while (dwWaited < CORE_START_TIMEOUT_US);

        if (pBootU->adwAlive[n] != 0)
            OALLogSerial(L"[SMP] core %u: running at its kernel address after %u us, MPIDR %08X\r\n",
                n, dwWaited, pBootU->adwAlive[n]);
        else
            OALLogSerial(L"[SMP] core %u: ***TIMEOUT*** after %u us, stage %u, mailbox 3 %08X\r\n",
                n, dwWaited, pBootU->adwStage[n],
                ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, ARMLOCAL_START_MBOX)));
    }

    OALLogSerial(L"[SMP] M2: cores 1-3 parked, running on one core\r\n");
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
