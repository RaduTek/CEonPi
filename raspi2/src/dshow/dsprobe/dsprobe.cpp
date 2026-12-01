//
// dsprobe.cpp - P0 graph probe (dsprobe.exe), CEonPi
//
// "dsprobe FILE [-t SECONDS]" (no arguments, e.g. started from Explorer: an
// Open dialog asks for FILE): lets DirectShow build a playback graph for
// FILE (IGraphBuilder::RenderFile), logs every filter and pin of it - the
// connected media type of each connected pin, and every type an
// UNCONNECTED pin offers (a demultiplexer output nothing could decode, e.g.
// H.264 or AAC on a stock CE 7 image) - then runs the graph for SECONDS
// (default 8), logging its events, and stops it.
//
// With dsprobeflt.dll registered (BSP_DSPROBE) every elementary stream goes
// to the probe filter, which logs the samples too.
//
// All lines start with "dsprobe:" in the debug output.
//
#include <windows.h>
#include <commdlg.h>
#include <streams.h>
#include "dsutil.h"

#define DEFAULT_SECONDS     8
#define MAX_UNCONNECTED     8

static void FreeType(AM_MEDIA_TYPE *pmt)
{
    if (pmt == NULL) return;
    if (pmt->pbFormat != NULL) CoTaskMemFree(pmt->pbFormat);
    if (pmt->pUnk != NULL) pmt->pUnk->Release();
    CoTaskMemFree(pmt);
}

static void DumpPin(int f, int p, IPin *pPin)
{
    PIN_INFO pi;
    IPin *pTo = NULL;
    AM_MEDIA_TYPE mt;
    IEnumMediaTypes *pEnum = NULL;
    AM_MEDIA_TYPE *pmt;
    ULONG n;
    int i = 0;
    char prefix[64];

    pi.achName[0] = L'\0';
    pi.pFilter = NULL;
    pPin->QueryPinInfo(&pi);
    if (pi.pFilter != NULL) pi.pFilter->Release();
    pPin->ConnectedTo(&pTo);
    DsLog("dsprobe:   pin %d.%d \"%S\" %s, %s", f, p, pi.achName,
        pi.dir == PINDIR_INPUT ? "input" : "output", pTo != NULL ? "connected" : "NOT connected");

    if (pTo != NULL) {
        memset(&mt, 0, sizeof(mt));
        if (SUCCEEDED(pPin->ConnectionMediaType(&mt))) {
            _snprintf(prefix, sizeof(prefix) - 1, "dsprobe:     %d.%d", f, p);
            prefix[sizeof(prefix) - 1] = '\0';
            DsDumpMediaType(prefix, &mt);
            if (mt.pbFormat != NULL) CoTaskMemFree(mt.pbFormat);
            if (mt.pUnk != NULL) mt.pUnk->Release();
        }
        pTo->Release();
        return;
    }
    if (pi.dir != PINDIR_OUTPUT) return;

    // What would a decoder for this pin have to accept?
    if (SUCCEEDED(pPin->EnumMediaTypes(&pEnum)) && pEnum != NULL) {
        while (i < MAX_UNCONNECTED && pEnum->Next(1, &pmt, &n) == S_OK && n == 1) {
            _snprintf(prefix, sizeof(prefix) - 1, "dsprobe:     %d.%d offers %d:", f, p, i);
            prefix[sizeof(prefix) - 1] = '\0';
            DsDumpMediaType(prefix, pmt);
            FreeType(pmt);
            i++;
        }
        pEnum->Release();
    }
    DsLog("dsprobe:     %d.%d: %d types offered", f, p, i);
}

static void LogGraph(IGraphBuilder *pGraph)
{
    IEnumFilters *pEnumF = NULL;
    IBaseFilter *pFilter;
    IEnumPins *pEnumP;
    IPin *pPin;
    FILTER_INFO fi;
    CLSID clsid;
    ULONG n;
    int f = 0, p;
    char name[64];

    if (FAILED(pGraph->EnumFilters(&pEnumF)) || pEnumF == NULL) return;
    while (pEnumF->Next(1, &pFilter, &n) == S_OK && n == 1) {
        fi.achName[0] = L'\0';
        fi.pGraph = NULL;
        pFilter->QueryFilterInfo(&fi);
        if (fi.pGraph != NULL) fi.pGraph->Release();
        if (FAILED(pFilter->GetClassID(&clsid))) clsid = GUID_NULL;
        DsGuidText(clsid, name, sizeof(name));
        DsLog("dsprobe: filter %d \"%S\" %s", f, fi.achName, name);
        pEnumP = NULL;
        if (SUCCEEDED(pFilter->EnumPins(&pEnumP)) && pEnumP != NULL) {
            p = 0;
            while (pEnumP->Next(1, &pPin, &n) == S_OK && n == 1) {
                DumpPin(f, p++, pPin);
                pPin->Release();
            }
            pEnumP->Release();
        }
        pFilter->Release();
        f++;
    }
    pEnumF->Release();
}

static void Probe(LPCWSTR pszFile, DWORD dwSeconds)
{
    IGraphBuilder *pGraph = NULL;
    IMediaControl *pControl = NULL;
    IMediaEvent *pEvent = NULL;
    HRESULT hr;
    DWORD t, tEnd;
    long code;
    long p1, p2;

    hr = CoCreateInstance(CLSID_FilterGraph, NULL, CLSCTX_INPROC_SERVER, IID_IGraphBuilder,
        (void **)&pGraph);
    if (FAILED(hr)) {
        DsLog("dsprobe: cannot create the filter graph (0x%08x)", hr);
        return;
    }
    t = GetTickCount();
    hr = pGraph->RenderFile(pszFile, NULL);
    DsLog("dsprobe: RenderFile 0x%08x%s (%u ms)", hr,
        hr == VFW_S_PARTIAL_RENDER ? " (partial: some streams have no decoder)" :
        hr == VFW_S_AUDIO_NOT_RENDERED ? " (audio not rendered)" :
        hr == VFW_S_VIDEO_NOT_RENDERED ? " (video not rendered)" : "", GetTickCount() - t);
    LogGraph(pGraph);

    if (SUCCEEDED(hr) && dwSeconds > 0) {
        pGraph->QueryInterface(IID_IMediaControl, (void **)&pControl);
        pGraph->QueryInterface(IID_IMediaEvent, (void **)&pEvent);
        if (pControl != NULL && pEvent != NULL) {
            hr = pControl->Run();
            DsLog("dsprobe: Run 0x%08x", hr);
            tEnd = GetTickCount() + dwSeconds * 1000;
            while ((LONG)(tEnd - GetTickCount()) > 0) {
                if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) break;
                while (pEvent->GetEvent(&code, &p1, &p2, 100) == S_OK) {
                    DsLog("dsprobe: event 0x%x (0x%x, 0x%x)", code, (DWORD)p1, (DWORD)p2);
                    pEvent->FreeEventParams(code, p1, p2);
                    if (code == EC_COMPLETE || code == EC_USERABORT || code == EC_ERRORABORT)
                        tEnd = GetTickCount();
                }
            }
            hr = pControl->Stop();
            DsLog("dsprobe: Stop 0x%08x", hr);
        }
        if (pEvent != NULL) pEvent->Release();
        if (pControl != NULL) pControl->Release();
    }
    pGraph->Release();
}

// No command line (started from Explorer): ask for the file with the common
// Open dialog. commdlg.dll is loaded at run time so the tool does not depend
// on it; returns FALSE if it is missing or the dialog is cancelled.
typedef BOOL (WINAPI *PFN_GETOPENFILENAMEW)(LPOPENFILENAMEW);

static BOOL AskForFile(WCHAR *pszFile, DWORD cchFile)
{
    HMODULE hCommDlg = LoadLibrary(L"commdlg.dll");
    PFN_GETOPENFILENAMEW pfnGetOpenFileName;
    OPENFILENAMEW ofn;
    BOOL fOk = FALSE;

    if (hCommDlg == NULL) return FALSE;
    pfnGetOpenFileName = (PFN_GETOPENFILENAMEW)GetProcAddress(hCommDlg, L"GetOpenFileNameW");
    if (pfnGetOpenFileName != NULL) {
        pszFile[0] = L'\0';
        memset(&ofn, 0, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter = L"All files (*.*)\0*.*\0";
        ofn.lpstrFile = pszFile;
        ofn.nMaxFile = cchFile;
        ofn.lpstrTitle = L"dsprobe: media file to probe";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        fOk = pfnGetOpenFileName(&ofn);
    }
    FreeLibrary(hCommDlg);
    return fOk;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine,
    int nCmdShow)
{
    WCHAR file[MAX_PATH], *p = lpCmdLine, *q;
    DWORD dwSeconds = DEFAULT_SECONDS;
    int n = 0;

    (void)hInstance;
    (void)hPrevInstance;
    (void)nCmdShow;

    // dsprobe ["]FILE["] [-t SECONDS]
    file[0] = L'\0';
    while (p != NULL && *p == L' ') p++;
    if (p != NULL && *p == L'"') {
        p++;
        while (*p != L'\0' && *p != L'"' && n < MAX_PATH - 1) file[n++] = *p++;
        if (*p == L'"') p++;
    } else {
        // Unquoted: up to " -t" or the end (paths may contain spaces)
        q = (p != NULL) ? wcsstr(p, L" -t ") : NULL;
        while (p != NULL && *p != L'\0' && p != q && n < MAX_PATH - 1) file[n++] = *p++;
        while (n > 0 && file[n - 1] == L' ') n--;
    }
    file[n] = L'\0';
    if (p != NULL && (q = wcsstr(p, L"-t ")) != NULL) dwSeconds = (DWORD)_wtoi(q + 3);

    if (file[0] == L'\0' && !AskForFile(file, MAX_PATH)) {
        DsLog("dsprobe: usage: dsprobe FILE [-t SECONDS]");
        MessageBox(NULL, L"Usage: dsprobe FILE [-t SECONDS]", L"dsprobe", MB_OK);
        return 2;
    }

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    DsLog("dsprobe: probing %S (run %u s)", file, dwSeconds);
    Probe(file, dwSeconds);
    DsLog("dsprobe: done");
    CoUninitialize();
    MessageBox(NULL, L"Done. The graph is in the debug output (lines starting with \"dsprobe:\").",
        L"dsprobe", MB_OK);
    return 0;
}
