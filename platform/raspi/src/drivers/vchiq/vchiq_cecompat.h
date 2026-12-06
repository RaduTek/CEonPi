//
// vchiq_cecompat.h - OS layer for the VCHIQ core on Windows CE (CEonPi)
//
// The VCHIQ core (vchiq_core.c, vchiq_kern_lib.c) comes from FreeBSD's
// sys/contrib/vchiq (Broadcom, BSD/GPL dual licence; used under the BSD
// terms). It was written against a Linux-like kernel API; FreeBSD maps that
// API in compat/vchi_bsd.h. This header does the same for a CE kernel-mode
// driver, and replaces compat/list.h (which needs GCC's typeof).
//
// Mapping:
//   struct semaphore  -> CE semaphore (down = wait, up = release)
//   struct mutex      -> CE semaphore with a count of 1 (not recursive, any
//                        thread may unlock, as the core needs)
//   spinlock_t        -> CRITICAL_SECTION (all users are threads; there is
//                        no interrupt-level code on CE)
//   atomic_t          -> volatile LONG with Interlocked* calls
//   barriers          -> an out-of-line call (vchiq_ce_barrier), which also
//                        stops the compiler from caching shared-memory values
//                        across it; the shared slot memory is mapped uncached
//                        (strongly ordered), so the VideoCore needs no barrier
//                        instruction for it; with several cores it issues a
//                        DMB (through InterlockedExchange) for cached memory
//   threads           -> CreateThread, started at once with the priority the
//                        driver configured (set_user_nice/wake_up_process are
//                        no-ops)
//   logging           -> vchiq_ce_log (RETAILMSG), format strings converted
//                        from C99 (%z, %j) to what the CE CRT understands
//
#ifndef VCHIQ_CECOMPAT_H
#define VCHIQ_CECOMPAT_H

#include <windows.h>
#include <stddef.h>
#include <string.h>

// The core uses two MSVC extensions on purpose: a zero-sized array at the
// end of VCHIQ_HEADER_T (C4200) and non-constant aggregate initializers
// (C4204)
#pragma warning(disable: 4200 4204)

#ifdef __cplusplus
extern "C" {
#endif

//------------------------------------------------------------------------------
// C99 types (VS2008 has no stdint.h)
//
typedef signed char         int8_t;
typedef unsigned char       uint8_t;
typedef short               int16_t;
typedef unsigned short      uint16_t;
typedef int                 int32_t;
typedef unsigned int        uint32_t;
typedef __int64             int64_t;
typedef unsigned __int64    uint64_t;
typedef unsigned __int64    uintmax_t;
#ifndef _UINTPTR_T_DEFINED
typedef unsigned int        uintptr_t;
#define _UINTPTR_T_DEFINED
#endif
#ifndef _SSIZE_T_DEFINED
typedef int                 ssize_t;
#define _SSIZE_T_DEFINED
#endif

//------------------------------------------------------------------------------
// Compiler
//
#ifndef __cplusplus
#define inline              __inline
#endif
#define __func__            __FUNCTION__
#define __unused
#define __init
#define __exit
#define __user
#define __must_check
#define likely(x)           (x)
#define unlikely(x)         (x)
// "EXPORT_SYMBOL(x);" must leave a declaration, not a bare ';' at file scope
#define EXPORT_SYMBOL(sym)  extern int vchiq_export_##sym

#define vchiq_static_assert(cond) \
    extern int vchiq_static_assert_check[(cond) ? 1 : -1]

#ifndef min
#define min(a, b)           (((a) < (b)) ? (a) : (b))
#endif
#ifndef max
#define max(a, b)           (((a) > (b)) ? (a) : (b))
#endif

#ifndef EIO
#define EIO                 5
#endif
#ifndef EINTR
#define EINTR               4
#endif
#ifndef ENOMEM
#define ENOMEM              12
#endif
#ifndef EINVAL
#define EINVAL              22
#endif

#ifndef PAGE_SIZE
#define PAGE_SIZE           4096
#endif
#define PAGE_ALIGN(x)       (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))

//------------------------------------------------------------------------------
// Logging
//
void vchiq_ce_log(const char *fmt, ...);

// The core's own log macros (vchiq_core.h only defines them if not yet
// defined). VCHIQ_LOG_* levels are defined in vchiq_core.h.
#define vchiq_log_error(cat, ...) \
    do { if ((cat) >= VCHIQ_LOG_ERROR) vchiq_ce_log(__VA_ARGS__); } while (0)
#define vchiq_log_warning(cat, ...) \
    do { if ((cat) >= VCHIQ_LOG_WARNING) vchiq_ce_log(__VA_ARGS__); } while (0)
#define vchiq_log_info(cat, ...) \
    do { if ((cat) >= VCHIQ_LOG_INFO) vchiq_ce_log(__VA_ARGS__); } while (0)
#define vchiq_log_trace(cat, ...) \
    do { if ((cat) >= VCHIQ_LOG_TRACE) vchiq_ce_log(__VA_ARGS__); } while (0)

int vchiq_ce_snprintf(char *buf, size_t size, const char *fmt, ...);
#define snprintf            vchiq_ce_snprintf

void vchiq_ce_bug(const char *file, int line);
#define BUG()               vchiq_ce_bug(__FILE__, __LINE__)
#define BUG_ON(cond)        do { if (cond) BUG(); } while (0)
#define WARN_ON(cond)       ((cond) ? (vchiq_ce_log("WARNING at %s:%d", \
                                __FILE__, __LINE__), 1) : 0)
#define WARN_ON_ONCE(cond)  WARN_ON(cond)
#define WARN(cond, msg)     ((cond) ? (vchiq_ce_log("WARNING at %s:%d: %s", \
                                __FILE__, __LINE__, (msg)), 1) : 0)

//------------------------------------------------------------------------------
// Memory
//
#define GFP_KERNEL          0
#define kmalloc(size, flags)    ((void *)LocalAlloc(LMEM_FIXED, (size)))
#define kzalloc(size, flags)    ((void *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, (size)))
#define kfree(p)                do { if ((p) != NULL) LocalFree((HLOCAL)(p)); } while (0)

void vchiq_ce_barrier(void);
#define mb()                vchiq_ce_barrier()
#define rmb()               vchiq_ce_barrier()
#define wmb()               vchiq_ce_barrier()
#define smp_mb()            vchiq_ce_barrier()
#define smp_rmb()           vchiq_ce_barrier()
#define smp_wmb()           vchiq_ce_barrier()
#define dsb()               vchiq_ce_barrier()

//------------------------------------------------------------------------------
// Atomics
//
typedef volatile LONG       atomic_t;
#define ATOMIC_INIT(v)      (v)
#define atomic_set(p, v)    (*(p) = (v))
#define atomic_read(p)      (*(p))
#define atomic_inc(p)       InterlockedIncrement((LONG *)(p))
#define atomic_dec(p)       InterlockedDecrement((LONG *)(p))
#define atomic_inc_return(p) InterlockedIncrement((LONG *)(p))
#define atomic_dec_return(p) InterlockedDecrement((LONG *)(p))
#define atomic_add(v, p)    InterlockedExchangeAdd((LONG *)(p), (v))
#define atomic_cmpxchg(p, oldv, newv) \
    InterlockedCompareExchange((LONG *)(p), (LONG)(newv), (LONG)(oldv))
#define atomic_xchg(p, newv) InterlockedExchange((LONG *)(p), (LONG)(newv))

//------------------------------------------------------------------------------
// Locks and semaphores
//
typedef CRITICAL_SECTION    spinlock_t;
#define DEFINE_SPINLOCK(name)   spinlock_t name
#define spin_lock_init(l)   InitializeCriticalSection(l)
#define spin_lock_destroy(l) DeleteCriticalSection(l)
#define spin_lock(l)        EnterCriticalSection(l)
#define spin_unlock(l)      LeaveCriticalSection(l)
#define spin_lock_bh(l)     EnterCriticalSection(l)
#define spin_unlock_bh(l)   LeaveCriticalSection(l)

struct semaphore {
    HANDLE h;
};

struct mutex {
    HANDLE h;
};

void _sema_init(struct semaphore *s, int value);
void _sema_destroy(struct semaphore *s);
void down(struct semaphore *s);
int  down_interruptible(struct semaphore *s);   // always 0 (no signals on CE)
int  down_trylock(struct semaphore *s);         // 0 = taken, 1 = not available
void up(struct semaphore *s);

void lmutex_init(struct mutex *m);
void lmutex_destroy(struct mutex *m);
void lmutex_lock(struct mutex *m);
void lmutex_unlock(struct mutex *m);
#define lmutex_lock_interruptible(m)    (lmutex_lock(m), 0)

// Only referenced by types in vchiq_arm.h (Linux suspend state, unused here)
struct completion {
    HANDLE h;
};
typedef int rwlock_t;
struct timer_list {
    int unused;
};

//------------------------------------------------------------------------------
// Threads
//
typedef struct vchiq_ce_thread *VCHIQ_THREAD_T;     // the CE thread id

VCHIQ_THREAD_T vchiq_thread_create(int (*fn)(void *), void *data,
    const char *name);
#define set_user_nice(thread, nice)
#define wake_up_process(thread)
#define current             ((VCHIQ_THREAD_T)(ULONG_PTR)GetCurrentThreadId())
#define fatal_signal_pending(thread)    0
#define flush_signals(thread)
int vchiq_ce_current_pid(void);

#define udelay(us)          Sleep(((us) + 999) / 1000)
#define mdelay(ms)          Sleep(ms)
#define msleep(ms)          Sleep(ms)

//------------------------------------------------------------------------------
// Doubly linked list (the subset vchiq_kern_lib.c uses)
//
struct list_head {
    struct list_head *next;
    struct list_head *prev;
};

#define INIT_LIST_HEAD(head) \
    do { (head)->next = (head); (head)->prev = (head); } while (0)

static __inline void list_add(struct list_head *entry, struct list_head *head)
{
    entry->next = head->next;
    entry->prev = head;
    head->next->prev = entry;
    head->next = entry;
}

static __inline void list_del(struct list_head *entry)
{
    entry->next->prev = entry->prev;
    entry->prev->next = entry->next;
    entry->next = entry->prev = NULL;
}

#define list_entry(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))
#define list_for_each(pos, head) \
    for ((pos) = (head)->next; (pos) != (head); (pos) = (pos)->next)
#define list_for_each_safe(pos, n, head) \
    for ((pos) = (head)->next, (n) = (pos)->next; (pos) != (head); \
         (pos) = (n), (n) = (pos)->next)

#ifdef __cplusplus
}
#endif

#endif
