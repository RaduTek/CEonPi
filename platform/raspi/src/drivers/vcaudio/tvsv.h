//
// tvsv.h - minimal client of the VideoCore firmware's TV service 'TVSV'
// (the service behind Linux "tvservice -s"), CEonPi
//
// Only VC_TV_GET_STATE: is the display in HDMI mode (audio possible) or in
// DVI mode / unplugged? Protocol from Raspberry Pi userland
// interface/vmcs_host/vc_tvservice_defs.h, vc_hdmi.h, vc_vchi_tvservice.c
// (BSD): service 'TVSV' version 1; the request is a 32-bit command code
// (no display id: the default display, as userland on single-display
// firmware); the reply to GET_STATE is 16 bytes (state, width, height,
// frame rate / scan mode), or a single negative int32 on error.
//
#ifndef __TVSV_H
#define __TVSV_H

// GET_STATE state flags (VC_HDMI_NOTIFY_T in vc_hdmi.h)
#define TVSV_HDMI_UNPLUGGED     0x01    // cable detached
#define TVSV_HDMI_ATTACHED      0x02    // attached, display not powered
#define TVSV_HDMI_DVI           0x04    // on, DVI mode (no audio)
#define TVSV_HDMI_HDMI          0x08    // on, HDMI mode

// Composite output (VC_SDTV_NOTIFY_T in vc_sdtv.h): no audio on the video
// signal, so auto plays on the jack (on the B+/A+ the same TRRS jack)
#define TVSV_SDTV_NTSC          0x40000 // composite on, NTSC
#define TVSV_SDTV_PAL           0x80000 // composite on, PAL

// Opens the service on first use (own VCQ1: handle), reopens after an
// error. TRUE and *pdwState = the state flags; FALSE if the firmware did
// not answer. One caller at a time.
BOOL TvsvGetState(DWORD *pdwState);
void TvsvClose(void);

#endif
