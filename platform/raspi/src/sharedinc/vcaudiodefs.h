//
// vcaudiodefs.h - VideoCore audio service ('AUDS') messages, CEonPi
//
// Adapted from Raspberry Pi userland interface/vmcs_host/
// vc_vchi_audioserv_defs.h (licence below): the same message layout with
// fixed-size Windows CE types. The pointer fields of WRITE/COMPLETE are
// 32-bit cookies the firmware echoes back.
//
// Behaviour notes (FreeBSD bcm2835_audio.c, BSD; observed in Linux
// snd-bcm2835): OPEN, START and STOP get no answer; CONTROL, CONFIG and
// CLOSE answer with a RESULT (success 0 = ok). From service version 2 the
// samples follow a WRITE inline, in messages of at most max_packet bytes.
//
/*
Copyright (c) 2012, Broadcom Europe Ltd
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the copyright holder nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/
#ifndef __VCAUDIODEFS_H
#define __VCAUDIODEFS_H

// Service fourcc 'AUDS' (VCHIQ_FOURCC in vchiqapi.h). Version 2 is the first
// with inline samples; we refuse older firmware (min 2).
#define VC_AUDIOSERV_VER            2
#define VC_AUDIOSERV_MIN_VER        2

// Message types
#define VC_AUDIO_MSG_TYPE_RESULT    0   // VC->ARM: answer to CONTROL/CONFIG/CLOSE
#define VC_AUDIO_MSG_TYPE_COMPLETE  1   // VC->ARM: bytes consumed
#define VC_AUDIO_MSG_TYPE_CONFIG    2
#define VC_AUDIO_MSG_TYPE_CONTROL   3
#define VC_AUDIO_MSG_TYPE_OPEN      4
#define VC_AUDIO_MSG_TYPE_CLOSE     5
#define VC_AUDIO_MSG_TYPE_START     6
#define VC_AUDIO_MSG_TYPE_STOP      7
#define VC_AUDIO_MSG_TYPE_WRITE     8
#define VC_AUDIO_MSG_TYPE_LATENCY   9

// CONTROL dest. AUTO is accepted (result 0) but plays nowhere on the current
// firmware (verified 2026-12-01); vcaudio does its own auto (tvsv.cpp).
#define VC_AUDIO_DEST_AUTO          0
#define VC_AUDIO_DEST_HEADPHONES    1   // the firmware's own analog output
#define VC_AUDIO_DEST_HDMI          2

// COMPLETE count: low 16 bits = bytes; bit 30 = the firmware ran empty
#define VC_AUDIO_COMPLETE_COUNT_MASK    0xFFFF
#define VC_AUDIO_COMPLETE_STARVED       (1UL << 30)

typedef struct {
    DWORD channels;
    DWORD samplerate;
    DWORD bps;
    DWORD channelmap;
} VC_AUDIO_CONFIG_T;

typedef struct {
    DWORD volume;           // attenuation in 1/256 dB; 0 = 0 dB
    DWORD dest;
} VC_AUDIO_CONTROL_T;

typedef struct {
    DWORD draining;
} VC_AUDIO_STOP_T;

typedef struct {
    DWORD count;            // bytes that follow
    DWORD callback;         // cookies echoed in COMPLETE
    DWORD cookie;
    WORD  silence;
    WORD  max_packet;       // bytes per data message
} VC_AUDIO_WRITE_T;

typedef struct {
    LONG  success;          // 0 = ok
} VC_AUDIO_RESULT_T;

typedef struct {
    DWORD count;            // see VC_AUDIO_COMPLETE_*
    DWORD callback;
    DWORD cookie;
} VC_AUDIO_COMPLETE_T;

typedef struct {
    LONG type;              // VC_AUDIO_MSG_TYPE_*
    union {
        VC_AUDIO_CONFIG_T   config;
        VC_AUDIO_CONTROL_T  control;
        VC_AUDIO_STOP_T     stop;
        VC_AUDIO_WRITE_T    write;
        VC_AUDIO_RESULT_T   result;
        VC_AUDIO_COMPLETE_T complete;
        DWORD               dummy;
    } u;
} VC_AUDIO_MSG_T;           // 20 bytes

#endif
