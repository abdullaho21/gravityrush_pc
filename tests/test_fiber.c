#define _GNU_SOURCE
#include "runtime.h"
#include <assert.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void runtime_restart(void) { abort(); }

typedef void (ABI *FiberEntry)(uint64_t arg_init, uint64_t arg_run);
typedef int32_t (ABI *FiberInit)(void *guest, const char *name, FiberEntry entry, uint64_t arg_init,
                                 void *addr_context, uint64_t size_context, const void *opt, uint32_t flags, uint32_t build);
typedef int32_t (ABI *FiberFin)(void *guest);
typedef int32_t (ABI *FiberRun)(void *guest, uint64_t arg, uint64_t *out_return);
typedef int32_t (ABI *FiberSwitch)(void *guest, uint64_t arg, uint64_t *out_on_run);
typedef int32_t (ABI *FiberReturn)(uint64_t arg, uint64_t *out_on_run);
typedef int32_t (ABI *FiberSelf)(void **out);

static FiberInit f_init;
static FiberFin f_fin;
static FiberRun f_run;
static FiberSwitch f_switch;
static FiberReturn f_ret;

static _Alignas(16) unsigned char fib_a[128], fib_b[128];
static volatile int ping_pong_count;

static ABI void entry_a(uint64_t init, uint64_t run) {
    assert(init == 0x1111);
    assert(run == 0x2222);
    /* Verify stack lives below 1 TiB (40-bit guest pointer invariant). */
    volatile int local = 0;
    uintptr_t sp = (uintptr_t)&local;
    assert(sp < (UINT64_C(1) << 40));
    /* Verify PS4 MXCSR (FTZ + DAZ + masked = 0x9fc0). */
    unsigned mxcsr = _mm_getcsr();
    assert((mxcsr & 0x9fc0u) == 0x9fc0u);

    uint64_t resume = 0;
    for (int i = 0; i < 100000; ++i) {
        ++ping_pong_count;
        assert(f_switch(fib_b, (uint64_t)i, &resume) == 0);
        assert(resume == (uint64_t)i + 1000000u);
    }
    assert(f_ret(0xdeadbeef, &resume) == 0);
    /* Resumed on a different thread! */
    assert(resume == 0xcafebabe);
    /* Return naturally from fiber entry (state -> finished, returns 0). */
}

static ABI void entry_b(uint64_t init, uint64_t run) {
    assert(init == 0x3333);
    uint64_t val = run;
    for (;;) {
        uint64_t next = 0;
        assert(f_switch(fib_a, val + 1000000u, &next) == 0);
        val = next;
    }
}

static void *other_thread(void *arg) {
    (void)arg;
    uint64_t out = 999;
    assert(f_run(fib_a, 0xcafebabe, &out) == 0);
    assert(out == 0);
    return NULL;
}

int main(void) {
    runtime_start(1);
    f_init = (FiberInit)runtime_extra_resolve("hVYD7Ou2pCQ#libSceFiber");
    f_fin = (FiberFin)runtime_extra_resolve("JeNX5F-NzQU#libSceFiber");
    f_run = (FiberRun)runtime_extra_resolve("a0LLrZWac0M#libSceFiber");
    f_switch = (FiberSwitch)runtime_extra_resolve("PFT2S-tJ7Uk#libSceFiber");
    f_ret = (FiberReturn)runtime_extra_resolve("B0ZX2hx9DMw#libSceFiber");
    assert(f_init && f_fin && f_run && f_switch && f_ret);

    /* Verify runtime_low_alloc returns < 1 TiB, 64-byte aligned, zeroed memory. */
    void *p1 = runtime_low_alloc(64);
    void *p2 = runtime_low_alloc(512);
    void *p3 = runtime_low_alloc(8192);
    assert(p1 && ((uintptr_t)p1 & 63) == 0 && (uintptr_t)p1 < (UINT64_C(1) << 40));
    assert(p2 && ((uintptr_t)p2 & 63) == 0 && (uintptr_t)p2 < (UINT64_C(1) << 40));
    assert(p3 && ((uintptr_t)p3 & 63) == 0 && (uintptr_t)p3 < (UINT64_C(1) << 40));
    runtime_low_free(p1, 64);
    runtime_low_free(p2, 512);
    runtime_low_free(p3, 8192);

    assert(f_init(fib_a, "A", entry_a, 0x1111, NULL, 65536, NULL, 0, 0) == 0);
    assert(f_init(fib_b, "B", entry_b, 0x3333, NULL, 65536, NULL, 0, 0) == 0);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t out = 0;
    assert(f_run(fib_a, 0x2222, &out) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    assert(out == 0xdeadbeef);
    assert(ping_pong_count == 100000);
    double ns = (double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec);
    printf("Fiber asm test PASS: 200,000 switches in %.2f ms (%.1f ns/switch)\n", ns / 1e6, ns / 200000.0);

    /* Migrate suspended fiber A to another pthread and run to natural completion. */
    pthread_t th;
    assert(pthread_create(&th, NULL, other_thread, NULL) == 0);
    assert(pthread_join(th, NULL) == 0);

    assert(f_fin(fib_a) == 0);
    assert(f_fin(fib_b) == 0);
    return 0;
}
