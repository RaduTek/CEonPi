//
// Copyright (c) Douglas Boling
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

#include <windows.h>
#include <nkintr.h>
#include <pehdr.h>
#include <romldr.h>
#include "binfilesystem.h"
#include "mailbox.h"
#include "Debugfuncs.h"
#include <image_cfg.h>
#include "video.h"

extern "C" LPVOID NKCreateStaticMapping (DWORD dwPhysBase, DWORD cbSize);

//
// Structure used by video mailbox
//
typedef struct _mailbox_frambuff_struct {
	DWORD	dwWidth;
	DWORD	dwHeight;
	DWORD	dwVirtWidth;
	DWORD	dwVirtHeight;
	DWORD	dwPitch;
	DWORD	dwDepth;
	DWORD	dwXOffset;
	DWORD	dwYOffset;
	BYTE *	pFrameBuff;
	DWORD	dwFrameBuffSize;
} MAILBOXFRAMEBUFFSTRUCT, *PMAILBOXFRAMEBUFFSTRUCT;


typedef void (VIDSETPROC)(HSURF, int, int, int, int, DWORD);
typedef void (VIDCOPYPROC)(HSURF, int, int, int, int, HSURF, int, int);
typedef void (VIDTXTBLTPROC)(HSURF, int, int, int, int, HSURF, int, int, DWORD, DWORD);

typedef struct {
	VIDSETPROC    *pSetBlt;
	VIDCOPYPROC   *pCopyBlt;
	VIDTXTBLTPROC *pTxtBlt;
} VIDBLTPROCSTRUCT, *PVIDBLTPROCSTRUCT;

VIDBLTPROCSTRUCT BltPtrs;

// Structure containing info about the video system
SURFINFO g_vbInfo;

// ARM physical address of the framebuffer (GetVideoSettings): drivers that
// need it (DMA, process mappings) cannot derive it from pBuffer when the
// buffer sits above 512 MB and pBuffer is a dynamic static mapping.
static DWORD s_dwFbPhys = 0;

//BYTE bBuff1[sizeof (MAILBOXFRAMEBUFFSTRUCT)+15];

//----------------------------------------------------------------------------------
// 16 bit Blts
//
void VidSet_16(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, DWORD dwColor);
void VidCopy_16(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				  HSURF hSrc,  int nXSrc, int nYSrc);
void VidTxtBlt_16(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				  HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwForeClr, DWORD dwBkClr);

//----------------------------------------------------------------------------------
// 24 bit Blts
//
void VidSet_24(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, DWORD dwColor);
void VidCopy_24(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				HSURF hSrc,  int nXSrc, int nYSrc);
void VidTxtBlt_24(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY,
				  HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwForeClr, DWORD dwBkClr);

//----------------------------------------------------------------------------------
// 32 bit Blts (0x00RRGGBB per pixel; the top byte is the alpha channel, which
// the framebuffer is set to ignore)
//
void VidSet_32(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, DWORD dwColor);
void VidCopy_32(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY,
				HSURF hSrc,  int nXSrc, int nYSrc);
void VidTxtBlt_32(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY,
				  HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwForeClr, DWORD dwBkClr);

static int AllocFrameBufferProp(int nWidth, int nHeight, int nBitsPerPixel,
				BOOL fVirtualMem, PMAILBOXFRAMEBUFFSTRUCT pFBS);

void VidXBlt_i(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
			 HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwXClr);
//----------------------------------------------------------------------------------
// InitVideoSystem
//
int InitVideoSystem(int nWidth, int nHeight, int nBitsPerPixel, HSURF *phVidFrame, BOOL fVirtualMem)
{
	int nRetryCnt, rc = -1;
	DWORD dwData, dwFill;
	PMAILBOXFRAMEBUFFSTRUCT pFBS;

	//Debug (TEXT("InitVideoSystem++\r\n"));

	// Get a pointer to a safe place to put this structure
	rc = MailboxGetMailboxBuffer (TRUE, (DWORD *)&pFBS, &dwData);

	// 32 bpp: allocated through property tags, which also set the pixel
	// order and alpha mode (the framebuffer channel below cannot). The
	// result lands in the same structure, so the code after the loop is
	// shared.
	nRetryCnt = 200;
	if (nBitsPerPixel == 32)
	{
		pFBS->pFrameBuff = 0;
		for (nRetryCnt = 20; nRetryCnt > 0; nRetryCnt--)
		{
			if (AllocFrameBufferProp (nWidth, nHeight, nBitsPerPixel, fVirtualMem, pFBS) == 0)
				break;
		}
		nRetryCnt = 0;		// skip the framebuffer channel
	}
	while (nRetryCnt > 0)
	{
		pFBS->dwWidth = nWidth;
		pFBS->dwHeight = nHeight;
		pFBS->dwVirtWidth = nWidth;
		pFBS->dwVirtHeight = nHeight;
		pFBS->dwPitch = 0;
		pFBS->dwDepth = nBitsPerPixel;
		pFBS->dwXOffset = 0;
		pFBS->dwYOffset = 0;
		pFBS->pFrameBuff = 0;
		pFBS->dwFrameBuffSize = 0;

		// Send the info to the video subsystem
		rc = MailboxSendMail (0, MAILBOX_CHAN_FRAMEBUFF, (DWORD)pFBS >> 4);
		if (rc == 0)
		{
			// Read back ack from the video subsystem. The data is updated in the existing structure.  
			// The value read is simply a return code.
			rc = MailboxGetMail (0, MAILBOX_CHAN_FRAMEBUFF, &dwData);
			if (rc != 0)
			{
				Debug (TEXT("Read failed\r\n"), nRetryCnt);
			}

			// Only leave if we have a frame buffer.
			if (pFBS->pFrameBuff != 0)
				break;
		}
		else
		{
			Debug (TEXT("Write failed\r\n"), nRetryCnt);
		}
		nRetryCnt--;
	}
	//Debug (TEXT("Framebuff == %x retry cnt %d\r\n"), pFBS->pFrameBuff, nRetryCnt);

	//Debug (TEXT("pFBS->dwWidth = %x (%d)\r\n"), pFBS->dwWidth, pFBS->dwWidth);
	//Debug (TEXT("pFBS->dwHeight = %x (%d)\r\n"), pFBS->dwHeight, pFBS->dwHeight);
	//Debug (TEXT("pFBS->dwVirtWidth = %x\r\n"), pFBS->dwVirtWidth);
	//Debug (TEXT("pFBS->dwVirtHeight = %x\r\n"), pFBS->dwVirtHeight);
	//Debug (TEXT("pFBS->dwPitch = %x\r\n"), pFBS->dwPitch);
	//Debug (TEXT("pFBS->dwDepth = %x\r\n"), pFBS->dwDepth);
	//Debug (TEXT("pFBS->dwXOffset = %x\r\n"), pFBS->dwXOffset);
	//Debug (TEXT("pFBS->dwYOffset = %x\r\n"), pFBS->dwYOffset);
	//Debug (TEXT("pFBS->pFrameBuff = %x\r\n"), pFBS->pFrameBuff);
	//Debug (TEXT("pFBS->dwFrameBuffSize = %x\r\n"), pFBS->dwFrameBuffSize);

	// See if we have a valid frame buffer
	if (pFBS->pFrameBuff != 0)
	{
		//
		// The firmware returns a bus address (0x4xxxxxxx on the BCM2835,
		// 0xCxxxxxxx on the BCM2836/7); bits 31:30 are the alias, the rest
		// is the ARM physical address. In the first 512 MB the uncached
		// OEMAddressTable view (0xA0000000 + pa) is used. A 1 GB board
		// (Pi 2/3) has the VideoCore memory, and so the framebuffer, near
		// the top of its RAM, outside that view: it gets an (uncached)
		// static mapping.
		//
		PVOID pUVA;
		DWORD dwPhysBuff;
		if (fVirtualMem)
		{
			dwPhysBuff = (DWORD)pFBS->pFrameBuff & 0x3fffffff;
			pFBS->pFrameBuff = (PBYTE)dwPhysBuff;
			if (dwPhysBuff + pFBS->dwFrameBuffSize <= 0x20000000)
				pUVA = (PBYTE)(dwPhysBuff | 0xA0000000);
			else
				pUVA = NKCreateStaticMapping (dwPhysBuff >> 8, pFBS->dwFrameBuffSize);
			Debug (TEXT("Video: framebuffer pa %x size %x va %x\r\n"), dwPhysBuff, pFBS->dwFrameBuffSize, pUVA);
			if (pUVA == 0)
				return -1;

			//Debug (TEXT("pFrameBuff      virt:%x phys:%x  size:%d\r\n"), pUVA, pFBS->pFrameBuff, pFBS->dwFrameBuffSize);
			//Debug (TEXT("pFrameBuff end  virt:%x phys:%x\r\n"), (DWORD)pUVA+pFBS->dwFrameBuffSize, (DWORD)pFBS->pFrameBuff+pFBS->dwFrameBuffSize);

			g_vbInfo.wID = 'SF';
			g_vbInfo.nWidth = pFBS->dwWidth;
			g_vbInfo.nHeight = pFBS->dwHeight;
			g_vbInfo.nBitsPerPixel = pFBS->dwDepth;
			g_vbInfo.dwStride = pFBS->dwPitch;
			s_dwFbPhys = dwPhysBuff;
			g_vbInfo.pBuffer = (PBYTE)pUVA;
			g_vbInfo.dwVidBuffSize = pFBS->dwFrameBuffSize;

		}
		else
		{
			g_vbInfo.wID = 'SF';
			g_vbInfo.nWidth = pFBS->dwWidth;
			g_vbInfo.nHeight = pFBS->dwHeight;
			g_vbInfo.nBitsPerPixel = pFBS->dwDepth;
			g_vbInfo.dwStride = pFBS->dwPitch;
			g_vbInfo.pBuffer = pFBS->pFrameBuff;
			s_dwFbPhys = (DWORD)pFBS->pFrameBuff & 0x3fffffff;
			g_vbInfo.dwVidBuffSize = pFBS->dwFrameBuffSize;
		}

		// Return the frame buffer info as a 'surface'.
		*phVidFrame = (HSURF)&g_vbInfo;

		switch (g_vbInfo.nBitsPerPixel)
		{
		case 32:
			BltPtrs.pSetBlt = &VidSet_32;
			BltPtrs.pCopyBlt = &VidCopy_32;
			BltPtrs.pTxtBlt = &VidTxtBlt_32;
			dwFill = 0;		// black (boot splash background)
			break;
		case 24:
			BltPtrs.pSetBlt = &VidSet_24;
			BltPtrs.pCopyBlt = &VidCopy_24;
			BltPtrs.pTxtBlt = &VidTxtBlt_24;
			dwFill = 0;		// black (boot splash background)
			break;
		case 16:
			BltPtrs.pSetBlt = &VidSet_16;
			BltPtrs.pCopyBlt = &VidCopy_16;
			BltPtrs.pTxtBlt = &VidTxtBlt_16;
			dwFill = 0;		// black (boot splash background)
			break;
		default:
			Debug (TEXT("***** ERROR ***** Unsupported pixel depth %d (0x%x)\r\n"), g_vbInfo.nBitsPerPixel, g_vbInfo.nBitsPerPixel);

		}

		// Clear the screen
		VidSet((HSURF)&g_vbInfo, 0, 0, g_vbInfo.nWidth, g_vbInfo.nHeight, dwFill);
		rc = 0;
	}
	else
	{
		Debug (TEXT("***** ERROR ***** Failed to get frame buffer pointer! Is the video monitor attached?\r\n"), rc);
	}

	//Debug (TEXT("InitVideoSystem-- rc=%d\r\n"), rc);
	return rc;
}

//----------------------------------------------------------------------------------
// GetBootDisplaySize - Asks the VideoCore for the physical display size
// (property tag 0x00040003, "get physical display width/height": the HDMI mode
// from EDID or config.txt). Falls back to VID_WIDTH x VID_HEIGHT.
//
// This runs from OEMInitDebugSerial, before OEMInit has set up the cache
// globals OEMCacheRangeFlush needs, so OALMailboxPropertyTag (ioctl.c) cannot
// be used. Instead the request is built through the uncached view of RAM
// (0xA0000000 + pa) and handed to the VideoCore as the uncached bus alias
// (0xC0000000 + pa), so no cache maintenance is needed. Offset 0x2800 keeps
// it off the cache lines of the 0x2000 buffer the other mailbox users reach
// through the cached view.
//
#define VIDPROP_BUFF_PA				0x00002800
#define VIDPROP_BUS_UNCACHED		0xC0000000
#define VIDPROP_TAG_GET_PHYS_WH		0x00040003
#define VIDPROP_RESPONSE_OK			0x80000000
#define VIDPROP_MAX_DIM				4096

void GetBootDisplaySize(BOOL fVirtualMem, int *pnWidth, int *pnHeight)
{
	volatile DWORD *pBuff;
	DWORD dwResp = 0;
	DWORD dwW = 0, dwH = 0;
	int rc;

	if (fVirtualMem)
		pBuff = (volatile DWORD *)(0xA0000000 | VIDPROP_BUFF_PA);
	else
		pBuff = (volatile DWORD *)VIDPROP_BUFF_PA;

	// [0] buffer size, [1] request code, [2] tag, [3] value size,
	// [4] tag request code, [5] width, [6] height, [7] end tag
	pBuff[0] = 8 * sizeof(DWORD);
	pBuff[1] = 0;
	pBuff[2] = VIDPROP_TAG_GET_PHYS_WH;
	pBuff[3] = 2 * sizeof(DWORD);
	pBuff[4] = 0;
	pBuff[5] = 0;
	pBuff[6] = 0;
	pBuff[7] = 0;

	rc = MailboxSendMail (0, MAILBOX_CHAN_PROPARM2VC, (VIDPROP_BUS_UNCACHED | VIDPROP_BUFF_PA) >> 4);
	if (rc == 0)
		rc = MailboxGetMail (0, MAILBOX_CHAN_PROPARM2VC, &dwResp);

	if ((rc == 0) && (pBuff[1] == VIDPROP_RESPONSE_OK) && (pBuff[4] & VIDPROP_RESPONSE_OK))
	{
		dwW = pBuff[5];
		dwH = pBuff[6];
	}

	if ((dwW == 0) || (dwH == 0) || (dwW > VIDPROP_MAX_DIM) || (dwH > VIDPROP_MAX_DIM))
	{
		*pnWidth = VID_WIDTH;
		*pnHeight = VID_HEIGHT;
		Debug (TEXT("Video: size query failed (rc %d resp %x w %d h %d), using %dx%d\r\n"),
		       rc, pBuff[1], dwW, dwH, *pnWidth, *pnHeight);
	}
	else
	{
		*pnWidth = (int)dwW;
		*pnHeight = (int)dwH;
		Debug (TEXT("Video: firmware display %dx%d\r\n"), *pnWidth, *pnHeight);
	}
}

//----------------------------------------------------------------------------------
// GetBootClockRate - Asks the VideoCore for the current rate of one of its
// clocks (property tag 0x00030002, "get clock rate"; clock id 2 = UART). Same
// uncached buffer and bus alias as GetBootDisplaySize, so it works from
// OEMInitDebugSerial. Returns the rate in Hz, or 0 if the query failed.
//
#define VIDPROP_TAG_GET_CLOCK_RATE	0x00030002

DWORD GetBootClockRate(BOOL fVirtualMem, DWORD dwClockId)
{
	volatile DWORD *pBuff;
	DWORD dwResp = 0;
	int rc;

	if (fVirtualMem)
		pBuff = (volatile DWORD *)(0xA0000000 | VIDPROP_BUFF_PA);
	else
		pBuff = (volatile DWORD *)VIDPROP_BUFF_PA;

	// [0] buffer size, [1] request code, [2] tag, [3] value size,
	// [4] tag request code, [5] clock id, [6] rate, [7] end tag
	pBuff[0] = 8 * sizeof(DWORD);
	pBuff[1] = 0;
	pBuff[2] = VIDPROP_TAG_GET_CLOCK_RATE;
	pBuff[3] = 2 * sizeof(DWORD);
	pBuff[4] = 0;
	pBuff[5] = dwClockId;
	pBuff[6] = 0;
	pBuff[7] = 0;

	rc = MailboxSendMail (0, MAILBOX_CHAN_PROPARM2VC, (VIDPROP_BUS_UNCACHED | VIDPROP_BUFF_PA) >> 4);
	if (rc == 0)
		rc = MailboxGetMail (0, MAILBOX_CHAN_PROPARM2VC, &dwResp);

	if ((rc == 0) && (pBuff[1] == VIDPROP_RESPONSE_OK) && (pBuff[4] & VIDPROP_RESPONSE_OK) &&
		(pBuff[5] == dwClockId))
		return pBuff[6];

	return 0;
}
// ---------------------------------------------------------------------------
// AllocFrameBufferProp - Allocates the framebuffer with one property message
// (32 bpp desktop, BSP_VID32): set physical and virtual size, depth, pixel
// order and alpha mode 2 (alpha ignored, so GDI's zero top byte does not
// matter), then allocate the buffer and read the pitch. Pixel order: the
// desktop must be 0x00RRGGBB in memory (bytes B, G, R, A: GDI, DIBs, XAML).
// Verified 2026-11-29 (Pi 1 Model B): order 1, documented as "RGB", shows red
// and blue swapped (the firmware's naming is inverted), so 0 is used. Tag ids
// and values are from the firmware's mailbox property interface
// documentation; the alpha mode meaning is not verified yet. Same uncached buffer and bus alias as
// GetBootDisplaySize (runs before the cache globals exist). Fills pFBS like
// the framebuffer channel does. Returns 0 when a buffer was allocated.
//
#define VIDPROP_TAG_SET_PHYS_WH		0x00048003
#define VIDPROP_TAG_SET_VIRT_WH		0x00048004
#define VIDPROP_TAG_SET_DEPTH		0x00048005
#define VIDPROP_TAG_SET_PIXEL_ORDER	0x00048006
#define VIDPROP_TAG_SET_ALPHA_MODE	0x00048007
#define VIDPROP_TAG_ALLOCATE		0x00040001
#define VIDPROP_TAG_GET_PITCH		0x00040008
#define VIDPROP_PIXEL_ORDER_RGB		0		// "BGR" in the firmware docs, see above
// Alpha mode: 0 = alpha enabled with 0 = opaque (docs), 1 = reversed
// (refused when set at run time), 2 = ignored. vc4disp's fb alpha probe
// (2026-11-29, Pi 1 Model B) found no visible difference between 0 and 2,
// whether allocated with them or switched at run time: a plane below the
// framebuffer never showed through any pixel. So the legacy framebuffer
// cannot reveal a video plane under it; 2 is kept.
#define VIDPROP_ALPHA_IGNORED		2
#define VIDPROP_ALLOC_WORDS			34

static int AllocFrameBufferProp(int nWidth, int nHeight, int nBitsPerPixel,
				BOOL fVirtualMem, PMAILBOXFRAMEBUFFSTRUCT pFBS)
{
	volatile DWORD *pBuff;
	DWORD dwResp = 0;
	int rc, i;

	if (fVirtualMem)
		pBuff = (volatile DWORD *)(0xA0000000 | VIDPROP_BUFF_PA);
	else
		pBuff = (volatile DWORD *)VIDPROP_BUFF_PA;

	for (i = 0; i < VIDPROP_ALLOC_WORDS; i++)
		pBuff[i] = 0;

	// [0] buffer size, [1] request code, then the tags (id, value size,
	// request/response code, values), then the end tag
	pBuff[0]  = VIDPROP_ALLOC_WORDS * sizeof(DWORD);
	pBuff[2]  = VIDPROP_TAG_SET_PHYS_WH;	pBuff[3]  = 8;	pBuff[5]  = nWidth;	pBuff[6]  = nHeight;
	pBuff[7]  = VIDPROP_TAG_SET_VIRT_WH;	pBuff[8]  = 8;	pBuff[10] = nWidth;	pBuff[11] = nHeight;
	pBuff[12] = VIDPROP_TAG_SET_DEPTH;		pBuff[13] = 4;	pBuff[15] = nBitsPerPixel;
	pBuff[16] = VIDPROP_TAG_SET_PIXEL_ORDER;pBuff[17] = 4;	pBuff[19] = VIDPROP_PIXEL_ORDER_RGB;
	pBuff[20] = VIDPROP_TAG_SET_ALPHA_MODE;	pBuff[21] = 4;	pBuff[23] = VIDPROP_ALPHA_IGNORED;
	pBuff[24] = VIDPROP_TAG_ALLOCATE;		pBuff[25] = 8;	pBuff[27] = 16;		// alignment in, base out
	pBuff[29] = VIDPROP_TAG_GET_PITCH;		pBuff[30] = 4;
	pBuff[33] = 0;							// end tag

	rc = MailboxSendMail (0, MAILBOX_CHAN_PROPARM2VC, (VIDPROP_BUS_UNCACHED | VIDPROP_BUFF_PA) >> 4);
	if (rc == 0)
		rc = MailboxGetMail (0, MAILBOX_CHAN_PROPARM2VC, &dwResp);

	if ((rc != 0) || (pBuff[1] != VIDPROP_RESPONSE_OK) || (pBuff[27] == 0))
	{
		Debug (TEXT("Video: 32 bpp allocation failed (rc %d resp %x base %x)\r\n"),
		       rc, pBuff[1], pBuff[27]);
		return -1;
	}

	pFBS->dwWidth = pBuff[5];
	pFBS->dwHeight = pBuff[6];
	pFBS->dwVirtWidth = pBuff[10];
	pFBS->dwVirtHeight = pBuff[11];
	pFBS->dwDepth = pBuff[15];
	pFBS->dwXOffset = 0;
	pFBS->dwYOffset = 0;
	pFBS->pFrameBuff = (BYTE *)pBuff[27];
	pFBS->dwFrameBuffSize = pBuff[28];
	pFBS->dwPitch = pBuff[32];

	Debug (TEXT("Video: %dx%d %d bpp pitch %d, pixel order %d, alpha mode %d, fb %x size %x\r\n"),
	       pBuff[5], pBuff[6], pBuff[15], pBuff[32], pBuff[19], pBuff[23], pBuff[27], pBuff[28]);
	return 0;
}

// ---------------------------------------------------------------------------
// GetVideoSettings
//
// This function returns the video settings. It's called by a HAL IOCTL
// call when the vidoe driver loads.
//
BOOL GetVideoSettings (PMYDISPLAYSETTTNGS pSettings) 
{
    BOOL rc = FALSE;

	//Debug (L"GetVideoSettings++\r\n");
	if (g_vbInfo.nWidth != 0)
	{
		pSettings->nWidth = g_vbInfo.nWidth;
		pSettings->nHeight = g_vbInfo.nHeight;
		pSettings->nBitsPerPixel = g_vbInfo.nBitsPerPixel;
		pSettings->dwStride = g_vbInfo.dwStride;
		pSettings->pFrameBuffer = g_vbInfo.pBuffer;
		pSettings->dwPhysFrameBuffer = s_dwFbPhys;
		pSettings->dwFBSize = g_vbInfo.dwVidBuffSize;
		if (g_vbInfo.nBitsPerPixel == 32)
		{
			// 0xAARRGGBB (AllocFrameBufferProp's pixel order)
			pSettings->dwColorMaskRed =   0x00ff0000;
			pSettings->dwColorMaskGreen = 0x0000ff00;
			pSettings->dwColorMaskBlue =  0x000000ff;
			pSettings->dwColorMaskAlpha = 0;
		}
		else if (g_vbInfo.nBitsPerPixel == 24)
		{
			pSettings->dwColorMaskRed = 0xff000000;
			pSettings->dwColorMaskGreen = 0x00ff0000;
			pSettings->dwColorMaskBlue = 0x0000ff00;
			pSettings->dwColorMaskAlpha = 0;
		}
		else if (g_vbInfo.nBitsPerPixel == 16)
		{
			//pSettings->dwColorMaskRed =   0x0000f800;
			//pSettings->dwColorMaskGreen = 0x000007e0;
			//pSettings->dwColorMaskBlue =  0x0000001f;

			pSettings->dwColorMaskRed =   0x0000f800;
			pSettings->dwColorMaskGreen = 0x000007e0;
			pSettings->dwColorMaskBlue =  0x0000001f;
			pSettings->dwColorMaskAlpha = 0;
		}
		rc = TRUE;
	} else
		Debug (L"Error calling GetVideoSettings. Video not initialized yet.\r\n", rc);

	//Debug (L"GetVideoSettings-- rc:%d\r\n", rc);
	return rc;
}


//==================================================================================
// Generic simple blits
//==================================================================================
//----------------------------------------------------------------------------------
// VidSet - Simple setblt. 
//
void VidSet(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, DWORD dwColor)
{
	(BltPtrs.pSetBlt)(hDest, nXDest, nYDest, nCX, nCY, dwColor);
}

//----------------------------------------------------------------------------------
// VidCopy - Simple copyblt.  
//
void VidCopy(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
			 HSURF hSrc,  int nXSrc, int nYSrc)
{
	(BltPtrs.pCopyBlt)(hDest, nXDest, nYDest, nCX, nCY, hSrc, nXSrc, nYSrc);
	//VidCopy_16(hDest, nXDest, nYDest, nCX, nCY, hSrc, nXSrc, nYSrc);
}

//----------------------------------------------------------------------------------
// VidTxtBlt - provides foreground/background colors for fonts
//
void VidTxtBlt(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
			   HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwForeClr, DWORD dwBkClr)
{
	(BltPtrs.pTxtBlt)(hDest, nXDest, nYDest, nCX, nCY, hSrc, nXSrc, nYSrc, dwForeClr, dwBkClr);
	//VidTxtBlt_16(hDest, nXDest, nYDest, nCX, nCY, hSrc, nXSrc, nYSrc);
}

//----------------------------------------------------------------------------------
// VidTxtBlt - Slower copyblt that understands bitmaps
//
void VidXBlt(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
			 HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwXClr)
{
	VidXBlt_i(hDest, nXDest, nYDest, nCX, nCY, hSrc, nXSrc, nYSrc, dwXClr);
}

//==================================================================================
// 16 bit simple blits
//==================================================================================
//----------------------------------------------------------------------------------
// VidSet_16 - Simple setblt.  Assumes we're writing to the frame buffer
//
void VidSet_16(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, DWORD dwColor)
{
	int i, j;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;

	BYTE *pFB = pDestSurf->pBuffer;
	BYTE *pDestRow;

	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);

	//Debug (TEXT("VidSet_16++ hDest:%08x x=%d y=%d cx=%d cy=%d pdst=%x ColStart %x\r\n"), 
	//       hDest, nXDest, nYDest, nCX, nCY, pDestSurf->pBuffer, pDColStart);

	// For each row
	for (i = nYDest; i < (int)nCY + nYDest; i++)
	{
		// Each col
		pDestRow = pDColStart + ((DWORD)i * pDestSurf->dwStride);
		//Debug (TEXT("r:%d pDestRow=%x \r\n"), i, pDestRow);
		
		for (j = nXDest; j < (int)nCX + nXDest; j++)
		{
			*(WORD *)pDestRow = (WORD)dwColor;
			pDestRow += 2;
		}
	}
	return;
}
//----------------------------------------------------------------------------------
// VidCopy_16 - Simple copyblt.  
//
//
void VidCopy_16(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				HSURF hSrc,  int nXSrc, int nYSrc)
{
	int i, j, k;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;
	BYTE *pDestRow, *pSrcRow;

	// Compute starting column offset
	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);
	PBYTE pSColStart = pSrcSurf->pBuffer +  (nXSrc *  pSrcSurf->nBitsPerPixel/8);

	//Debug (TEXT("VidCopy_16++ x=%d y=%d cx=%d cy=%d pSrc=%x %d %d pD=%x pS=%x\r\n"), nXDest, nYDest, nCX, nCY, pSrcSurf->pBuffer, 
	//       nXSrc, nYSrc, pDColStart, pSColStart);

	int nWidth = nXDest + nCX;
	// See if src and dest start on both even or odd pixels
	if (((nXDest & 1) ^ (nXSrc & 1)) == 0)
	{
		int nBlk = nWidth / 2;
		int nRem = nWidth % 2;
		// If we have an odd start and even blocks, we need to dec blks by 1 since singles are on both ends
		if (((nBlk % 2) == 0) && (nXDest & 1))
			nBlk--;

		// Process the copy mostly with DWORD copies
		for (i = nYDest, k = nYSrc; i < (int)nYDest + nCY; i++, k++)
		{
			// Each col
			pDestRow = pDColStart + ((DWORD)i * pDestSurf->dwStride);
			pSrcRow =  pSColStart + ((DWORD)k * pSrcSurf->dwStride);

			// See if starting on an odd pixel
			if (nXDest & 1)
			{
				*((WORD *)pDestRow) = *((WORD *)pSrcRow);
				pDestRow += 2;
				pSrcRow += 2;
				nRem--;
			}
			// Copy bulk of row with DWORDS
			for (j = 0; j < nBlk; j++)
			{
				*((DWORD *)pDestRow) = *((DWORD *)pSrcRow);
				pDestRow += 4;
				pSrcRow += 4;
			}
			// If started even but odd rows, copy last pixel
			if (nRem)
			{
				*((WORD *)pDestRow) = *((WORD *)pSrcRow);
			}
		}
	}
	else
	{
		// simple and slow case, copy each pixel individually
		for (i = nYDest, k = nYSrc; i < (int)nYDest + nCY; i++, k++)
		{
			// Each col
			pDestRow = pDColStart + ((DWORD)i * pDestSurf->dwStride);
			pSrcRow =  pSColStart + ((DWORD)k * pSrcSurf->dwStride);

			//Debug (TEXT("%d %d dst:%x src:%x\r\n"), i, k, pDestRow, pSrcRow);

			for (j = nXDest; j < nWidth; j++)
			{
				*((WORD *)pDestRow) = *((WORD *)pSrcRow);
				pDestRow += 2;
				pSrcRow += 2;
			}
		}
	}
	return;
}
//----------------------------------------------------------------------------------
// VidTxtBlt_16 - Converts the source (font) bitmap into a font. The font pixels 
// are considered monochrome whatever the bit count for the BMP. The font bmp
// has a white background and black letters.
//
void VidTxtBlt_16(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				  HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwForeClr, DWORD dwBkClr)
{
	int i, j, k;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;
	int nBytesPerPixel;

	nBytesPerPixel = pSrcSurf->nBitsPerPixel/8;

	//Debug (TEXT("VidTxtBlt_16++ x=%d y=%d cx=%d cy=%d pSrc=%x %d %d \r\n"), nXDest, nYDest, nCX, nCY, pSrcSurf->pBuffer, nXSrc, nYSrc);

	BYTE *pDestBuff = pDestSurf->pBuffer;
	BYTE *pDestRow, *pSrcRow;

	// Compute starting column offset
	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);
	PBYTE pSColStart = pSrcSurf->pBuffer +  (nXSrc *  pSrcSurf->nBitsPerPixel/8);

	for (i = nYDest, k = nYSrc; i < (int)nYDest + nCY; i++, k++)
	{
		// Each col
		pDestRow = pDColStart + ((DWORD)i * pDestSurf->dwStride);
		pSrcRow =  pSColStart + ((DWORD)k * pSrcSurf->dwStride);

		//Debug (TEXT("%d %d dst:%x src:%x\r\n"), i, k, pDestRow, pSrcRow);

		for (j = nXDest; j < (int)nXDest + nCX; j++)
		{
			// Look at 1st byte of font pixel for B/W
			if (*pSrcRow == 0)
				*((WORD *)pDestRow) = (WORD)dwForeClr;
			else
				*((WORD *)pDestRow) = (WORD)dwBkClr;

			pDestRow += 2;
			pSrcRow += nBytesPerPixel;
		}
	}
	return;
}

//==================================================================================
// 24 bit simple blits
//==================================================================================
//----------------------------------------------------------------------------------
// VidSet_24 - Simple setblt.  Assumes we're writing to the frame buffer
//
void VidSet_24(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, DWORD dwColor)
{
	int i, j;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;

	BYTE *pFB = pDestSurf->pBuffer;
	BYTE *pDestRow, R, G, B;

	Debug (TEXT("VidSet_24++ x=%d y=%d cx=%d cy=%d clr=%x\r\n"), nXDest, nYDest, nCX, nCY, dwColor);

	R = dwColor & 0xff;
	G = (dwColor >> 8) & 0xff;
	B = (dwColor >> 16) & 0xff;

	Debug (TEXT("pbuff=%x stride=%x clr=%x.%x.%x\r\n"), pFB, pDestSurf->dwStride, R, G, B);

	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);
	// For each row
	for (i = nYDest; i < (int)nCY + nYDest; i++)
	{
		// Each col
		pDestRow = pDColStart + ((DWORD)i * pDestSurf->dwStride);
		
		for (j = nXDest; j < (int)nCX + nXDest; j++)
		{
			*pDestRow++ = R;
			*pDestRow++ = G;
			*pDestRow++ = B;
		}
	}
	return;
}

//----------------------------------------------------------------------------------
// VidCopy_24 - Simple copyblt.  This assumes that the src surface is the same
// format as the destination and that the destination is the frame buffer.
//
//
void VidCopy_24(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				HSURF hSrc,  int nXSrc, int nYSrc)
{
	int d, j, s;
	//PBITMAPFILEHEADER pbmfh;
	//PBITMAPINFOHEADER pbmih;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;
	int nSrcStart, nSrcInc;

	nSrcStart = nYSrc;
	nSrcInc = 1;

	BYTE *pDestBuff = pDestSurf->pBuffer;
	BYTE *pDestRow, *pSrcRow;

	// Compute starting column offset
	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);
	PBYTE pSColStart = pSrcSurf->pBuffer +  (nXSrc *  pSrcSurf->nBitsPerPixel/8);

	//Debug (TEXT("VidCopy_24++ x=%d y=%d cx=%d cy=%d pSrc=%x %d %d pD=%x pS=%x\r\n"), nXDest, nYDest, nCX, nCY, pSrcSurf->pBuffer, 
	//       nXSrc, nYSrc, pDColStart, pSColStart);

	int nWidth = nXDest + nCX;
	int nBlk = nWidth / 4;
	int nRem = nWidth % 4;

	for (d = nYDest, s = nSrcStart; d < (int)nYDest + nCY; d++, s += nSrcInc)
	{
		// Each col
		pDestRow = pDColStart + ((DWORD)d * pDestSurf->dwStride);
		pSrcRow =  pSColStart + ((DWORD)s * pSrcSurf->dwStride);

		//Debug (TEXT("%d %d dst:%x src:%x\r\n"), i, k, pDestRow, pSrcRow);

//		for (j = nXDest; j < (int)nXDest + nCX; j++)
		for (j = 0; j < nBlk; j++)
		{
			*((DWORD *)pDestRow) = *((DWORD *)pSrcRow);
			*((DWORD *)(pDestRow+4)) = *((DWORD *)(pSrcRow+4));
			*((DWORD *)(pDestRow+8)) = *((DWORD *)(pSrcRow+8));
			pDestRow += 12;
			pSrcRow += 12;

		}
		for (j = 0; j < nRem; j++)
		{
			*pDestRow++ = *pSrcRow++;
			*pDestRow++ = *pSrcRow++;
			*pDestRow++ = *pSrcRow++;
		}
	}
	return;
}

//----------------------------------------------------------------------------------
// VidTxtBlt_24 - Converts the source (font) bitmap into a font. The font pixels 
// are considered monochrome whatever the bit count for the BMP. The font bmp
// has a white background and black letters.
//
void VidTxtBlt_24(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				  HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwForeClr, DWORD dwBkClr)
{
	int i, j, k;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;
	BYTE fR,fG,fB,bR,bG,bB;

	//Debug (TEXT("VidTxtBlt_24++. x=%d y=%d cx=%d cy=%d\r\n"), nXDest, nYDest, nCX, nCY);

	fR = dwForeClr & 0xff;
	fG = (dwForeClr >> 8) & 0xff;
	fB = (dwForeClr >> 16) & 0xff;

	bR = dwBkClr & 0xff;
	bG = (dwBkClr >> 8) & 0xff;
	bB = (dwBkClr >> 16) & 0xff;

	int nBytesPerPixel = pSrcSurf->nBitsPerPixel/8;

	//Debug (TEXT("VidTxtBlt_24++ x=%d y=%d cx=%d cy=%d pSrc=%x %d %d \r\n"), nXDest, nYDest, nCX, nCY, pSrcSurf->pBuffer, nXSrc, nYSrc);

	BYTE *pDestBuff = pDestSurf->pBuffer;
	BYTE *pDestRow, *pSrcRow;

	// Compute starting column offset
	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);
	PBYTE pSColStart = pSrcSurf->pBuffer +  (nXSrc *  pSrcSurf->nBitsPerPixel/8);

	int nWidth = nXDest + nCX;
	int nBlk = nWidth / 4;
	int nRem = nWidth % 4;

	for (i = nYDest, k = nYSrc; i < (int)nYDest + nCY; i++, k++)
	{
		// Each col
		pDestRow = pDColStart + ((DWORD)i * pDestSurf->dwStride);
		pSrcRow =  pSColStart + ((DWORD)k * pSrcSurf->dwStride);

		//Debug (TEXT("%d %d dst:%x src:%x\r\n"), i, k, pDestRow, pSrcRow);
		for (j = nXDest; j < (int)nXDest + nCX; j++)
		{
			//We don't care the color of the pixel. If it
			if (*pSrcRow == 0)
			{
				*pDestRow++ = fR;
				*pDestRow++ = fG;
				*pDestRow++ = fB;
			}
			else
			{
				*pDestRow++ = bR;
				*pDestRow++ = bG;
				*pDestRow++ = bB;
			}
			pSrcRow += nBytesPerPixel;
		}
	}
	return;
}
//==================================================================================
// 32 bit simple blits (one DWORD per pixel, 0x00RRGGBB)
//==================================================================================
//----------------------------------------------------------------------------------
// VidSet_32 - Simple setblt.  Assumes we're writing to the frame buffer
//
void VidSet_32(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, DWORD dwColor)
{
	int i, j;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	DWORD *pDestRow;

	for (i = nYDest; i < nYDest + nCY; i++)
	{
		pDestRow = (DWORD *)(pDestSurf->pBuffer + ((DWORD)i * pDestSurf->dwStride)) + nXDest;
		for (j = 0; j < nCX; j++)
			*pDestRow++ = dwColor;
	}
	return;
}

//----------------------------------------------------------------------------------
// VidCopy_32 - Simple copyblt between 32 bpp surfaces (console scrolling).
//
void VidCopy_32(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY,
				HSURF hSrc,  int nXSrc, int nYSrc)
{
	int i, j, k;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;
	DWORD *pDestRow, *pSrcRow;

	for (i = nYDest, k = nYSrc; i < nYDest + nCY; i++, k++)
	{
		pDestRow = (DWORD *)(pDestSurf->pBuffer + ((DWORD)i * pDestSurf->dwStride)) + nXDest;
		pSrcRow = (DWORD *)(pSrcSurf->pBuffer + ((DWORD)k * pSrcSurf->dwStride)) + nXSrc;
		for (j = 0; j < nCX; j++)
			*pDestRow++ = *pSrcRow++;
	}
	return;
}

//----------------------------------------------------------------------------------
// VidTxtBlt_32 - Font glyph to a 32 bpp surface; same rules as VidTxtBlt_16
// (the font bmp has a white background and black letters).
//
void VidTxtBlt_32(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY,
				  HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwForeClr, DWORD dwBkClr)
{
	int i, j, k;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;
	int nBytesPerPixel = pSrcSurf->nBitsPerPixel / 8;
	DWORD *pDestRow;
	BYTE *pSrcRow;

	for (i = nYDest, k = nYSrc; i < nYDest + nCY; i++, k++)
	{
		pDestRow = (DWORD *)(pDestSurf->pBuffer + ((DWORD)i * pDestSurf->dwStride)) + nXDest;
		pSrcRow = pSrcSurf->pBuffer + ((DWORD)k * pSrcSurf->dwStride) +
			(nXSrc * nBytesPerPixel);
		for (j = 0; j < nCX; j++)
		{
			// Look at 1st byte of font pixel for B/W
			*pDestRow++ = (*pSrcRow == 0) ? dwForeClr : dwBkClr;
			pSrcRow += nBytesPerPixel;
		}
	}
	return;
}

//----------------------------------------------------------------------------------
// VidCopy_24 - Simple textblt.  This assumes that the src surface is the same
// format as the destination and that the destination is the frame buffer.
//
//
void VidTxtBlt_24sav(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
				  HSURF hSrc,  int nXSrc, int nYSrc)
{
	int i, j, k;
	PBITMAPFILEHEADER pbmfh;
	PBITMAPINFOHEADER pbmih;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;

	SURFINFO siSrc;			// Needed if src is a bitmap

	// The source can be a surface or a Bitmap file. See which it is
	pbmfh = (PBITMAPFILEHEADER)hSrc;
	if (pbmfh->bfType == 'MB')
	{
		pbmih = (PBITMAPINFOHEADER)(hSrc + sizeof (BITMAPFILEHEADER));

		// Create a fake surf struct.
		siSrc.nWidth = pbmih->biWidth;
		siSrc.nHeight = pbmih->biHeight;
		siSrc.nBitsPerPixel = pbmih->biBitCount;
		siSrc.dwStride = ((pbmih->biWidth * (pbmih->biBitCount/8)) + 3) & 0xfffffffc;
		siSrc.pBuffer = (PBYTE)hSrc + pbmfh->bfOffBits;
		siSrc.dwVidBuffSize = pbmfh->bfSize;

		pSrcSurf = &siSrc;
	}
	int nBytesPerPixel = pbmih->biBitCount/8;

	//Debug (TEXT("VidTxtBlt_24++ x=%d y=%d cx=%d cy=%d pSrc=%x %d %d \r\n"), nXDest, nYDest, nCX, nCY, pSrcSurf->pBuffer, nXSrc, nYSrc);

	BYTE *pDestBuff = pDestSurf->pBuffer;
	BYTE *pDestRow, *pSrcRow;

	// Compute starting column offset
	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);
	PBYTE pSColStart = pSrcSurf->pBuffer +  (nXSrc *  pSrcSurf->nBitsPerPixel/8);

	int nWidth = nXDest + nCX;
	int nBlk = nWidth / 4;
	int nRem = nWidth % 4;

	for (i = nYDest, k = nYSrc; i < (int)nYDest + nCY; i++, k++)
	{
		// Each col
		pDestRow = pDColStart + ((DWORD)i * pDestSurf->dwStride);
		pSrcRow =  pSColStart + ((DWORD)k * pSrcSurf->dwStride);

		//Debug (TEXT("%d %d dst:%x src:%x\r\n"), i, k, pDestRow, pSrcRow);

		for (j = nXDest; j < (int)nXDest + nCX; j++)
		{
			*pDestRow++ = *pSrcRow++;
			*pDestRow++ = *pSrcRow++;
			*pDestRow++ = *pSrcRow++;
		}
	}
	return;
}

//----------------------------------------------------------------------------------
// VidXBlt_i - Draws an 8 bit bitmap onto either a 24 or 16 bpp surface. Used for
// splash screen display. Supports a transparent color.
//
void VidXBlt_i(HSURF hDest, int nXDest, int nYDest, int nCX, int nCY, 
			 HSURF hSrc,  int nXSrc, int nYSrc, DWORD dwXClr)
{
	int d, j, s;
	int nSrcStart, nSrcInc;
	PBITMAPFILEHEADER pbmfh;
	PBITMAPINFOHEADER pbmih;
	PSURFINFO pDestSurf = (PSURFINFO)hDest;
	PSURFINFO pSrcSurf = (PSURFINFO)hSrc;
	PBYTE pPal;
	SURFINFO siSrc;			// Needed if src is a bitmap

	// The source can be a surface or a Bitmap file. See which it is
	pbmfh = (PBITMAPFILEHEADER)hSrc;
	if (pbmfh->bfType == 'MB')
	{
		pbmih = (PBITMAPINFOHEADER)(hSrc + sizeof (BITMAPFILEHEADER));

		// Create a fake surf struct.
		siSrc.nWidth = pbmih->biWidth;
		siSrc.nHeight = pbmih->biHeight;
		siSrc.nBitsPerPixel = pbmih->biBitCount;
		siSrc.dwStride = ((pbmih->biWidth * (pbmih->biBitCount/8)) + 3) & 0xfffffffc;
		siSrc.pBuffer = (PBYTE)hSrc + pbmfh->bfOffBits;
		siSrc.dwVidBuffSize = pbmfh->bfSize;

		pSrcSurf = &siSrc;

		nSrcStart = nYSrc + nCY;
		nSrcInc = -1;
	}
	else
	{
		nSrcStart = nYSrc;
		nSrcInc = 1;
	}

	int nSrcBytePP = pSrcSurf->nBitsPerPixel/8;
	int nDstBytePP = pDestSurf->nBitsPerPixel/8;

	//Debug (TEXT("VidTxtBlt_24++ x=%d y=%d cx=%d cy=%d pSrc=%x %d %d \r\n"), nXDest, nYDest, nCX, nCY, pSrcSurf->pBuffer, nXSrc, nYSrc);

	BYTE *pDestBuff = pDestSurf->pBuffer;
	BYTE *pDestRow, *pSrcRow;

	// Compute starting column offset
	PBYTE pDColStart = pDestSurf->pBuffer + (nXDest * pDestSurf->nBitsPerPixel/8);
	PBYTE pSColStart = pSrcSurf->pBuffer +  (nXSrc *  pSrcSurf->nBitsPerPixel/8);

	Debug (TEXT("nSrcBytePP %d\r\n"), nSrcBytePP);

	int nWidth = nXDest + nCX;
	int nBlk = nWidth / 4;
	int nRem = nWidth % 4;

	BYTE xRed, xGrn, xBlu, clr;
	WORD wrd;
	switch (nSrcBytePP)
	{
	case 3:
		xRed = *(pSColStart+2);
		xGrn = *(pSColStart+1);
		xBlu = *(pSColStart+0);
		break;
	case 2:
		wrd = *(WORD *)pSColStart;
		xRed = wrd & 0x001f;
		xGrn = (wrd >> 5) & 0x001f;
		xBlu = (wrd >> 10) & 0x002f;
		break;
	case 1:
		pPal = (PBYTE)pbmih + pbmih->biSize;
		clr = *pSColStart;
		xRed = *(pPal + (clr*4) + 2);
		xGrn = *(pPal + (clr*4) + 1);
		xBlu = *(pPal + (clr*4) + 0);
		break;
	}
	Debug (TEXT("VidXBlt_i x=%d y=%d cx=%d cy=%d pSrc=%x %d %d xRGB %x:%x:%x\r\n"), nXDest, nYDest, nCX, nCY, pSrcSurf->pBuffer, nXSrc, nYSrc, xRed, xGrn, xBlu);
	Debug (TEXT("pSrc %x pBuff %x dif %x pal %x xRGB %x:%x:%x\r\n"), pSColStart, pSrcSurf, pSColStart - (PBYTE)pSrcSurf, pPal - (PBYTE)pSrcSurf, xRed, xGrn, xBlu);

	BYTE r, g, b;
	for (d = nYDest, s = nSrcStart; d < (int)nYDest + nCY; d++, s += nSrcInc)
	{
		// Each col
		pDestRow = pDColStart + ((DWORD)d * pDestSurf->dwStride);
		pSrcRow =  pSColStart + ((DWORD)s * pSrcSurf->dwStride);

		//Debug (TEXT("%d %d dst:%x src:%x\r\n"), i, k, pDestRow, pSrcRow);
		for (j = nXDest; j < (int)nXDest + nCX; j++)
		{
			switch (nSrcBytePP)
			{
			case 3:
				r = *(pSrcRow+2);
				g = *(pSrcRow+1);
				b = *(pSrcRow+0);
				break;
			case 2:
				wrd = *(WORD *)pSrcRow;
				r = wrd & 0x001f;
				g = (wrd >> 5) & 0x001f;
				b = (wrd >> 10) & 0x002f;
				break;
			case 1:
				clr = *pSrcRow;
				r = *(pPal + (clr*4) + 2);
				g = *(pPal + (clr*4) + 1);
				b = *(pPal + (clr*4) + 0);
				break;
			}
			// Check for transparent color
			//if ((r != xRed) || (g != xGrn) || (b != xBlu))
			{
				switch (nDstBytePP)
				{
				case 4:
					*(DWORD *)pDestRow = ((DWORD)r << 16) | ((DWORD)g << 8) | b;
					break;
				case 3:
					*(pDestRow+0) = r;
					*(pDestRow+1) = g;
					*(pDestRow+2) = b;
					break;
				case 2:

					//wrd = (((b >> 0) & 0x001f) << 0);
					//wrd |= (((g >> 0) & 0x003f) << 5); //good
					//wrd |= (((r >> 0) & 0x001f) << 11);
wrd = 0;
					wrd =  ((((b << 1)+1) & 0x003f) << 0);
					wrd |= ((((g << 1)+1) & 0x001f) << 6);
					wrd |= ((((r << 1)+1) & 0x001f) << 11);

					*(WORD *)pDestRow = wrd;
					break;
					// 8 bit display not supported
				case 1:
					break;

				}
			}
			pSrcRow += nSrcBytePP;
			pDestRow += nDstBytePP;
		}
	}
	return;
}

