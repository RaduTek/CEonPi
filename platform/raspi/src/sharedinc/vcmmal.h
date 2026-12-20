//
// vcmmal.h - small user-mode MMAL client over vchiq.dll (CEonPi)
//
// Talks to the firmware's MMAL worker (VCHIQ service 'mmal') with the
// message set in mmalwire.h: create components (e.g. "ril.video_decode"),
// read and commit port formats, set parameters, enable ports, send buffers.
// Library: src\Common\vcmmal (vcmmal.lib); link coredll.lib too.
//
// One VCMMAL per client: it owns a VCQ1: handle, the 'mmal' service on it
// and a receive thread. Requests wait for their reply (timeout
// VCMMAL_REPLY_TIMEOUT_MS). Buffers coming back (BUFFER_TO_HOST) and events
// (EVENT_TO_HOST) are passed to the callbacks on the receive thread; keep
// them short. Memory for zero-copy buffers comes from VcMmalMemAlloc, on the
// same VCQ1: handle, so VcMmalClose (or the process exiting) cleans
// everything up in the right order (driver: services first, then memory).
//
#ifndef __VCMMAL_H
#define __VCMMAL_H

#include <windows.h>
#include <vchiqapi.h>
#include <mmalwire.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VCMMAL_REPLY_TIMEOUT_MS     3000

typedef struct VCMMAL VCMMAL;

typedef struct {
    DWORD hComponent;
    DWORD nInputs;
    DWORD nOutputs;
    DWORD nClocks;
} VCMMAL_COMPONENT;

// A port as the firmware last reported it (PortGet/PortSet). Change format,
// es, extradata or port.buffer_num/buffer_size, then PortSet to commit.
typedef struct {
    DWORD hComponent;
    DWORD dwType;                   // MMAL_PORT_TYPE_*
    DWORD dwIndex;
    DWORD hPort;
    MMAL_PORT_T port;
    MMAL_ES_FORMAT_T format;
    MMAL_ES_SPECIFIC_FORMAT_T es;
    BYTE extradata[MMAL_FORMAT_EXTRADATA_MAX_SIZE];
} VCMMAL_PORT;

// Receive thread callbacks. pMsg points to the message as received.
typedef void (*VCMMAL_BUFFER_CB)(void *pCtx, const MMAL_WORKER_BUFFER_FROM_HOST_MSG *pMsg);
typedef void (*VCMMAL_EVENT_CB)(void *pCtx, const MMAL_WORKER_EVENT_TO_HOST_MSG *pMsg,
    DWORD cbMsg);

MMAL_STATUS_T VcMmalOpen(VCMMAL **ppMmal);
void VcMmalClose(VCMMAL *pMmal);
void VcMmalSetCallbacks(VCMMAL *pMmal, VCMMAL_BUFFER_CB pfnBuffer,
    VCMMAL_EVENT_CB pfnEvent, void *pCtx);

// Zero-copy memory (see vchiqapi.h MEM_ALLOC)
MMAL_STATUS_T VcMmalMemAlloc(VCMMAL *pMmal, DWORD cbSize, VCHIQ_MEM_INFO *pInfo);
MMAL_STATUS_T VcMmalMemFree(VCMMAL *pMmal, DWORD dwId);

MMAL_STATUS_T VcMmalComponentCreate(VCMMAL *pMmal, const char *pszName,
    VCMMAL_COMPONENT *pComp);
MMAL_STATUS_T VcMmalComponentDestroy(VCMMAL *pMmal, DWORD hComponent);
MMAL_STATUS_T VcMmalComponentEnable(VCMMAL *pMmal, DWORD hComponent);
MMAL_STATUS_T VcMmalComponentDisable(VCMMAL *pMmal, DWORD hComponent);

MMAL_STATUS_T VcMmalPortGet(VCMMAL *pMmal, DWORD hComponent, DWORD dwType,
    DWORD dwIndex, VCMMAL_PORT *pPort);
// Commits pPort (port, format, es, extradata) and reads it back into pPort
MMAL_STATUS_T VcMmalPortSet(VCMMAL *pMmal, VCMMAL_PORT *pPort);

MMAL_STATUS_T VcMmalPortParamSet(VCMMAL *pMmal, const VCMMAL_PORT *pPort,
    DWORD dwId, const void *pValue, DWORD cbValue);
// *pcbValue: in = room in pValue, out = the parameter's value size
MMAL_STATUS_T VcMmalPortParamGet(VCMMAL *pMmal, const VCMMAL_PORT *pPort,
    DWORD dwId, void *pValue, DWORD *pcbValue);
MMAL_STATUS_T VcMmalPortParamSetUint32(VCMMAL *pMmal, const VCMMAL_PORT *pPort,
    DWORD dwId, DWORD dwValue);

// MMAL_WORKER_PORT_ACTION_ENABLE sends pPort->port along (buffer_num/size)
MMAL_STATUS_T VcMmalPortAction(VCMMAL *pMmal, const VCMMAL_PORT *pPort, DWORD dwAction);

// BUFFER_FROM_HOST (no reply; the buffer comes back via the buffer
// callback with drvbuf.client_context = dwClientContext). Zero copy:
// pHdr->data is the VideoCore handle of the memory block.
MMAL_STATUS_T VcMmalBufferSend(VCMMAL *pMmal, const VCMMAL_PORT *pPort,
    const MMAL_BUFFER_HEADER_T *pHdr, DWORD dwVideoFlags, DWORD dwClientContext,
    BOOL fZeroCopy);

const char *VcMmalStatusName(MMAL_STATUS_T status);

// printf-style line to the debug output (KITL), prefix included by caller
void VcMmalLog(const char *pszFormat, ...);

#ifdef __cplusplus
}
#endif

#endif
