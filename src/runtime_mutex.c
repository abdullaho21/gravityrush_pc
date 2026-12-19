/* Linux pthread-backed opaque PS4 mutex handles. No guest threads yet. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
typedef struct { int type; } GuestAttr;
typedef struct { pthread_mutex_t native; } GuestMutex;
static size_t created, locks, unlocks;
static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = runtime_low_alloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
/* Priority protocols need a PS4 scheduler; the value is validated and recorded only. */
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    runtime_low_free(*attr, sizeof(**attr)); *attr = NULL; return 0;
}
static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = runtime_low_alloc(sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { runtime_low_free(mutex, sizeof(*mutex)); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (!e) e = pthread_mutex_init(&mutex->native, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { runtime_low_free(mutex, sizeof(*mutex)); return orbis_error(e); }
    *out = mutex; __atomic_add_fetch(&created, 1, __ATOMIC_RELAXED); return 0;
}
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
/* Statically initialized handles (0/1) are created once, even under contention. */
static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t mutex_lock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    return orbis_error(pthread_mutex_lock(&(*mutex)->native));
}
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    return orbis_error(pthread_mutex_trylock(&(*mutex)->native));
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
    return orbis_error(pthread_mutex_unlock(&(*mutex)->native));
}
/* Destroyed mutexes are retired through a ring and only freed after many later destroys: a game
 * may destroy a mutex while another thread is still leaving an unlock or a condition wait on it
 * (the PS4 kernel tolerates it; freeing at once crashed inside winpthread with NpToolkit2). */
#define RETIRED 8192
static GuestMutex *retired[RETIRED];
static size_t retired_next;
static pthread_mutex_t retired_lock = PTHREAD_MUTEX_INITIALIZER;
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
    GuestMutex *dead = *mutex;
    if (pthread_mutex_trylock(&dead->native)) return orbis_error(EBUSY); /* still held */
    pthread_mutex_unlock(&dead->native);
    *mutex = (GuestMutex *)(uintptr_t)2;
    pthread_mutex_lock(&retired_lock);
    GuestMutex *oldest = retired[retired_next];
    retired[retired_next] = dead;
    retired_next = (retired_next + 1) % RETIRED;
    pthread_mutex_unlock(&retired_lock);
    if (oldest) {
        pthread_mutex_destroy(&oldest->native);
        runtime_low_free(oldest, sizeof(*oldest));
    }
    return 0;
}
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return timed_error(pthread_mutex_timedlock(&(*mutex)->native, &end));
}
/* Condition variables: opaque handles over host pthread_cond (CLOCK_REALTIME,
 * like FreeBSD's default), sharing the host mutex behind GuestMutex. */
/* waiters: threads inside a wait. pending_us: when a wakeup found no waiter (0: none).
 *
 * The startup hang: the main thread creates a thread whose first act is a bare signal of an
 * event (eboot 0x3f4f10, no mutex) and then waits on it with no predicate (0x3f5235 ->
 * 0x44e220). The PS4 scheduler runs the new thread only once the creator waits; here it may
 * signal first, the wakeup is lost and the game never gets past start-up (1 start in 4-8).
 * A wakeup that finds no waiter is therefore kept for 50 ms, and a wait beginning within that
 * time returns at once: a spurious wakeup, which POSIX allows and code with a predicate loop
 * simply waits again after. */
typedef struct { pthread_cond_t native; volatile long waiters; volatile int64_t pending_us; } GuestCond;
static int64_t cond_now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}
/* Called with the mutex held, before waiting: 1 when a recent wakeup without waiter is consumed. */
static int cond_take_pending(GuestCond *c) {
    const int64_t pending = __atomic_load_n(&c->pending_us, __ATOMIC_ACQUIRE);
    if (!pending) return 0;
    if (cond_now_us() - pending > 50000) {
        __atomic_compare_exchange_n(&c->pending_us, &(int64_t){pending}, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        return 0;
    }
    int64_t expected = pending;
    return __atomic_compare_exchange_n(&c->pending_us, &expected, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void cond_note_wakeup(GuestCond *c) {
    static int enabled = -1; /* GOW3_COND_PENDING=0 turns it off (A/B tests) */
    if (enabled < 0) {
        const char *env = getenv("GOW3_COND_PENDING");
        enabled = !(env && env[0] == '0');
    }
    if (enabled && __atomic_load_n(&c->waiters, __ATOMIC_ACQUIRE) == 0)
        __atomic_store_n(&c->pending_us, cond_now_us(), __ATOMIC_RELEASE);
}
static size_t conds, waits, wakeups;
static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = runtime_low_alloc(sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { runtime_low_free(c, sizeof(*c)); return orbis_error(e); }
    *out = c; __atomic_add_fetch(&conds, 1, __ATOMIC_RELAXED); return 0;
}
static int32_t ensure_cond(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)cond, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*cond < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    } else if ((uintptr_t)*cond == 2) {
        e = orbis_error(EINVAL);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond || (uintptr_t)*cond == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*cond < 2) return 0;
    /* Retired like mutexes: a woken waiter may still be returning through it. */
    static GuestCond *retired_conds[RETIRED];
    static size_t next;
    GuestCond *dead = *cond;
    *cond = (GuestCond *)(uintptr_t)2;
    pthread_mutex_lock(&retired_lock);
    GuestCond *oldest = retired_conds[next];
    retired_conds[next] = dead;
    next = (next + 1) % RETIRED;
    pthread_mutex_unlock(&retired_lock);
    if (oldest) {
        pthread_cond_destroy(&oldest->native);
        runtime_low_free(oldest, sizeof(*oldest));
    }
    return 0;
}
/* GOW3_COND_TRACE=<guest return address of a wait> (the startup hang: the main thread waits at
 * eboot+0x44e246 for good): a wait from there logs the recent wakeups of its condition (a ring
 * of the last 256 on any condition) and every later one, with the guest code that made them. */
typedef struct { GuestCond **cond; void *caller; unsigned long thread; } CondEvent;
static CondEvent cond_ring[256];
static unsigned cond_ring_next;
static GuestCond **_Atomic cond_watched;
static uintptr_t cond_trace_caller(void) {
    static uintptr_t traced = 1;
    if (traced == 1) {
        const char *env = getenv("GOW3_COND_TRACE");
        traced = env ? (uintptr_t)strtoull(env, NULL, 0) : 0;
    }
    return traced;
}
static void cond_trace(GuestCond **cond, const char *what, void *caller) {
    if (!cond_trace_caller()) return;
    const unsigned long thread = (unsigned long)pthread_self();
    if (what[0] == 'w' || what[0] == 't') {
        if ((uintptr_t)caller != cond_trace_caller()) return;
        printf("Cond %p: %s from %p (thread %lu); earlier wakeups of it:\n", (void *)cond, what, caller, thread);
        for (unsigned i = 0; i < 256; ++i) {
            const CondEvent e = cond_ring[(cond_ring_next + i) % 256];
            if (e.cond == cond) printf("  wakeup from %p (thread %lu)\n", e.caller, e.thread);
        }
        cond_watched = cond;
        fflush(stdout);
        return;
    }
    const unsigned at = __atomic_fetch_add(&cond_ring_next, 1, __ATOMIC_RELAXED) % 256;
    cond_ring[at] = (CondEvent){cond, caller, thread};
    if (cond_watched == cond) {
        printf("Cond %p: %s from %p (thread %lu)\n", (void *)cond, what, caller, thread);
        fflush(stdout);
    }
}
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    cond_trace(cond, "wait", __builtin_return_address(0));
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    GuestCond *c = *cond;
    if (cond_take_pending(c)) return 0;
    __atomic_add_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
    e = orbis_error(pthread_cond_wait(&c->native, &(*mutex)->native));
    __atomic_sub_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
    return e;
}
static int32_t cond_wait_until(GuestCond **cond, GuestMutex **mutex, const struct timespec *end) {
    cond_trace(cond, "timed wait", __builtin_return_address(0));
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3 || !end) return orbis_error(EINVAL);
    GuestCond *c = *cond;
    if (cond_take_pending(c)) return 0;
    __atomic_add_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
    e = timed_error(pthread_cond_timedwait(&c->native, &(*mutex)->native, end));
    __atomic_sub_fetch(&c->waiters, 1, __ATOMIC_ACQ_REL);
    return e;
}
static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end);
}
static ABI int32_t cond_signal(GuestCond **cond) {
    cond_trace(cond, "signal", __builtin_return_address(0));
    int32_t e = ensure_cond(cond);
    if (e) return e;
    cond_note_wakeup(*cond);
    return orbis_error(pthread_cond_signal(&(*cond)->native));
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    cond_trace(cond, "broadcast", __builtin_return_address(0));
    int32_t e = ensure_cond(cond);
    if (e) return e;
    cond_note_wakeup(*cond);
    return orbis_error(pthread_cond_broadcast(&(*cond)->native));
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end);
}
/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(GuestMutex **out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(GuestMutex **m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(GuestMutex **m) { return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
static ABI int32_t condattr_init(void **attr) {
    if (!attr) return (int32_t)0x80020016; /* EINVAL */
    *attr=runtime_low_alloc(16);
    return *attr ? 0 : (int32_t)0x8002000C; /* ENOMEM */
}
static ABI int32_t condattr_destroy(void **attr) {
    if (!attr || !*attr) return (int32_t)0x80020016;
    runtime_low_free(*attr,16); *attr=NULL; return 0;
}
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"m5-2bsNfv7s#libkernel")) return (uintptr_t)condattr_init;
    if (!strcmp(name,"waPcxYiR3WA#libkernel")) return (uintptr_t)condattr_destroy;
    if (!strcmp(name,"0TyVk4MSLt0#libkernel")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#libkernel")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#libkernel")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#libkernel")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#libkernel")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#libkernel")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#libkernel")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#libkernel")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#libkernel")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#libkernel")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#libkernel")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#libkernel")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#libkernel")) return (uintptr_t)mutex_timedlock;
    if (!strcmp(name,"dQHWEsJtoE4#libkernel")) return (uintptr_t)posix_attr_init;
    if (!strcmp(name,"mDmgMOGVUqg#libkernel")) return (uintptr_t)posix_attr_type;
    if (!strcmp(name,"HF7lK46xzjY#libkernel")) return (uintptr_t)posix_attr_destroy;
    if (!strcmp(name,"ttHNfU+qDBU#libkernel")) return (uintptr_t)posix_mutex_init;
    if (!strcmp(name,"ltCfaGr2JGE#libkernel")) return (uintptr_t)posix_mutex_destroy;
    if (!strcmp(name,"7H0iTOciTLo#libkernel")) return (uintptr_t)posix_mutex_lock;
    if (!strcmp(name,"K-jXhbt2gn4#libkernel")) return (uintptr_t)posix_mutex_trylock;
    if (!strcmp(name,"2Z+PpY6CaJg#libkernel")) return (uintptr_t)posix_mutex_unlock;
    if (!strcmp(name, "F8bUHwAG284#libkernel")) return (uintptr_t)attr_init;
    if (!strcmp(name, "iMp8QpE+XO4#libkernel")) return (uintptr_t)attr_type;
    if (!strcmp(name, "smWEktiyyG0#libkernel")) return (uintptr_t)attr_destroy;
    if (!strcmp(name, "1FGvU0i9saQ#libkernel")) return (uintptr_t)attr_protocol;
    if (!strcmp(name, "cmo1RIYva9o#libkernel")) return (uintptr_t)mutex_init;
    if (!strcmp(name, "9UK1vLZQft4#libkernel")) return (uintptr_t)mutex_lock;
    if (!strcmp(name, "upoVrzMHFeE#libkernel")) return (uintptr_t)mutex_trylock;
    if (!strcmp(name, "tn3VlD0hG60#libkernel")) return (uintptr_t)mutex_unlock;
    if (!strcmp(name, "2Of0f+3mhhE#libkernel")) return (uintptr_t)mutex_destroy;
    return 0;
}
void runtime_mutex_report(void) {
    printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu\n", created, locks, unlocks);
    printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu\n", conds, waits, wakeups);
}

