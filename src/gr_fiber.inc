/* libSceFiber for Gravity Rush, built on Windows fibers.
 * Included by runtime_extra.c just before the exports[] table.
 * A PS4 fiber runs on the thread that calls sceFiberRun; it gives control back with
 * sceFiberReturnToThread, or hands it to another fiber with sceFiberSwitch. */
#ifdef _WIN32
#include <windows.h>
#ifndef FIBER_FLAG_FLOAT_SWITCH
#define FIBER_FLAG_FLOAT_SWITCH 0x1
#endif

#define GR_FIB_MAGIC 0x52424946u
#define GR_FIB_ERR(n) ((int32_t)(UINT32_C(0x80590000)|(n)))
/* 1 NULL, 2 ALIGNMENT, 3 RANGE, 4 INVALID, 5 PERMISSION, 6 STATE, 7 BUSY, 8 AGAIN, 9 FATAL */

typedef void (ABI *GrFiberEntry)(uint64_t arg_init, uint64_t arg_run);

typedef struct GrFiber {
    uint32_t magic;
    int state;              /* 0 not started, 1 running, 2 suspended, 3 finished */
    void *win;              /* Windows fiber that holds this fiber's stack */
    void *return_to;        /* Windows fiber of the thread that ran us */
    void *guest;            /* the buffer the game gave to sceFiberInitialize */
    GrFiberEntry entry;
    uint64_t arg_init, arg_run;
    uint64_t *out_return;   /* receives the value passed to ReturnToThread */
    uint64_t *resume_out;   /* receives the value when this fiber is resumed */
    size_t stack;
    char name[32];
} GrFiber;

static __thread GrFiber *gr_current;
static __thread void *gr_thread_fiber;
static unsigned gr_fibers_created, gr_fiber_switches;

static GrFiber *gr_fiber_get(void *guest) {
    if (!guest) return NULL;
    uint64_t *g = guest;
    GrFiber *f = (GrFiber *)(uintptr_t)g[1];
    return (g[0] == GR_FIB_MAGIC && f && f->magic == GR_FIB_MAGIC) ? f : NULL;
}

static void gr_thread_to_fiber(void) {
    if (!gr_thread_fiber)
        gr_thread_fiber = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
}

static VOID CALLBACK gr_fiber_main(PVOID param) {
    GrFiber *f = param;
    f->entry(f->arg_init, f->arg_run);   /* normally never returns */
    f->state = 3;                        /* it returned: treat as a final ReturnToThread(0) */
    if (f->out_return) *f->out_return = 0;
    gr_current = NULL;
    for (;;) SwitchToFiber(f->return_to);
}

static int gr_fiber_start(GrFiber *f, uint64_t arg) {
    f->arg_run = arg;
    f->win = CreateFiberEx(f->stack, f->stack, FIBER_FLAG_FLOAT_SWITCH, gr_fiber_main, f);
    return f->win != NULL;
}

static ABI int32_t gr_fiber_initialize(void *guest, const char *name, GrFiberEntry entry, uint64_t arg_init,
                                       void *addr_context, uint64_t size_context, const void *opt, uint32_t flags, uint32_t build) {
    (void)addr_context; (void)opt; (void)flags; (void)build;
    if (!guest || !entry) return GR_FIB_ERR(1);
    if ((uintptr_t)guest & 15) return GR_FIB_ERR(2);
    GrFiber *f = calloc(1, sizeof(*f));
    if (!f) return GR_FIB_ERR(9);
    f->magic = GR_FIB_MAGIC; f->guest = guest; f->entry = entry; f->arg_init = arg_init;
    size_t s = (size_t)size_context * 2;
    if (s < 256 * 1024) s = 256 * 1024;
    if (s > 8u * 1024 * 1024) s = 8u * 1024 * 1024;
    f->stack = s;
    if (name) snprintf(f->name, sizeof(f->name), "%s", name);
    uint64_t *g = guest;
    g[0] = GR_FIB_MAGIC; g[1] = (uint64_t)(uintptr_t)f;
    ++gr_fibers_created;
    return 0;
}

static ABI int32_t gr_fiber_finalize(void *guest) {
    GrFiber *f = gr_fiber_get(guest);
    if (!f) return GR_FIB_ERR(1);
    if (f->state == 1) return GR_FIB_ERR(6);
    if (f->win) DeleteFiber(f->win);
    uint64_t *g = guest;
    g[0] = 0; g[1] = 0; f->magic = 0;
    free(f);
    return 0;
}

static ABI int32_t gr_fiber_run(void *guest, uint64_t arg, uint64_t *out_return) {
    GrFiber *f = gr_fiber_get(guest);
    if (!f) return GR_FIB_ERR(1);
    if (gr_current) return GR_FIB_ERR(5);               /* Run belongs to a thread, not to a fiber */
    if (f->state == 1 || f->state == 3) return GR_FIB_ERR(6);
    gr_thread_to_fiber();
    f->return_to = gr_thread_fiber;
    f->out_return = out_return;
    if (f->state == 0) { if (!gr_fiber_start(f, arg)) return GR_FIB_ERR(9); }
    else if (f->resume_out) *f->resume_out = arg;
    f->state = 1; gr_current = f; ++gr_fiber_switches;
    SwitchToFiber(f->win);
    gr_current = NULL;                                   /* back on the thread */
    return 0;
}

static ABI int32_t gr_fiber_switch(void *guest, uint64_t arg, uint64_t *out_on_run) {
    GrFiber *to = gr_fiber_get(guest), *from = gr_current;
    if (!to) return GR_FIB_ERR(1);
    if (!from) return GR_FIB_ERR(5);
    if (to == from || to->state == 1 || to->state == 3) return GR_FIB_ERR(6);
    to->return_to = from->return_to; to->out_return = from->out_return;
    if (to->state == 0) { if (!gr_fiber_start(to, arg)) return GR_FIB_ERR(9); }
    else if (to->resume_out) *to->resume_out = arg;
    from->resume_out = out_on_run; from->state = 2;
    to->state = 1; gr_current = to; ++gr_fiber_switches;
    SwitchToFiber(to->win);
    return 0;                                            /* resumed: our value is already stored */
}

static ABI int32_t gr_fiber_return_to_thread(uint64_t arg, uint64_t *out_on_run) {
    GrFiber *f = gr_current;
    if (!f) return GR_FIB_ERR(5);
    f->resume_out = out_on_run; f->state = 2;
    if (f->out_return) *f->out_return = arg;
    gr_current = NULL; ++gr_fiber_switches;
    SwitchToFiber(f->return_to);
    return 0;
}

static ABI int32_t gr_fiber_get_self(void **out) {
    if (!out) return GR_FIB_ERR(1);
    if (!gr_current) return GR_FIB_ERR(5);
    *out = gr_current->guest;
    return 0;
}
#else /* POSIX x86-64: fast syscall-free SysV ABI assembly fibers + low-VA guarded stack pool */
#include <sys/mman.h>

#define GR_FIB_MAGIC 0x52424946u
#define GR_FIB_ERR(n) ((int32_t)(UINT32_C(0x80590000)|(n)))
/* 1 NULL, 2 ALIGNMENT, 3 RANGE, 4 INVALID, 5 PERMISSION, 6 STATE, 7 BUSY, 8 AGAIN, 9 FATAL */

typedef void (ABI *GrFiberEntry)(uint64_t arg_init, uint64_t arg_run);

typedef struct GrFiberCtx {
    uint64_t rbx;    /* +0x00 */
    uint64_t rbp;    /* +0x08 */
    uint64_t r12;    /* +0x10 */
    uint64_t r13;    /* +0x18 */
    uint64_t r14;    /* +0x20 */
    uint64_t r15;    /* +0x28 */
    uint64_t rsp;    /* +0x30 */
    uint64_t rip;    /* +0x38 */
    uint32_t mxcsr;  /* +0x40 */
    uint16_t fcw;    /* +0x44 */
    uint16_t pad;    /* +0x46 */
} GrFiberCtx;

_Static_assert(offsetof(GrFiberCtx, rsp) == 0x30, "GrFiberCtx rsp offset");
_Static_assert(offsetof(GrFiberCtx, rip) == 0x38, "GrFiberCtx rip offset");
_Static_assert(offsetof(GrFiberCtx, mxcsr) == 0x40, "GrFiberCtx mxcsr offset");
_Static_assert(offsetof(GrFiberCtx, fcw) == 0x44, "GrFiberCtx fcw offset");

/* Saves callee-saved GPRs, rsp, rip, MXCSR and x87 CW into `from`, switches onto `to`'s stack,
 * optionally publishes `*publish_state = new_state` (after leaving `from`'s stack), and jumps
 * into `to`. Zero syscalls (no rt_sigprocmask). */
extern void gr_fiber_swap_ctx(GrFiberCtx *from, const GrFiberCtx *to, int *publish_state, int new_state);
extern void gr_fiber_trampoline(void);

__asm__(
    ".text\n"
    ".p2align 4\n"
    ".type gr_fiber_swap_ctx, @function\n"
    "gr_fiber_swap_ctx:\n"
    "  popq %rax\n"
    "  movq %rbx, 0x00(%rdi)\n"
    "  movq %rbp, 0x08(%rdi)\n"
    "  movq %r12, 0x10(%rdi)\n"
    "  movq %r13, 0x18(%rdi)\n"
    "  movq %r14, 0x20(%rdi)\n"
    "  movq %r15, 0x28(%rdi)\n"
    "  movq %rsp, 0x30(%rdi)\n"
    "  movq %rax, 0x38(%rdi)\n"
    "  stmxcsr    0x40(%rdi)\n"
    "  fnstcw     0x44(%rdi)\n"
    "  movq 0x30(%rsi), %rsp\n"
    "  testq %rdx, %rdx\n"
    "  jz 1f\n"
    "  movl %ecx, (%rdx)\n"
    "1:\n"
    "  movq 0x00(%rsi), %rbx\n"
    "  movq 0x08(%rsi), %rbp\n"
    "  movq 0x10(%rsi), %r12\n"
    "  movq 0x18(%rsi), %r13\n"
    "  movq 0x20(%rsi), %r14\n"
    "  movq 0x28(%rsi), %r15\n"
    "  ldmxcsr    0x40(%rsi)\n"
    "  fldcw      0x44(%rsi)\n"
    "  jmp *0x38(%rsi)\n"
    ".size gr_fiber_swap_ctx, .-gr_fiber_swap_ctx\n"
    ".p2align 4\n"
    ".type gr_fiber_trampoline, @function\n"
    "gr_fiber_trampoline:\n"
    "  movq %r12, %rdi\n"
    "  xorl %ebp, %ebp\n"
    "  call gr_fiber_main\n"
    "  ud2\n"
    ".size gr_fiber_trampoline, .-gr_fiber_trampoline\n"
);

typedef struct GrFiber {
    uint32_t magic;
    int state;              /* 0 not started, 1 running, 2 suspended, 3 finished */
    GrFiberCtx ctx;         /* this fiber's registers while it is not running */
    void *stack_base;       /* low-VA mapping including 4 KiB bottom guard page */
    size_t stack_map_size;  /* usable stack + guard page */
    GrFiberCtx *return_to;  /* context of the thread that ran us */
    void *guest;            /* the buffer the game gave to sceFiberInitialize */
    GrFiberEntry entry;
    uint64_t arg_init, arg_run;
    uint64_t *out_return;   /* receives the value passed to ReturnToThread */
    uint64_t *resume_out;   /* receives the value when this fiber is resumed */
    size_t stack;
    char name[32];
} GrFiber;

/* Pool of guarded low-VA fiber stacks to avoid repeated mmap/munmap TLB shootdowns. */
#define GR_FIBER_POOL_MAX 16
static pthread_mutex_t gr_fiber_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { void *base; size_t map_size; } gr_fiber_pool[GR_FIBER_POOL_MAX];
static unsigned gr_fiber_pool_count;

static void *gr_fiber_alloc_stack(size_t usable, size_t *out_map_size) {
    size_t map_size = ((usable + 4095u) & ~(size_t)4095u) + 4096u;
    pthread_mutex_lock(&gr_fiber_pool_lock);
    for (unsigned i = 0; i < gr_fiber_pool_count; ++i) {
        if (gr_fiber_pool[i].map_size == map_size) {
            void *base = gr_fiber_pool[i].base;
            gr_fiber_pool[i] = gr_fiber_pool[--gr_fiber_pool_count];
            pthread_mutex_unlock(&gr_fiber_pool_lock);
            *out_map_size = map_size;
            return base;
        }
    }
    pthread_mutex_unlock(&gr_fiber_pool_lock);
    void *base = runtime_low_map(map_size, PROT_READ | PROT_WRITE);
    if (!base) return NULL;
    mprotect(base, 4096u, PROT_NONE); /* bottom guard page */
    *out_map_size = map_size;
    return base;
}

static void gr_fiber_free_stack(void *base, size_t map_size) {
    if (!base) return;
    pthread_mutex_lock(&gr_fiber_pool_lock);
    if (gr_fiber_pool_count < GR_FIBER_POOL_MAX) {
        gr_fiber_pool[gr_fiber_pool_count].base = base;
        gr_fiber_pool[gr_fiber_pool_count].map_size = map_size;
        ++gr_fiber_pool_count;
        pthread_mutex_unlock(&gr_fiber_pool_lock);
        return;
    }
    pthread_mutex_unlock(&gr_fiber_pool_lock);
    munmap(base, map_size);
}

static __thread GrFiber *gr_current;
static __thread GrFiberCtx gr_thread_ctx;
static unsigned gr_fibers_created, gr_fiber_switches;

static GrFiber *gr_fiber_get(void *guest) {
    if (!guest) return NULL;
    uint64_t *g = guest;
    GrFiber *f = (GrFiber *)(uintptr_t)g[1];
    return (g[0] == GR_FIB_MAGIC && f && f->magic == GR_FIB_MAGIC) ? f : NULL;
}

__attribute__((used, noreturn)) static void gr_fiber_main(GrFiber *f) {
    f->entry(f->arg_init, f->arg_run);   /* normally never returns */
    if (f->out_return) *f->out_return = 0;
    gr_current = NULL;
    for (;;) gr_fiber_swap_ctx(&f->ctx, f->return_to, &f->state, 3);
}

static int gr_fiber_start(GrFiber *f, uint64_t arg) {
    f->arg_run = arg;
    size_t map_size = 0;
    void *base = gr_fiber_alloc_stack(f->stack, &map_size);
    if (!base) return 0;
    f->stack_base = base;
    f->stack_map_size = map_size;
    memset(&f->ctx, 0, sizeof(f->ctx));
    uintptr_t top = ((uintptr_t)base + map_size) & ~(uintptr_t)15u;
    f->ctx.r12 = (uint64_t)(uintptr_t)f;
    f->ctx.rsp = (uint64_t)top;
    f->ctx.rip = (uint64_t)(uintptr_t)gr_fiber_trampoline;
    f->ctx.mxcsr = 0x9fc0u; /* PS4 FTZ + DAZ + all exceptions masked */
    f->ctx.fcw = 0x037fu;
    return 1;
}

static ABI int32_t gr_fiber_initialize(void *guest, const char *name, GrFiberEntry entry, uint64_t arg_init,
                                       void *addr_context, uint64_t size_context, const void *opt, uint32_t flags, uint32_t build) {
    (void)addr_context; (void)opt; (void)flags; (void)build;
    if (!guest || !entry) return GR_FIB_ERR(1);
    if ((uintptr_t)guest & 15) return GR_FIB_ERR(2);
    GrFiber *f = runtime_low_alloc(sizeof(*f));
    if (!f) return GR_FIB_ERR(9);
    f->magic = GR_FIB_MAGIC; f->guest = guest; f->entry = entry; f->arg_init = arg_init;
    size_t s = (size_t)size_context * 2;
    if (s < 256 * 1024) s = 256 * 1024;
    if (s > 8u * 1024 * 1024) s = 8u * 1024 * 1024;
    f->stack = s;
    if (name) snprintf(f->name, sizeof(f->name), "%s", name);
    uint64_t *g = guest;
    g[0] = GR_FIB_MAGIC; g[1] = (uint64_t)(uintptr_t)f;
    __atomic_add_fetch(&gr_fibers_created, 1, __ATOMIC_RELAXED);
    return 0;
}

static ABI int32_t gr_fiber_finalize(void *guest) {
    GrFiber *f = gr_fiber_get(guest);
    if (!f) return GR_FIB_ERR(1);
    if (__atomic_load_n(&f->state, __ATOMIC_ACQUIRE) == 1) return GR_FIB_ERR(6);
    if (f->stack_base) gr_fiber_free_stack(f->stack_base, f->stack_map_size);
    uint64_t *g = guest;
    g[0] = 0; g[1] = 0; f->magic = 0;
    runtime_low_free(f, sizeof(*f));
    return 0;
}

static ABI int32_t gr_fiber_run(void *guest, uint64_t arg, uint64_t *out_return) {
    GrFiber *f = gr_fiber_get(guest);
    if (!f) return GR_FIB_ERR(1);
    if (gr_current) return GR_FIB_ERR(5);               /* Run belongs to a thread, not to a fiber */
    int st = __atomic_load_n(&f->state, __ATOMIC_ACQUIRE);
    if (st == 1 || st == 3) return GR_FIB_ERR(6);
    f->return_to = &gr_thread_ctx;
    f->out_return = out_return;
    if (st == 0) { if (!gr_fiber_start(f, arg)) return GR_FIB_ERR(9); }
    else if (f->resume_out) *f->resume_out = arg;
    __atomic_store_n(&f->state, 1, __ATOMIC_RELEASE);
    gr_current = f;
    __atomic_add_fetch(&gr_fiber_switches, 1, __ATOMIC_RELAXED);
    gr_fiber_swap_ctx(f->return_to, &f->ctx, NULL, 0);
    gr_current = NULL;                                   /* back on the thread */
    return 0;
}

static ABI int32_t gr_fiber_switch(void *guest, uint64_t arg, uint64_t *out_on_run) {
    GrFiber *to = gr_fiber_get(guest), *from = gr_current;
    if (!to) return GR_FIB_ERR(1);
    if (!from) return GR_FIB_ERR(5);
    int st = __atomic_load_n(&to->state, __ATOMIC_ACQUIRE);
    if (to == from || st == 1 || st == 3) return GR_FIB_ERR(6);
    to->return_to = from->return_to; to->out_return = from->out_return;
    if (st == 0) { if (!gr_fiber_start(to, arg)) return GR_FIB_ERR(9); }
    else if (to->resume_out) *to->resume_out = arg;
    from->resume_out = out_on_run;
    __atomic_store_n(&to->state, 1, __ATOMIC_RELEASE);
    gr_current = to;
    __atomic_add_fetch(&gr_fiber_switches, 1, __ATOMIC_RELAXED);
    gr_fiber_swap_ctx(&from->ctx, &to->ctx, &from->state, 2);
    return 0;                                            /* resumed: our value is already stored */
}

static ABI int32_t gr_fiber_return_to_thread(uint64_t arg, uint64_t *out_on_run) {
    GrFiber *f = gr_current;
    if (!f) return GR_FIB_ERR(5);
    f->resume_out = out_on_run;
    if (f->out_return) *f->out_return = arg;
    gr_current = NULL;
    __atomic_add_fetch(&gr_fiber_switches, 1, __ATOMIC_RELAXED);
    gr_fiber_swap_ctx(&f->ctx, f->return_to, &f->state, 2);
    return 0;
}

static ABI int32_t gr_fiber_get_self(void **out) {
    if (!out) return GR_FIB_ERR(1);
    if (!gr_current) return GR_FIB_ERR(5);
    *out = gr_current->guest;
    return 0;
}
#endif /* _WIN32 */
