//
// ce_egl.h - internal interface between the CE files of libEGL.dll, CEonPi
//
#ifndef CE_EGL_H
#define CE_EGL_H

extern HINSTANCE g_hInstance;

// Opens VCQ1: and the firmware's services once; FALSE = no OpenGL ES
BOOL CeRpcOpen(void);

#endif
