//
// pcsample.c - tick PC sampler (diagnostic), CEonPi
//
// The Timer 3 tick ISR (intr.c, every 1 ms) calls OALPcSample with the return
// address of the interrupted code. It stores that PC and the ID of the thread
// that was running in a ring. IOCTL_HAL_MY_GET_PC_SAMPLES (raspi_ioctl.h)
// copies the newest samples out. A statistical profiler that sees every
// thread, including the main thread of a process that is still being created
// (toolhelp does not list it yet). When the CPU idles the PC is in OEMIdle.
//
// Ring: single producer (the ISR), the reader copies without a lock; a sample
// overwritten during the copy only blurs the statistics.
//
#include <windows.h>
#include <kfuncs.h>
#include <oemglobal.h>
#include <nkintr.h>
#include <oal.h>
#include <bsp.h>
#include <image_cfg.h>

static volatile RASPI_PC_SAMPLE g_aPcsRing[RASPI_PC_SAMPLE_RING];
static volatile DWORD g_dwPcsCount;     // written by the ISR only

// Current thread ID as GetCurrentThreadId reads it (kfuncs.h): the kernel
// keeps it in the KData page, which is mapped in kernel mode as well.
#define PCS_CUR_THREAD_ID   (*(volatile DWORD *)(PUserKData + SYSHANDLE_OFFSET + (SH_CURTHREAD * sizeof(HANDLE))))

void OALPcSample(ULONG ra)
{
	DWORD i = g_dwPcsCount & (RASPI_PC_SAMPLE_RING - 1);

	g_aPcsRing[i].dwPc = ra;
	g_aPcsRing[i].dwThreadId = PCS_CUR_THREAD_ID;
	g_dwPcsCount++;
}

// OALIoCtlHalGetPcSamples: IOCTL_HAL_MY_GET_PC_SAMPLES handler (table in ioctl.c).
BOOL OALIoCtlHalGetPcSamples(UINT32 code, VOID *pInpBuffer, UINT32 inpSize,
							 VOID *pOutBuffer, UINT32 outSize, UINT32 *pOutSize)
{
	RASPI_PC_SAMPLES *pOut = (RASPI_PC_SAMPLES *)pOutBuffer;
	DWORD dwCount;
	DWORD nMax;
	DWORD n;
	DWORD i;

	UNREFERENCED_PARAMETER(code);
	UNREFERENCED_PARAMETER(pInpBuffer);
	UNREFERENCED_PARAMETER(inpSize);

	if ((pOut == NULL) || (outSize < RASPI_PC_SAMPLES_HDR))
		return FALSE;

	dwCount = g_dwPcsCount;
	nMax = (outSize - RASPI_PC_SAMPLES_HDR) / sizeof(RASPI_PC_SAMPLE);
	n = dwCount;
	if (n > RASPI_PC_SAMPLE_RING)
		n = RASPI_PC_SAMPLE_RING;
	if (n > nMax)
		n = nMax;

	for (i = 0; i < n; i++)
	{
		DWORD j = (dwCount - n + i) & (RASPI_PC_SAMPLE_RING - 1);
		pOut->aSamples[i].dwPc = g_aPcsRing[j].dwPc;
		pOut->aSamples[i].dwThreadId = g_aPcsRing[j].dwThreadId;
	}
	pOut->dwCount = dwCount;
	pOut->nSamples = n;

	if (pOutSize != NULL)
		*pOutSize = RASPI_PC_SAMPLES_HDR + n * sizeof(RASPI_PC_SAMPLE);
	return TRUE;
}
