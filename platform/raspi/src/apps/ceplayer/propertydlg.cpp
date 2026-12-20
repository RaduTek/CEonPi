//
// Copyright (c) Microsoft Corporation.  All rights reserved.
//
//
// Use of this sample source code is subject to the terms of the Microsoft
// license agreement under which you licensed this sample source code. If
// you did not accept the terms of the license agreement, you are not
// authorized to use this sample source code. For the terms of the license,
// please see the license agreement between you and Microsoft or, if applicable,
// see the LICENSE.RTF on your install media or the root of your tools installation.
// THE SAMPLE SOURCE CODE IS PROVIDED "AS IS", WITH NO WARRANTIES.
//
///////////////////////////////////////////////////////////////////////////////
// File: PropertyDlg.cpp
//
// Desc: This file defines the member functions of the Property Dialog class
//       as well as the DialogProc for the dialog.
//
///////////////////////////////////////////////////////////////////////////////

#include <windows.h>
#include <stdio.h>

#define _COMCTL32_
#include <commctrl.h>
#undef  _COMCTL32_

#include <nsplay.h>

#include "PropertyDlg.h"
#include "resource.h"

#include <uuids.h>

#ifndef UNDER_CE
#include <initguid.h>
#endif // !UNDER_CE
#include "qnetwork.h"

#include "aygshell_helper.h"
#include "centerdlg.h"
#include <strsafe.h>

extern bool g_bSmallScreen;

///////////////////////////////////////////////////////////////////////////////
// Name: PropertyDialogProc()
// Desc: This function handles dialog messages for the Property dialog box.
///////////////////////////////////////////////////////////////////////////////
BOOL CALLBACK PropertyDialogProc(HWND hWndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
   static CPropertyDlg *pPropertyDlg = NULL;

   switch (uMsg)
   {
    case WM_INITDIALOG:
      // Once this dialog is created, create the associated PropertyDlg class.
      // There can only be one Property dialog open at a time, hence the need
      // for the static variable pPropertyDlg.
      pPropertyDlg = new CPropertyDlg;

      if (NULL == pPropertyDlg || false == pPropertyDlg->Init(hWndDlg))
      {
         DestroyWindow(hWndDlg);
      }
      else if( g_bSmallScreen && g_AygshellHelper.Loaded() )
      {
          SHINITDLGINFO shidi;
          shidi.dwMask = SHIDIM_FLAGS;
          shidi.dwFlags = SHIDIF_SIZEDLGFULLSCREEN | SHIDIF_SIPDOWN | SHIDIF_DONEBUTTON;
          shidi.hDlg = hWndDlg;
          g_AygshellHelper.SHInitDialog( &shidi );
      }
      else
      {
          CenterWindowOnParent(hWndDlg);
      }

      return TRUE;

    case WM_COMMAND:
      switch (LOWORD(wParam))
      {
       case IDCANCEL:
       case IDOK:
       case ID_DLG_CLOSE:
         DestroyWindow(hWndDlg);
         return TRUE;
      }

      return FALSE;

    case WM_NOTIFY:
        if(pPropertyDlg)
            return pPropertyDlg->HandleNotifyMsg( hWndDlg, uMsg, wParam, lParam );
        break;

    case WM_CLOSE:
        DestroyWindow(hWndDlg);
        return FALSE;

    case WM_DESTROY:
      if (NULL != pPropertyDlg)
      {
         delete pPropertyDlg;
         pPropertyDlg = NULL;
      }

      return TRUE;

    // This message is sent by the parent window to tell the dialog to show
    // itself.
    case PD_SHOW:
        if(pPropertyDlg)
        {
            pPropertyDlg->Show(static_cast<int>(wParam));
            return TRUE;
        }
        break;

    // This message is sent by the parent window to get the dialog to update
    // its display.
    case PD_UPDATE:
        if(pPropertyDlg)
        {
            if (!lParam)
                pPropertyDlg->Update(reinterpret_cast<TCHAR*>(wParam));
            else
                pPropertyDlg->UpdateAndRender(reinterpret_cast<TCHAR*>(wParam));
            return TRUE;
        }
        break;
   }

   return FALSE;
}

CPropertyDlg::CPropertyDlg() : m_hWnd(NULL),
                               m_hWndParent(NULL),
                               m_hListView(NULL),
                               m_hFont(NULL),
                               m_hdc(NULL),
                               m_iItem(0),
                               m_cx(0)
{
    LOGFONT logfont;
    memset( &logfont, 0, sizeof( logfont ) );
    logfont.lfWeight = FW_SEMIBOLD;
    logfont.lfHeight = -11;
    m_hFont = CreateFontIndirect( &logfont );
}

CPropertyDlg::~CPropertyDlg()
{
   (void)Fini();

   if (m_hFont)
       DeleteObject(m_hFont);
}

BOOL CPropertyDlg::HandleNotifyMsg( HWND hWndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam )
{
    BOOL fHandled = FALSE;
    NMHDR *pnmh = (NMHDR *)lParam;
    NMLISTVIEW *pnmlv = (NMLISTVIEW *)lParam;

    if( ( NM_CUSTOMDRAW == pnmh->code ) &&
        ( m_hListView == pnmh->hwndFrom ) )
    {
        NMLVCUSTOMDRAW *pcd = (NMLVCUSTOMDRAW *)lParam;

        if( CDDS_PREPAINT == pcd->nmcd.dwDrawStage )
        {
            SetWindowLong( hWndDlg, DWL_MSGRESULT, CDRF_NOTIFYITEMDRAW );
            fHandled = TRUE;
        }
        else if( CDDS_ITEMPREPAINT == pcd->nmcd.dwDrawStage )
        {
            if( 0 == ( pcd->nmcd.dwItemSpec % 2 ) && m_hFont)
            {
                SelectObject( pcd->nmcd.hdc, m_hFont);
                SetWindowLong( hWndDlg, DWL_MSGRESULT, CDRF_NEWFONT );
            }
            fHandled = TRUE;
        }
    }
    else if( LVN_DELETEALLITEMS == pnmh->code )
    {
        //
        // Suppress LVN_DELETEITEM notifications
        //
        SetWindowLong( hWndDlg, DWL_MSGRESULT, TRUE );
        fHandled = TRUE;
    }
    return fHandled;
}

///////////////////////////////////////////////////////////////////////////////
// Name: CPropertyDlg::Init()
// Desc: This function initializes the PropertyDlg class.  The parameter hWnd
//       is a handle to the Property dialog box.
///////////////////////////////////////////////////////////////////////////////
bool CPropertyDlg::Init(HWND hWnd)
{
    m_hWnd       = hWnd;
    m_hWndParent = ::GetParent(m_hWnd);
    m_hListView  = GetDlgItem( m_hWnd, IDC_PROPERTIES_LIST );

    //
    // Check to see if the screen is small
    //
    if (g_bSmallScreen)
    {
        RECT rcWorkArea;
        RECT rcWnd, rcList;

        GetWindowRect(m_hWnd,      &rcWnd);
        GetWindowRect(m_hListView, &rcList);

        if (!SystemParametersInfo(SPI_GETWORKAREA, 0, &rcWorkArea, 0))
        {
            HDC hdc = ::GetDC(NULL);

            rcWorkArea.left = 0;
            rcWorkArea.top  = 0;

            rcWorkArea.right  = GetDeviceCaps(hdc, HORZRES);
            rcWorkArea.bottom = GetDeviceCaps(hdc, VERTRES) - GetSystemMetrics(SM_CYMENU);

            ::ReleaseDC(NULL, hdc);
        }

        MoveWindow(m_hWnd,
                   rcWorkArea.left,
                   rcWorkArea.top,
                   rcWorkArea.right,
                   rcWorkArea.bottom,
                   TRUE);

        rcWorkArea.left   += rcList.left - rcWnd.left;
        rcWorkArea.right  -= rcList.left - rcWnd.left;
        rcWorkArea.right  += rcList.right - rcWnd.right - 2*GetSystemMetrics(SM_CXDLGFRAME);

        rcWorkArea.top    += rcList.top  - rcWnd.top - GetSystemMetrics(SM_CYCAPTION);
        rcWorkArea.bottom -= rcList.top  - rcWnd.top;
        rcWorkArea.bottom += rcList.bottom - rcWnd.bottom;

        MoveWindow(m_hListView,
                   rcWorkArea.left,
                   rcWorkArea.top,
                   rcWorkArea.right,
                   rcWorkArea.bottom,
                   TRUE);
    }

    LVCOLUMN column;
    int i = 0;

    RECT rect;
    GetClientRect( m_hListView, &rect );
    column.mask = LVCF_FMT | LVCF_WIDTH;
    column.fmt = LVCFMT_LEFT;
    column.cx = rect.right - rect.left;
    column.iSubItem = 0;
    column.iOrder = 0;
    column.iImage = 0;
    int result = ListView_InsertColumn( m_hListView, 0, &column );

    ListView_SetExtendedListViewStyle( m_hListView, LVS_EX_GRIDLINES );
   return true;
}

///////////////////////////////////////////////////////////////////////////////
// Name: CPropertyDlg::Fini()
// Desc: This function takes care of all the clean-up necessary for the
//       PropertyDlg class, including destroying the window and notifying the
//       parent window that the dialog has closed.
///////////////////////////////////////////////////////////////////////////////
bool CPropertyDlg::Fini()
{
   bool bResult = false;

   if (NULL != m_hWndParent)
   {
      PostMessage(m_hWndParent, PD_CLOSED, NULL, NULL);
      m_hWndParent = NULL;
   }

   return bResult;
}

///////////////////////////////////////////////////////////////////////////////
// Name: CPropertyDlg::Show()
// Desc: This function makes the dialog show/hide itself.
///////////////////////////////////////////////////////////////////////////////
bool CPropertyDlg::Show(int iShowCmd)
{
   bool  bResult = false;

   // Simple error check
   if (NULL == m_hWnd)
   {
      return bResult;
   }

   if (FALSE == ShowWindow(m_hWnd, iShowCmd))
   {
      bResult = false;
   }
   else
   {
      bResult = true;
   }

   return bResult;
}

static void Time2String( double dTime, __out_ecount (dwcchTime) LPTSTR tszTime, DWORD dwcchTime, BOOL fShowMilliSecs, BOOL fShowZeroHour, LPCTSTR tszTimeSep, LPCTSTR tszDecimalSep )
{
    LONG lRemainingSecs;  // remaining secons we have to convert

    lRemainingSecs = (LONG) dTime;  // ignore fractions of secs for a sec :-)

    LONG lHours = lRemainingSecs / 3600;   // 3600 seconds in the hour
    lRemainingSecs  = lRemainingSecs % 3600;

    LONG lMinutes = lRemainingSecs / 60;   // 60 seconds in the minute
    lRemainingSecs    = lRemainingSecs % 60;

    LONG lSeconds = lRemainingSecs;

    // take remaining fraction and scale to millisecs
    if (fShowMilliSecs) {
        LONG lMilliSecs = (LONG) ((dTime - (LONG) dTime) * 1000.0);

        if (lHours == 0 && !fShowZeroHour) {
            StringCchPrintf( tszTime, dwcchTime, TEXT("%02lu%s%02lu%s%03lu"), lMinutes, tszTimeSep, lSeconds, tszDecimalSep, lMilliSecs );
        } else {
            StringCchPrintf( tszTime, dwcchTime, TEXT("%02lu%s%02lu%s%02lu%s%03lu"), lHours, tszTimeSep, lMinutes, tszTimeSep, lSeconds, tszDecimalSep, lMilliSecs );
        }
    } else {
        if (lHours == 0 && !fShowZeroHour) {
            StringCchPrintf( tszTime, dwcchTime, TEXT("%02lu%s%02lu"), lMinutes, tszTimeSep, lSeconds );
        } else {
            StringCchPrintf( tszTime, dwcchTime, TEXT("%02lu%s%02lu%s%02lu"), lHours, tszTimeSep, lMinutes, tszTimeSep, lSeconds );
        }
    }
}

///////////////////////////////////////////////////////////////////////////////
// Media type GUIDs. Defined here so the dialog does not depend on which of
// them strmiids.lib exports (values from uuids.h and ksuuids.h).
///////////////////////////////////////////////////////////////////////////////
static const GUID s_MEDIATYPE_Video =
    { 0x73646976, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID s_MEDIATYPE_Audio =
    { 0x73647561, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID s_FORMAT_VideoInfo =
    { 0x05589f80, 0xc356, 0x11ce, { 0xbf, 0x01, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a } };
static const GUID s_FORMAT_WaveFormatEx =
    { 0x05589f81, 0xc356, 0x11ce, { 0xbf, 0x01, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a } };
static const GUID s_FORMAT_MPEGVideo =
    { 0x05589f82, 0xc356, 0x11ce, { 0xbf, 0x01, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a } };
static const GUID s_FORMAT_VideoInfo2 =
    { 0xf72a76a0, 0xeb0a, 0x11d0, { 0xac, 0xe4, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba } };
static const GUID s_FORMAT_MPEG2Video =
    { 0xe06d80e3, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };
static const GUID s_SUBTYPE_MPEG1Packet =
    { 0xe436eb80, 0x524f, 0x11ce, { 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 } };
static const GUID s_SUBTYPE_MPEG1Payload =
    { 0xe436eb81, 0x524f, 0x11ce, { 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 } };
static const GUID s_SUBTYPE_MPEG2_VIDEO =
    { 0xe06d8026, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };
static const GUID s_SUBTYPE_MPEG2_AUDIO =
    { 0xe06d802b, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };
static const GUID s_SUBTYPE_DOLBY_AC3 =
    { 0xe06d802c, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };

// FOURCC subtypes are {xxxxxxxx-0000-0010-8000-00AA00389B71}
static const BYTE s_abFourccTail[8] = { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 };

#define PROP_FILTER_NAME_LEN 128

// One elementary stream as the splitter delivers it: the media type on the
// splitter -> first filter connection (the compressed format), the first
// filter (the decoder, or the renderer when nothing needs decoding) and, for
// a decoder, the media type on its output (the decoded format).
typedef struct _StreamDesc
{
    bool          fFound;
    bool          fIsDecoder;
    AM_MEDIA_TYPE mtIn;
    AM_MEDIA_TYPE mtOut;
    WCHAR         szFilter[PROP_FILTER_NAME_LEN];
} STREAMDESC;

static void FreeMediaTypeContents(AM_MEDIA_TYPE *pmt)
{
    if (NULL != pmt->pbFormat)
    {
        CoTaskMemFree(pmt->pbFormat);
    }
    pmt->pbFormat = NULL;
    pmt->cbFormat = 0;

    if (NULL != pmt->pUnk)
    {
        pmt->pUnk->Release();
        pmt->pUnk = NULL;
    }
}

static bool IsSameObject(IUnknown *pA, IUnknown *pB)
{
    IUnknown *pUnkA = NULL;
    IUnknown *pUnkB = NULL;
    bool      fSame = false;

    if (NULL == pA || NULL == pB)
    {
        return false;
    }
    if (SUCCEEDED(pA->QueryInterface(IID_IUnknown, (void **)&pUnkA))
        && SUCCEEDED(pB->QueryInterface(IID_IUnknown, (void **)&pUnkB)))
    {
        fSame = (pUnkA == pUnkB);
    }
    if (NULL != pUnkA) pUnkA->Release();
    if (NULL != pUnkB) pUnkB->Release();

    return fSame;
}

static bool IsAudioVideo(const GUID &majortype)
{
    return (majortype == s_MEDIATYPE_Video || majortype == s_MEDIATYPE_Audio);
}

// Gets the media type of a connected pin (and, optionally, the filter at the
// other end, AddRef'd). Returns false if the pin is not connected.
static bool GetPinConnection(IPin *pPin, AM_MEDIA_TYPE *pmt, IBaseFilter **ppPeerFilter)
{
    IPin    *pPeer = NULL;
    PIN_INFO pi;

    memset(pmt, 0, sizeof (*pmt));
    if (NULL != ppPeerFilter)
    {
        *ppPeerFilter = NULL;
    }

    if (FAILED(pPin->ConnectedTo(&pPeer)) || NULL == pPeer)
    {
        return false;
    }

    if (NULL != ppPeerFilter && SUCCEEDED(pPeer->QueryPinInfo(&pi)))
    {
        *ppPeerFilter = pi.pFilter;
    }
    pPeer->Release();

    if (FAILED(pPin->ConnectionMediaType(pmt)))
    {
        memset(pmt, 0, sizeof (*pmt));
        if (NULL != ppPeerFilter && NULL != *ppPeerFilter)
        {
            (*ppPeerFilter)->Release();
            *ppPeerFilter = NULL;
        }
        return false;
    }

    return true;
}

static void GetFilterName(IBaseFilter *pFilter, LPWSTR pszName, size_t cchName)
{
    FILTER_INFO fi;

    pszName[0] = L'\0';
    if (SUCCEEDED(pFilter->QueryFilterInfo(&fi)))
    {
        StringCchCopy(pszName, cchName, fi.achName);
        if (NULL != fi.pGraph)
        {
            fi.pGraph->Release();
        }
    }
}

// Reports whether a filter has connected audio/video input and output pins.
static void GetFilterAvPins(IBaseFilter *pFilter, bool *pfAvIn, bool *pfAvOut)
{
    IEnumPins    *pEnum = NULL;
    IPin         *pPin  = NULL;
    PIN_DIRECTION dir;
    AM_MEDIA_TYPE mt;

    *pfAvIn  = false;
    *pfAvOut = false;

    if (FAILED(pFilter->EnumPins(&pEnum)) || NULL == pEnum)
    {
        return;
    }

    while (S_OK == pEnum->Next(1, &pPin, NULL))
    {
        if (SUCCEEDED(pPin->QueryDirection(&dir))
            && GetPinConnection(pPin, &mt, NULL))
        {
            if (IsAudioVideo(mt.majortype))
            {
                if (PINDIR_INPUT == dir)
                {
                    *pfAvIn = true;
                }
                else
                {
                    *pfAvOut = true;
                }
            }
            FreeMediaTypeContents(&mt);
        }
        pPin->Release();
        pPin = NULL;
    }

    pEnum->Release();
}

// Gets the media type on the first connected audio/video output pin.
static bool GetFilterAvOutput(IBaseFilter *pFilter, AM_MEDIA_TYPE *pmt)
{
    IEnumPins    *pEnum  = NULL;
    IPin         *pPin   = NULL;
    PIN_DIRECTION dir;
    bool          fFound = false;

    memset(pmt, 0, sizeof (*pmt));

    if (FAILED(pFilter->EnumPins(&pEnum)) || NULL == pEnum)
    {
        return false;
    }

    while (!fFound && S_OK == pEnum->Next(1, &pPin, NULL))
    {
        if (SUCCEEDED(pPin->QueryDirection(&dir)) && PINDIR_OUTPUT == dir
            && GetPinConnection(pPin, pmt, NULL))
        {
            if (IsAudioVideo(pmt->majortype))
            {
                fFound = true;
            }
            else
            {
                FreeMediaTypeContents(pmt);
            }
        }
        pPin->Release();
        pPin = NULL;
    }

    pEnum->Release();
    return fFound;
}

// Walks the filter graph: finds the splitter (the filter that outputs
// audio/video but takes none in) and, for the first video and the first audio
// stream it delivers, the filter that receives that stream.
static void DescribeGraph(IFilterGraph *pFG, LPWSTR pszSplitter, size_t cchSplitter,
                          STREAMDESC *pVideo, STREAMDESC *pAudio)
{
    IEnumFilters *pEnum     = NULL;
    IBaseFilter  *pFilter   = NULL;
    IBaseFilter  *pSplitter = NULL;
    bool          fAvIn, fAvOut;

    pszSplitter[0] = L'\0';
    memset(pVideo, 0, sizeof (*pVideo));
    memset(pAudio, 0, sizeof (*pAudio));

    if (NULL == pFG || FAILED(pFG->EnumFilters(&pEnum)) || NULL == pEnum)
    {
        return;
    }

    // Pass 1: the splitter
    while (NULL == pSplitter && S_OK == pEnum->Next(1, &pFilter, NULL))
    {
        GetFilterAvPins(pFilter, &fAvIn, &fAvOut);
        if (fAvOut && !fAvIn)
        {
            pSplitter = pFilter;
            pSplitter->AddRef();
            GetFilterName(pSplitter, pszSplitter, cchSplitter);
        }
        pFilter->Release();
        pFilter = NULL;
    }

    // Pass 2: the filters connected to the splitter's outputs
    if (NULL != pSplitter && SUCCEEDED(pEnum->Reset()))
    {
        while (S_OK == pEnum->Next(1, &pFilter, NULL))
        {
            IEnumPins    *pEnumPins = NULL;
            IPin         *pPin      = NULL;
            PIN_DIRECTION dir;

            if (!IsSameObject(pFilter, pSplitter)
                && SUCCEEDED(pFilter->EnumPins(&pEnumPins)) && NULL != pEnumPins)
            {
                while (S_OK == pEnumPins->Next(1, &pPin, NULL))
                {
                    AM_MEDIA_TYPE mt;
                    IBaseFilter  *pPeer   = NULL;
                    STREAMDESC   *pStream = NULL;

                    if (SUCCEEDED(pPin->QueryDirection(&dir)) && PINDIR_INPUT == dir
                        && GetPinConnection(pPin, &mt, &pPeer))
                    {
                        if (mt.majortype == s_MEDIATYPE_Video)
                        {
                            pStream = pVideo;
                        }
                        else if (mt.majortype == s_MEDIATYPE_Audio)
                        {
                            pStream = pAudio;
                        }

                        if (NULL != pStream && !pStream->fFound
                            && IsSameObject(pPeer, pSplitter))
                        {
                            pStream->fFound = true;
                            pStream->mtIn   = mt;   // takes ownership
                            memset(&mt, 0, sizeof (mt));
                            GetFilterName(pFilter, pStream->szFilter, PROP_FILTER_NAME_LEN);
                            pStream->fIsDecoder = GetFilterAvOutput(pFilter, &pStream->mtOut);
                        }

                        FreeMediaTypeContents(&mt);
                        if (NULL != pPeer)
                        {
                            pPeer->Release();
                        }
                    }
                    pPin->Release();
                    pPin = NULL;
                }
                pEnumPins->Release();
            }

            pFilter->Release();
            pFilter = NULL;
        }
    }

    if (NULL != pSplitter)
    {
        pSplitter->Release();
    }
    pEnum->Release();
}

static void FreeStreamDesc(STREAMDESC *pStream)
{
    FreeMediaTypeContents(&pStream->mtIn);
    FreeMediaTypeContents(&pStream->mtOut);
    pStream->fFound = false;
}

static DWORD FourccFromSubtype(const GUID &subtype)
{
    if (0 == subtype.Data2 && 0x0010 == subtype.Data3
        && 0 == memcmp(subtype.Data4, s_abFourccTail, sizeof (s_abFourccTail)))
    {
        return subtype.Data1;
    }
    return 0;
}

// FOURCC as text ("h264"), or in hex if it is not printable
static void FourccText(DWORD dwFourcc, LPWSTR psz, size_t cch)
{
    WCHAR sz[5];
    int   i;

    for (i = 0; i < 4; i++)
    {
        BYTE b = (BYTE)(dwFourcc >> (8 * i));
        if (b < 0x20 || b > 0x7e)
        {
            StringCchPrintf(psz, cch, L"0x%08X", dwFourcc);
            return;
        }
        sz[i] = (WCHAR)b;
    }
    sz[4] = L'\0';
    StringCchCopy(psz, cch, sz);
}

static void VideoCodecName(const AM_MEDIA_TYPE *pmt, LPWSTR psz, size_t cch)
{
    static const struct
    {
        LPCWSTR pszFourcc;  // upper case
        LPCWSTR pszName;
    } s_map[] =
    {
        { L"H264", L"H.264 / AVC" },
        { L"AVC1", L"H.264 / AVC" },
        { L"X264", L"H.264 / AVC" },
        { L"MP4V", L"MPEG-4 Part 2" },
        { L"FMP4", L"MPEG-4 Part 2" },
        { L"M4S2", L"MPEG-4 Part 2" },
        { L"XVID", L"MPEG-4 Part 2 (Xvid)" },
        { L"DIVX", L"MPEG-4 Part 2 (DivX)" },
        { L"DX50", L"MPEG-4 Part 2 (DivX 5)" },
        { L"DIV3", L"DivX 3 (MS MPEG-4 v3)" },
        { L"MP43", L"MS MPEG-4 v3" },
        { L"MP42", L"MS MPEG-4 v2" },
        { L"MPG4", L"MS MPEG-4 v1" },
        { L"H263", L"H.263" },
        { L"S263", L"H.263" },
        { L"WVC1", L"VC-1 Advanced Profile" },
        { L"WMV3", L"Windows Media Video 9" },
        { L"WMV2", L"Windows Media Video 8" },
        { L"WMV1", L"Windows Media Video 7" },
        { L"MJPG", L"Motion JPEG" },
        { L"MPG2", L"MPEG-2 Video" },
        { L"YV12", L"Uncompressed YV12" },
        { L"I420", L"Uncompressed I420" },
        { L"IYUV", L"Uncompressed I420" },
        { L"NV12", L"Uncompressed NV12" },
        { L"YUY2", L"Uncompressed YUY2" },
        { L"UYVY", L"Uncompressed UYVY" },
    };
    DWORD dwFourcc = FourccFromSubtype(pmt->subtype);

    if (0 != dwFourcc)
    {
        WCHAR szFourcc[16];
        WCHAR szUpper[5];
        int   i;

        FourccText(dwFourcc, szFourcc, 16);
        for (i = 0; i < 4; i++)
        {
            BYTE b = (BYTE)(dwFourcc >> (8 * i));
            szUpper[i] = (b >= 'a' && b <= 'z') ? (WCHAR)(b - 'a' + 'A') : (WCHAR)b;
        }
        szUpper[4] = L'\0';

        for (i = 0; i < (int)(sizeof (s_map) / sizeof (s_map[0])); i++)
        {
            if (0 == wcscmp(szUpper, s_map[i].pszFourcc))
            {
                StringCchPrintf(psz, cch, L"%s (%s)", s_map[i].pszName, szFourcc);
                return;
            }
        }
        StringCchPrintf(psz, cch, L"FOURCC %s", szFourcc);
        return;
    }

    if (pmt->subtype == s_SUBTYPE_MPEG1Payload || pmt->subtype == s_SUBTYPE_MPEG1Packet)
    {
        // CE 7's MPEG-I Stream Splitter delivers MPEG-2 program streams the same way
        StringCchCopy(psz, cch, L"MPEG-1/MPEG-2 Video");
    }
    else if (pmt->subtype == s_SUBTYPE_MPEG2_VIDEO)
    {
        StringCchCopy(psz, cch, L"MPEG-2 Video");
    }
    else
    {
        StringCchCopy(psz, cch, L"Unknown");
    }
}

static const WAVEFORMATEX *GetWaveFormat(const AM_MEDIA_TYPE *pmt)
{
    // The fields we read are all in the 16-byte WAVEFORMAT/PCMWAVEFORMAT part
    if (pmt->formattype == s_FORMAT_WaveFormatEx && NULL != pmt->pbFormat
        && pmt->cbFormat >= 16)
    {
        return (const WAVEFORMATEX *)pmt->pbFormat;
    }
    return NULL;
}

static void AudioCodecName(const AM_MEDIA_TYPE *pmt, LPWSTR psz, size_t cch)
{
    const WAVEFORMATEX *pwfx = GetWaveFormat(pmt);
    LPCWSTR             pszName = NULL;

    if (pmt->subtype == s_SUBTYPE_MPEG2_AUDIO)
    {
        pszName = L"MPEG-2 Audio";
    }
    else if (pmt->subtype == s_SUBTYPE_DOLBY_AC3)
    {
        pszName = L"Dolby Digital (AC-3)";
    }
    else if (NULL != pwfx)
    {
        switch (pwfx->wFormatTag)
        {
        case 0x0001: pszName = L"PCM";                            break;
        case 0x0002: pszName = L"Microsoft ADPCM";                break;
        case 0x0003: pszName = L"PCM (floating point)";           break;
        case 0x0006: pszName = L"A-law";                          break;
        case 0x0007: pszName = L"mu-law";                         break;
        case 0x0011: pszName = L"IMA ADPCM";                      break;
        case 0x0031: pszName = L"GSM 6.10";                       break;
        case 0x0050: pszName = L"MPEG-1 Audio Layer I/II";        break;
        case 0x0055: pszName = L"MP3 (MPEG Audio Layer III)";     break;
        case 0x0092: pszName = L"Dolby Digital (AC-3)";           break;
        case 0x00FF: pszName = L"AAC";                            break;
        case 0x0160: pszName = L"Windows Media Audio 1";          break;
        case 0x0161: pszName = L"Windows Media Audio";            break;
        case 0x0162: pszName = L"Windows Media Audio Pro";        break;
        case 0x0163: pszName = L"Windows Media Audio Lossless";   break;
        case 0x1600: pszName = L"AAC (ADTS)";                     break;
        case 0x1602: pszName = L"AAC (LATM)";                     break;
        case 0x1610: pszName = L"HE-AAC";                         break;
        case 0x2000: pszName = L"Dolby Digital (AC-3)";           break;
        case 0x2001: pszName = L"DTS";                            break;
        case 0xFFFE: pszName = L"PCM (extensible)";               break;
        default:
            StringCchPrintf(psz, cch, L"Format tag 0x%04X", pwfx->wFormatTag);
            return;
        }
    }
    else if (pmt->subtype == s_SUBTYPE_MPEG1Payload || pmt->subtype == s_SUBTYPE_MPEG1Packet)
    {
        pszName = L"MPEG-1 Audio";
    }
    else
    {
        pszName = L"Unknown";
    }

    StringCchCopy(psz, cch, pszName);
}

// VIDEOINFOHEADER, VIDEOINFOHEADER2, MPEG1VIDEOINFO and MPEG2VIDEOINFO all
// start with rcSource, rcTarget, dwBitRate (offset 32), dwBitErrorRate and
// AvgTimePerFrame (offset 40). The BITMAPINFOHEADER follows at offset 48
// (VIDEOINFOHEADER, MPEG1VIDEOINFO) or 72 (VIDEOINFOHEADER2, MPEG2VIDEOINFO).
static bool GetVideoFormatInfo(const AM_MEDIA_TYPE *pmt, DWORD *pdwBitRate,
                               REFERENCE_TIME *ptAvgTimePerFrame, LONG *plWidth, LONG *plHeight)
{
    DWORD cbHeader;

    *pdwBitRate        = 0;
    *ptAvgTimePerFrame = 0;
    *plWidth           = 0;
    *plHeight          = 0;

    if (pmt->formattype == s_FORMAT_VideoInfo || pmt->formattype == s_FORMAT_MPEGVideo)
    {
        cbHeader = 48;
    }
    else if (pmt->formattype == s_FORMAT_VideoInfo2 || pmt->formattype == s_FORMAT_MPEG2Video)
    {
        cbHeader = 72;
    }
    else
    {
        return false;
    }

    if (NULL == pmt->pbFormat || pmt->cbFormat < 48)
    {
        return false;
    }

    memcpy(pdwBitRate, pmt->pbFormat + 32, sizeof (DWORD));
    memcpy(ptAvgTimePerFrame, pmt->pbFormat + 40, sizeof (REFERENCE_TIME));

    if (pmt->cbFormat >= cbHeader + sizeof (BITMAPINFOHEADER))
    {
        BITMAPINFOHEADER bih;

        memcpy(&bih, pmt->pbFormat + cbHeader, sizeof (bih));
        *plWidth  = bih.biWidth;
        *plHeight = (bih.biHeight < 0) ? -bih.biHeight : bih.biHeight;
    }

    return true;
}

static void ContainerName(LPCWSTR pszFile, LPWSTR psz, size_t cch)
{
    static const struct
    {
        LPCWSTR pszExt;     // lower case, with the dot
        LPCWSTR pszName;
    } s_map[] =
    {
        { L".mp4",  L"MPEG-4 (MP4)" },
        { L".m4v",  L"MPEG-4 (MP4)" },
        { L".m4a",  L"MPEG-4 (MP4)" },
        { L".mov",  L"QuickTime (MOV)" },
        { L".3gp",  L"3GPP" },
        { L".avi",  L"AVI" },
        { L".mpg",  L"MPEG Program Stream" },
        { L".mpeg", L"MPEG Program Stream" },
        { L".vob",  L"MPEG Program Stream" },
        { L".ts",   L"MPEG-2 Transport Stream" },
        { L".m2ts", L"MPEG-2 Transport Stream" },
        { L".wmv",  L"Windows Media (ASF)" },
        { L".wma",  L"Windows Media (ASF)" },
        { L".asf",  L"Windows Media (ASF)" },
        { L".mp3",  L"MPEG Audio (MP3)" },
        { L".mp2",  L"MPEG Audio" },
        { L".wav",  L"WAVE" },
        { L".aac",  L"AAC (ADTS)" },
    };
    LPCWSTR pszDot = NULL;
    WCHAR   szExt[16];
    int     i;

    psz[0] = L'\0';
    if (NULL == pszFile)
    {
        return;
    }

    pszDot = wcsrchr(pszFile, L'.');
    if (NULL == pszDot || NULL != wcschr(pszDot, L'\\') || NULL != wcschr(pszDot, L'/')
        || wcslen(pszDot) >= 16)
    {
        return;
    }

    for (i = 0; pszDot[i] != L'\0'; i++)
    {
        WCHAR c = pszDot[i];
        szExt[i] = (c >= L'A' && c <= L'Z') ? (WCHAR)(c - L'A' + L'a') : c;
    }
    szExt[i] = L'\0';

    for (i = 0; i < (int)(sizeof (s_map) / sizeof (s_map[0])); i++)
    {
        if (0 == wcscmp(szExt, s_map[i].pszExt))
        {
            StringCchCopy(psz, cch, s_map[i].pszName);
            return;
        }
    }

    // Unknown extension: show it in upper case, without the dot
    for (i = 1; szExt[i] != L'\0'; i++)
    {
        WCHAR c = szExt[i];
        szExt[i] = (c >= L'a' && c <= L'z') ? (WCHAR)(c - L'a' + L'A') : c;
    }
    StringCchCopy(psz, cch, szExt + 1);
}

static void BitrateText(double dBitsPerSec, LPWSTR psz, size_t cch)
{
    if (dBitsPerSec >= 10000000.0)
    {
        StringCchPrintf(psz, cch, L"%.1f Mbps", dBitsPerSec / 1000000.0);
    }
    else
    {
        StringCchPrintf(psz, cch, L"%u kbps", (DWORD)(dBitsPerSec / 1000.0 + 0.5));
    }
}

///////////////////////////////////////////////////////////////////////////////
// List view rows. Each property is two items: the label (drawn bold by
// HandleNotifyMsg) and the value.
///////////////////////////////////////////////////////////////////////////////
void CPropertyDlg::BeginList()
{
    SendMessage(m_hListView, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(m_hListView);
    m_iItem = 0;
    m_cx    = 0;
    m_hdc   = ::GetDC(m_hListView);
}

void CPropertyDlg::AddLine(LPCWSTR pszText)
{
    LVITEM item;
    SIZE   size;

    memset(&item, 0, sizeof (item));
    item.mask    = LVIF_TEXT;
    item.iItem   = m_iItem;
    item.pszText = const_cast<LPWSTR>(pszText);
    if (-1 != ListView_InsertItem(m_hListView, &item))
    {
        m_iItem++;
    }

    if (NULL != m_hdc
        && GetTextExtentExPoint(m_hdc, pszText, wcslen(pszText), 0, NULL, NULL, &size)
        && size.cx > m_cx)
    {
        m_cx = size.cx;
    }
}

void CPropertyDlg::AddRow(LPCWSTR pszLabel, LPCWSTR pszValue)
{
    if (NULL == pszValue || L'\0' == *pszValue)
    {
        return;
    }
    AddLine(pszLabel);
    AddLine(pszValue);
}

void CPropertyDlg::EndList()
{
    RECT rc;
    LONG width;
    LONG cx = m_cx + 8;     // margin: the labels are measured in the normal font

    if (NULL != m_hdc)
    {
        ::ReleaseDC(m_hListView, m_hdc);
        m_hdc = NULL;
    }

    // Leave room for the scroll bar if the list is taller than the view
    GetClientRect(m_hListView, &rc);
    width = rc.right - rc.left;
    if (ListView_GetCountPerPage(m_hListView) < ListView_GetItemCount(m_hListView))
    {
        width -= GetSystemMetrics(SM_CXVSCROLL);
    }
    if (cx < width)
    {
        cx = width;
    }

    ListView_SetColumnWidth(m_hListView, 0, cx);
    SendMessage(m_hListView, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(m_hListView, NULL, TRUE);
}

///////////////////////////////////////////////////////////////////////////////
// Name: CPropertyDlg::AddMediaDetails()
// Desc: Adds the rows shared by Update() and UpdateAndRender(): container,
//       file size, overall bitrate, and the video and audio streams as the
//       filter graph sees them. lWidth/lHeight are the video size from the
//       player (0 if unknown; the format blocks are the fallback).
///////////////////////////////////////////////////////////////////////////////
void CPropertyDlg::AddMediaDetails(IFilterGraph *pFG, LPCWSTR pszFile, double dDuration,
                                   LONG lWidth, LONG lHeight)
{
    WCHAR          szSplitter[PROP_FILTER_NAME_LEN];
    WCHAR          szText[160];
    WCHAR          szName[64];
    STREAMDESC     video, audio;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    double         dFileBytes = 0.0;

    DescribeGraph(pFG, szSplitter, PROP_FILTER_NAME_LEN, &video, &audio);

    // Container: from the file extension, plus the splitter that read it
    ContainerName(pszFile, szName, 64);
    if (L'\0' != szName[0] && L'\0' != szSplitter[0])
    {
        StringCchPrintf(szText, 160, L"%s - %s", szName, szSplitter);
    }
    else if (L'\0' != szName[0])
    {
        StringCchCopy(szText, 160, szName);
    }
    else
    {
        StringCchCopy(szText, 160, szSplitter);
    }
    AddRow(L"Container:", szText);

    // File size and overall bitrate (local files only)
    if (NULL != pszFile && L'\\' == pszFile[0]
        && GetFileAttributesEx(pszFile, GetFileExInfoStandard, &fad))
    {
        dFileBytes = (double)fad.nFileSizeHigh * 4294967296.0 + (double)fad.nFileSizeLow;

        if (dFileBytes >= 1073741824.0)
        {
            StringCchPrintf(szText, 160, L"%.2f GB", dFileBytes / 1073741824.0);
        }
        else if (dFileBytes >= 1048576.0)
        {
            StringCchPrintf(szText, 160, L"%.1f MB", dFileBytes / 1048576.0);
        }
        else
        {
            StringCchPrintf(szText, 160, L"%u KB", (DWORD)((dFileBytes + 1023.0) / 1024.0));
        }
        AddRow(L"File Size:", szText);

        if (dDuration > 0.0)
        {
            BitrateText(dFileBytes * 8.0 / dDuration, szText, 160);
            AddRow(L"Overall Bitrate:", szText);
        }
    }

    // Video stream
    if (video.fFound)
    {
        DWORD          dwBitRate = 0, dwBitRateOut = 0;
        REFERENCE_TIME tAvg = 0, tAvgOut = 0;
        LONG           lW = 0, lH = 0, lWOut = 0, lHOut = 0;

        VideoCodecName(&video.mtIn, szText, 160);
        AddRow(L"Video Codec:", szText);
        if (video.fIsDecoder)
        {
            AddRow(L"Video Decoder:", video.szFilter);
        }

        GetVideoFormatInfo(&video.mtIn, &dwBitRate, &tAvg, &lW, &lH);
        if (video.fIsDecoder)
        {
            GetVideoFormatInfo(&video.mtOut, &dwBitRateOut, &tAvgOut, &lWOut, &lHOut);
        }

        if (lWidth <= 0 || lHeight <= 0)
        {
            lWidth  = (lWOut > 0 && lHOut > 0) ? lWOut : lW;
            lHeight = (lWOut > 0 && lHOut > 0) ? lHOut : lH;
        }
        if (lWidth > 0 && lHeight > 0)
        {
            StringCchPrintf(szText, 160, L"%d x %d", lWidth, lHeight);
            AddRow(L"Video Size:", szText);
        }

        // Splitters that do not know the frame rate report 0 or a bogus 1 s
        if (tAvg <= 0 || tAvg >= 10000000)
        {
            tAvg = tAvgOut;
        }
        if (tAvg > 0 && tAvg < 10000000)
        {
            StringCchPrintf(szText, 160, L"%.2f fps", 10000000.0 / (double)tAvg);
            AddRow(L"Frame Rate:", szText);
        }

        if (0 != dwBitRate)
        {
            BitrateText((double)dwBitRate, szText, 160);
            AddRow(L"Video Bitrate:", szText);
        }
    }

    // Audio stream
    if (audio.fFound)
    {
        const WAVEFORMATEX *pwfxIn  = GetWaveFormat(&audio.mtIn);
        const WAVEFORMATEX *pwfxOut = audio.fIsDecoder ? GetWaveFormat(&audio.mtOut) : pwfxIn;

        if (NULL == pwfxOut)
        {
            pwfxOut = pwfxIn;
        }

        AudioCodecName(&audio.mtIn, szText, 160);
        AddRow(L"Audio Codec:", szText);
        if (audio.fIsDecoder)
        {
            AddRow(L"Audio Decoder:", audio.szFilter);
        }

        if (NULL != pwfxIn && 0 != pwfxIn->nAvgBytesPerSec)
        {
            BitrateText((double)pwfxIn->nAvgBytesPerSec * 8.0, szText, 160);
            AddRow(L"Audio Bitrate:", szText);
        }

        if (NULL != pwfxOut && 0 != pwfxOut->nSamplesPerSec)
        {
            StringCchPrintf(szText, 160, L"%.1f kHz", (double)pwfxOut->nSamplesPerSec / 1000.0);
            AddRow(L"Sample Rate:", szText);
        }

        if (NULL != pwfxOut && 0 != pwfxOut->nChannels)
        {
            switch (pwfxOut->nChannels)
            {
            case 1:  StringCchCopy(szText, 160, L"1 (mono)");   break;
            case 2:  StringCchCopy(szText, 160, L"2 (stereo)"); break;
            case 6:  StringCchCopy(szText, 160, L"6 (5.1)");    break;
            case 8:  StringCchCopy(szText, 160, L"8 (7.1)");    break;
            default: StringCchPrintf(szText, 160, L"%u", pwfxOut->nChannels); break;
            }
            AddRow(L"Channels:", szText);
        }

        if (NULL != pwfxOut && 0 != pwfxOut->wBitsPerSample
            && (0x0001 == pwfxOut->wFormatTag || 0x0003 == pwfxOut->wFormatTag
                || 0xFFFE == pwfxOut->wFormatTag))
        {
            StringCchPrintf(szText, 160, L"%u", pwfxOut->wBitsPerSample);
            AddRow(L"Bits per Sample:", szText);
        }
    }

    FreeStreamDesc(&video);
    FreeStreamDesc(&audio);
}

///////////////////////////////////////////////////////////////////////////////
// Name: CPropertyDlg::Update()
// Desc: This function is called when the dialog receives a PD_UPDATE message.
//       It shows the properties of the clip that is open in the player.
///////////////////////////////////////////////////////////////////////////////
void CPropertyDlg::Update(TCHAR *szFilename)
{
    static const struct
    {
        MPMediaInfoType type;
        LPCWSTR         pszLabel;
    } s_info[] =
    {
        { mpShowTitle,       L"Show Title:" },
        { mpShowAuthor,      L"Show Author:" },
        { mpShowCopyright,   L"Show Copyright:" },
        { mpClipTitle,       L"Clip Title:" },
        { mpClipAuthor,      L"Clip Artist:" },
        // mpClipDescription maps to IAMMediaContent internally. On CE 4.2 and
        // later the "description" field carries the album (ID3 or ASF
        // metadata), so call it what it usually is.
        { mpClipDescription, L"Clip Album:" },
        { mpClipCopyright,   L"Clip Copyright:" },
    };
    IMediaPlayer          * pMP      = g_pPlayerWindow->m_pMP;
    IFilterGraph          * pFG      = NULL;
    IAMSecureMediaContent * psmc     = NULL;
    BSTR                    property = NULL;
    BSTR                    bstrFile = NULL;
    double                  duration = 0.0;
    VARIANT_BOOL            fDurationValid = VARIANT_FALSE;
    VARIANT_BOOL            fSecure  = VARIANT_FALSE;
    long                    lWidth   = 0, lHeight = 0;
    int                     i;

    if (NULL == pMP)
    {
        return;
    }

    BeginList();

    for (i = 0; i < (int)(sizeof (s_info) / sizeof (s_info[0])); i++)
    {
        property = NULL;
        if (SUCCEEDED(pMP->GetMediaInfoString(s_info[i].type, &property)) && NULL != property)
        {
            AddRow(s_info[i].pszLabel, property);
            SysFreeString(property);
        }
    }

    // Filename (without the path)
    if (SUCCEEDED(pMP->get_FileName(&bstrFile)) && NULL != bstrFile && L'\0' != *bstrFile)
    {
        TCHAR *slash = wcsrchr(bstrFile, L'\\');
        AddRow(L"Filename:", slash ? slash + 1 : bstrFile);
    }

    // Duration
    pMP->get_Duration(&duration);
    pMP->get_IsDurationValid(&fDurationValid);
    if (fDurationValid && duration > 0.0)
    {
        WCHAR durationText[16] = L"";
        Time2String(duration, durationText, 16, FALSE, FALSE, L":", L".");
        AddRow(L"Duration:", durationText);
    }
    else
    {
        duration = 0.0;
    }

    // Container, bitrate and streams
    if (FAILED(pMP->get_ImageSourceWidth(&lWidth))
        || FAILED(pMP->get_ImageSourceHeight(&lHeight)))
    {
        lWidth  = 0;
        lHeight = 0;
    }
    g_pPlayerWindow->GetFilterGraph(&pFG);
    AddMediaDetails(pFG, bstrFile, duration, lWidth, lHeight);

    // Protected
    g_pPlayerWindow->FindInterfaceOnGraph(IID_IAMSecureMediaContent, (void**)&psmc);
    if (NULL != psmc)
    {
        psmc->get_IsSecure(&fSecure);
    }
    AddRow(L"Protected:", fSecure ? L"Yes" : L"No");

    EndList();

    if (NULL != psmc)
    {
        psmc->Release();
    }
    if (NULL != pFG)
    {
        pFG->Release();
    }
    if (NULL != bstrFile)
    {
        SysFreeString(bstrFile);
    }
}

///////////////////////////////////////////////////////////////////////////////
// Name: CPropertyDlg::UpdateAndRender()
// Desc: Shows the properties of a file that is not open in the player (a
//       playlist entry): builds a private filter graph for it.
///////////////////////////////////////////////////////////////////////////////
void CPropertyDlg::UpdateAndRender(TCHAR * szFilename)
{
    IGraphBuilder         * pGraphBuilder = NULL;
    IAMMediaContent       * pMediaContent = NULL;
    IEnumFilters          * pEnum         = NULL;
    IBaseFilter           * pFilter       = NULL;
    IBasicVideo           * pibv          = NULL;
    IAMSecureMediaContent * psmc          = NULL;
    IMediaSeeking         * pims          = NULL;
    BSTR                    property      = NULL;
    VARIANT_BOOL            fSecure       = VARIANT_FALSE;
    double                  dDuration     = 0.0;
    long                    lWidth        = 0, lHeight = 0;
    HRESULT                 hr            = S_OK;
    HCURSOR                 hPrevCursor;

    if (NULL == szFilename)
    {
        return;
    }

    BeginList();

    //
    // Render file
    //

    // Display an hour glass while rendering the file
    hPrevCursor = SetCursor(LoadCursor(NULL, IDC_WAIT));

    hr = CoCreateInstance(CLSID_FilterGraph,
                          NULL,
                          CLSCTX_INPROC_SERVER,
                          IID_IGraphBuilder,
                          (void**)&pGraphBuilder);

    if (SUCCEEDED(hr))
    {
        hr = pGraphBuilder->RenderFile(szFilename, NULL);
    }

    if (SUCCEEDED(hr))
    {
        // The graph manager forwards these to the right filters
        pGraphBuilder->QueryInterface(IID_IMediaSeeking, (void**)&pims);
        pGraphBuilder->QueryInterface(IID_IBasicVideo,   (void**)&pibv);

        if (SUCCEEDED(pGraphBuilder->EnumFilters(&pEnum)) && NULL != pEnum)
        {
            while ((NULL == pMediaContent || NULL == psmc)
                   && S_OK == pEnum->Next(1, &pFilter, NULL))
            {
                if (NULL == pMediaContent)
                    pFilter->QueryInterface(IID_IAMMediaContent,       (void**)&pMediaContent);
                if (NULL == psmc)
                    pFilter->QueryInterface(IID_IAMSecureMediaContent, (void**)&psmc);

                pFilter->Release();
                pFilter = NULL;
            }

            pEnum->Release();
            pEnum = NULL;
        }
    }

    // Restore the old cursor
    SetCursor(hPrevCursor);

    //
    // Display info
    //

    if (NULL != pMediaContent)
    {
        property = NULL;
        if (SUCCEEDED(pMediaContent->get_Title(&property)) && NULL != property)
        {
            AddRow(L"Clip Title:", property);
            SysFreeString(property);
        }

        property = NULL;
        if (SUCCEEDED(pMediaContent->get_AuthorName(&property)) && NULL != property)
        {
            AddRow(L"Clip Artist:", property);
            SysFreeString(property);
        }

        property = NULL;
        if (SUCCEEDED(pMediaContent->get_Description(&property)) && NULL != property)
        {
            AddRow(L"Clip Album:", property);
            SysFreeString(property);
        }

        property = NULL;
        if (SUCCEEDED(pMediaContent->get_Copyright(&property)) && NULL != property)
        {
            AddRow(L"Clip Copyright:", property);
            SysFreeString(property);
        }
    }

    // Filename (without the path)
    {
        TCHAR *slash = wcsrchr(szFilename, L'\\');
        AddRow(L"Filename:", slash ? slash + 1 : szFilename);
    }

    // Duration
    if (NULL != pims)
    {
        LONGLONG llDuration = 0;

        if (SUCCEEDED(pims->GetDuration(&llDuration)) && llDuration > 0)
        {
            WCHAR durationText[16] = L"";

            dDuration = llDuration / 1E7;
            Time2String(dDuration, durationText, 16, FALSE, FALSE, L":", L".");
            AddRow(L"Duration:", durationText);
        }
    }

    // Container, bitrate and streams
    if (NULL == pibv
        || FAILED(pibv->get_VideoWidth(&lWidth))
        || FAILED(pibv->get_VideoHeight(&lHeight)))
    {
        lWidth  = 0;
        lHeight = 0;
    }
    AddMediaDetails(pGraphBuilder, szFilename, dDuration, lWidth, lHeight);

    // Protected
    if (NULL != psmc)
    {
        psmc->get_IsSecure(&fSecure);
    }
    AddRow(L"Protected:", fSecure ? L"Yes" : L"No");

    EndList();

    // Release filter interfaces
    if (NULL != pMediaContent)
    {
        pMediaContent->Release();
    }
    if (NULL != pibv)
    {
        pibv->Release();
    }
    if (NULL != psmc)
    {
        psmc->Release();
    }
    if (NULL != pims)
    {
        pims->Release();
    }

    // Release IGraphBuilder
    if (NULL != pGraphBuilder)
    {
        pGraphBuilder->Release();
    }
}
