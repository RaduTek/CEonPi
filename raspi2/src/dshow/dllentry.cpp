//
// dllentry.cpp - COM entry points of a CEonPi DirectShow filter DLL
//
// Compiled into each filter DLL (SOURCES lists ..\dllentry.cpp: makefile.def only has inference
// rules for ., .. and $(_SRCDIR), so it lives in src\dshow itself), not into
// dsutil.lib, so its symbols always win over strmbase.lib's.
//
// The DirectShow base classes' own dllentry.cpp (in strmbase.lib) is
// quartz.dll's (WMI setup, filter graph cache), so each filter DLL brings
// this small one instead: the globals the base classes need (g_hInst,
// g_amPlatform, g_osInfo), a class factory over g_Templates[],
// DllGetClassObject and DllCanUnloadNow. Defining these keeps the linker
// from pulling strmbase's dllentry.obj. Registration is static
// (files\platform.reg), so DllRegisterServer only reports success.
//
#include <windows.h>
#include <streams.h>

extern CFactoryTemplate g_Templates[];
extern int g_cTemplates;

HINSTANCE g_hInst;
DWORD g_amPlatform;
OSVERSIONINFO g_osInfo;

static LONG g_cLocks;

class CDsClassFactory : public IClassFactory, public CBaseObject
{
public:
    CDsClassFactory(const CFactoryTemplate *pTemplate)
        : CBaseObject(NAME("CEonPi class factory")), m_pTemplate(pTemplate), m_cRef(0) {}

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv)
    {
        if (ppv == NULL) return E_POINTER;
        *ppv = NULL;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = (IClassFactory *)this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() { return (ULONG)InterlockedIncrement(&m_cRef); }
    STDMETHODIMP_(ULONG) Release()
    {
        LONG n = InterlockedDecrement(&m_cRef);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    STDMETHODIMP CreateInstance(LPUNKNOWN pUnkOuter, REFIID riid, void **ppv)
    {
        HRESULT hr = S_OK;
        CUnknown *pObj;

        if (ppv == NULL) return E_POINTER;
        *ppv = NULL;
        // COM aggregation rule: an outer object asks for IUnknown only
        if (pUnkOuter != NULL && riid != IID_IUnknown) return E_NOINTERFACE;
        pObj = m_pTemplate->CreateInstance(pUnkOuter, &hr);
        if (pObj == NULL) return SUCCEEDED(hr) ? E_OUTOFMEMORY : hr;
        if (FAILED(hr)) {
            delete pObj;
            return hr;
        }
        pObj->NonDelegatingAddRef();
        hr = pObj->NonDelegatingQueryInterface(riid, ppv);
        pObj->NonDelegatingRelease();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL fLock)
    {
        if (fLock) InterlockedIncrement(&g_cLocks);
        else InterlockedDecrement(&g_cLocks);
        return S_OK;
    }

private:
    const CFactoryTemplate *m_pTemplate;
    LONG m_cRef;
};

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void **ppv)
{
    int i;

    if (ppv == NULL) return E_POINTER;
    *ppv = NULL;
    if (riid != IID_IUnknown && riid != IID_IClassFactory) return E_NOINTERFACE;
    for (i = 0; i < g_cTemplates; i++) {
        if (g_Templates[i].IsClassID(rclsid)) {
            CDsClassFactory *pFactory = new CDsClassFactory(&g_Templates[i]);
            if (pFactory == NULL) return E_OUTOFMEMORY;
            pFactory->AddRef();
            *ppv = (IClassFactory *)pFactory;
            return S_OK;
        }
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow(void)
{
    return (g_cLocks > 0 || CBaseObject::ObjectsActive() > 0) ? S_FALSE : S_OK;
}

STDAPI DllRegisterServer(void)
{
    return S_OK;
}

STDAPI DllUnregisterServer(void)
{
    return S_OK;
}

static void InitClasses(BOOL fLoading)
{
    int i;

    for (i = 0; i < g_cTemplates; i++) {
        if (g_Templates[i].m_lpfnInit != NULL)
            (*g_Templates[i].m_lpfnInit)(fLoading, g_Templates[i].m_ClsID);
    }
}

extern "C" BOOL WINAPI DllMain(HANDLE hInstance, DWORD dwReason, LPVOID pv)
{
    (void)pv;
    switch (dwReason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls((HMODULE)hInstance);
#ifdef DEBUG
        DbgInitialise((HINSTANCE)hInstance);
#endif
        g_hInst = (HINSTANCE)hInstance;
        g_amPlatform = VER_PLATFORM_WIN32_WINDOWS;
        g_osInfo.dwOSVersionInfoSize = sizeof(g_osInfo);
        if (GetVersionEx(&g_osInfo)) g_amPlatform = g_osInfo.dwPlatformId;
        InitClasses(TRUE);
        break;
    case DLL_PROCESS_DETACH:
        InitClasses(FALSE);
#ifdef DEBUG
        DbgTerminate();
#endif
        break;
    }
    return TRUE;
}
