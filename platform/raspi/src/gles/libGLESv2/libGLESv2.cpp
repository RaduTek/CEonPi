//
// libGLESv2.dll, CEonPi: DllMain only. The functions are jump stubs
// (stubs.s) into libEGL.dll, where the client and its per-process state live
// (one copy for both DLLs).
//
#include <windows.h>

extern "C" BOOL WINAPI DllMain(HANDLE hInstance, DWORD dwReason, LPVOID)
{
    if (dwReason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls((HMODULE)hInstance);
    return TRUE;
}
