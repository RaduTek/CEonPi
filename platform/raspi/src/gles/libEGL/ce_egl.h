//
// ce_egl.h - internal interface between the CE files of libEGL.dll, CEonPi
//
#ifndef CE_EGL_H
#define CE_EGL_H

extern HINSTANCE g_hInstance;

// Opens VCQ1: and the firmware's services once; FALSE = no OpenGL ES
BOOL CeRpcOpen(void);

// Another firmware service on the same device; 0 = failed
DWORD CeRpcOpenService(DWORD dwFourCC, WORD wVersion);

// One message to such a service and, if cbReply is not 0, the answer. The
// caller serializes the calls on a service.
BOOL CeRpcMessage(DWORD hService, const void *pv, DWORD cb, void *pvReply, DWORD cbReply);

// ce_window.cpp; from DllMain
BOOL CeWindowInit(void);

#endif
