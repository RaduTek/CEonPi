//
// cirkeys.h - IR remote key injection for cir.dll (cirkeys.c), CEonPi
//
#ifndef __CIRKEYS_H
#define __CIRKEYS_H

// fMceKeymap: inject keys for Windows Media Center remotes (registry
// MceKeymap). dwLog != 0: log every key down / up.
void CirKeysInit(BOOL fMceKeymap, DWORD dwKeyUpMs, DWORD dwRepeatDelayMs, DWORD dwLog);

// A decoded frame (IST, in order)
void CirKeysFrame(const CIR_FRAME *pf);

// Releases a held key whose frames stopped. Returns the ms until it must be
// called again, or INFINITE when no key is down.
DWORD CirKeysPoll(void);

// Releases a held key at once (driver unload)
void CirKeysReleaseAll(void);

#endif
