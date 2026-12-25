//
// testagent.cpp - remote control for the test bench (src\apps\testagent)
//
// Listens on TCP port 5710 for utils\bench.py on the PC (docs\automation.md).
// One command per connection, ASCII lines:
//
//   agent:  CEonPi-agent 1 paired            (or: unpaired)
//   PC:     <key> <command>
//   agent:  OK [text]                        (or: ERR <text>)
//
//   info       uptime, whether the desktop is up, build date
//   shutdown   SetSystemPowerState(POWER_STATE_SUSPEND): halts the board
//   restart    SetSystemPowerState(POWER_STATE_RESET), else IOCTL_HAL_REBOOT
//
// The key: an agent without one accepts "PAIR <key>" once and keeps it in the
// registry; until then it does nothing else. The connection is not encrypted:
// for a trusted network only. That is why this is an optional, off by default
// catalog item.
//
// Started by the kernel through HKLM\init (Launch90, platform.reg). A registry
// that is already on the SD card does not get that entry from a new image, so
// running testagent.exe by hand adds it.
//
// Optional image component: BSP_TESTAGENT=1 (catalog item "Test agent
// (testagent.exe)").
//

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pm.h>
#include <pkfuncs.h>

#define AGENT_CAPTION       TEXT("Test agent")
#define AGENT_PORT          5710
#define AGENT_EVENT         TEXT("CEonPiTestAgent")
#define AGENT_KEY_PATH      TEXT("Software\\CEonPi\\TestAgent")
#define AGENT_KEY_VALUE     TEXT("Key")
#define KEY_MIN             16
#define KEY_MAX             64
#define LINE_MAX_CHARS      200     // longest line from the PC
#define LINE_TIMEOUT_MS     5000    // time the PC has to send it
#define RETRY_MS            2000

enum AGENT_ACTION { ACTION_NONE, ACTION_SHUTDOWN, ACTION_RESTART };

static char g_szKey[KEY_MAX + 1];   // empty = not paired

// ---------------------------------------------------------------------------
// IsValidKey: 16 to 64 letters and digits
//
static BOOL IsValidKey(const char *psz)
{
    int n;

    for (n = 0; psz[n]; n++)
    {
        if (!((psz[n] >= '0' && psz[n] <= '9') ||
              (psz[n] >= 'A' && psz[n] <= 'Z') ||
              (psz[n] >= 'a' && psz[n] <= 'z')))
            return FALSE;
    }
    return (n >= KEY_MIN) && (n <= KEY_MAX);
}

// ---------------------------------------------------------------------------
// LoadKey / SaveKey: the key in the registry
//
static void LoadKey(void)
{
    HKEY hKey;
    WCHAR wsz[KEY_MAX + 1];
    DWORD dwType, cb = sizeof(wsz) - sizeof(WCHAR);
    int n;

    g_szKey[0] = 0;
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, AGENT_KEY_PATH, 0, 0, &hKey) != ERROR_SUCCESS)
        return;
    memset(wsz, 0, sizeof(wsz));
    if ((RegQueryValueEx(hKey, AGENT_KEY_VALUE, NULL, &dwType, (BYTE *)wsz, &cb) == ERROR_SUCCESS) &&
        (dwType == REG_SZ))
    {
        for (n = 0; n < KEY_MAX && wsz[n]; n++)
            g_szKey[n] = (wsz[n] < 128) ? (char)wsz[n] : '?';
        g_szKey[n] = 0;
        if (!IsValidKey(g_szKey))
            g_szKey[0] = 0;
    }
    RegCloseKey(hKey);
}

static BOOL SaveKey(const char *pszKey)
{
    HKEY hKey;
    WCHAR wsz[KEY_MAX + 1];
    DWORD dwDisp;
    LONG lErr;
    int n;

    for (n = 0; pszKey[n]; n++)
        wsz[n] = (WCHAR)pszKey[n];
    wsz[n] = 0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, AGENT_KEY_PATH, 0, NULL, 0, 0, NULL,
                       &hKey, &dwDisp) != ERROR_SUCCESS)
        return FALSE;
    lErr = RegSetValueEx(hKey, AGENT_KEY_VALUE, 0, REG_SZ, (const BYTE *)wsz,
                         (n + 1) * sizeof(WCHAR));
    RegCloseKey(hKey);
    if (lErr != ERROR_SUCCESS)
        return FALSE;
    RegFlushKey(HKEY_LOCAL_MACHINE);
    strcpy(g_szKey, pszKey);
    return TRUE;
}

// ---------------------------------------------------------------------------
// InstallAutostart: the HKLM\init entry that platform.reg has for new
// registries: start after the device manager (20) and GWES (30).
//
static LONG InstallAutostart(void)
{
    static const BYTE abDepend[] = { 0x14, 0x00, 0x1E, 0x00 };
    static const WCHAR wszExe[] = L"testagent.exe";
    HKEY hKey;
    LONG lErr;

    lErr = RegOpenKeyEx(HKEY_LOCAL_MACHINE, TEXT("init"), 0, 0, &hKey);
    if (lErr != ERROR_SUCCESS)
        return lErr;
    lErr = RegSetValueEx(hKey, TEXT("Launch90"), 0, REG_SZ, (const BYTE *)wszExe, sizeof(wszExe));
    if (lErr == ERROR_SUCCESS)
        lErr = RegSetValueEx(hKey, TEXT("Depend90"), 0, REG_BINARY, abDepend, sizeof(abDepend));
    RegCloseKey(hKey);
    if (lErr == ERROR_SUCCESS)
        lErr = RegFlushKey(HKEY_LOCAL_MACHINE);
    return lErr;
}

// ---------------------------------------------------------------------------
// SendText / RecvLine
//
static void SendText(SOCKET s, const char *psz)
{
    int cb = (int)strlen(psz);
    int n;

    while (cb > 0)
    {
        n = send(s, psz, cb, 0);
        if (n <= 0)
            return;
        psz += n;
        cb -= n;
    }
}

// Reads one line without its CR LF. FALSE: too long, too slow or closed.
static BOOL RecvLine(SOCKET s, char *psz, int cchMax)
{
    DWORD dwStart = GetTickCount();
    DWORD dwUsed;
    int cch = 0;
    char ch;
    fd_set fds;
    struct timeval tv;

    for (;;)
    {
        dwUsed = GetTickCount() - dwStart;
        if (dwUsed >= LINE_TIMEOUT_MS)
            return FALSE;
        FD_ZERO(&fds);
        FD_SET(s, &fds);
        tv.tv_sec = (LINE_TIMEOUT_MS - dwUsed) / 1000;
        tv.tv_usec = ((LINE_TIMEOUT_MS - dwUsed) % 1000) * 1000;
        if (select(0, &fds, NULL, NULL, &tv) <= 0)
            return FALSE;
        if (recv(s, &ch, 1, 0) != 1)
            return FALSE;
        if (ch == '\n')
        {
            if (cch > 0 && psz[cch - 1] == '\r')
                cch--;
            psz[cch] = 0;
            return TRUE;
        }
        if (cch >= cchMax - 1)
            return FALSE;
        psz[cch++] = ch;
    }
}

// ---------------------------------------------------------------------------
// HandleClient: one connection. Returns what to do after it is closed.
//
static AGENT_ACTION HandleClient(SOCKET s)
{
    char szLine[LINE_MAX_CHARS];
    char szReply[128];
    char *pszCmd;

    SendText(s, g_szKey[0] ? "CEonPi-agent 1 paired\r\n" : "CEonPi-agent 1 unpaired\r\n");
    if (!RecvLine(s, szLine, LINE_MAX_CHARS))
        return ACTION_NONE;

    pszCmd = strchr(szLine, ' ');
    if (pszCmd == NULL)
    {
        SendText(s, "ERR bad command\r\n");
        return ACTION_NONE;
    }
    *pszCmd++ = 0;

    if (g_szKey[0] == 0)
    {
        if (strcmp(szLine, "PAIR") != 0)
            SendText(s, "ERR not paired\r\n");
        else if (!IsValidKey(pszCmd))
            SendText(s, "ERR the key must be 16 to 64 letters and digits\r\n");
        else if (!SaveKey(pszCmd))
            SendText(s, "ERR cannot write the registry\r\n");
        else
        {
            RETAILMSG(1, (TEXT("testagent: paired\r\n")));
            SendText(s, "OK paired\r\n");
        }
        return ACTION_NONE;
    }

    if (strcmp(szLine, g_szKey) != 0)
    {
        RETAILMSG(1, (TEXT("testagent: wrong key\r\n")));
        Sleep(1000);        // slows down guessing
        SendText(s, "ERR wrong key\r\n");
        return ACTION_NONE;
    }

    if (strcmp(pszCmd, "info") == 0)
    {
        // The taskbar is the last part of the standard shell to come up
        sprintf(szReply, "OK uptime_ms=%u desktop=%d build=%s %s\r\n",
                GetTickCount(), FindWindow(TEXT("HHTaskBar"), NULL) ? 1 : 0,
                __DATE__, __TIME__);
        SendText(s, szReply);
        return ACTION_NONE;
    }
    if (strcmp(pszCmd, "shutdown") == 0)
    {
        SendText(s, "OK shutting down\r\n");
        return ACTION_SHUTDOWN;
    }
    if (strcmp(pszCmd, "restart") == 0)
    {
        SendText(s, "OK restarting\r\n");
        return ACTION_RESTART;
    }
    SendText(s, "ERR unknown command\r\n");
    return ACTION_NONE;
}

// ---------------------------------------------------------------------------
// RunAction: see src\apps\poweroff for the two ways out. Returns only if the
// power manager refused.
//
static void RunAction(AGENT_ACTION action)
{
    DWORD dwErr;

    Sleep(500);             // lets the answer reach the PC
    if (action == ACTION_SHUTDOWN)
    {
        RETAILMSG(1, (TEXT("testagent: shutdown\r\n")));
        dwErr = SetSystemPowerState(NULL, POWER_STATE_SUSPEND, POWER_FORCE);
    }
    else
    {
        RETAILMSG(1, (TEXT("testagent: restart\r\n")));
        dwErr = SetSystemPowerState(NULL, POWER_STATE_RESET, POWER_FORCE);
        if (dwErr != ERROR_SUCCESS)
            KernelIoControl(IOCTL_HAL_REBOOT, NULL, 0, NULL, 0, NULL);
    }
    RETAILMSG(1, (TEXT("testagent: ***FAILED***, error %u\r\n"), dwErr));
}

// ---------------------------------------------------------------------------
// ServerThread: listens for ever. The network may come up long after us, and
// the listening socket is made again if it fails.
//
static DWORD WINAPI ServerThread(LPVOID pvParam)
{
    WSADATA wsa;
    SOCKET sListen, s;
    struct sockaddr_in addr;
    struct linger ling;
    AGENT_ACTION action;

    while (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        Sleep(RETRY_MS);

    for (;;)
    {
        sListen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sListen != INVALID_SOCKET)
        {
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_port = htons(AGENT_PORT);
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            if ((bind(sListen, (struct sockaddr *)&addr, sizeof(addr)) == 0) &&
                (listen(sListen, 2) == 0))
            {
                RETAILMSG(1, (TEXT("testagent: listening on port %d, %s\r\n"), AGENT_PORT,
                    g_szKey[0] ? TEXT("paired") : TEXT("not paired")));
                while ((s = accept(sListen, NULL, NULL)) != INVALID_SOCKET)
                {
                    action = HandleClient(s);
                    // Send what is queued, then close
                    ling.l_onoff = 1;
                    ling.l_linger = 2;
                    setsockopt(s, SOL_SOCKET, SO_LINGER, (const char *)&ling, sizeof(ling));
                    shutdown(s, SD_SEND);
                    closesocket(s);
                    if (action != ACTION_NONE)
                        RunAction(action);
                }
            }
            closesocket(sListen);
        }
        Sleep(RETRY_MS);
    }
}

// ---------------------------------------------------------------------------
// WinMain: the kernel passes the launch number (90); no argument = by hand
//
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR pszCmdLine, int nCmdShow)
{
    HANDLE hEvent, hThread;
    BOOL fRunning;
    DWORD dwLaunch = _wtol(pszCmdLine);
    LONG lErr;
    TCHAR sz[160];

    SetLastError(ERROR_SUCCESS);    // CreateEvent sets it only if the event exists
    hEvent = CreateEvent(NULL, TRUE, FALSE, AGENT_EVENT);
    fRunning = (hEvent != NULL) && (GetLastError() == ERROR_ALREADY_EXISTS);
    RETAILMSG(1, (TEXT("testagent: started, launch %u%s\r\n"), dwLaunch,
        fRunning ? TEXT(", already running") : TEXT("")));
    hThread = NULL;
    if (!fRunning)
    {
        LoadKey();
        hThread = CreateThread(NULL, 0, ServerThread, NULL, 0, NULL);
    }

    if (dwLaunch != 0)
    {
        SignalStarted(dwLaunch);
    }
    else
    {
        lErr = InstallAutostart();
        if (lErr == ERROR_SUCCESS)
            wsprintf(sz, TEXT("The test agent is running on port %d and will start with the system."), AGENT_PORT);
        else
            wsprintf(sz, TEXT("The test agent is running on port %d, but cannot be set to start with the system (error %d)."), AGENT_PORT, lErr);
        MessageBox(NULL, sz, AGENT_CAPTION, MB_OK | (lErr == ERROR_SUCCESS ? MB_ICONINFORMATION : MB_ICONERROR));
    }

    if (hThread)
        WaitForSingleObject(hThread, INFINITE);
    return 0;
}
