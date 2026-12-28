//
// vcos.h - the few VCOS (VideoCore OS abstraction) names that the OpenGL ES
// client uses, on Windows CE. CEonPi's own file, not Broadcom's VCOS.
//
#ifndef CEONPI_VCOS_H
#define CEONPI_VCOS_H

#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef short              int16_t;
typedef unsigned short     uint16_t;
typedef int                int32_t;
typedef unsigned int       uint32_t;
typedef __int64            int64_t;
typedef unsigned __int64   uint64_t;

#define VCOS_STATIC_INLINE static __inline
#define VCOS_FUNCTION __FUNCTION__

typedef int VCOS_STATUS_T;
#define VCOS_SUCCESS 0
#define VCOS_ENOMEM  1

// Errors and warnings go to the debug output; the rest is compiled out
#ifdef __cplusplus
extern "C" {
#endif
void KhrnCeLog(const char *pszFormat, ...);
#ifdef __cplusplus
}
#endif

typedef struct { int level; } VCOS_LOG_CAT_T;
#define VCOS_LOG_WARN 2
#define VCOS_LOG_INIT(name, level) { level }
#define vcos_log_error KhrnCeLog
#define vcos_log_warn  KhrnCeLog
#define vcos_log_info(...)  ((void)0)
#define vcos_log_trace(...) ((void)0)
#define vcos_log_register(name, cat)    ((void)0)
#define vcos_log_unregister(cat)        ((void)0)
#define vcos_log_set_level(cat, level)  ((void)0)

// Without NDEBUG the condition is always evaluated ("verify" relies on it)
#ifdef NDEBUG
#define vcos_assert(x) ((void)0)
#else
#define vcos_assert(x) \
    ((x) ? (void)0 : KhrnCeLog("assertion failed: %s, line %d\r\n", __FILE__, __LINE__))
#endif
#define vcos_assert_msg(x, ...) vcos_assert(x)
#define vcos_verify(x) ((void)(x))
#define VCOS_CASSERT_JOIN2(a, b) a##b
#define VCOS_CASSERT_JOIN(a, b) VCOS_CASSERT_JOIN2(a, b)
#define vcos_static_assert(x) \
    typedef char VCOS_CASSERT_JOIN(vcos_cassert_, __COUNTER__)[(x) ? 1 : -1]

// Recursive mutex
typedef CRITICAL_SECTION VCOS_REENTRANT_MUTEX_T;
#define vcos_reentrant_mutex_create(m, name) (InitializeCriticalSection(m), VCOS_SUCCESS)
#define vcos_reentrant_mutex_delete(m) DeleteCriticalSection(m)
#define vcos_reentrant_mutex_lock(m)   EnterCriticalSection(m)
#define vcos_reentrant_mutex_unlock(m) LeaveCriticalSection(m)

// Named counting semaphore (created by khronos_platform_semaphore_create)
typedef HANDLE VCOS_NAMED_SEMAPHORE_T;
#define vcos_named_semaphore_delete(s) ((void)CloseHandle(*(s)))
#define vcos_named_semaphore_wait(s)   ((void)WaitForSingleObject(*(s), INFINITE))
#define vcos_named_semaphore_post(s)   ((void)ReleaseSemaphore(*(s), 1, NULL))

// Thread-local storage
typedef DWORD VCOS_TLS_KEY_T;
VCOS_STATIC_INLINE VCOS_STATUS_T vcos_tls_create(VCOS_TLS_KEY_T *pKey)
{
    *pKey = TlsAlloc();
    return (*pKey == TLS_OUT_OF_INDEXES) ? VCOS_ENOMEM : VCOS_SUCCESS;
}
#define vcos_tls_delete(key) ((void)TlsFree(key))
#define vcos_tls_set(key, v) ((void)TlsSetValue(key, v))
#define vcos_tls_get(key)    TlsGetValue(key)

#endif
