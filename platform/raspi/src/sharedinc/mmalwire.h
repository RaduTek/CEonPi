//
// mmalwire.h - MMAL messages between the host and the VideoCore (CEonPi)
//
// The message set of the firmware's MMAL worker (VCHIQ service 'mmal'),
// taken from Raspberry Pi userland interface/mmal (mmal_vc_msgs.h,
// mmal_types.h, mmal_format.h, mmal_port.h, mmal_buffer.h, mmal_events.h,
// mmal_encodings.h, mmal_parameters_*.h). Pointer members are written as
// DWORD: they are 32 bits on both sides and the firmware treats the host's
// values as opaque. Layout checked against the Linux vchiq-mmal headers.
//
// Copyright (c) 2012, Broadcom Europe Ltd
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above copyright
//       notice, this list of conditions and the following disclaimer in the
//       documentation and/or other materials provided with the distribution.
//     * Neither the name of the copyright holder nor the
//       names of its contributors may be used to endorse or promote products
//       derived from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
#ifndef __MMALWIRE_H
#define __MMALWIRE_H

#include <windows.h>

//------------------------------------------------------------------------------
// Service
//
// VCHIQ fourcc (first character in the HIGH byte): VCHIQ_FOURCC('m','m','a','l')
#define MMAL_SERVICE_VERSION        16      // WORKER_VER_MAJOR
#define MMAL_SERVICE_VERSION_MIN    10      // WORKER_VER_MINIMUM
#define MMAL_WORKER_MAX_MSG_LEN     512
#define MMAL_FORMAT_EXTRADATA_MAX_SIZE 128
#define MMAL_VC_SHORT_DATA          128
#define MMAL_WORKER_EVENT_SPACE     256
#define MMAL_WORKER_PORT_PARAMETER_SPACE 96

// MMAL fourccs have the first character in the LOW byte
#define MMAL_FOURCC(a, b, c, d) \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | \
     ((DWORD)(BYTE)(c) << 16) | ((DWORD)(BYTE)(d) << 24))

#define MMAL_MAGIC                  MMAL_FOURCC('m', 'm', 'a', 'l')

//------------------------------------------------------------------------------
// Basic types
//
typedef LONG MMAL_STATUS_T;
#define MMAL_SUCCESS                0
#define MMAL_ENOMEM                 1
#define MMAL_ENOSPC                 2
#define MMAL_EINVAL                 3
#define MMAL_ENOSYS                 4
#define MMAL_ENOENT                 5
#define MMAL_ENXIO                  6
#define MMAL_EIO                    7
#define MMAL_ESPIPE                 8
#define MMAL_ECORRUPT               9
#define MMAL_ENOTREADY              10
#define MMAL_ECONFIG                11
#define MMAL_EISCONN                12
#define MMAL_ENOTCONN               13
#define MMAL_EAGAIN                 14
#define MMAL_EFAULT                 15

typedef LONG MMAL_BOOL_T;
typedef DWORD MMAL_FOURCC_T;

#define MMAL_TIME_UNKNOWN           ((__int64)1 << 63)

typedef struct {
    LONG x;
    LONG y;
    LONG width;
    LONG height;
} MMAL_RECT_T;

typedef struct {
    LONG num;
    LONG den;
} MMAL_RATIONAL_T;

//------------------------------------------------------------------------------
// Formats
//
#define MMAL_ES_TYPE_UNKNOWN        0
#define MMAL_ES_TYPE_CONTROL        1
#define MMAL_ES_TYPE_AUDIO          2
#define MMAL_ES_TYPE_VIDEO          3
#define MMAL_ES_TYPE_SUBPICTURE     4

#define MMAL_ES_FORMAT_FLAG_FRAMED  0x1

typedef struct {
    DWORD width;                    // of the buffer (aligned)
    DWORD height;
    MMAL_RECT_T crop;               // visible region
    MMAL_RATIONAL_T frame_rate;
    MMAL_RATIONAL_T par;            // pixel aspect ratio
    MMAL_FOURCC_T color_space;
} MMAL_VIDEO_FORMAT_T;

typedef struct {
    DWORD channels;
    DWORD sample_rate;
    DWORD bits_per_sample;
    DWORD block_align;
} MMAL_AUDIO_FORMAT_T;

typedef struct {
    DWORD x_offset;
    DWORD y_offset;
} MMAL_SUBPICTURE_FORMAT_T;

typedef union {
    MMAL_AUDIO_FORMAT_T audio;
    MMAL_VIDEO_FORMAT_T video;
    MMAL_SUBPICTURE_FORMAT_T subpicture;
} MMAL_ES_SPECIFIC_FORMAT_T;

typedef struct {
    DWORD type;                     // MMAL_ES_TYPE_*
    MMAL_FOURCC_T encoding;
    MMAL_FOURCC_T encoding_variant;
    DWORD es;                       // pointer, opaque on the wire
    DWORD bitrate;
    DWORD flags;                    // MMAL_ES_FORMAT_FLAG_*
    DWORD extradata_size;
    DWORD extradata;                // pointer, opaque on the wire
} MMAL_ES_FORMAT_T;

//------------------------------------------------------------------------------
// Ports
//
#define MMAL_PORT_TYPE_UNKNOWN      0
#define MMAL_PORT_TYPE_CONTROL      1
#define MMAL_PORT_TYPE_INPUT        2
#define MMAL_PORT_TYPE_OUTPUT       3
#define MMAL_PORT_TYPE_CLOCK        4

#define MMAL_PORT_CAPABILITY_PASSTHROUGH                    0x01
#define MMAL_PORT_CAPABILITY_ALLOCATION                     0x02
#define MMAL_PORT_CAPABILITY_SUPPORTS_EVENT_FORMAT_CHANGE   0x04

typedef struct {
    DWORD priv;                     // pointers: opaque on the wire
    DWORD name;
    DWORD type;                     // MMAL_PORT_TYPE_*
    WORD  index;
    WORD  index_all;
    DWORD is_enabled;
    DWORD format;
    DWORD buffer_num_min;
    DWORD buffer_size_min;
    DWORD buffer_alignment_min;
    DWORD buffer_num_recommended;
    DWORD buffer_size_recommended;
    DWORD buffer_num;               // set by the client
    DWORD buffer_size;              // set by the client
    DWORD component;
    DWORD userdata;
    DWORD capabilities;
} MMAL_PORT_T;

//------------------------------------------------------------------------------
// Buffers
//
#define MMAL_BUFFER_HEADER_FLAG_EOS             (1 << 0)
#define MMAL_BUFFER_HEADER_FLAG_FRAME_START     (1 << 1)
#define MMAL_BUFFER_HEADER_FLAG_FRAME_END       (1 << 2)
#define MMAL_BUFFER_HEADER_FLAG_FRAME           (MMAL_BUFFER_HEADER_FLAG_FRAME_START | \
                                                 MMAL_BUFFER_HEADER_FLAG_FRAME_END)
#define MMAL_BUFFER_HEADER_FLAG_KEYFRAME        (1 << 3)
#define MMAL_BUFFER_HEADER_FLAG_DISCONTINUITY   (1 << 4)
#define MMAL_BUFFER_HEADER_FLAG_CONFIG          (1 << 5)
#define MMAL_BUFFER_HEADER_FLAG_CORRUPTED       (1 << 9)
#define MMAL_BUFFER_HEADER_FLAG_DECODEONLY      (1 << 11)
#define MMAL_BUFFER_HEADER_VIDEO_FLAG_INTERLACED      (1 << 16)
#define MMAL_BUFFER_HEADER_VIDEO_FLAG_TOP_FIELD_FIRST (1 << 17)

typedef struct {
    DWORD next;                     // pointers: opaque on the wire
    DWORD priv;
    DWORD cmd;                      // 0, or an MMAL_EVENT_* for events
    DWORD data;                     // zero copy: the VideoCore handle
    DWORD alloc_size;
    DWORD length;
    DWORD offset;
    DWORD flags;                    // MMAL_BUFFER_HEADER_FLAG_*
    __int64 pts;                    // microseconds, or MMAL_TIME_UNKNOWN
    __int64 dts;
    DWORD type;
    DWORD user_data;
} MMAL_BUFFER_HEADER_T;

typedef struct {
    DWORD planes;
    DWORD offset[4];
    DWORD pitch[4];
    DWORD flags;
} MMAL_BUFFER_HEADER_VIDEO_SPECIFIC_T;

typedef union {
    MMAL_BUFFER_HEADER_VIDEO_SPECIFIC_T video;
} MMAL_BUFFER_HEADER_TYPE_SPECIFIC_T;

//------------------------------------------------------------------------------
// Events (buffer cmd)
//
#define MMAL_EVENT_ERROR            MMAL_FOURCC('E', 'R', 'R', 'O')
#define MMAL_EVENT_EOS              MMAL_FOURCC('E', 'E', 'O', 'S')
#define MMAL_EVENT_FORMAT_CHANGED   MMAL_FOURCC('E', 'F', 'C', 'H')
#define MMAL_EVENT_PARAMETER_CHANGED MMAL_FOURCC('E', 'P', 'C', 'H')

// FORMAT_CHANGED event data: this, then an MMAL_ES_FORMAT_T, then its
// MMAL_ES_SPECIFIC_FORMAT_T, then the extradata (userland mmal_events.c).
// With a zero-copy output port the decoder writes the event into one of
// the port's buffers and returns that buffer with cmd = the event (Linux
// bcm2835-codec handle_fmt_changed); otherwise it comes as EVENT_TO_HOST.
typedef struct {
    DWORD buffer_size_min;
    DWORD buffer_num_min;
    DWORD buffer_size_recommended;
    DWORD buffer_num_recommended;
    DWORD format;                   // pointer, opaque on the wire
} MMAL_EVENT_FORMAT_CHANGED_T;

//------------------------------------------------------------------------------
// Encodings
//
#define MMAL_ENCODING_H264          MMAL_FOURCC('H', '2', '6', '4')
#define MMAL_ENCODING_H263          MMAL_FOURCC('H', '2', '6', '3')
#define MMAL_ENCODING_MP4V          MMAL_FOURCC('M', 'P', '4', 'V')
#define MMAL_ENCODING_MP2V          MMAL_FOURCC('M', 'P', '2', 'V')
#define MMAL_ENCODING_MP1V          MMAL_FOURCC('M', 'P', '1', 'V')
#define MMAL_ENCODING_WVC1          MMAL_FOURCC('W', 'V', 'C', '1')
#define MMAL_ENCODING_WMV3          MMAL_FOURCC('W', 'M', 'V', '3')
#define MMAL_ENCODING_I420          MMAL_FOURCC('I', '4', '2', '0')
#define MMAL_ENCODING_OPAQUE        MMAL_FOURCC('O', 'P', 'Q', 'V')

#define MMAL_ENCODING_VARIANT_H264_DEFAULT  0
#define MMAL_ENCODING_VARIANT_H264_AVC1     MMAL_FOURCC('A', 'V', 'C', '1')
#define MMAL_ENCODING_VARIANT_H264_RAW      MMAL_FOURCC('R', 'A', 'W', ' ')

#define MMAL_COLOR_SPACE_ITUR_BT601 MMAL_FOURCC('Y', '6', '0', '1')
#define MMAL_COLOR_SPACE_ITUR_BT709 MMAL_FOURCC('Y', '7', '0', '9')

//------------------------------------------------------------------------------
// Parameters (enum order of userland mmal_parameters_common.h /
// mmal_parameters_video.h, checked against the Linux vchiq-mmal copy)
//
#define MMAL_PARAMETER_GROUP_COMMON                 (0 << 16)
#define MMAL_PARAMETER_GROUP_VIDEO                  (2 << 16)

#define MMAL_PARAMETER_SUPPORTED_ENCODINGS          1
#define MMAL_PARAMETER_ZERO_COPY                    4
#define MMAL_PARAMETER_NO_IMAGE_PADDING             14
#define MMAL_PARAMETER_EXTRA_BUFFERS                131091
#define MMAL_PARAMETER_VIDEO_TIMESTAMP_FIFO         131108
#define MMAL_PARAMETER_VIDEO_DECODE_ERROR_CONCEALMENT 131109
#define MMAL_PARAMETER_VIDEO_INTERLACE_TYPE         131118
#define MMAL_PARAMETER_VIDEO_INTERPOLATE_TIMESTAMPS 131119
#define MMAL_PARAMETER_VIDEO_MAX_NUM_CALLBACKS      131121
#define MMAL_PARAMETER_VIDEO_VALIDATE_TIMESTAMPS    131127
#define MMAL_PARAMETER_VIDEO_STOP_ON_PAR_COLOUR_CHANGE 131128

// MMAL_PARAMETER_VIDEO_INTERLACE_TYPE value (after the parameter header)
#define MMAL_INTERLACE_PROGRESSIVE                  0
#define MMAL_INTERLACE_FIELD_SINGLE_UPPER_FIRST     1
#define MMAL_INTERLACE_FIELD_SINGLE_LOWER_FIRST     2
#define MMAL_INTERLACE_FIELDS_INTERLEAVED_UPPER_FIRST 3
#define MMAL_INTERLACE_FIELDS_INTERLEAVED_LOWER_FIRST 4
#define MMAL_INTERLACE_MIXED                        5

typedef struct {
    DWORD eMode;                    // MMAL_INTERLACE_*
    MMAL_BOOL_T bRepeatFirstField;
} MMAL_VIDEO_INTERLACE_T;

typedef struct {
    DWORD id;
    DWORD size;                     // including this header
} MMAL_PARAMETER_HEADER_T;

//------------------------------------------------------------------------------
// Worker messages (mmal_vc_msgs.h)
//
#define MMAL_WORKER_QUIT                    1
#define MMAL_WORKER_SERVICE_CLOSED          2
#define MMAL_WORKER_GET_VERSION             3
#define MMAL_WORKER_COMPONENT_CREATE        4
#define MMAL_WORKER_COMPONENT_DESTROY       5
#define MMAL_WORKER_COMPONENT_ENABLE        6
#define MMAL_WORKER_COMPONENT_DISABLE       7
#define MMAL_WORKER_PORT_INFO_GET           8
#define MMAL_WORKER_PORT_INFO_SET           9
#define MMAL_WORKER_PORT_ACTION             10
#define MMAL_WORKER_BUFFER_FROM_HOST        11
#define MMAL_WORKER_BUFFER_TO_HOST          12
#define MMAL_WORKER_GET_STATS               13
#define MMAL_WORKER_PORT_PARAMETER_SET      14
#define MMAL_WORKER_PORT_PARAMETER_GET      15
#define MMAL_WORKER_EVENT_TO_HOST           16

#define MMAL_WORKER_PORT_ACTION_ENABLE      1
#define MMAL_WORKER_PORT_ACTION_DISABLE     2
#define MMAL_WORKER_PORT_ACTION_FLUSH       3
#define MMAL_WORKER_PORT_ACTION_CONNECT     4
#define MMAL_WORKER_PORT_ACTION_DISCONNECT  5
#define MMAL_WORKER_PORT_ACTION_SET_REQUIREMENTS 6

typedef struct {
    DWORD magic;                    // MMAL_MAGIC
    DWORD msgid;                    // MMAL_WORKER_*
    DWORD control_service;          // opaque
    DWORD context;                  // ours, returned in the reply (userland: u.waiter)
    MMAL_STATUS_T status;
    DWORD dummy;                    // keeps the header 64-bit aligned
} MMAL_WORKER_MSG_HEADER;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD flags;
    DWORD major;
    DWORD minor;
    DWORD minimum;
} MMAL_WORKER_VERSION;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD client_component;         // opaque, ours
    char  name[128];                // without the "vc." prefix: "ril.video_decode"
    DWORD pid;
} MMAL_WORKER_COMPONENT_CREATE_MSG;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    MMAL_STATUS_T status;
    DWORD component_handle;
    DWORD input_num;
    DWORD output_num;
    DWORD clock_num;
} MMAL_WORKER_COMPONENT_CREATE_REPLY;

// COMPONENT_DESTROY / ENABLE / DISABLE
typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD component_handle;
} MMAL_WORKER_COMPONENT_OP;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    MMAL_STATUS_T status;
} MMAL_WORKER_REPLY;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD component_handle;
    DWORD port_type;                // MMAL_PORT_TYPE_*
    DWORD index;
} MMAL_WORKER_PORT_INFO_GET_MSG;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD component_handle;
    DWORD port_type;
    DWORD index;
    MMAL_PORT_T port;
    MMAL_ES_FORMAT_T format;
    MMAL_ES_SPECIFIC_FORMAT_T es;
    BYTE extradata[MMAL_FORMAT_EXTRADATA_MAX_SIZE];
} MMAL_WORKER_PORT_INFO_SET_MSG;

// Reply to PORT_INFO_GET and PORT_INFO_SET
typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    MMAL_STATUS_T status;
    DWORD component_handle;
    DWORD port_type;
    DWORD index;
    LONG  found;                    // NOT set by the firmware: use status
    DWORD port_handle;
    MMAL_PORT_T port;
    MMAL_ES_FORMAT_T format;
    MMAL_ES_SPECIFIC_FORMAT_T es;
    BYTE extradata[MMAL_FORMAT_EXTRADATA_MAX_SIZE];
} MMAL_WORKER_PORT_INFO;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD component_handle;
    DWORD port_handle;
    DWORD action;                   // MMAL_WORKER_PORT_ACTION_*
    union {
        struct {
            MMAL_PORT_T port;
        } enable;
        struct {
            DWORD component_handle;
            DWORD port_handle;
        } connect;
    } param;
} MMAL_WORKER_PORT_ACTION_MSG;

// PORT_PARAMETER_SET / GET: sent up to param + param.size bytes
typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD component_handle;
    DWORD port_handle;
    MMAL_PARAMETER_HEADER_T param;
    DWORD space[MMAL_WORKER_PORT_PARAMETER_SPACE];
} MMAL_WORKER_PORT_PARAM;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    MMAL_STATUS_T status;
    MMAL_PARAMETER_HEADER_T param;
    DWORD space[MMAL_WORKER_PORT_PARAMETER_SPACE];
} MMAL_WORKER_PORT_PARAM_GET_REPLY;

typedef struct {
    DWORD magic;                    // MMAL_MAGIC
    DWORD component_handle;
    DWORD port_handle;
    DWORD client_context;           // ours, comes back with the buffer
} MMAL_DRIVER_BUFFER_T;

// BUFFER_FROM_HOST (host -> VC) and BUFFER_TO_HOST (VC -> host)
typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    MMAL_DRIVER_BUFFER_T drvbuf;
    MMAL_DRIVER_BUFFER_T drvbuf_ref;
    MMAL_BUFFER_HEADER_T buffer_header;
    MMAL_BUFFER_HEADER_TYPE_SPECIFIC_T buffer_header_type_specific;
    MMAL_BOOL_T is_zero_copy;
    MMAL_BOOL_T has_reference;
    DWORD payload_in_message;
    BYTE short_data[MMAL_VC_SHORT_DATA];
} MMAL_WORKER_BUFFER_FROM_HOST_MSG;

typedef struct {
    MMAL_WORKER_MSG_HEADER header;
    DWORD client_component;
    DWORD port_type;
    DWORD port_num;
    DWORD cmd;                      // MMAL_EVENT_*
    DWORD length;
    BYTE data[MMAL_WORKER_EVENT_SPACE];
    DWORD delayed_buffer;
} MMAL_WORKER_EVENT_TO_HOST_MSG;

#endif
