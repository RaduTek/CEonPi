//
// cmdline.c - options from cmdline.txt (docs\automation.md)
//
// The firmware reads cmdline.txt from where it loads the kernel (SD card or
// network boot server) and hands it out with the property tag "get command
// line". It may add options of its own, for Linux. Ours start with "ce.":
//
//   ce.resetreg=system   delete the system registry hive (HKLM) at this boot
//   ce.resetreg=all      the user hives (HKCU) too; CE then also deletes the
//                        user profile folders with all their files
//
// See OALIoCtlHalGetHiveCleanFlag (ioctl.c) for the use. The file is read at
// every boot: on an SD card the option works until it is taken out again.
//

#include <windows.h>
#include <oemglobal.h>
#include <nkintr.h>
#include <oal.h>
#include <bsp.h>
#include <image_cfg.h>

#define RASPI_PROPTAG_GET_CMDLINE   0x00050001
#define CMDLINE_WORDS               512         // 2 KB

extern BOOL OALMailboxPropertyTag(DWORD dwTag, DWORD *pdwValues, DWORD nWords);
extern DWORD g_adwPropLastAnswer[3];            // ioctl.c

// One word more than the firmware may fill: always ends with a NUL
static DWORD g_adwCmdLine[CMDLINE_WORDS + 1];

static BOOL IsSeparator(char ch)
{
	return (ch == ' ') || (ch == '\t') || (ch == '\r') || (ch == '\n');
}

//------------------------------------------------------------------------------
// OALCmdLineInit: called by OEMInit, before the scheduler runs. Logs our own
// options only: a log line is cut at 128 characters.
//
void OALCmdLineInit(void)
{
	const char *psz = (const char *)g_adwCmdLine;
	WCHAR wsz[64];
	DWORD cb, i;

	if (!OALMailboxPropertyTag(RASPI_PROPTAG_GET_CMDLINE, g_adwCmdLine, CMDLINE_WORDS))
	{
		OALLogSerial(L"[OAL] Command line: not available (%08X %08X)\r\n",
			g_adwPropLastAnswer[0], g_adwPropLastAnswer[1]);
		g_adwCmdLine[0] = 0;
		return;
	}
	g_adwCmdLine[CMDLINE_WORDS] = 0;

	cb = g_adwPropLastAnswer[1] & 0x7FFFFFFF;
	OALLogSerial(L"[OAL] Command line: %d bytes%s\r\n", cb,
		(cb > CMDLINE_WORDS * sizeof(DWORD)) ? L" ***CUT OFF***" : L"");

	while (*psz)
	{
		while (IsSeparator(*psz))
			psz++;
		if ((psz[0] == 'c') && (psz[1] == 'e') && (psz[2] == '.'))
		{
			for (i = 0; (i < 63) && psz[i] && !IsSeparator(psz[i]); i++)
				wsz[i] = (WCHAR)(BYTE)psz[i];
			wsz[i] = 0;
			OALLogSerial(L"[OAL] Command line option: %s\r\n", wsz);
		}
		while (*psz && !IsSeparator(*psz))
			psz++;
	}
}

//------------------------------------------------------------------------------
// OALCmdLineHas: TRUE if the command line has exactly this option.
//
BOOL OALCmdLineHas(const char *pszOption)
{
	const char *psz = (const char *)g_adwCmdLine;
	DWORD i;

	while (*psz)
	{
		while (IsSeparator(*psz))
			psz++;
		for (i = 0; pszOption[i] && (psz[i] == pszOption[i]); i++)
			;
		if ((pszOption[i] == 0) && ((psz[i] == 0) || IsSeparator(psz[i])))
			return TRUE;
		while (*psz && !IsSeparator(*psz))
			psz++;
	}
	return FALSE;
}
