//
// cirdecode.h - IR protocol decoders for cir.dll (cirdecode.c), CEonPi
//
#ifndef __CIRDECODE_H
#define __CIRDECODE_H

// Fills dwProtocol, dwBits, dwScancode, dwAddress, dwCommand and dwFlags of a
// finished frame. Call for every frame in order (repeats refer to the
// previous decoded frame).
void CirDecode(CIR_FRAME *pf);

#endif
