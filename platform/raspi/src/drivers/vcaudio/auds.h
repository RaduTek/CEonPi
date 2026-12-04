//
// auds.h - client of the VideoCore audio service 'AUDS' over vchiq.dll's
// VCQ1: interface (src\sharedinc\vchiqapi.h), CEonPi
//
// One connection for the driver's life: opened on first use (AudsConnect),
// reopened if the firmware closes it. Per stream: AudsConfig, AudsStart,
// AudsWrite* (one packet of at most AUDS_PACKET_BYTES each); AudsStop only
// for pause/reset (the firmware otherwise stays started between streams, so
// the HDMI audio link keeps running).
//
// AudsQueued() = bytes written minus bytes the firmware reported consumed
// (COMPLETE messages). It runs across streams, because the firmware still
// holds the end of one sound when the next opens; only STOP (which drops the
// firmware's data) clears it. If data is out and no COMPLETE comes for
// 500 ms, it is taken as dropped (logged as a stall).
//
// This module wakes nobody: the PDD's clock thread polls AudsQueued().
//
#ifndef __AUDS_H
#define __AUDS_H

#define AUDS_PACKET_BYTES       4000    // as Linux/FreeBSD; < VCHIQ_MAX_MSG_BYTES

typedef struct {
    // since the last AudsStart
    DWORD dwWrites;             // WRITE messages (packets)
    DWORD dwSent;               // bytes written
    DWORD dwCompletes;          // COMPLETE messages counted
    DWORD dwPlayed;             // bytes they reported (includes the end of the
                                // previous stream, reported after its close)
    DWORD dwStarved;            // COMPLETEs with the "ran empty" flag
    // all time
    DWORD dwForeign;            // COMPLETEs for data sent before a STOP (ignored)
    DWORD dwOverrun;            // reported more than was out (clamped)
    DWORD dwStalls;             // data taken as dropped by the stall check
} AUDS_STATS;

// fVerbose: log the write/COMPLETE cadence every 10 s while there is traffic.
BOOL  AudsInit(DWORD dwPriority, BOOL fVerbose);
void  AudsDeinit(void);

// Opens VCQ1:, the service, the receive thread; sends OPEN. TRUE if connected.
BOOL  AudsConnect(void);

// CONTROL (dest, 0 dB) + CONFIG, only when the format or the output changed
// or after a reconnect (a running firmware stream is stopped first).
// bps = 16; dwDest = VC_AUDIO_DEST_HDMI or _HEADPHONES (the firmware's own
// _AUTO plays nowhere).
BOOL  AudsConfig(DWORD dwChannels, DWORD dwRate, DWORD dwBits, DWORD dwDest);

// New stream: statistics reset; START unless the firmware is still started.
BOOL  AudsStart(void);

// The data buffer AudsWrite sends from (AUDS_PACKET_BYTES, 4-byte aligned).
// Fill it, then AudsWrite(cb). One user at a time (the PDD's clock thread,
// or the test tone before any stream).
BYTE *AudsPacketBuffer(void);
BOOL  AudsWrite(DWORD cb);

// STOP (not draining), for pause and reset: the firmware drops its data;
// its late COMPLETEs are ignored. The next AudsStart sends START again.
BOOL  AudsStop(void);

DWORD AudsQueued(void);
void  AudsGetStats(AUDS_STATS *pStats);

#endif
