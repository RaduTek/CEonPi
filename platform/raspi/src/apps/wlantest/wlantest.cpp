//
// wlantest.cpp - Native Wi-Fi test app, CEonPi
//
//   wlantest list [scan]             networks in range
//   wlantest connect <ssid> [-k <file with the key>]
//                                    open or WPA2-PSK; waits for an address.
//                                    REMOVES all other saved networks
//   wlantest forget <ssid>|-all      removes one saved network, or all
//   wlantest status
//   wlantest ping <address> [count] [bytes]
//   wlantest tcp <address> <port> <seconds> [send]
//                                    receives (or sends) from the Wi-Fi address
//   wlantest log                     bcmwlan counters and firmware log (debug log)
//
// "-a <adapter>" before the command picks the adapter (BCMWLAN1, RTWLANU1);
// without it the first Wi-Fi adapter is used.
//
// Exit code 0 = it worked. The key comes from a file so that it does not show
// up in command lines and logs.
//
// Networks go through the Connection Manager (cmnet.dll): it owns the Wi-Fi
// profiles on CE 7, and while it runs the WLAN service answers WlanSetProfile,
// WlanConnect, WlanDisconnect and the other profile calls with error 5
// (access denied). Entries are named after the network, as the CE Wi-Fi window
// does it: netui.dll crashed when one name was reused for different networks.
// Scanning and queries still work through wlanapi.dll.
//
#include <winsock2.h>
#include <windows.h>
#include <initguid.h>
#include <objbase.h>
#include <iphlpapi.h>
#include <ipexport.h>
#include <icmpapi.h>
#include <wlanapi.h>
#include <cmnet.h>
#include <rmnet.h>
#include <cmcspwifi.h>
#include <stdio.h>
#include <stdlib.h>

#define CONNECT_MS              30000
#define ADDRESS_MS              30000

typedef DWORD (WINAPI *PFN_OPEN)(DWORD, PVOID, PDWORD, PHANDLE);
typedef DWORD (WINAPI *PFN_CLOSE)(HANDLE, PVOID);
typedef DWORD (WINAPI *PFN_ENUM)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST *);
typedef DWORD (WINAPI *PFN_SCAN)(HANDLE, const GUID *, const PDOT11_SSID, const PWLAN_RAW_DATA, PVOID);
typedef DWORD (WINAPI *PFN_BSSLIST)(HANDLE, const GUID *, const PDOT11_SSID, DOT11_BSS_TYPE, BOOL, PVOID, PWLAN_BSS_LIST *);
typedef DWORD (WINAPI *PFN_QUERY)(HANDLE, const GUID *, WLAN_INTF_OPCODE, PVOID, PDWORD, PVOID *, PWLAN_OPCODE_VALUE_TYPE);
typedef DWORD (WINAPI *PFN_NOTIFY)(HANDLE, DWORD, BOOL, WLAN_NOTIFICATION_CALLBACK, PVOID, PVOID, PDWORD);
typedef VOID (WINAPI *PFN_FREE)(PVOID);
typedef BOOL (*PFN_CMINIT)(void);
typedef CM_RESULT (*PFN_CMADD)(const WCHAR *, CM_CONNECTION_CONFIG *, DWORD);
typedef CM_RESULT (*PFN_CMDELETE)(const WCHAR *);
typedef CM_RESULT (*PFN_CMENUM)(CM_CONNECTION_TYPE, CM_CONNECTION_NAME_LIST *, DWORD *);

static PFN_OPEN s_pfnOpen;
static PFN_CLOSE s_pfnClose;
static PFN_ENUM s_pfnEnum;
static PFN_SCAN s_pfnScan;
static PFN_BSSLIST s_pfnBssList;
static PFN_QUERY s_pfnQuery;
static PFN_NOTIFY s_pfnNotify;
static PFN_FREE s_pfnFree;
static PFN_CMADD s_pfnCmAdd;
static PFN_CMDELETE s_pfnCmDelete;
static PFN_CMENUM s_pfnCmEnum;

static HANDLE s_hWlan;
static GUID s_Interface;
static char s_szAdapter[128];           // NDIS name; empty = the first one
static DWORD s_dwStart;
static volatile LONG s_lFailed, s_lScanDone;

#define SECONDS                 ((GetTickCount() - s_dwStart) / 1000.0)

static BOOL
LoadApi(void)
{
    HMODULE h = LoadLibrary(L"wlanapi.dll");
    BOOL fOk = TRUE;

    if (h == NULL) {
        printf("no wlanapi.dll in this image (%u)\n", GetLastError());
        return FALSE;
    }
#define GET(p, t, n) if ((p = (t)GetProcAddress(h, n)) == NULL) { printf("no %S\n", n); fOk = FALSE; }
    GET(s_pfnOpen, PFN_OPEN, L"WlanOpenHandle");
    GET(s_pfnClose, PFN_CLOSE, L"WlanCloseHandle");
    GET(s_pfnEnum, PFN_ENUM, L"WlanEnumInterfaces");
    GET(s_pfnScan, PFN_SCAN, L"WlanScan");
    GET(s_pfnBssList, PFN_BSSLIST, L"WlanGetNetworkBssList");
    GET(s_pfnQuery, PFN_QUERY, L"WlanQueryInterface");
    GET(s_pfnNotify, PFN_NOTIFY, L"WlanRegisterNotification");
    GET(s_pfnFree, PFN_FREE, L"WlanFreeMemory");
    return fOk;
}

static BOOL
LoadCm(void)
{
    HMODULE h = LoadLibrary(L"cmnet.dll");
    PFN_CMINIT pfnInit;
    BOOL fOk = TRUE;

    if (h == NULL) {
        printf("no cmnet.dll in this image (%u)\n", GetLastError());
        return FALSE;
    }
    GET(pfnInit, PFN_CMINIT, L"CmApiInit");
    GET(s_pfnCmAdd, PFN_CMADD, L"CmAddConnectionConfig");
    GET(s_pfnCmDelete, PFN_CMDELETE, L"CmDeleteConnectionConfig");
    GET(s_pfnCmEnum, PFN_CMENUM, L"CmEnumConnectionsConfigByType");
    if (fOk && !pfnInit()) {
        printf("CmApiInit failed (%u)\n", GetLastError());
        fOk = FALSE;
    }
    return fOk;
}

static VOID WINAPI
OnNotification(PWLAN_NOTIFICATION_DATA p, PVOID pv)
{
    DWORD dwReason = 0;

    if (p->NotificationSource == WLAN_NOTIFICATION_SOURCE_ACM) {
        if (p->NotificationCode == wlan_notification_acm_scan_complete ||
            p->NotificationCode == wlan_notification_acm_scan_fail) {
            InterlockedExchange((LONG *)&s_lScanDone, 1);
            return;
        }
        if (p->NotificationCode == wlan_notification_acm_connection_attempt_fail ||
            p->NotificationCode == wlan_notification_acm_connection_complete) {
            if (p->pData != NULL && p->dwDataSize >= sizeof(WLAN_CONNECTION_NOTIFICATION_DATA)) {
                dwReason = ((PWLAN_CONNECTION_NOTIFICATION_DATA)p->pData)->wlanReasonCode;
            }
            if (dwReason != 0) InterlockedExchange((LONG *)&s_lFailed, 1);
        }
    }
    printf("  %5.1f s: notification source %u code %u reason 0x%x\n", SECONDS,
        p->NotificationSource, p->NotificationCode, dwReason);
}

static BOOL
OpenWlan(void)
{
    PWLAN_INTERFACE_INFO_LIST pList = NULL;
    DWORD dw, dwVersion = 0, dwTick = GetTickCount();
    BOOL fFound = FALSE;
    DWORD i;
    char sz[128];

    CoInitializeEx(NULL, COINIT_MULTITHREADED);     // wlanapi.dll parses the profile XML in this process
    if (!LoadApi()) return FALSE;
    do {
        dw = s_pfnOpen(WLAN_API_VERSION, NULL, &dwVersion, &s_hWlan);
        if (dw == ERROR_SUCCESS) break;
        Sleep(500);
    } while (GetTickCount() - dwTick < 10000);
    if (dw != ERROR_SUCCESS) {
        printf("WlanOpenHandle failed (%u)\n", dw);
        return FALSE;
    }
    do {
        dw = s_pfnEnum(s_hWlan, NULL, &pList);
        // The description is the NDIS adapter name on CE
        for (i = 0; dw == ERROR_SUCCESS && !fFound && i < pList->dwNumberOfItems; i++) {
            memset(sz, 0, sizeof(sz));
            wcstombs(sz, pList->InterfaceInfo[i].strInterfaceDescription, sizeof(sz) - 1);
            if (s_szAdapter[0] != 0 && _stricmp(sz, s_szAdapter) != 0) continue;
            strcpy(s_szAdapter, sz);
            s_Interface = pList->InterfaceInfo[i].InterfaceGuid;
            printf("adapter: %s, state %u\n", sz, pList->InterfaceInfo[i].isState);
            fFound = TRUE;
        }
        if (pList != NULL) s_pfnFree(pList);
        pList = NULL;
        if (!fFound) Sleep(500);
    } while (!fFound && GetTickCount() - dwTick < 20000);
    if (!fFound) printf("no Wi-Fi adapter %s (%u)\n", s_szAdapter, dw);
    return fFound;
}

static int
InterfaceState(void)
{
    WLAN_INTERFACE_STATE *pState = NULL;
    DWORD cb = 0;
    int iState = -1;

    if (s_pfnQuery(s_hWlan, &s_Interface, wlan_intf_opcode_interface_state, NULL, &cb,
                   (PVOID *)&pState, NULL) == ERROR_SUCCESS) {
        iState = *pState;
        s_pfnFree(pState);
    }
    return iState;
}

// TRUE when connected to this network
static BOOL
ConnectedTo(const char *pszSsid)
{
    WLAN_CONNECTION_ATTRIBUTES *p = NULL;
    DWORD cb = 0;
    BOOL fYes = FALSE;

    if (s_pfnQuery(s_hWlan, &s_Interface, wlan_intf_opcode_current_connection, NULL, &cb,
                   (PVOID *)&p, NULL) == ERROR_SUCCESS) {
        const DOT11_SSID *pSsid = &p->wlanAssociationAttributes.dot11Ssid;
        fYes = p->isState == wlan_interface_state_connected &&
            pSsid->uSSIDLength == strlen(pszSsid) &&
            memcmp(pSsid->ucSSID, pszSsid, pSsid->uSSIDLength) == 0;
        s_pfnFree(p);
    }
    return fYes;
}

static BOOL
PrintConnection(void)
{
    WLAN_CONNECTION_ATTRIBUTES *p = NULL;
    DWORD cb = 0;
    DWORD dw = s_pfnQuery(s_hWlan, &s_Interface, wlan_intf_opcode_current_connection, NULL, &cb,
                          (PVOID *)&p, NULL);

    if (dw != ERROR_SUCCESS) {
        printf("not connected (%u)\n", dw);
        return FALSE;
    }
    const UCHAR *b = p->wlanAssociationAttributes.dot11Bssid;
    char sz[DOT11_SSID_MAX_LENGTH + 1];
    DWORD cch = min(p->wlanAssociationAttributes.dot11Ssid.uSSIDLength, DOT11_SSID_MAX_LENGTH);
    memcpy(sz, p->wlanAssociationAttributes.dot11Ssid.ucSSID, cch);
    sz[cch] = 0;
    printf("connected: \"%s\", %02x:%02x:%02x:%02x:%02x:%02x, signal %u %%, authentication %u, cipher %u\n",
        sz, b[0], b[1], b[2], b[3], b[4], b[5],
        p->wlanAssociationAttributes.wlanSignalQuality,
        p->wlanSecurityAttributes.dot11AuthAlgorithm, p->wlanSecurityAttributes.dot11CipherAlgorithm);
    s_pfnFree(p);
    return TRUE;
}

static void
Scan(void)
{
    DWORD dwTick = GetTickCount(), dw;

    s_lScanDone = 0;
    dw = s_pfnScan(s_hWlan, &s_Interface, NULL, NULL, NULL);
    if (dw != ERROR_SUCCESS) printf("WlanScan: %u\n", dw);
    while (!s_lScanDone && GetTickCount() - dwTick < 10000) Sleep(50);
    printf("scan %s after %u ms\n", s_lScanDone ? "done" : "not reported done", GetTickCount() - dwTick);
}

static int
List(void)
{
    PWLAN_BSS_LIST pList = NULL;
    DWORD dw, i, j;

    dw = s_pfnBssList(s_hWlan, &s_Interface, NULL, dot11_BSS_type_any, FALSE, NULL, &pList);
    if (dw != ERROR_SUCCESS) {
        printf("WlanGetNetworkBssList failed (%u)\n", dw);
        return 1;
    }
    printf("%u access points\n", pList->dwNumberOfItems);
    for (i = 0; i < pList->dwNumberOfItems; i++) {
        PWLAN_BSS_ENTRY p = &pList->wlanBssEntries[i];
        char sz[33];
        for (j = 0; j < p->dot11Ssid.uSSIDLength && j < 32; j++) {
            UCHAR c = p->dot11Ssid.ucSSID[j];
            sz[j] = (c >= 0x20 && c < 0x7F) ? c : '?';
        }
        sz[j] = 0;
        printf("  %02x:%02x:%02x:%02x:%02x:%02x  %7u kHz  %4d dBm  %s  \"%s\"\n",
            p->dot11Bssid[0], p->dot11Bssid[1], p->dot11Bssid[2], p->dot11Bssid[3],
            p->dot11Bssid[4], p->dot11Bssid[5], p->ulChCenterFrequency, p->lRssi,
            (p->usCapabilityInformation & 0x10) ? "protected" : "open     ", sz);
    }
    i = pList->dwNumberOfItems;
    s_pfnFree(pList);
    return (i != 0) ? 0 : 1;
}

static void
AppendXml(WCHAR *pszOut, DWORD cch, const char *psz)
{
    WCHAR *p = pszOut + wcslen(pszOut);

    for (; *psz != 0 && p < pszOut + cch - 8; psz++) {
        switch (*psz) {
        case '&': wcscpy(p, L"&amp;"); p += 5; break;
        case '<': wcscpy(p, L"&lt;"); p += 4; break;
        case '>': wcscpy(p, L"&gt;"); p += 4; break;
        default: *p++ = (UCHAR)*psz; *p = 0; break;
        }
    }
}

static BOOL
AdapterInfo(IP_ADAPTER_INFO *pOut)
{
    ULONG cb = 0;
    IP_ADAPTER_INFO *pList, *p;
    BOOL fFound = FALSE;

    GetAdaptersInfo(NULL, &cb);
    pList = (IP_ADAPTER_INFO *)malloc(cb + 1024);
    cb += 1024;
    if (pList != NULL && GetAdaptersInfo(pList, &cb) == ERROR_SUCCESS) {
        for (p = pList; p != NULL; p = p->Next) {
            if (_stricmp(p->AdapterName, s_szAdapter) == 0) {
                *pOut = *p;
                fFound = TRUE;
            }
        }
    }
    free(pList);
    return fFound && strcmp(pOut->IpAddressList.IpAddress.String, "0.0.0.0") != 0;
}

static BOOL
PrintAddress(void)
{
    IP_ADAPTER_INFO info;

    if (!AdapterInfo(&info)) {
        printf("no IP address\n");
        return FALSE;
    }
    printf("address %s, mask %s, gateway %s, DHCP server %s\n", info.IpAddressList.IpAddress.String,
        info.IpAddressList.IpMask.String, info.GatewayList.IpAddress.String,
        info.DhcpServer.IpAddress.String);
    return strncmp(info.IpAddressList.IpAddress.String, "169.254.", 8) != 0;
}

static int
Forget(const char *pszSsid)
{
    WCHAR szName[CM_CONNECTION_NAME_LENGTH];
    CM_CONNECTION_NAME_LIST *pList;
    DWORD i, cb = 16384;
    CM_RESULT cr;

    if (!LoadCm()) return 2;
    if (strcmp(pszSsid, "-all") != 0) {
        _snwprintf(szName, CM_CONNECTION_NAME_LENGTH - 1, L"%S", pszSsid);
        szName[CM_CONNECTION_NAME_LENGTH - 1] = 0;
        cr = s_pfnCmDelete(szName);
        printf("CmDeleteConnectionConfig: 0x%x\n", cr);
        return (cr == CMRE_SUCCESS) ? 0 : 1;
    }
    pList = (CM_CONNECTION_NAME_LIST *)calloc(1, cb);
    if (pList == NULL) return 2;
    pList->Version = CM_CURRENT_VERSION;
    cr = s_pfnCmEnum(CM_CSP_WIFI_TYPE, pList, &cb);
    if (cr != CMRE_SUCCESS) {
        printf("CmEnumConnectionsConfigByType: 0x%x\n", cr);
    } else {
        for (i = 0; i < pList->cConnection; i++) {
            cr = s_pfnCmDelete(pList->Connection[i].szName);
            printf("%S: 0x%x\n", pList->Connection[i].szName, cr);
        }
    }
    free(pList);
    return (cr == CMRE_SUCCESS) ? 0 : 1;
}

static int
Connect(const char *pszSsid, const char *pszKeyFile)
{
    static WCHAR szXml[4096];
    char szKey[80] = "";
    WCHAR szName[CM_CONNECTION_NAME_LENGTH];
    CM_CONNECTION_CONFIG *pConfig;
    CspWiFiSpecificInfo *pWifi;
    CM_RESULT cr;
    IP_ADAPTER_INFO info, last;
    char szOld[16];
    DWORD cbXml, cbWifi, cb, dwTick, dwStable;
    int iState = -1, iLast = -1;
    BOOL fConnected = FALSE;

    if (!LoadCm()) return 2;
    memset(&info, 0, sizeof(info));
    AdapterInfo(&info);
    strcpy(szOld, info.IpAddressList.IpAddress.String);
    if (pszKeyFile != NULL) {
        FILE *f = fopen(pszKeyFile, "r");
        if (f == NULL || fgets(szKey, sizeof(szKey), f) == NULL) {
            printf("cannot read the key file\n");
            return 2;
        }
        fclose(f);
        szKey[strcspn(szKey, "\r\n")] = 0;
    }
    wcscpy(szXml, L"<?xml version=\"1.0\"?><WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\"><name>");
    AppendXml(szXml, 4096, pszSsid);
    wcscat(szXml, L"</name><SSIDConfig><SSID><name>");
    AppendXml(szXml, 4096, pszSsid);
    wcscat(szXml, L"</name></SSID></SSIDConfig><connectionType>ESS</connectionType><connectionMode>manual</connectionMode><MSM><security><authEncryption>");
    if (szKey[0] == 0) {
        wcscat(szXml, L"<authentication>open</authentication><encryption>none</encryption><useOneX>false</useOneX></authEncryption>");
    } else {
        wcscat(szXml, L"<authentication>WPA2PSK</authentication><encryption>AES</encryption><useOneX>false</useOneX></authEncryption><sharedKey><keyType>passPhrase</keyType><protected>false</protected><keyMaterial>");
        AppendXml(szXml, 4096, szKey);
        wcscat(szXml, L"</keyMaterial></sharedKey>");
    }
    wcscat(szXml, L"</security></MSM></WLANProfile>");

    cbXml = (wcslen(szXml) + 1) * sizeof(WCHAR);
    cbWifi = offsetof(CspWiFiSpecificInfo, DevConfigXml) + cbXml;
    cb = CmGetConnectionConfigNeededSize(cbWifi);
    if (cb < sizeof(*pConfig)) cb = sizeof(*pConfig);
    pConfig = (CM_CONNECTION_CONFIG *)calloc(1, cb);
    if (pConfig == NULL) return 2;
    // Same values as the CE Wi-Fi window; the characteristics stay 0
    pConfig->Version = CM_CURRENT_VERSION;
    _snwprintf(pConfig->szDescription, CM_CONNECTION_DESCRIPTION_LENGTH - 1, L"%S", pszSsid);
    pConfig->Type = CM_CSP_WIFI_TYPE;
    pConfig->ConnectBehavior = CMCB_ALWAYS_CONNECTED;
    pConfig->AutoReconnect.ReconnectAlg = CMTR_DEFAULT;
    pConfig->fEnabled = TRUE;
    pConfig->cbTypeSpecificInfo = cbWifi;
    pWifi = (CspWiFiSpecificInfo *)pConfig->TypeSpecificInfo;
    pWifi->Version = CSP_WIFI_SPECIFIC_INFO_VERSION;
    pWifi->InterfaceSpecific = TRUE;
    pWifi->InterfaceGuid = s_Interface;
    pWifi->cbUserDataOffset = cbXml;        // no EAP user data
    pWifi->cbDevConfig = cbXml;
    memcpy(pWifi->DevConfigXml, szXml, cbXml);

    _snwprintf(szName, CM_CONNECTION_NAME_LENGTH - 1, L"%S", pszSsid);
    szName[CM_CONNECTION_NAME_LENGTH - 1] = 0;
    s_dwStart = GetTickCount();
    s_lFailed = 0;
    // A new entry does not take over from a connected one
    Forget("-all");
    cr = s_pfnCmAdd(szName, pConfig, cb);
    memset(szXml, 0, sizeof(szXml));
    free(pConfig);
    if (cr != CMRE_SUCCESS) {
        printf("CmAddConnectionConfig failed (0x%x)\n", cr);
        return 1;
    }
    while (GetTickCount() - s_dwStart < CONNECT_MS) {
        iState = InterfaceState();
        if (iState != iLast) printf("  %5.1f s: state %d\n", SECONDS, iState);
        iLast = iState;
        fConnected = ConnectedTo(pszSsid);
        if (fConnected) break;
        Sleep(50);
    }
    if (!fConnected) {
        printf("NOT CONNECTED to \"%s\" after %.1f s\n", pszSsid, SECONDS);
        return 1;
    }
    printf("CONNECTED to \"%s\" after %.1f s\n", pszSsid, SECONDS);
    PrintConnection();
    // DHCP first tries the old lease, so the old network's address can stay
    // for 5 to 9 s. An address that is not the one from before counts after 1 s,
    // the same address only after 10 s.
    dwTick = dwStable = GetTickCount();
    memset(&last, 0, sizeof(last));
    while (GetTickCount() - dwTick < ADDRESS_MS) {
        memset(&info, 0, sizeof(info));
        if (!AdapterInfo(&info) || info.GatewayList.IpAddress.String[0] == '0' ||
            strncmp(info.IpAddressList.IpAddress.String, "169.254.", 8) == 0 ||     // DHCP still running
            strcmp(info.IpAddressList.IpAddress.String, last.IpAddressList.IpAddress.String) != 0 ||
            strcmp(info.GatewayList.IpAddress.String, last.GatewayList.IpAddress.String) != 0) {
            dwStable = GetTickCount();
            last = info;
        }
        if (GetTickCount() - dwStable >=
            (DWORD)((strcmp(info.IpAddressList.IpAddress.String, szOld) != 0) ? 1000 : 10000)) break;
        Sleep(100);
    }
    printf("  %5.1f s: ", SECONDS);
    return PrintAddress() ? 0 : 1;
}

static int
Ping(const char *pszAddress, DWORD nCount, DWORD cb)
{
    HANDLE h = IcmpCreateFile();
    char *pSend = (char *)malloc(cb + 1), *pReply = (char *)malloc(cb + 256);
    DWORD i, dw, nOk = 0, dwSum = 0, dwMax = 0, dwMin = 0xFFFFFFFF, dwTick = GetTickCount();

    if (h == INVALID_HANDLE_VALUE || pSend == NULL || pReply == NULL) return 2;
    memset(pSend, 'w', cb);
    for (i = 0; i < nCount; i++) {
        if (IcmpSendEcho(h, inet_addr(pszAddress), pSend, (WORD)cb, NULL, pReply, cb + 256, 1000) != 0 &&
            ((ICMP_ECHO_REPLY *)pReply)->Status == IP_SUCCESS) {
            dw = ((ICMP_ECHO_REPLY *)pReply)->RoundTripTime;
            nOk++;
            dwSum += dw;
            if (dw > dwMax) dwMax = dw;
            if (dw < dwMin) dwMin = dw;
        }
    }
    dwTick = GetTickCount() - dwTick;
    printf("ping %s, %u bytes: %u of %u answered, min %u avg %.1f max %u ms, %u ms in all\n", pszAddress,
        cb, nOk, nCount, nOk ? dwMin : 0, nOk ? (double)dwSum / nOk : 0.0, dwMax, dwTick);
    IcmpCloseHandle(h);
    return (nOk * 10 >= nCount * 9) ? 0 : 1;
}

static int
Tcp(const char *pszAddress, int iPort, DWORD dwSeconds, BOOL fSend)
{
    static char ab[65536];
    IP_ADAPTER_INFO info;
    SOCKADDR_IN sa;
    WSADATA wsa;
    SOCKET s;
    DWORD dwTick, dwMs, dwIdle0, dwIdle;
    double dBytes = 0;
    int n = 0;

    if (s_szAdapter[0] == 0 && !OpenWlan()) return 2;       // the first adapter's name
    if (!AdapterInfo(&info)) {
        printf("no IP address\n");
        return 1;
    }
    WSAStartup(MAKEWORD(2, 2), &wsa);
    s = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = inet_addr(info.IpAddressList.IpAddress.String);
    if (bind(s, (SOCKADDR *)&sa, sizeof(sa)) != 0) printf("bind failed (%d)\n", WSAGetLastError());
    n = 128 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&n, sizeof(n));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (char *)&n, sizeof(n));
    sa.sin_addr.s_addr = inet_addr(pszAddress);
    sa.sin_port = htons((u_short)iPort);
    if (connect(s, (SOCKADDR *)&sa, sizeof(sa)) != 0) {
        printf("connect failed (%d)\n", WSAGetLastError());
        return 1;
    }
    send(s, fSend ? "S" : "R", 1, 0);
    dwTick = GetTickCount();
    dwIdle0 = GetIdleTime();
    while ((dwMs = GetTickCount() - dwTick) < dwSeconds * 1000) {
        n = fSend ? send(s, ab, sizeof(ab), 0) : recv(s, ab, sizeof(ab), 0);
        if (n <= 0) break;
        dBytes += n;
    }
    dwIdle = GetIdleTime() - dwIdle0;
    printf("TCP %s from %s: %.0f bytes in %u ms = %.2f Mbit/s, CPU 0 idle %u %%%s\n",
        fSend ? "send" : "receive", info.IpAddressList.IpAddress.String, dBytes, dwMs,
        dwMs ? dBytes * 8 / 1000 / dwMs : 0.0, dwMs ? dwIdle * 100 / dwMs : 0,
        (n <= 0) ? " (connection ended early)" : "");
    closesocket(s);
    return (n > 0) ? 0 : 1;
}

static int
DriverLog(void)
{
    HANDLE h = CreateFile(L"BWL1:", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    DWORD cb;

    if (h == INVALID_HANDLE_VALUE) {
        printf("no bcmwlan driver (%u)\n", GetLastError());
        return 1;
    }
    DeviceIoControl(h, 1, NULL, 0, NULL, 0, &cb, NULL);
    DeviceIoControl(h, 2, NULL, 0, NULL, 0, &cb, NULL);
    CloseHandle(h);
    printf("written to the debug log\n");
    return 0;
}

int
wmain(int argc, WCHAR *argv[])
{
    char aszArg[6][128];
    int i, iResult = 2;

    memset(aszArg, 0, sizeof(aszArg));
    if (argc >= 3 && wcscmp(argv[1], L"-a") == 0) {
        wcstombs(s_szAdapter, argv[2], sizeof(s_szAdapter) - 1);
        argv += 2;
        argc -= 2;
    }
    for (i = 1; i < argc && i <= 6; i++) wcstombs(aszArg[i - 1], argv[i], 127);
    s_dwStart = GetTickCount();

    if (strcmp(aszArg[0], "log") == 0) return DriverLog();
    if (strcmp(aszArg[0], "ping") == 0 && argc >= 3) {
        return Ping(aszArg[1], (argc > 3) ? atoi(aszArg[2]) : 10, (argc > 4) ? atoi(aszArg[3]) : 32);
    }
    if (strcmp(aszArg[0], "tcp") == 0 && argc >= 5) {
        return Tcp(aszArg[1], atoi(aszArg[2]), atoi(aszArg[3]), strcmp(aszArg[4], "send") == 0);
    }
    if (argc < 2 || !OpenWlan()) {
        if (argc < 2) printf("wlantest [-a adapter] list|connect|forget|status|ping|tcp|log\n");
        return 2;
    }
    s_pfnNotify(s_hWlan, WLAN_NOTIFICATION_SOURCE_ALL, FALSE, OnNotification, NULL, NULL, NULL);
    if (strcmp(aszArg[0], "list") == 0) {
        if (strcmp(aszArg[1], "scan") == 0) Scan();
        iResult = List();
    } else if (strcmp(aszArg[0], "connect") == 0 && argc >= 3) {
        iResult = Connect(aszArg[1], (strcmp(aszArg[2], "-k") == 0) ? aszArg[3] : NULL);
    } else if (strcmp(aszArg[0], "forget") == 0 && argc >= 3) {
        iResult = Forget(aszArg[1]);
    } else if (strcmp(aszArg[0], "status") == 0) {
        iResult = (PrintConnection() && PrintAddress()) ? 0 : 1;
    }
    s_pfnNotify(s_hWlan, WLAN_NOTIFICATION_SOURCE_NONE, FALSE, NULL, NULL, NULL, NULL);
    s_pfnClose(s_hWlan, NULL);
    return iResult;
}
