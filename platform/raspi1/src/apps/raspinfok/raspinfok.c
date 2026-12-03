//
// raspinfok.c - kernel library for raspinfo.exe (src\apps\raspinfok)
//
// A user mode KernelIoControl goes to the stock oalioctl.dll, which does not
// know our OEM IOCTLs (error 50, ERROR_NOT_SUPPORTED). Kernel mode code
// reaches OEMIoControl directly (this is how the K-flag drivers read the MAC
// address). So raspinfo.exe loads this DLL with LoadKernelLibrary and calls
// its IOControl export through KernelLibIoControl; IOControl forwards to
// IOCTL_HAL_MY_GET_BOARD_INFO. See docs\raspinfo.md.
//
#include <windows.h>
#include <pkfuncs.h>
#include <image_cfg.h>

BOOL WINAPI DllEntry(HANDLE hInstDll, DWORD dwReason, LPVOID lpvReserved)
{
    UNREFERENCED_PARAMETER(lpvReserved);
    if (dwReason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls((HMODULE)hInstDll);
    return TRUE;
}

// Called by the kernel for KernelLibIoControl on this library
BOOL IOControl(DWORD dwInstData, DWORD dwCode, LPVOID pIn, DWORD cbIn, LPVOID pOut,
               DWORD cbOut, LPDWORD pcbReturned)
{
    RASPI_BOARD_INFO bi;
    DWORD cb = 0;

    UNREFERENCED_PARAMETER(dwInstData);
    UNREFERENCED_PARAMETER(pIn);
    UNREFERENCED_PARAMETER(cbIn);

    if (dwCode != IOCTL_RASPINFOK_GET_BOARD_INFO || pOut == NULL || cbOut < sizeof(bi)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    memset(&bi, 0, sizeof(bi));
    if (!KernelIoControl(IOCTL_HAL_MY_GET_BOARD_INFO, NULL, 0, &bi, sizeof(bi), &cb))
        return FALSE;
    memcpy(pOut, &bi, sizeof(bi));
    if (pcbReturned != NULL)
        *pcbReturned = sizeof(bi);
    return TRUE;
}
