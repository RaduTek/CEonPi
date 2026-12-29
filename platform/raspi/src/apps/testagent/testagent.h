//
// testagent.h - shared by testagent.cpp (server) and agentcmd.cpp (commands)
//

#define LINE_MAX_CHARS      1024    // longest line from the PC

extern CRITICAL_SECTION g_csAgent;  // pairing, and starting a program

// testagent.cpp
BOOL SendData(SOCKET s, const void *pv, DWORD cb);
void SendText(SOCKET s, const char *psz);
// One recv: bytes read, 0 closed, -1 error or nothing for dwTimeoutMs
int RecvData(SOCKET s, void *pv, int cb, DWORD dwTimeoutMs);

// agentcmd.cpp. Changes the text of the command.
BOOL RunCommand(SOCKET s, char *pszCmd);
