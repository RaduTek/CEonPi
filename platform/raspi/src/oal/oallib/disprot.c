//
// disprot.c - display rotation set in config.txt
//
// The firmware turns the picture itself (display_lcd_rotate for the DSI
// display, display_hdmi_rotate for HDMI) and reports the turned size, so CE
// sees an ordinary portrait or landscape screen. lcd_rotate=2 is a separate
// setting: the DSI panel scans upside down. Touch drivers need the angle to
// follow the picture. No property tag returns it, so OEMInit asks once with
// the firmware's text commands ("vcgencmd get_config <name>") and
// IOCTL_HAL_MY_GET_DISPLAY_ROTATION hands the answer out.
//

#include <windows.h>
#include <oemglobal.h>
#include <nkintr.h>
#include <oal.h>
#include <bsp.h>
#include <image_cfg.h>

#define RASPI_PROPTAG_GENCMD            0x00030080  // error code, text (both ways)
#define RASPI_PROPTAG_GET_DISPLAY_ID    0x00040016  // in: index, out: id
#define GENCMD_WORDS                    33          // error code + 128 characters

extern BOOL OALMailboxPropertyTag(DWORD dwTag, DWORD *pdwValues, DWORD nWords);

static RASPI_DISPLAY_ROTATION g_rotation;

//------------------------------------------------------------------------------
// GetConfig: a number from config.txt. The answer is "name=value", the value
// decimal or 0x hexadecimal. FALSE if the firmware gives no such answer.
//
static BOOL GetConfig(const char *pszName, DWORD *pdwValue)
{
	static const char szCommand[] = "get_config ";
	DWORD adw[GENCMD_WORDS + 1];
	char *psz = (char *)&adw[1];
	DWORD i, n = 0, dwBase = 10, dwDigit, dwValue = 0;

	memset(adw, 0, sizeof(adw));
	for (i = 0; szCommand[i]; i++)
		psz[n++] = szCommand[i];
	for (i = 0; pszName[i]; i++)
		psz[n++] = pszName[i];

	if (!OALMailboxPropertyTag(RASPI_PROPTAG_GENCMD, adw, GENCMD_WORDS))
		return FALSE;
	adw[GENCMD_WORDS] = 0;		// ends the text

	for (i = 0; pszName[i]; i++)
	{
		if (psz[i] != pszName[i])
			return FALSE;
	}
	if (psz[i] != '=')
		return FALSE;
	psz += i + 1;
	if ((psz[0] == '0') && (psz[1] == 'x'))
	{
		dwBase = 16;
		psz += 2;
	}
	for (n = 0; ; n++, psz++)
	{
		if ((*psz >= '0') && (*psz <= '9'))
			dwDigit = *psz - '0';
		else if ((dwBase == 16) && (*psz >= 'a') && (*psz <= 'f'))
			dwDigit = *psz - 'a' + 10;
		else
			break;
		dwValue = dwValue * dwBase + dwDigit;
	}
	if (n == 0)
		return FALSE;
	*pdwValue = dwValue;
	return TRUE;
}

//------------------------------------------------------------------------------
// OALDisplayRotationInit: called by OEMInit, before the scheduler runs.
//
void OALDisplayRotationInit(void)
{
	DWORD dwLcd = 0, dwHdmi = 0, dwBoth = 0, dwPanel = 0, dwId = 0;
	BOOL fLcd, fHdmi, fBoth, fPanel, fId;

	fLcd = GetConfig("display_lcd_rotate", &dwLcd);
	fHdmi = GetConfig("display_hdmi_rotate", &dwHdmi);
	fBoth = GetConfig("display_rotate", &dwBoth);
	fPanel = GetConfig("lcd_rotate", &dwPanel);
	fId = OALMailboxPropertyTag(RASPI_PROPTAG_GET_DISPLAY_ID, &dwId, 1);

	OALLogSerial(L"[OAL] Display %d (%d), rotate: lcd %x (%d) hdmi %x (%d) both %x (%d) panel %x (%d)\r\n",
		dwId, fId, dwLcd, fLcd, dwHdmi, fHdmi, dwBoth, fBoth, dwPanel, fPanel);

	g_rotation.dwDisplay = fId ? dwId : RASPI_DISPLAY_UNKNOWN;
	if (dwId == RASPI_DISPLAY_LCD && fId)
	{
		g_rotation.dwRotation = dwLcd & 3;
		g_rotation.dwPanelRotation = dwPanel & 3;
	}
	else
		g_rotation.dwRotation = dwHdmi & 3;
}

BOOL OALIoCtlHalGetDisplayRotation(UINT32 code, VOID *pInpBuffer, UINT32 inpSize,
								   VOID *pOutBuffer, UINT32 outSize, UINT32 *pOutSize)
{
	UNREFERENCED_PARAMETER(code);
	UNREFERENCED_PARAMETER(pInpBuffer);
	UNREFERENCED_PARAMETER(inpSize);

	if (pOutSize != 0)
		*pOutSize = 0;
	if ((pOutBuffer == 0) || (outSize < sizeof(g_rotation)))
	{
		NKSetLastError(ERROR_INSUFFICIENT_BUFFER);
		return FALSE;
	}
	memcpy(pOutBuffer, &g_rotation, sizeof(g_rotation));
	if (pOutSize != 0)
		*pOutSize = sizeof(g_rotation);
	return TRUE;
}
