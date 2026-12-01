//
// vcmem.cpp - memory report for vdectest's leak tests (CEonPi)
//
// Milestone H6: one debug output line with
//   - the free CE RAM (GlobalMemoryStatus),
//   - vchiq.dll's user memory blocks over all handles (IOCTL_VCHIQ_MEM_STATS:
//     allocated, waiting for the VideoCore's RELEASED, totals),
//   - the firmware's free GPU memory ("get_mem reloc" and "get_mem malloc"
//     through our own 'GCMD' service on VCQ1:; the answers are logged as the
//     firmware gives them, an unknown command shows its error text).
// Before and after each run of "vdectest -runs N": the numbers must come back
// to the same values after every run.
//
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vchiqapi.h>
#include "vdectest.h"

#define GCMD_VERSION        1
#define GCMD_TIMEOUT_MS     2000
#define GCMD_MAX_REPLY      1024

// One command through an open 'GCMD' service; the answer text (newline
// removed) or the error goes to pszOut
static void Gencmd(HANDLE hDev, DWORD hService, const char *pszCmd, char *pszOut,
    DWORD cchOut)
{
    BYTE msg[sizeof(VCHIQ_MSG_SEND_HDR) + 64];
    VCHIQ_MSG_SEND_HDR *pHdr = (VCHIQ_MSG_SEND_HDR *)msg;
    VCHIQ_MSG_RECV_IN rin;
    BYTE reply[GCMD_MAX_REPLY];
    DWORD cbCmd = strlen(pszCmd) + 1, cb = 0, cbText, i;
    int nError;

    pszOut[0] = '\0';
    if (cbCmd > sizeof(msg) - sizeof(*pHdr)) return;
    pHdr->hService = hService;
    pHdr->cbData = cbCmd;
    memcpy(msg + sizeof(*pHdr), pszCmd, cbCmd);
    if (!DeviceIoControl(hDev, IOCTL_VCHIQ_MSG_SEND, msg, sizeof(*pHdr) + cbCmd, NULL, 0,
        &cb, NULL)) {
        _snprintf(pszOut, cchOut - 1, "(send failed %u)", GetLastError());
        pszOut[cchOut - 1] = '\0';
        return;
    }
    rin.hService = hService;
    rin.dwTimeoutMs = GCMD_TIMEOUT_MS;
    cb = 0;
    if (!DeviceIoControl(hDev, IOCTL_VCHIQ_MSG_RECV, &rin, sizeof(rin), reply,
        sizeof(reply) - 1, &cb, NULL) || cb < sizeof(int)) {
        _snprintf(pszOut, cchOut - 1, "(no answer %u)", GetLastError());
        pszOut[cchOut - 1] = '\0';
        return;
    }
    memcpy(&nError, reply, sizeof(int));
    cbText = cb - sizeof(int);
    if (cbText > cchOut - 16) cbText = cchOut - 16;
    reply[sizeof(int) + cbText] = '\0';
    for (i = 0; i < cbText; i++) {
        char c = (char)reply[sizeof(int) + i];
        if (c == '\r' || c == '\n') c = ' ';
        reply[sizeof(int) + i] = (BYTE)c;
    }
    if (nError != 0) {
        _snprintf(pszOut, cchOut - 1, "(error %d) %s", nError, (const char *)reply + sizeof(int));
    } else {
        _snprintf(pszOut, cchOut - 1, "%s", (const char *)reply + sizeof(int));
    }
    pszOut[cchOut - 1] = '\0';
}

void MemReport(const char *pszWhen)
{
    MEMORYSTATUS ms;
    VCHIQ_MEM_STATS st;
    VCHIQ_SERVICE_OPEN_IN in;
    HANDLE hDev;
    DWORD hService = 0, cb = 0;
    char szReloc[96], szMalloc[96], szVchiq[160];

    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatus(&ms);

    strcpy(szReloc, "?");
    strcpy(szMalloc, "?");
    strcpy(szVchiq, "vchiq stats not available");
    hDev = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hDev != INVALID_HANDLE_VALUE) {
        memset(&st, 0, sizeof(st));
        if (DeviceIoControl(hDev, IOCTL_VCHIQ_MEM_STATS, NULL, 0, &st, sizeof(st), &cb,
            NULL)) {
            _snprintf(szVchiq, sizeof(szVchiq) - 1, "vchiq blocks %u (%u KB), releasing %u "
                "(%u KB), allocs %u, released %u", st.nBlocks, st.cbBlocks / 1024,
                st.nReleasing, st.cbReleasing / 1024, st.nAllocs, st.nReleased);
            szVchiq[sizeof(szVchiq) - 1] = '\0';
        } else {
            _snprintf(szVchiq, sizeof(szVchiq) - 1, "vchiq MEM_STATS failed (%u: old "
                "vchiq.dll?)", GetLastError());
            szVchiq[sizeof(szVchiq) - 1] = '\0';
        }

        in.dwFourCC = VCHIQ_FOURCC('G', 'C', 'M', 'D');
        in.wVersion = GCMD_VERSION;
        in.wVersionMin = GCMD_VERSION;
        if (DeviceIoControl(hDev, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in), &hService,
            sizeof(hService), &cb, NULL)) {
            Gencmd(hDev, hService, "get_mem reloc", szReloc, sizeof(szReloc));
            Gencmd(hDev, hService, "get_mem malloc", szMalloc, sizeof(szMalloc));
            DeviceIoControl(hDev, IOCTL_VCHIQ_SERVICE_CLOSE, &hService, sizeof(hService),
                NULL, 0, &cb, NULL);
        } else {
            _snprintf(szReloc, sizeof(szReloc) - 1, "(GCMD open failed %u)", GetLastError());
            szReloc[sizeof(szReloc) - 1] = '\0';
        }
        CloseHandle(hDev);
    }

    Log("vdectest: memory %s: CE free %u KB; %s; VC %s, %s", pszWhen,
        ms.dwAvailPhys / 1024, szVchiq, szReloc, szMalloc);
}
