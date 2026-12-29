//
// vchiqapi.h - user-mode interface of vchiq.dll (VCQ1:), CEonPi
//
// Lets an application talk to VideoCore services over VCHIQ (for example
// the MMAL media service, see src\Common\vcmmal) and get memory that both
// the application and the VideoCore can use without copying.
//
// Open "VCQ1:" with CreateFile; everything belongs to that handle. Closing
// the handle (also when the process exits) closes its services first, then
// frees its memory blocks once the VideoCore has let go of them.
//
//   SERVICE_OPEN   VCHIQ_SERVICE_OPEN_IN -> DWORD hService (1..)
//                  Fails (ERROR_NOT_FOUND) if the firmware has no such
//                  service or refuses the version.
//   SERVICE_CLOSE  DWORD hService
//   MSG_SEND       VCHIQ_MSG_SEND_HDR followed by cbData message bytes
//                  (cbData 1..VCHIQ_MAX_MSG_BYTES)
//   MSG_RECV       VCHIQ_MSG_RECV_IN -> the next message from the service,
//                  *pdwActualOut = its size. Errors: ERROR_TIMEOUT (nothing
//                  arrived in dwTimeoutMs), ERROR_INSUFFICIENT_BUFFER (the
//                  message stays queued; *pdwActualOut = its size),
//                  ERROR_HANDLE_EOF (the VideoCore closed the service and
//                  the queue is empty).
//                  A process cannot end (or be killed) while one of its
//                  threads waits here: wait in short steps, not INFINITE,
//                  in a thread that is not told to stop.
//   BULK_SEND      VCHIQ_BULK_IN: sends cbData bytes at pvData as one bulk
//                  transfer; the service on the VideoCore must expect one of
//                  that size. Returns when the VideoCore has taken them.
//                  Errors: ERROR_TIMEOUT, ERROR_HANDLE_EOF (service closed),
//                  ERROR_OPERATION_ABORTED. After a timeout the service takes
//                  no more bulk transfers (ERROR_BUSY): close it.
//   BULK_RECV      The same in the other direction. No alignment is needed.
//   MEM_ALLOC      DWORD cbSize -> VCHIQ_MEM_INFO. Physically contiguous,
//                  zeroed, mapped UNCACHED into the caller, and imported
//                  into the VideoCore: dwVcHandle is what MMAL zero-copy
//                  buffers carry, dwBusAddr the uncached bus address (e.g.
//                  for an HVS plane).
//   MEM_FREE       DWORD dwId. Unmaps the block at once; the memory itself
//                  is freed when the VideoCore reports it released.
//   MEM_STATS      -> VCHIQ_MEM_STATS: every user block of the driver (all
//                  handles and processes), for leak tests.
//
#ifndef __VCHIQAPI_H
#define __VCHIQAPI_H

#include <winioctl.h>

#define VCHIQ_DEVICE_NAME           TEXT("VCQ1:")

#define VCHIQ_IOCTL(n) \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_VCHIQ_SERVICE_OPEN    VCHIQ_IOCTL(1)
#define IOCTL_VCHIQ_SERVICE_CLOSE   VCHIQ_IOCTL(2)
#define IOCTL_VCHIQ_MSG_SEND        VCHIQ_IOCTL(3)
#define IOCTL_VCHIQ_MSG_RECV        VCHIQ_IOCTL(4)
#define IOCTL_VCHIQ_MEM_ALLOC       VCHIQ_IOCTL(5)
#define IOCTL_VCHIQ_MEM_FREE        VCHIQ_IOCTL(6)
#define IOCTL_VCHIQ_MEM_STATS       VCHIQ_IOCTL(7)
#define IOCTL_VCHIQ_BULK_SEND       VCHIQ_IOCTL(8)
#define IOCTL_VCHIQ_BULK_RECV       VCHIQ_IOCTL(9)

// VCHIQ_SLOT_SIZE - sizeof(VCHIQ_HEADER_T)
#define VCHIQ_MAX_MSG_BYTES         4088

// One bulk transfer; the longest wait for it (longer timeouts are cut)
#define VCHIQ_MAX_BULK_BYTES        (4 * 1024 * 1024)
#define VCHIQ_MAX_BULK_WAIT_MS      30000

#define VCHIQ_FOURCC(a, b, c, d) \
    (((DWORD)(BYTE)(a) << 24) | ((DWORD)(BYTE)(b) << 16) | \
     ((DWORD)(BYTE)(c) << 8) | (DWORD)(BYTE)(d))

typedef struct {
    DWORD dwFourCC;         // VCHIQ_FOURCC('m', 'm', 'a', 'l')
    WORD  wVersion;
    WORD  wVersionMin;
} VCHIQ_SERVICE_OPEN_IN;

typedef struct {
    DWORD hService;
    DWORD cbData;           // followed by the message bytes
} VCHIQ_MSG_SEND_HDR;

typedef struct {
    DWORD hService;
    DWORD dwTimeoutMs;      // 0 = poll, INFINITE allowed
} VCHIQ_MSG_RECV_IN;

typedef struct {
    DWORD hService;
    DWORD dwTimeoutMs;
    void *pvData;           // read by BULK_SEND, written by BULK_RECV
    DWORD cbData;           // 1..VCHIQ_MAX_BULK_BYTES
} VCHIQ_BULK_IN;

typedef struct {
    DWORD dwId;             // for MEM_FREE
    void *pvUser;           // the caller's (uncached) mapping
    DWORD dwBusAddr;        // VideoCore bus address, uncached alias
    DWORD dwVcHandle;       // VideoCore handle of the imported block
    DWORD cbSize;           // rounded up to whole pages
} VCHIQ_MEM_INFO;

typedef struct {
    DWORD nBlocks;          // allocated and not yet freed (incl. releasing)
    DWORD cbBlocks;
    DWORD nReleasing;       // freed, waiting for the VideoCore's RELEASED
    DWORD cbReleasing;
    DWORD nAllocs;          // MEM_ALLOCs since the driver loaded
    DWORD nReleased;        // blocks the VideoCore released since then
} VCHIQ_MEM_STATS;

#endif
