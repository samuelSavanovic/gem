/* scheduler, coroutines, mailboxes, spawn/send/receive, process stacks */

/* for REG_RIP / REG_RSP in <ucontext.h> */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#define MINICORO_IMPL
/* minicoro logs with puts, i.e. into the program's stdout */
#define MCO_LOG(s) ((void)0)
#include "minicoro.h"

#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <stdlib.h>

#include <limits.h>
#include "gem.h"
#include "stb_ds.h"

#ifdef GEM_ASAN
/* LSan off by default: it flags memory only reachable from the mmap'd process table and arenas */
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0"; }
#endif

GemProcess *gem_proc_table = NULL;
int gem_current_pid = -1;
/* free slots, FIFO, linked through GemProcess.pid */
int gem_free_head = -1;
int gem_free_tail = -1;
int gem_proc_hwm = 0;
GemNameEntry *gem_name_registry = NULL;
GemTimer *gem_timers = NULL;
int gem_timer_count = 0;
static int gem_timer_cap = 0;
static uint64_t gem_timer_next_seq = 0;

/* by deadline, then insertion order */
static inline int gem_timer_lt(const GemTimer *a, const GemTimer *b) {
    if (a->deadline_ms != b->deadline_ms) return a->deadline_ms < b->deadline_ms;
    return a->seq < b->seq;
}

static void gem_timer_heap_grow(void) {
    int new_cap = gem_timer_cap == 0 ? 16 : gem_timer_cap * 2;
    GemTimer *t = (GemTimer *)realloc(gem_timers, sizeof(GemTimer) * new_cap);
    if (!t) gem_error("send_after: out of memory growing timer heap");
    gem_timers = t;
    gem_timer_cap = new_cap;
}

static void gem_timer_sift_up(int i) {
    while (i > 0) {
        int parent = (i - 1) / 2;
        if (gem_timer_lt(&gem_timers[i], &gem_timers[parent])) {
            GemTimer tmp = gem_timers[i];
            gem_timers[i] = gem_timers[parent];
            gem_timers[parent] = tmp;
            i = parent;
        } else {
            break;
        }
    }
}

static void gem_timer_sift_down(int i) {
    for (;;) {
        int l = 2 * i + 1, r = 2 * i + 2, smallest = i;
        if (l < gem_timer_count && gem_timer_lt(&gem_timers[l], &gem_timers[smallest])) smallest = l;
        if (r < gem_timer_count && gem_timer_lt(&gem_timers[r], &gem_timers[smallest])) smallest = r;
        if (smallest == i) break;
        GemTimer tmp = gem_timers[i];
        gem_timers[i] = gem_timers[smallest];
        gem_timers[smallest] = tmp;
        i = smallest;
    }
}

static void gem_timer_remove_at(int i) {
    int last = gem_timer_count - 1;
    if (i != last) {
        gem_timers[i] = gem_timers[last];
        gem_timer_count--;
        gem_timer_sift_down(i);
        gem_timer_sift_up(i);
    } else {
        gem_timer_count--;
    }
}

static void gem_timer_untrack(const GemTimer *t) {
    int slot = gem_slot_of_pid(t->target_pid);
    if (slot >= 0) gem_proc_table[slot].pending_timers--;
}

static void gem_timer_drop_for_slot(int slot) {
    int64_t pid = gem_pid_of_slot(slot);
    int kept = 0;
    for (int i = 0; i < gem_timer_count; i++) {
        if (gem_timers[i].target_pid == pid) {
            gem_deep_free(gem_timers[i].msg);
        } else {
            gem_timers[kept++] = gem_timers[i];
        }
    }
    gem_timer_count = kept;
    for (int i = kept / 2 - 1; i >= 0; i--) gem_timer_sift_down(i);
    gem_proc_table[slot].pending_timers = 0;
}
int gem_main_pid = -1;
static int gem_proc_cap = 0;        /* slots reserved: the process limit */

/* spawns refused for lack of room (table full, map limit, stack mmap); benchmarks/stomp/sweep.sh parses it */
static uint64_t gem_spawn_overflow_count = 0;

static void gem_diag_print_on_exit(void) {
    const char *force = getenv("GEM_DIAG");
    int interesting = gem_spawn_overflow_count > 0;
    if (!interesting && !(force && (force[0] == '1' || force[0] == '2'))) return;
    int res_open, res_ownerless;
    gem_res_diag_counts(&res_open, &res_ownerless);
    fprintf(stderr,
            "gem_diag: spawn_overflow=%llu proc_hwm=%d max_procs=%d resources_open=%d ownerless=%d\n",
            (unsigned long long)gem_spawn_overflow_count,
            gem_proc_hwm, gem_proc_cap, res_open, res_ownerless);
    fflush(stderr);
}

/* poll scratch: one per fd waiter, plus the pool's wake pipe */
static struct pollfd *gem_poll_fds = NULL;
static int *gem_poll_pids = NULL;

/* POLLNVAL too: an fd closed behind our back (say by extern C code) would otherwise spin the scheduler;
   the waiter then gets EBADF and raises */
#define GEM_POLL_WAKE (POLLIN | POLLOUT | POLLERR | POLLHUP | POLLNVAL)

/* Process stacks.
 *
 * minicoro lays a coroutine out as one block, [mco_coro | _mco_context | storage | stack], stack growing
 * down toward the header. We mmap the block ourselves and pad the unused storage so it ends in a PROT_NONE
 * guard right below the stack:
 *
 *     [header page(s) | guard (GEM_STACK_GUARD_BYTES) | stack ............]
 *     ^ mco_coro        ^ storage tail                ^ stack_lo     top ^
 *
 * Overflow is caught twice:
 *   soft: gem_push_frame checks against gem_stack_limit (stack_lo + GEM_STACK_RED_ZONE), a pcall-able error.
 *   hard: C code recursing on its own (behind an extern fn) runs into the guard. The SIGSEGV/SIGBUS handler
 *     checks the fault is in the running process's guard and returns into gem_stack_overflow_rescue on a
 *     rescue stack, which longjmps to proc_jmp and the process dies of a stack overflow. The C code is
 *     abandoned midway, so pcall never sees this one. Any other fault gets the default action.
 */

#include <sys/mman.h>
#include <sys/resource.h>
#ifdef __APPLE__
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif

#ifndef GEM_STACK_GUARD_BYTES
/* more than a page, so a C frame of a few KB can't step over the guard */
#define GEM_STACK_GUARD_BYTES (64 * 1024)
#endif

uintptr_t gem_stack_limit = 0;
size_t gem_stack_size = GEM_STACK_SCALE * 8 * 1024 * 1024;
static int gem_running_slot = -1;   /* slot whose coroutine is running, else -1 */
static size_t gem_page_size = 0;
static size_t gem_guard_size = 0;

static size_t gem_round_up(size_t n, size_t to) {
    return (n + to - 1) / to * to;
}

#if defined(MCO_USE_ASM) || defined(MCO_USE_UCONTEXT)
#define GEM_CORO_HEADER_BYTES \
    (_mco_align_forward(sizeof(mco_coro), 16) + _mco_align_forward(sizeof(_mco_context), 16))
#else
#error "gem: process stacks assume minicoro's asm or ucontext backend"
#endif

/* Cache of released standard-size stacks: mmap+mprotect+munmap per spawn more than doubles the cost of a
   short-lived process. Everything below the top GEM_STACK_KEEP_BYTES goes back to the OS on release; capped
   so a burst of spawns doesn't pin thousands of stacks (3 mappings each) forever. */
#ifndef GEM_STACK_CACHE_MAX
#define GEM_STACK_CACHE_MAX 1024
#endif
#define GEM_STACK_KEEP_BYTES (16 * 1024)
/* how far below the kept region to probe for touched pages */
#define GEM_STACK_PROBE_BYTES (64 * 1024)
static void *gem_stack_cache[GEM_STACK_CACHE_MAX];
static int gem_stack_cache_len = 0;
static size_t gem_stack_cache_block = 0;
static size_t gem_stack_cache_guard_off = 0;

/* udata: guard offset from the block start */
static void *gem_coro_stack_alloc(size_t size, void *udata) {
    size_t guard_off = (size_t)udata;
    size_t len = gem_round_up(size, gem_page_size);
    if (len == gem_stack_cache_block && guard_off == gem_stack_cache_guard_off &&
        gem_stack_cache_len > 0)
        return gem_stack_cache[--gem_stack_cache_len];
    int flags = MAP_PRIVATE | MAP_ANON;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED) return NULL;
    if (mprotect((char *)p + guard_off, gem_guard_size, PROT_NONE) != 0) {
        munmap(p, len);
        return NULL;
    }
    gem_runtime_maps += 3;   /* header, guard, stack */
    return p;
}

/* Stacks are touched top down, so if nothing just below `keep` is resident nothing deeper is either and we
   skip the madvise (several us over 8 MB on macOS even when empty). A huge C frame could skip the probe
   window; then some pages stay resident in the cache. Memory, not safety. */
static int gem_stack_pages_resident(char *lo, char *keep) {
    char *from = keep - GEM_STACK_PROBE_BYTES;
    if (from < lo) from = lo;
    size_t npages = (size_t)(keep - from) / gem_page_size;
    unsigned char vec[GEM_STACK_PROBE_BYTES / 4096];
    if (npages == 0) return 0;
    if (npages > sizeof vec) npages = sizeof vec;
    if (mincore(keep - npages * gem_page_size, npages * gem_page_size, (void *)vec) != 0)
        return 1;  /* can't tell: trim */
    for (size_t i = 0; i < npages; i++)
        if (vec[i] & 1) return 1;
    return 0;
}

#ifdef GEM_ASAN
void __asan_get_shadow_mapping(size_t *shadow_scale, size_t *shadow_offset);

/* Unpoisoning a whole stack writes all its shadow pages (1 MB per 8 MB stack).
   Shadow that was never written is zero, so only resident shadow pages can hold poison. */
static void gem_asan_unpoison_written(char *ptr, size_t len) {
    size_t scale, offset;
    __asan_get_shadow_mapping(&scale, &offset);
    uintptr_t beg = (uintptr_t)ptr, end = beg + len;
    uintptr_t sp = (((beg >> scale) + offset) / gem_page_size) * gem_page_size;
    uintptr_t send = ((end - 1) >> scale) + offset + 1;
    unsigned char vec[256];
    while (sp < send) {
        size_t npages = (send - sp + gem_page_size - 1) / gem_page_size;
        if (npages > sizeof vec) npages = sizeof vec;
        if (mincore((void *)sp, npages * gem_page_size, (void *)vec) != 0) {
            GEM_ASAN_UNPOISON(ptr, len);
            return;
        }
        for (size_t i = 0; i < npages; i++, sp += gem_page_size) {
            if (!(vec[i] & 1)) continue;
            uintptr_t a = (sp - offset) << scale, b = (sp + gem_page_size - offset) << scale;
            if (a < beg) a = beg;
            if (b > end) b = end;
            GEM_ASAN_UNPOISON((void *)a, b - a);
        }
    }
}
#endif

static void gem_coro_stack_free(void *ptr, size_t size, void *udata) {
    size_t len = gem_round_up(size, gem_page_size);
    size_t guard_off = (size_t)udata;
#ifdef GEM_ASAN
    /* a process killed while suspended leaves ASan redzones poisoned */
    gem_asan_unpoison_written(ptr, len);
#endif
    if (len == gem_stack_cache_block && guard_off == gem_stack_cache_guard_off &&
        gem_stack_cache_len < GEM_STACK_CACHE_MAX) {
        char *lo = (char *)ptr + guard_off + gem_guard_size;
        /* from the stack top, not the mapping end: minicoro's +16 adds a
           trailing page, which alone fills the kept region with 16 KB pages */
        char *top = lo + gem_round_up(gem_stack_size, gem_page_size);
        char *keep = top - gem_round_up(GEM_STACK_KEEP_BYTES, gem_page_size);
        if (keep > lo && !gem_stack_pages_resident(lo, keep)) keep = lo;
        if (keep > lo) {
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
            madvise(lo, (size_t)(keep - lo), MADV_FREE_REUSABLE);
#else
            madvise(lo, (size_t)(keep - lo), MADV_DONTNEED);
#endif
        }
        gem_stack_cache[gem_stack_cache_len++] = ptr;
        return;
    }
    munmap(ptr, len);
    gem_runtime_maps -= 3;
}

static void gem_coro_entry(mco_coro *co);

/* the only place that calls mco_create: it depends on minicoro's layout */
static mco_result gem_coro_create(mco_coro **out, size_t stack_size, void *user_data,
                                  char **stack_lo) {
    size_t hdr = GEM_CORO_HEADER_BYTES;
    size_t guard_off = gem_round_up(hdr, gem_page_size);
    stack_size = gem_round_up(stack_size, gem_page_size);
    mco_desc desc = mco_desc_init(gem_coro_entry, stack_size);
    /* storage runs to the end of the guard; both terms are multiples of 16, so minicoro's rounding keeps the stack */
    desc.storage_size = guard_off + gem_guard_size - hdr;
    desc.stack_size = stack_size;
    desc.coro_size = hdr + desc.storage_size + stack_size + 16;
    desc.alloc_cb = gem_coro_stack_alloc;
    desc.dealloc_cb = gem_coro_stack_free;
    desc.allocator_data = (void *)guard_off;
    desc.user_data = user_data;
    mco_result res = mco_create(out, &desc);
    if (res != MCO_SUCCESS) return res;
    char *expect = (char *)*out + guard_off + gem_guard_size;
    if ((char *)(*out)->stack_base != expect) {
        /* minicoro's layout changed: refuse rather than run unguarded */
        mco_destroy(*out);
        *out = NULL;
        return MCO_INVALID_ARGUMENTS;
    }
    *stack_lo = expect;
    return MCO_SUCCESS;
}

void gem_stack_overflow(const char *name) {
    /* runs in the red zone, which leaves room for this plain-C path; gem_raise_error unwinds, so the limit stays armed */
    char msg[256];
    snprintf(msg, sizeof msg, "stack overflow in %s", name);
    gem_raise_error(msg);
    abort(); /* unreachable */
}

/* static, not mmap: glibc's fortified longjmp won't jump to a lower stack
   address off the signal stack, and .bss is below every mmap'd stack */
static _Alignas(16) char gem_rescue_stack[64 * 1024];
static volatile int gem_rescue_slot = -1;

#ifdef GEM_ASAN
/* ASan: the rescue reports both stack changes as fiber switches; the switch
   back is finished by gem_coro_entry after the longjmp lands */
static void *gem_rescue_fake;
static const void *gem_rescue_back_bottom;
static size_t gem_rescue_back_size;
#endif

/* the program's own code. A guard-page fault outside it (libc, malloc, a shared library) may have left a
   lock held that the rest of the program needs, so it ends the program instead of the process. */
static uintptr_t gem_text_lo, gem_text_hi;
static volatile uintptr_t gem_rescue_pc;

static void gem_text_range_init(void) {
#if defined(__APPLE__)
    unsigned long size = 0;
    uint8_t *p = getsegmentdata(&_mh_execute_header, "__TEXT", &size);
    if (p) { gem_text_lo = (uintptr_t)p; gem_text_hi = (uintptr_t)p + size; }
#elif defined(__linux__)
    extern const char __executable_start[], etext[];
    gem_text_lo = (uintptr_t)__executable_start;
    gem_text_hi = (uintptr_t)etext;
#endif
}

static void gem_native_overflow_fatal(void) {
    char msg[400];
    const char *from = gem_leaf_site ? gem_leaf_site->name
                       : gem_call_depth > 0 ? gem_call_stack[(gem_call_depth <= GEM_MAX_CALL_DEPTH ? gem_call_depth
                                                                                                  : GEM_MAX_CALL_DEPTH) - 1].name
                       : "main";
    int n = snprintf(msg, sizeof msg,
                     "gem: stack overflow in a library called from %s (process %lld); "
                     "it may hold a lock the program needs, so the program stops\n",
                     from, (long long)gem_pid_of_slot(gem_rescue_slot));
    if (n > (int)sizeof msg - 1) n = (int)sizeof msg - 1;
    if (write(2, msg, (size_t)n) < 0) {}
    _exit(1);
}

static void gem_stack_overflow_rescue(void) {
    uintptr_t pc = gem_rescue_pc;
    gem_rescue_pc = 0;
    if (pc && gem_text_hi && (pc < gem_text_lo || pc >= gem_text_hi)) gem_native_overflow_fatal();
    int slot = gem_rescue_slot;
    GemProcess *proc = &gem_proc_table[slot];
    gem_current_pid = slot;
    gem_stack_limit = 0;
    proc->stack_overflowed = 1;
#ifdef GEM_ASAN
    __sanitizer_start_switch_fiber(&gem_rescue_fake, gem_rescue_stack, sizeof gem_rescue_stack);
    __sanitizer_finish_switch_fiber(NULL, &gem_rescue_back_bottom, &gem_rescue_back_size);
    __sanitizer_start_switch_fiber(NULL, gem_rescue_back_bottom, gem_rescue_back_size);
#endif
    longjmp(proc->proc_jmp, 1);
}

/* 0 when we don't know this platform's ucontext layout */
static int gem_redirect_to_rescue(void *uctx_v) {
    uintptr_t top = (uintptr_t)(gem_rescue_stack + sizeof gem_rescue_stack) & ~(uintptr_t)15;
    ucontext_t *uc = (ucontext_t *)uctx_v;
    (void)uc; (void)top;
#if defined(__APPLE__) && defined(__x86_64__)
    gem_rescue_pc = (uintptr_t)uc->uc_mcontext->__ss.__rip;
    uc->uc_mcontext->__ss.__rip = (uint64_t)(uintptr_t)gem_stack_overflow_rescue;
    uc->uc_mcontext->__ss.__rsp = (uint64_t)(top - 8);  /* as if called */
    return 1;
#elif defined(__APPLE__) && defined(__aarch64__) && defined(__darwin_arm_thread_state64_set_sp)
    gem_rescue_pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss, gem_stack_overflow_rescue);
    __darwin_arm_thread_state64_set_sp(uc->uc_mcontext->__ss, top);
    return 1;
#elif defined(__linux__) && defined(__x86_64__) && defined(REG_RIP)
    gem_rescue_pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)gem_stack_overflow_rescue;
    uc->uc_mcontext.gregs[REG_RSP] = (greg_t)(top - 8);  /* as if called */
    return 1;
#elif defined(__linux__) && defined(__aarch64__)
    gem_rescue_pc = (uintptr_t)uc->uc_mcontext.pc;
    uc->uc_mcontext.pc = (uint64_t)(uintptr_t)gem_stack_overflow_rescue;
    uc->uc_mcontext.sp = (uint64_t)top;
    return 1;
#else
    return 0;
#endif
}

/* compared with pthread_self() rather than a __thread flag: on Darwin a thread's first TLS access can
   allocate, and the handler may be running on a pool worker that faulted inside malloc */
static pthread_t gem_sched_thread;
static volatile int gem_sched_thread_set = 0;

static void gem_fault_handler(int sig, siginfo_t *si, void *uctx) {
    int slot = gem_running_slot;
    if (gem_sched_thread_set && pthread_equal(pthread_self(), gem_sched_thread) && slot >= 0) {
        GemProcess *proc = &gem_proc_table[slot];
        uintptr_t addr = (uintptr_t)si->si_addr;
        uintptr_t lo = (uintptr_t)proc->stack_lo;
        if (lo && addr < lo && addr >= lo - gem_guard_size) {
            gem_rescue_slot = slot;
            if (gem_redirect_to_rescue(uctx)) return;
            /* unknown platform: longjmp out, unblocking the signal first since setjmp may not have saved the mask */
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, sig);
            sigprocmask(SIG_UNBLOCK, &set, NULL);
            gem_stack_overflow_rescue();
        }
    }
    /* not ours: restore the default; the faulting instruction reruns and dies */
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
}

static void gem_install_overflow_handler(void) {
    gem_page_size = (size_t)sysconf(_SC_PAGESIZE);
    if (gem_page_size == 0 || gem_page_size == (size_t)-1) gem_page_size = 4096;
    gem_guard_size = gem_round_up(GEM_STACK_GUARD_BYTES, gem_page_size);
    gem_sched_thread = pthread_self();
    gem_sched_thread_set = 1;
    gem_text_range_init();
    /* must match gem_coro_create's sizing */
    gem_stack_cache_guard_off = gem_round_up(GEM_CORO_HEADER_BYTES, gem_page_size);
    gem_stack_cache_block = gem_round_up(gem_stack_cache_guard_off + gem_guard_size +
                                         gem_round_up(gem_stack_size, gem_page_size) + 16,
                                         gem_page_size);

    stack_t ss;
    size_t alt = 64 * 1024;
#ifdef SIGSTKSZ
    if ((size_t)SIGSTKSZ > alt) alt = (size_t)SIGSTKSZ;
#endif
    ss.ss_sp = malloc(alt);
    ss.ss_size = alt;
    ss.ss_flags = 0;
    if (!ss.ss_sp || sigaltstack(&ss, NULL) != 0) return;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = gem_fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    /* macOS reports some guard-page hits as SIGBUS */
    sigaction(SIGBUS, &sa, NULL);
}

/* Process table: one PROT_NONE reservation, committed in chunks as gem_proc_hwm grows. It never moves,
 * so a GemProcess * stays valid across a spawn.
 *
 * New slots come off the hwm until GEM_PROC_REUSE_MIN, then from the FIFO free list, then off the hwm
 * again, so the table only grows to max(GEM_PROC_REUSE_MIN, peak live processes).
 */

#ifndef GEM_PROC_REUSE_MIN
#define GEM_PROC_REUSE_MIN 1024
#endif
#define GEM_PROC_COMMIT_SLOTS 64

static int gem_procs_alive = 0;     /* slots handed out and not yet freed */
static int gem_proc_committed = 0;  /* slots accessible (a prefix of the table) */
static size_t gem_proc_committed_bytes = 0;

/* gem_propagate_exit's worklist; a slot appears at most once */
static int *gem_exit_worklist = NULL;
static const char **gem_exit_reasons = NULL;

static int gem_proc_limit(void) {
    const char *env = getenv("GEM_MAX_PROCS");
    if (!env) return GEM_MAX_PROCS;
    long n = 0;
    int ok = *env != '\0';
    for (const char *c = env; *c && ok; c++) {
        if (*c < '0' || *c > '9') ok = 0;
        else if (n <= GEM_MAX_PROCS) n = n * 10 + (*c - '0');
    }
    if (!ok || n < 2) {
        fprintf(stderr, "gem: GEM_MAX_PROCS must be a number of processes (at least 2), got '%s'\n", env);
        exit(1);
    }
    return n < GEM_MAX_PROCS ? (int)n : GEM_MAX_PROCS;
}

static void gem_proc_table_reserve(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int flags = MAP_PRIVATE | MAP_ANON;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    int limit = gem_proc_limit();
    /* under ulimit -v take at most 1/16; stacks and arenas need the rest */
    struct rlimit rl;
    if (getrlimit(RLIMIT_AS, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        size_t share = (size_t)(rl.rlim_cur / 16) / sizeof(GemProcess);
        if (share < 2) share = 2;
        if (share < (size_t)limit) limit = (int)share;
    }
    for (int cap = limit; cap >= 2; cap = cap > GEM_PROC_COMMIT_SLOTS ? cap / 2 : 1) {
        size_t len = ((size_t)cap * sizeof(GemProcess) + page - 1) / page * page;
        void *p = mmap(NULL, len, PROT_NONE, flags, -1, 0);
        if (p != MAP_FAILED) {
            gem_proc_table = (GemProcess *)p;
            gem_proc_cap = cap;
            return;
        }
    }
    fprintf(stderr, "gem: cannot reserve the process table\n");
    exit(1);
}

static int gem_proc_table_commit(int n) {
    if (n <= gem_proc_committed) return 1;
    int want = (n + GEM_PROC_COMMIT_SLOTS - 1) / GEM_PROC_COMMIT_SLOTS * GEM_PROC_COMMIT_SLOTS;
    if (want > gem_proc_cap) want = gem_proc_cap;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t bytes = ((size_t)want * sizeof(GemProcess) + page - 1) / page * page;
    if (mprotect((char *)gem_proc_table + gem_proc_committed_bytes,
                 bytes - gem_proc_committed_bytes, PROT_READ | PROT_WRITE) != 0)
        return 0;
    int *wl = (int *)realloc(gem_exit_worklist, sizeof(int) * (size_t)want);
    if (!wl) return 0;
    gem_exit_worklist = wl;
    const char **rs = (const char **)realloc(gem_exit_reasons, sizeof(char *) * (size_t)want);
    if (!rs) return 0;
    gem_exit_reasons = rs;
    gem_proc_committed_bytes = bytes;
    gem_proc_committed = want;
    return 1;
}

/* Linux vm.max_map_count minus headroom (0: no limit). Running out in gem_arena_new_block kills the
   program, so spawn refuses early enough that live processes can still grow their arenas. */
static long gem_map_limit = 0;
static long gem_map_system = 0;

/* GEM_MAX_MAPS env var (lowers the system limit), 0 if unset */
static long gem_map_env(void) {
    const char *env = getenv("GEM_MAX_MAPS");
    if (!env) return 0;
    long n = 0;
    int ok = *env != '\0';
    for (const char *c = env; *c && ok; c++) {
        if (*c < '0' || *c > '9') ok = 0;
        else if (n <= 1000000000L) n = n * 10 + (*c - '0');
    }
    if (!ok || n < 1) {
        fprintf(stderr, "gem: GEM_MAX_MAPS must be a number of memory mappings (at least 1), got '%s'\n", env);
        exit(1);
    }
    return n;
}

static void gem_map_limit_init(void) {
    long lower = gem_map_env();
    FILE *f = gem_fopen("/proc/sys/vm/max_map_count", "r");
    if (!f) return;
    long n = 0;
    if (fscanf(f, "%ld", &n) == 1 && n > 0) {
        if (lower > 0 && lower < n) n = lower;
        long headroom = n / 8 > 1024 ? n / 8 : 1024;
        gem_map_system = n;
        gem_map_limit = n > headroom ? n - headroom : 1;
    }
    fclose(f);
}

static int gem_proc_alloc_slot(void) {
    int from_free = gem_free_head >= 0 &&
                    (gem_proc_hwm >= GEM_PROC_REUSE_MIN || gem_proc_hwm >= gem_proc_cap);
    if (!from_free && gem_proc_hwm < gem_proc_cap) {
        if (!gem_proc_table_commit(gem_proc_hwm + 1)) {
            if (gem_free_head < 0) return -1;
        } else {
            gem_procs_alive++;
            return gem_proc_hwm++;
        }
    }
    if (gem_free_head < 0) return -1;
    int slot = gem_free_head;
    gem_free_head = gem_proc_table[slot].pid;
    if (gem_free_head < 0) gem_free_tail = -1;
    gem_procs_alive++;
    return slot;
}

/* Run state. A pass never scans the process table; instead:
 *   ready set: 3-level bitmap, READY slots in slot order
 *   deadline heap: any waiter with a deadline (after, sleep, tcp/lookup timeout)
 *   fd waiters (polled) and pool waiters (checked on pool completion)
 *   count of WAITING processes
 * All of it is kept in step by gem_proc_set_state; never set ->state directly.
 */

#define GEM_RDY_L0 ((GEM_MAX_PROCS + 63) / 64)
#define GEM_RDY_L1 ((GEM_RDY_L0 + 63) / 64)
#define GEM_RDY_L2 ((GEM_RDY_L1 + 63) / 64)
static uint64_t gem_rdy_l0[GEM_RDY_L0];
static uint64_t gem_rdy_l1[GEM_RDY_L1];
static uint64_t gem_rdy_l2[GEM_RDY_L2];

static void gem_ready_set(int i) {
    gem_rdy_l0[i >> 6] |= 1ULL << (i & 63);
    gem_rdy_l1[i >> 12] |= 1ULL << ((i >> 6) & 63);
    gem_rdy_l2[i >> 18] |= 1ULL << ((i >> 12) & 63);
}

static void gem_ready_clear(int i) {
    int w0 = i >> 6;
    gem_rdy_l0[w0] &= ~(1ULL << (i & 63));
    if (gem_rdy_l0[w0]) return;
    int w1 = w0 >> 6;
    gem_rdy_l1[w1] &= ~(1ULL << (w0 & 63));
    if (gem_rdy_l1[w1]) return;
    gem_rdy_l2[w1 >> 6] &= ~(1ULL << (w1 & 63));
}

/* lowest READY slot >= i, or -1 */
static int gem_ready_next(int i) {
    if (i < 0) i = 0;
    if (i >= GEM_RDY_L0 * 64) return -1;
    int w0 = i >> 6;
    uint64_t m = gem_rdy_l0[w0] & (~0ULL << (i & 63));
    if (m) return (w0 << 6) + __builtin_ctzll(m);
    int j = w0 + 1;
    if (j >= GEM_RDY_L0) return -1;
    int w1 = j >> 6;
    m = gem_rdy_l1[w1] & (~0ULL << (j & 63));
    if (m) {
        int a = (w1 << 6) + __builtin_ctzll(m);
        return (a << 6) + __builtin_ctzll(gem_rdy_l0[a]);
    }
    int k = w1 + 1;
    if (k >= GEM_RDY_L1) return -1;
    for (int w2 = k >> 6; w2 < GEM_RDY_L2; w2++) {
        m = gem_rdy_l2[w2];
        if (w2 == (k >> 6)) m &= ~0ULL << (k & 63);
        if (m) {
            int b = (w2 << 6) + __builtin_ctzll(m);
            int a = (b << 6) + __builtin_ctzll(gem_rdy_l1[b]);
            return (a << 6) + __builtin_ctzll(gem_rdy_l0[a]);
        }
    }
    return -1;
}

/* pass: the gem_pass_no the wait began in */
typedef struct { int64_t dl; int slot; uint64_t pass; } GemDeadline;
static uint64_t gem_pass_no = 0;
static GemDeadline *gem_dl_heap = NULL;
static int gem_dl_n = 0, gem_dl_cap = 0;

static void gem_dl_place(int i, GemDeadline e) {
    gem_dl_heap[i] = e;
    gem_proc_table[e.slot].dl_idx = i + 1;
}

static void gem_dl_sift_up(int i) {
    GemDeadline e = gem_dl_heap[i];
    while (i > 0) {
        int parent = (i - 1) / 2;
        if (gem_dl_heap[parent].dl <= e.dl) break;
        gem_dl_place(i, gem_dl_heap[parent]);
        i = parent;
    }
    gem_dl_place(i, e);
}

static void gem_dl_sift_down(int i) {
    GemDeadline e = gem_dl_heap[i];
    for (;;) {
        int l = 2 * i + 1, r = l + 1, c = l;
        if (l >= gem_dl_n) break;
        if (r < gem_dl_n && gem_dl_heap[r].dl < gem_dl_heap[l].dl) c = r;
        if (gem_dl_heap[c].dl >= e.dl) break;
        gem_dl_place(i, gem_dl_heap[c]);
        i = c;
    }
    gem_dl_place(i, e);
}

static void gem_dl_push(int slot, int64_t dl) {
    if (gem_dl_n == gem_dl_cap) {
        int cap = gem_dl_cap ? gem_dl_cap * 2 : 64;
        GemDeadline *h = (GemDeadline *)gem_xrealloc(gem_dl_heap, sizeof(GemDeadline) * (size_t)cap);
        gem_dl_heap = h;
        gem_dl_cap = cap;
    }
    gem_dl_heap[gem_dl_n++] = (GemDeadline){dl, slot, gem_pass_no};
    gem_dl_sift_up(gem_dl_n - 1);
}

static void gem_dl_remove(int slot) {
    int i = gem_proc_table[slot].dl_idx - 1;
    gem_proc_table[slot].dl_idx = 0;
    gem_dl_n--;
    if (i == gem_dl_n) return;
    gem_dl_heap[i] = gem_dl_heap[gem_dl_n];
    gem_dl_sift_down(i);
    gem_dl_sift_up(gem_proc_table[gem_dl_heap[i].slot].dl_idx - 1);
}

typedef struct { int *slots; int n, cap; } GemWaitList;
static GemWaitList gem_fd_waiters = {NULL, 0, 0};
static GemWaitList gem_pool_waiters = {NULL, 0, 0};
static int gem_poll_cap = 0;
static int gem_n_msg_wait = 0;

static void gem_waitlist_add(GemWaitList *wl, int slot) {
    if (wl->n == wl->cap) {
        int cap = wl->cap ? wl->cap * 2 : 64;
        int *a = (int *)gem_xrealloc(wl->slots, sizeof(int) * (size_t)cap);
        wl->slots = a;
        wl->cap = cap;
    }
    gem_proc_table[slot].wait_idx = wl->n;
    wl->slots[wl->n++] = slot;
    if (wl == &gem_fd_waiters && gem_poll_cap < wl->n + 1) {
        int cap = wl->cap + 1;
        gem_poll_fds = (struct pollfd *)gem_xrealloc(gem_poll_fds, sizeof(struct pollfd) * (size_t)cap);
        gem_poll_pids = (int *)gem_xrealloc(gem_poll_pids, sizeof(int) * (size_t)cap);
        gem_poll_cap = cap;
    }
}

static void gem_waitlist_remove(GemWaitList *wl, int slot) {
    int i = gem_proc_table[slot].wait_idx;
    int last = wl->slots[--wl->n];
    wl->slots[i] = last;
    gem_proc_table[last].wait_idx = i;
}

/* set deadline_ms (and io_request for a pool wait) before entering WAITING or IO_WAIT */
static void gem_proc_set_state(int slot, GemProcState st) {
    GEM_ASSERT(slot >= 0 && slot < gem_proc_hwm, "a process slot outside the table's high-water mark");
    GemProcess *p = &gem_proc_table[slot];
    switch (p->state) {
        case GEM_PROC_READY:   gem_ready_clear(slot); break;
        case GEM_PROC_WAITING: gem_n_msg_wait--; break;
        case GEM_PROC_IO_WAIT:
            gem_waitlist_remove(p->wait_kind == GEM_WAIT_POOL ? &gem_pool_waiters
                                                              : &gem_fd_waiters, slot);
            p->wait_kind = GEM_WAIT_NONE;
            break;
        default: break;
    }
    if (p->dl_idx) gem_dl_remove(slot);
    p->state = st;
    switch (st) {
        case GEM_PROC_READY: gem_ready_set(slot); break;
        case GEM_PROC_WAITING:
            gem_n_msg_wait++;
            p->arena.wait_clock = gem_mut_clock + 1;
            if (p->deadline_ms >= 0) gem_dl_push(slot, p->deadline_ms);
            break;
        case GEM_PROC_IO_WAIT:
            if (p->io_request) {
                p->wait_kind = GEM_WAIT_POOL;
                gem_waitlist_add(&gem_pool_waiters, slot);
                if (p->deadline_ms >= 0) gem_dl_push(slot, p->deadline_ms);
            } else {
                p->wait_kind = GEM_WAIT_FD;
                p->arena.wait_clock = gem_mut_clock + 1;
                gem_waitlist_add(&gem_fd_waiters, slot);
                if (p->deadline_ms >= 0) gem_dl_push(slot, p->deadline_ms);
            }
            break;
        default: break;
    }
}

/* Runs after a pass. A wait that began in this same pass is held for the next one (the recorded
   interleavings of sleep(0) and short `after` timeouts depend on it). Returns how many woke. */
static GemDeadline *gem_dl_held = NULL;
static int gem_dl_held_cap = 0;

static int gem_expire_deadlines(void) {
    if (gem_dl_n == 0) return 0;
    int64_t now = gem_now_ms();
    int woke = 0, held = 0;
    while (gem_dl_n > 0 && gem_dl_heap[0].dl <= now) {
        GemDeadline e = gem_dl_heap[0];
        if (e.pass == gem_pass_no) {
            if (held == gem_dl_held_cap) {
                int cap = gem_dl_held_cap ? gem_dl_held_cap * 2 : 64;
                GemDeadline *h = (GemDeadline *)gem_xrealloc(gem_dl_held, sizeof(GemDeadline) * (size_t)cap);
                gem_dl_held = h;
                gem_dl_held_cap = cap;
            }
            gem_dl_held[held++] = e;
            gem_dl_remove(e.slot);
            continue;
        }
        GemProcess *p = &gem_proc_table[e.slot];
        p->timed_out = 1;
        p->deadline_ms = -1;
        gem_proc_set_state(e.slot, GEM_PROC_READY);
        woke++;
    }
    for (int k = 0; k < held; k++) {
        gem_dl_push(gem_dl_held[k].slot, gem_dl_held[k].dl);
        gem_dl_heap[gem_proc_table[gem_dl_held[k].slot].dl_idx - 1].pass = gem_dl_held[k].pass;
    }
    return woke;
}

static void gem_wake_pool_waiters(void) {
    for (int k = gem_pool_waiters.n - 1; k >= 0; k--) {
        int slot = gem_pool_waiters.slots[k];
        GemIORequest *req = gem_proc_table[slot].io_request;
        if (req && __atomic_load_n(&req->done, __ATOMIC_ACQUIRE))
            gem_proc_set_state(slot, GEM_PROC_READY);
    }
}

static int gem_poll_fill(void) {
    int nfds = 0;
    for (int k = 0; k < gem_fd_waiters.n; k++) {
        int slot = gem_fd_waiters.slots[k];
        GemProcess *p = &gem_proc_table[slot];
        gem_poll_fds[nfds].fd = p->wait_fd;
        gem_poll_fds[nfds].events = p->wait_write ? POLLOUT : POLLIN;
        gem_poll_fds[nfds].revents = 0;
        gem_poll_pids[nfds] = slot;
        nfds++;
    }
    return nfds;
}

static void gem_poll_wake(int nfds) {
    for (int j = 0; j < nfds; j++) {
        int slot = gem_poll_pids[j];
        if (slot < 0 || !(gem_poll_fds[j].revents & GEM_POLL_WAKE)) continue;
        GemProcess *p = &gem_proc_table[slot];
        if (p->state == GEM_PROC_IO_WAIT && p->wait_kind == GEM_WAIT_FD)
            gem_proc_set_state(slot, GEM_PROC_READY);
    }
}

void gem_scheduler_init(void) {
    gem_proc_table_reserve();
    gem_map_limit_init();
    gem_poll_cap = 65;
    gem_poll_fds = (struct pollfd *)gem_xmalloc(sizeof(struct pollfd) * (size_t)gem_poll_cap);
    gem_poll_pids = (int *)gem_xmalloc(sizeof(int) * (size_t)gem_poll_cap);
    gem_install_overflow_handler();
    /* registry keys come from arenas a reset or exit frees, so the table keeps its own copies */
    sh_new_strdup(gem_name_registry);
    gem_threadpool_init();
    atexit(gem_diag_print_on_exit);
}

static void gem_free_proc_slot(int pid) {
    GemProcess *proc = &gem_proc_table[pid];

    proc->mailbox = (GemMailbox){0};

    GemLinkNode *l = proc->links;
    while (l) { GemLinkNode *next = l->next; free(l); l = next; }
    proc->links = NULL;

    GemMonitorNode *m = proc->monitors;
    while (m) { GemMonitorNode *next = m->next; free(m); m = next; }
    proc->monitors = NULL;

    gem_pin_free_all(proc);

    if (pid != gem_main_pid) gem_globals_free(proc);

    if (proc->pending_timers > 0) gem_timer_drop_for_slot(pid);

    if (pid != gem_main_pid)
        gem_arena_destroy(&proc->arena);

    /* may take over the pool request (parked sockets) */
    gem_res_proc_exit(pid);

    /* killed while on the pool: drop its reference for it */
    if (proc->io_request) gem_io_release(proc->io_request);

    gem_proc_set_state(pid, GEM_PROC_FREE);
    gem_procs_alive--;
    proc->coro = NULL;
    proc->stack_lo = NULL;
    proc->stack_overflowed = 0;
    proc->crashed = 0;
    proc->io_request = NULL;
    proc->trap_exit = 0;
    proc->pcall_depth = 0;
    proc->pending_timers = 0;
    proc->gen++;
    proc->pid = -1;
    /* main's slot is never reused: its arena and globals live on, and a process mistaken for main would end the program */
    if (pid == gem_main_pid) {
        gem_main_pid = -1;
        return;
    }
    if (gem_free_tail >= 0) {
        gem_proc_table[gem_free_tail].pid = pid;
    } else {
        gem_free_head = pid;
    }
    gem_free_tail = pid;
}

#define GEM_REDUCTION_LIMIT 4000

int gem_arena_over_level(const GemArena *arena) {
    if (gem_current_pid < 0) return GEM_OVER_JUDGED;
    const GemProcess *proc = &gem_proc_table[gem_current_pid];
    return arena == &proc->arena && proc->state == GEM_PROC_READY ? GEM_OVER_GRACE : GEM_OVER_JUDGED;
}

void gem_arena_force_yield(const GemArena *arena) {
    if (gem_running_slot >= 0 && arena == &gem_proc_table[gem_running_slot].arena)
        gem_proc_table[gem_running_slot].reductions = GEM_REDUCTION_LIMIT;
}

void gem_yield_check(void) {
    if (gem_current_pid < 0) return;
    GemProcess *proc = &gem_proc_table[gem_current_pid];
    proc->reductions++;
    if (proc->reductions >= GEM_REDUCTION_LIMIT) {
        proc->reductions = 0;
        gem_proc_set_state(gem_current_pid, GEM_PROC_READY);
        mco_yield(proc->coro);
    }
}

static void gem_mailbox_push(GemMailbox *mb, GemVal val) {
    GemMsgNode *node = ALLOC(GemMsgNode);
    node->value = val;
    node->next = NULL;
    if (mb->tail) {
        mb->tail->next = node;
    } else {
        mb->head = node;
    }
    mb->tail = node;
}

static int gem_mailbox_empty(GemMailbox *mb) {
    return mb->head == NULL;
}

static GemVal gem_mailbox_pop(GemMailbox *mb) {
    GemMsgNode *node = mb->head;
    GemVal val = node->value;
    mb->head = node->next;
    if (!mb->head) mb->tail = NULL;
    mb->removals++;
    return val;
}

void gem_mailbox_remove(GemMailbox *mb, GemMsgNode *prev, GemMsgNode *node) {
    if (prev) {
        prev->next = node->next;
    } else {
        mb->head = node->next;
    }
    if (node == mb->tail) {
        mb->tail = prev;
    }
    mb->removals++;
}

/* finds node's predecessor again after the mailbox changed under a scan; 0 if node is no longer queued */
int gem_mailbox_relink(GemMailbox *mb, GemMsgNode **prev, GemMsgNode *node) {
    GemMsgNode *p = NULL;
    for (GemMsgNode *n = mb->head; n; p = n, n = n->next) {
        if (n == node) {
            *prev = p;
            return 1;
        }
    }
    return 0;
}

int64_t gem_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* saturates at INT64_MAX (never) instead of overflowing */
int64_t gem_deadline_in(int64_t ms) {
    int64_t now = gem_now_ms();
    if (ms <= 0) return now;
    if (ms > INT64_MAX - now) return INT64_MAX;
    return now + ms;
}

int64_t gem_after_deadline(GemVal ms) {
    if (ms.type != VAL_INT) {
        char buf[128];
        snprintf(buf, sizeof(buf), "receive: after expects an int (milliseconds), got %s", gem_type_str(ms));
        gem_error(buf);
    }
    return gem_deadline_in(ms.ival);
}

void gem_selective_yield(int64_t deadline_ms) {
    if (gem_current_pid < 0 || gem_current_pid >= gem_proc_hwm) {
        gem_error("receive: not inside a spawned process");
        return;
    }
    GemProcess *proc = &gem_proc_table[gem_current_pid];
    proc->deadline_ms = deadline_ms;
    proc->timed_out = 0;
    gem_proc_set_state(gem_current_pid, GEM_PROC_WAITING);
    mco_yield(proc->coro);
    /* woken by a message or the deadline: clear it either way, or it would wake a later wait of another kind */
    proc->deadline_ms = -1;
}

/* an uncaught error in a process longjmps back to gem_coro_entry, which ends just that process */
typedef struct {
    GemFnPtr fn;
    void *env;
} GemCoroCtx;

static void gem_coro_entry(mco_coro *co) {
    GemCoroCtx ctx = *(GemCoroCtx *)mco_get_user_data(co);

    if (setjmp(gem_proc_table[gem_current_pid].proc_jmp) == 0) {
        ctx.fn(ctx.env, NULL, 0);
        gem_proc_table[gem_current_pid].exit_reason = gem_xstrdup("normal");
    } else {
        /* exit_reason is already set, except after a guard-page overflow
           (the rescue can't allocate) */
        GemProcess *proc = &gem_proc_table[gem_current_pid];
        if (proc->stack_overflowed) {
            proc->stack_overflowed = 0;
#ifdef GEM_ASAN
            /* abandoned frames and the rescue's own keep their redzones */
            __sanitizer_finish_switch_fiber(gem_rescue_fake, NULL, NULL);
            gem_rescue_fake = NULL;
            GEM_ASAN_UNPOISON(proc->stack_lo,
                              (size_t)((char *)__builtin_frame_address(0) - proc->stack_lo));
            GEM_ASAN_UNPOISON(gem_rescue_stack, sizeof gem_rescue_stack);
#endif
            /* the guard was hit by C code; blame the Gem frame that called it */
            char msg[256];
            if (gem_leaf_site) {
                snprintf(msg, sizeof msg, "stack overflow in native code called from %s",
                         gem_leaf_site->name);
            } else if (gem_call_depth > 0) {
                int top = (gem_call_depth <= GEM_MAX_CALL_DEPTH ? gem_call_depth
                                                                : GEM_MAX_CALL_DEPTH) - 1;
                snprintf(msg, sizeof msg, "stack overflow in native code called from %s",
                         gem_call_stack[top].name);
            } else {
                snprintf(msg, sizeof msg, "stack overflow");
            }
            if (gem_current_pid == gem_main_pid) {
                gem_print_runtime_error(msg);
                exit(1);
            }
            gem_report_process_crash(gem_current_pid, msg);
            if (proc->exit_reason) free((char *)proc->exit_reason);
            proc->exit_reason = gem_xstrdup(msg);
            proc->crashed = 1;
            proc->pcall_depth = 0;
            gem_call_depth = 0;
        }
    }
}

void gem_exit_self(const char *reason) {
    /* main exiting abnormally reports like an uncaught error */
    if (gem_current_pid == gem_main_pid && strcmp(reason, "normal") != 0) {
        gem_print_runtime_error(reason);
        exit(1);
    }
    GemProcess *proc = &gem_proc_table[gem_current_pid];
    proc->exit_reason = gem_xstrdup(reason);
    proc->pcall_depth = 0;
    gem_call_depth = 0;
    longjmp(proc->proc_jmp, 1);
}

int gem_spawn_fn(GemFnPtr fn, void *env) {
    /* arena block, plus a stack (3 maps) unless cached */
    int new_maps = gem_stack_cache_len > 0 ? 1 : 4;
    if (gem_map_limit > 0 && gem_runtime_maps + new_maps > gem_map_limit) {
        gem_spawn_overflow_count++;
        char msg[200];
        snprintf(msg, sizeof msg,
                 "spawn: too many processes for the system's memory-mapping limit "
                 "(%d alive, vm.max_map_count = %ld)", gem_procs_alive, gem_map_system);
        gem_error(msg);
        return -1;
    }
    int pid = gem_proc_alloc_slot();
    if (pid < 0) {
        gem_spawn_overflow_count++;
        gem_error("spawn: process table full");
        return -1;
    }

    if (gem_proc_table[pid].exit_reason) {
        free((char *)gem_proc_table[pid].exit_reason);
        gem_proc_table[pid].exit_reason = NULL;
    }

    gem_arena_init(&gem_proc_table[pid].arena);
    if (gem_current_pid >= 0)
        gem_proc_table[pid].arena.max_memory = gem_proc_table[gem_current_pid].arena.max_memory;
    /* before the copy below, which registers pinned boxes in the child */
    gem_proc_table[pid].pinned_boxes = NULL;

    int saved = gem_current_pid;
    gem_current_pid = pid;

    GemCoroCtx *ctx = ALLOC(GemCoroCtx);
    /* child gets a copy of the env and of the parent's module state as of now (gem_spawn_module_state) */
    GemVal fn_val = gem_make_fn(fn, env);
    GemVal *child_globals = gem_globals_alloc();
    gem_proc_table[pid].globals = child_globals;
    gem_spawn_module_state(env ? &fn_val : NULL, child_globals, saved);
    ctx->fn = fn_val.fn;
    ctx->env = fn_val.env;

    gem_current_pid = saved;

    mco_coro *co;
    char *stack_lo;
    mco_result res = gem_coro_create(&co, gem_stack_size, ctx, &stack_lo);
    if (res != MCO_SUCCESS) {
        gem_spawn_overflow_count++;
        gem_arena_destroy(&gem_proc_table[pid].arena);
        gem_pin_free_all(&gem_proc_table[pid]);
        gem_globals_free(&gem_proc_table[pid]);
        /* slot back on the free list before raising */
        gem_procs_alive--;
        gem_proc_table[pid].pid = gem_free_head;
        gem_free_head = pid;
        if (gem_free_tail < 0) gem_free_tail = pid;
        char msg[160];
        snprintf(msg, sizeof msg,
                 "spawn: cannot map a stack for a new process (%d processes alive)",
                 gem_procs_alive);
        gem_error(msg);
        return -1;
    }
    gem_proc_table[pid].stack_lo = stack_lo;
    gem_proc_table[pid].stack_overflowed = 0;

    gem_proc_table[pid].coro = co;
    gem_proc_table[pid].mailbox = (GemMailbox){0};
    gem_proc_table[pid].pid = pid;
    gem_proc_table[pid].io_request = NULL;
    gem_proc_table[pid].monitors = NULL;
    gem_proc_table[pid].links = NULL;
    gem_proc_table[pid].trap_exit = 0;
    gem_proc_table[pid].exit_reason = NULL;
    gem_proc_table[pid].deadline_ms = -1;
    gem_proc_table[pid].timed_out = 0;
    gem_proc_table[pid].reductions = 0;
    gem_proc_table[pid].pcall_depth = 0;
    gem_proc_table[pid].call_depth = 0;
    gem_proc_table[pid].leaf_site = NULL;
    /* gem_res_proc_name reads these */
    gem_proc_table[pid].call_stack[0].name = NULL;
    gem_proc_table[pid].call_stack[1].name = NULL;
    gem_res_proc_init(&gem_proc_table[pid]);
    gem_proc_set_state(pid, GEM_PROC_READY);
    return pid;
}

void gem_send_msg(int pid, GemVal val) {
    if (pid < 0 || pid >= gem_proc_hwm) return;
    GemProcess *proc = &gem_proc_table[pid];
    if (proc->state == GEM_PROC_FREE || proc->state == GEM_PROC_DEAD) return;

    int saved = gem_current_pid;
    gem_current_pid = pid;
    GemVal copied = gem_deep_copy(val, saved);
    gem_mailbox_push(&proc->mailbox, copied);
    gem_current_pid = saved;

    /* past its limit, a process blocked on I/O is woken too, and the scheduler kills it */
    if (proc->state == GEM_PROC_WAITING || (proc->state == GEM_PROC_IO_WAIT && proc->arena.over_memory))
        gem_proc_set_state(pid, GEM_PROC_READY);
}

GemVal gem_receive_msg(void) {
    if (gem_current_pid < 0 || gem_current_pid >= gem_proc_hwm) {
        gem_error("receive: not inside a spawned process");
        return GEM_NIL;
    }
    GemProcess *proc = &gem_proc_table[gem_current_pid];

    while (gem_mailbox_empty(&proc->mailbox)) {
        gem_proc_set_state(gem_current_pid, GEM_PROC_WAITING);
        mco_yield(proc->coro);
    }

    return gem_mailbox_pop(&proc->mailbox);
}

int gem_self_pid(void) {
    return gem_current_pid;
}

int64_t gem_pid_of_slot(int slot) {
    return (int64_t)slot + gem_proc_table[slot].gen * GEM_MAX_PROCS;
}

int gem_slot_of_pid(int64_t pid) {
    if (pid < 0) return -1;
    int slot = (int)(pid % GEM_MAX_PROCS);
    if (slot >= gem_proc_hwm) return -1;
    GemProcess *proc = &gem_proc_table[slot];
    if (proc->gen != pid / GEM_MAX_PROCS) return -1;
    if (proc->state == GEM_PROC_FREE) return -1;
    return slot;
}

void gem_io_pool_yield(void) {
    gem_io_pool_yield_until(-1);
}

int gem_io_pool_yield_until(int64_t deadline) {
    if (gem_current_pid < 0 || gem_current_pid >= gem_proc_hwm) return 0;
    GemProcess *proc = &gem_proc_table[gem_current_pid];
    proc->deadline_ms = deadline;
    proc->timed_out = 0;
    gem_proc_set_state(gem_current_pid, GEM_PROC_IO_WAIT);
    mco_yield(proc->coro);
    proc->deadline_ms = -1;
    proc->timed_out = 0;
    return __atomic_load_n(&proc->io_request->done, __ATOMIC_ACQUIRE);
}

void gem_io_yield(int fd, int for_write, GemVal sock) {
    if (gem_current_pid < 0 || gem_current_pid >= gem_proc_hwm) return;
    GemProcess *proc = &gem_proc_table[gem_current_pid];
    proc->wait_fd = fd;
    proc->wait_write = for_write;
    proc->wait_res = sock;
    gem_proc_set_state(gem_current_pid, GEM_PROC_IO_WAIT);
    mco_yield(proc->coro);
    proc->wait_res = GEM_NIL;
}

void gem_io_wake_closing(void) {
    /* backwards: waking k moves the (already seen) last entry into k */
    for (int k = gem_fd_waiters.n - 1; k >= 0; k--) {
        int slot = gem_fd_waiters.slots[k];
        if (gem_res_closing(gem_proc_table[slot].wait_res))
            gem_proc_set_state(slot, GEM_PROC_READY);
    }
}

static void gem_fire_timers(void) {
    int64_t now = gem_now_ms();
    while (gem_timer_count > 0 && now >= gem_timers[0].deadline_ms) {
        GemTimer t = gem_timers[0];
        gem_timer_untrack(&t);
        gem_timer_remove_at(0);
        int pid = gem_slot_of_pid(t.target_pid);
        if (pid >= 0) {
            GemProcess *proc = &gem_proc_table[pid];
            if (proc->state != GEM_PROC_FREE && proc->state != GEM_PROC_DEAD) {
                gem_send_msg(pid, t.msg);
            }
        }
        gem_deep_free(t.msg);
    }
}

static int64_t gem_earliest_timer_deadline(void) {
    return gem_timer_count > 0 ? gem_timers[0].deadline_ms : -1;
}

/* GEM_MAX_PROCESS_MEMORY: main's starting limit, in bytes or with a K, M or G suffix */
static size_t gem_env_max_memory(void) {
    const char *env = getenv("GEM_MAX_PROCESS_MEMORY");
    if (!env) return 0;
    uint64_t n = 0;
    const char *c = env;
    int ok = *c >= '0' && *c <= '9';
    for (; *c >= '0' && *c <= '9' && ok; c++) {
        n = n * 10 + (uint64_t)(*c - '0');
        if (n > ((uint64_t)1 << 50)) ok = 0;
    }
    int shift = 0;
    if (*c == 'K' || *c == 'k') shift = 10;
    else if (*c == 'M' || *c == 'm') shift = 20;
    else if (*c == 'G' || *c == 'g') shift = 30;
    if (shift) c++;
    if (!ok || *c != '\0' || n == 0 || n > (((uint64_t)1 << 50) >> shift)) {
        fprintf(stderr, "gem: GEM_MAX_PROCESS_MEMORY must be a number of bytes above 0, optionally with a K, M or G "
                        "suffix, got '%s'\n", env);
        exit(1);
    }
    return (size_t)(n << shift);
}

void gem_run_main(GemFnPtr fn, void *env) {
    int pid = gem_proc_alloc_slot();
    if (pid < 0) {
        gem_error("spawn: process table full");
        return;
    }

    gem_arena_init(&gem_proc_table[pid].arena);
    gem_proc_table[pid].arena.max_memory = gem_env_max_memory();
    gem_main_pid = pid;
    gem_proc_table[pid].globals = gem_globals_alloc();

    int saved = gem_current_pid;
    gem_current_pid = pid;

    GemCoroCtx *ctx = ALLOC(GemCoroCtx);
    ctx->fn = fn;
    ctx->env = env;

    gem_current_pid = saved;

    mco_coro *co;
    char *stack_lo;
    mco_result res = gem_coro_create(&co, gem_stack_size, ctx, &stack_lo);
    if (res != MCO_SUCCESS) {
        gem_arena_destroy(&gem_proc_table[pid].arena);
        gem_error("gem_run_main: coroutine creation failed");
        return;
    }
    gem_proc_table[pid].stack_lo = stack_lo;
    gem_proc_table[pid].stack_overflowed = 0;

    gem_proc_table[pid].coro = co;
    gem_proc_table[pid].mailbox = (GemMailbox){0};
    gem_proc_table[pid].pid = pid;
    gem_proc_table[pid].io_request = NULL;
    gem_proc_table[pid].monitors = NULL;
    gem_proc_table[pid].links = NULL;
    gem_proc_table[pid].trap_exit = 0;
    gem_proc_table[pid].exit_reason = NULL;
    gem_proc_table[pid].deadline_ms = -1;
    gem_proc_table[pid].timed_out = 0;
    gem_proc_table[pid].reductions = 0;
    gem_proc_table[pid].pcall_depth = 0;
    gem_proc_table[pid].call_depth = 0;
    gem_proc_table[pid].leaf_site = NULL;
    gem_proc_table[pid].pinned_boxes = NULL;
    gem_res_proc_init(&gem_proc_table[pid]);
    gem_proc_set_state(pid, GEM_PROC_READY);
    gem_run_scheduler();
}

/* main waits in a receive with no `after` and nothing can ever send to it */
static void gem_report_main_deadlock(void) {
    GemProcess *mp = &gem_proc_table[gem_main_pid];
    int others = 0;
    for (int i = 0; i < gem_proc_hwm; i++)
        if (i != gem_main_pid && gem_proc_table[i].state == GEM_PROC_WAITING) others++;
    gem_current_pid = gem_main_pid;
    gem_call_stack = mp->call_stack;
    gem_call_depth = mp->call_depth;
    char msg[192];
    if (others > 0)
        snprintf(msg, sizeof msg,
                 "deadlock: main process is waiting in receive and the other %d "
                 "process%s %s also waiting in receive",
                 others, others == 1 ? "" : "es", others == 1 ? "is" : "are");
    else
        snprintf(msg, sizeof msg,
                 "deadlock: main process is waiting in receive and no other "
                 "process can send to it");
    fflush(stdout);
    gem_print_runtime_error(msg);
    exit(1);
}

/* main got an exit signal (link, kill or exit): report like an uncaught error, with main's stack as it was */
void gem_report_main_killed(int64_t from_pid, const char *reason, int linked) {
    GemProcess *mp = &gem_proc_table[gem_main_pid];
    if (gem_running_slot != gem_main_pid) {
        /* main is suspended: use its saved frames */
        gem_current_pid = gem_main_pid;
        gem_call_stack = mp->call_stack;
        gem_call_depth = mp->call_depth;
        gem_leaf_site = mp->leaf_site;
        gem_leaf_line = mp->leaf_line;
    }
    size_t n = strlen(reason) + 96;
    char *msg = (char *)gem_xmalloc(n);
    snprintf(msg, n, "main process killed by %sprocess %lld: %s",
             linked ? "linked " : "", (long long)from_pid, reason);
    gem_print_runtime_error(msg);
    exit(1);
}

/* kill a process that isn't running: it dies where it last yielded */
static void gem_kill_slot(int pid, const char *reason) {
    GemProcess *proc = &gem_proc_table[pid];
    proc->exit_reason = gem_xstrdup(reason);
    if (proc->coro) {
        mco_destroy(proc->coro);
        proc->coro = NULL;
    }
    gem_proc_set_state(pid, GEM_PROC_DEAD);
    gem_deliver_down_messages(pid, proc->exit_reason);
    gem_unregister_name_for_pid(pid);
    gem_propagate_exit(pid, proc->exit_reason);
}

/* with the process's frames swapped in, so the trace shows where it last yielded */
static void gem_report_out_of_memory(int slot) {
    char msg[160];
    snprintf(msg, sizeof msg, "out of memory: the process passed its limit of %zu bytes (process_flag \"max_memory\")",
             gem_proc_table[slot].arena.max_memory);
    if (slot == gem_main_pid) {
        gem_print_runtime_error(msg);
        exit(1);
    }
    gem_report_process_crash(slot, msg);
}

static void gem_run_proc(int i) {
    GemProcess *proc = &gem_proc_table[i];
    gem_current_pid = i;
    proc->reductions = 0;
    /* swap in the per-process globals (call stack, leaf site, module slots) */
    int saved_global_depth = gem_call_depth;
    GemFrame *saved_global_stack = gem_call_stack;
    gem_call_depth = proc->call_depth;
    gem_call_stack = proc->call_stack;
    gem_leaf_site = proc->leaf_site;
    gem_leaf_line = proc->leaf_line;
    gem_cur_globals = proc->globals;
    gem_running_slot = i;
    gem_stack_limit = (uintptr_t)proc->stack_lo + GEM_STACK_RED_ZONE;
    int oom = 0;
    if (proc->arena.over_memory && gem_arena_still_over(&proc->arena)) {
        if (proc->arena.over_memory == GEM_OVER_JUDGED) oom = 1;
        else proc->arena.over_memory = GEM_OVER_JUDGED;   /* one more slice to reach a reset */
    }
    if (oom) {
        gem_report_out_of_memory(i);
    } else {
        GEM_ASSERT(gem_tail_fn == NULL, "the mutual-TCO TLB is set while no body runs");
        mco_resume(proc->coro);
        GEM_ASSERT(gem_tail_fn == NULL, "a process yielded with the mutual-TCO TLB set");
    }
    gem_stack_limit = 0;
    gem_running_slot = -1;
    proc->call_depth = gem_call_depth;
    proc->leaf_site = gem_leaf_site;
    proc->leaf_line = gem_leaf_line;
    gem_leaf_site = NULL;
    gem_call_depth = saved_global_depth;
    gem_call_stack = saved_global_stack;
    gem_cur_globals = NULL;

    if (oom) {
        proc->crashed = 1;
        gem_kill_slot(i, "out of memory");
    } else if (mco_status(proc->coro) == MCO_DEAD) {
        mco_destroy(proc->coro);
        proc->coro = NULL;
        const char *reason = proc->exit_reason ? proc->exit_reason : "normal";
        gem_proc_set_state(i, GEM_PROC_DEAD);
        gem_deliver_down_messages(i, reason);
        gem_unregister_name_for_pid(i);
        gem_propagate_exit(i, reason);
    } else if (proc->arena.max_memory && proc->state != GEM_PROC_READY && gem_arena_still_over(&proc->arena)) {
        /* blocked past its limit: run it again so the check above kills it */
        proc->arena.over_memory = GEM_OVER_JUDGED;
        gem_proc_set_state(i, GEM_PROC_READY);
    }
}

/* We poll up to GEM_POLL_EVERY_PASS_MAX fd waiters after every busy pass. Past that the gap before the next
   poll is GEM_POLL_COST_FACTOR times the last poll's cost, capped at 1 ms, so polling stays a bounded share
   of scheduler time with thousands of idle connections. */
#define GEM_POLL_EVERY_PASS_MAX 64
#define GEM_POLL_COST_FACTOR 2
static int64_t gem_next_poll_us = 0;

static int64_t gem_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

void gem_run_scheduler(void) {
    for (;;) {
        gem_fire_timers();
        if (gem_io_check_completions()) {
            gem_wake_pool_waiters();
            gem_res_check_parked();
        }

        /* one pass over READY slots in order; one readied mid-pass runs now if its slot is higher, else next pass */
        int ran = 0;
        for (int i = gem_ready_next(0); i >= 0; i = gem_ready_next(i + 1)) {
            ran = 1;
            gem_run_proc(i);
        }
        if (gem_expire_deadlines() > 0) ran = 1;
        gem_pass_no++;

        if (ran) {
            /* poll even while processes stay READY, or one busy process (a reader on a never-empty socket)
               would starve every fd waiter */
            if (gem_fd_waiters.n > 0) {
                int many = gem_fd_waiters.n > GEM_POLL_EVERY_PASS_MAX;
                int64_t t0 = many ? gem_now_us() : 0;
                if (!many || t0 >= gem_next_poll_us) {
                    int nfds = gem_poll_fill();
                    if (poll(gem_poll_fds, (nfds_t)nfds, 0) > 0) gem_poll_wake(nfds);
                    if (many) {
                        int64_t t1 = gem_now_us();
                        int64_t gap = (t1 - t0) * GEM_POLL_COST_FACTOR;
                        gem_next_poll_us = t1 + (gap < 1000 ? gap : 1000);
                    }
                }
            }
            continue;
        }

        int64_t earliest = gem_dl_n > 0 ? gem_dl_heap[0].dl : -1;
        int64_t timer_dl = gem_earliest_timer_deadline();
        if (timer_dl >= 0 && (earliest < 0 || timer_dl < earliest)) earliest = timer_dl;

        /* a parked request has no waiter, but its completion still has to be seen to close its sockets */
        int wake_fd = gem_io_wake_fd();
        int pool_wait = gem_pool_waiters.n > 0 || (gem_res_parked_pending() && wake_fd >= 0);
        if (gem_fd_waiters.n > 0 || pool_wait) {
            int nfds = gem_poll_fill();
            if (pool_wait && wake_fd >= 0) {
                gem_poll_fds[nfds].fd = wake_fd;
                gem_poll_fds[nfds].events = POLLIN;
                gem_poll_fds[nfds].revents = 0;
                gem_poll_pids[nfds] = -1;
                nfds++;
            }
            int poll_timeout = -1;
            if (earliest >= 0) {
                int64_t wait_ms = earliest - gem_now_ms();
                if (wait_ms > INT_MAX) wait_ms = INT_MAX;   /* poll again then */
                poll_timeout = (wait_ms > 0) ? (int)wait_ms : 0;
            }
            if (poll(gem_poll_fds, (nfds_t)nfds, poll_timeout) > 0) gem_poll_wake(nfds);
            continue;
        }

        if (gem_n_msg_wait > 0 || timer_dl >= 0) {
            if (earliest < 0) {
                /* deadlock: an error if main is stuck; if main already finished, the leftover receivers are abandoned */
                if (gem_main_pid >= 0 &&
                    gem_proc_table[gem_main_pid].state == GEM_PROC_WAITING)
                    gem_report_main_deadlock();
                break;
            }
            /* the next pass wakes it */
            int64_t wait_ms = earliest - gem_now_ms();
            if (wait_ms > 0) {
                struct timespec ts_sleep;
                ts_sleep.tv_sec = wait_ms / 1000;
                ts_sleep.tv_nsec = (wait_ms % 1000) * 1000000;
                nanosleep(&ts_sleep, NULL);
            }
            continue;
        }

        break;
    }
    gem_current_pid = -1;
    gem_threadpool_shutdown();
}


void gem_deliver_down_messages(int pid, const char *reason) {
    GemProcess *proc = &gem_proc_table[pid];
    GemMonitorNode *mon = proc->monitors;
    while (mon) {
        GemMonitorNode *next = mon->next;
        GemVal msg = gem_table_new();
        gem_table_set(msg, gem_string("tag"), gem_string("DOWN"));
        gem_table_set(msg, gem_string("pid"), gem_int(gem_pid_of_slot(pid)));
        gem_table_set(msg, gem_string("reason"), gem_string(reason));
        int watcher = gem_slot_of_pid(mon->pid);
        if (watcher >= 0) gem_send_msg(watcher, msg);
        free(mon);
        mon = next;
    }
    proc->monitors = NULL;
}

int gem_monitor_fn(int64_t target_pid) {
    int caller = gem_current_pid;
    if (caller < 0) {
        gem_error("monitor: not inside a spawned process");
        return 0;
    }
    int target_slot = gem_slot_of_pid(target_pid);

    /* already gone: DOWN right away */
    if (target_slot < 0 || gem_proc_table[target_slot].state == GEM_PROC_DEAD) {
        const char *reason = "noproc";
        if (target_slot >= 0 && gem_proc_table[target_slot].exit_reason)
            reason = gem_proc_table[target_slot].exit_reason;
        GemVal msg = gem_table_new();
        gem_table_set(msg, gem_string("tag"), gem_string("DOWN"));
        gem_table_set(msg, gem_string("pid"), gem_int(target_pid));
        gem_table_set(msg, gem_string("reason"), gem_string(reason));
        gem_send_msg(caller, msg);
        return 1;
    }

    GemProcess *target = &gem_proc_table[target_slot];
    int64_t caller_pid = gem_pid_of_slot(caller);

    /* dedupe, and prune watchers that died meanwhile, so a long-lived target watched by many short-lived
       processes doesn't grow its list forever (a reused slot's pid has a new generation) */
    GemMonitorNode **link = &target->monitors;
    while (*link) {
        GemMonitorNode *node = *link;
        if (node->pid == caller_pid) return 0;
        int watcher = gem_slot_of_pid(node->pid);
        if (watcher < 0 || gem_proc_table[watcher].state == GEM_PROC_DEAD) {
            *link = node->next;
            free(node);
            continue;
        }
        link = &node->next;
    }

    GemMonitorNode *new_node = (GemMonitorNode *)gem_xmalloc(sizeof(GemMonitorNode));
    new_node->pid = caller_pid;
    new_node->next = target->monitors;
    target->monitors = new_node;
    return 1;
}

/* 1 if there was a monitor. A DOWN already delivered stays in the mailbox. */
int gem_demonitor_fn(int64_t target_pid) {
    int caller = gem_current_pid;
    if (caller < 0) return 0;
    int target_slot = gem_slot_of_pid(target_pid);
    if (target_slot < 0 || gem_proc_table[target_slot].state == GEM_PROC_DEAD) return 0;
    int64_t caller_pid = gem_pid_of_slot(caller);
    GemMonitorNode **link = &gem_proc_table[target_slot].monitors;
    while (*link) {
        GemMonitorNode *node = *link;
        if (node->pid == caller_pid) {
            *link = node->next;
            free(node);
            return 1;
        }
        link = &node->next;
    }
    return 0;
}

static void gem_link_add(GemProcess *proc, int pid) {
    GemLinkNode *node = proc->links;
    while (node) {
        if (node->pid == pid) return;
        node = node->next;
    }
    GemLinkNode *new_node = (GemLinkNode *)gem_xmalloc(sizeof(GemLinkNode));
    new_node->pid = pid;
    new_node->next = proc->links;
    proc->links = new_node;
}

static void gem_link_remove(GemProcess *proc, int pid) {
    GemLinkNode **cur = &proc->links;
    while (*cur) {
        if ((*cur)->pid == pid) {
            GemLinkNode *to_free = *cur;
            *cur = (*cur)->next;
            free(to_free);
            return;
        }
        cur = &(*cur)->next;
    }
}

void gem_link_fn(int64_t target_pid) {
    int caller = gem_current_pid;
    if (caller < 0) {
        gem_error("link: not inside a spawned process");
        return;
    }
    int target_slot = gem_slot_of_pid(target_pid);
    if (target_slot == caller) return;

    GemProcess *self = &gem_proc_table[caller];

    /* target gone: exit signal "noproc", as in Erlang; pcall can't catch it, it's an exit, not an error */
    if (target_slot < 0 || gem_proc_table[target_slot].state == GEM_PROC_DEAD) {
        if (self->trap_exit) {
            GemVal msg = gem_table_new();
            gem_table_set(msg, gem_string("tag"), gem_string("EXIT"));
            gem_table_set(msg, gem_string("pid"), gem_int(target_pid));
            gem_table_set(msg, gem_string("reason"), gem_string("noproc"));
            gem_send_msg(caller, msg);
        } else if (caller == gem_main_pid) {
            gem_report_main_killed(target_pid, "noproc", 1);
        } else {
            gem_exit_self("noproc");
        }
        return;
    }

    gem_link_add(self, target_slot);
    gem_link_add(&gem_proc_table[target_slot], caller);
}

void gem_unlink_fn(int64_t target_pid) {
    int caller = gem_current_pid;
    if (caller < 0) return;
    int target_slot = gem_slot_of_pid(target_pid);
    if (target_slot < 0) return;

    gem_link_remove(&gem_proc_table[caller], target_slot);
    gem_link_remove(&gem_proc_table[target_slot], caller);
}

/* dead_pid must already be DEAD. If the running process itself gets killed (linked to what it just killed)
   its coroutine can't be destroyed mid-flight: it ends with gem_exit_self once the rest is done, and the
   scheduler propagates its own links after that. */
void gem_propagate_exit(int dead_pid, const char *reason) {
    int *worklist = gem_exit_worklist;
    const char **reasons = gem_exit_reasons;
    int wl_head = 0, wl_tail = 0;
    worklist[wl_tail] = dead_pid;
    reasons[wl_tail] = reason;
    wl_tail++;

    int self_pid = gem_current_pid;
    int self_kill_pending = 0;
    const char *self_kill_reason = NULL;
    int64_t self_kill_from = -1;

    while (wl_head < wl_tail) {
        int pid = worklist[wl_head];
        const char *r = reasons[wl_head];
        wl_head++;

        GemProcess *proc = &gem_proc_table[pid];
        GemLinkNode *link = proc->links;
        proc->links = NULL;

        while (link) {
            int lpid = link->pid;
            GemLinkNode *link_next = link->next;
            free(link);
            link = link_next;
            if (lpid < 0 || lpid >= gem_proc_hwm) continue;
            GemProcess *lproc = &gem_proc_table[lpid];
            if (lproc->state == GEM_PROC_FREE || lproc->state == GEM_PROC_DEAD) continue;

            /* drop the back-link so pid isn't visited again */
            gem_link_remove(lproc, pid);

            if (lproc->trap_exit) {
                GemVal msg = gem_table_new();
                gem_table_set(msg, gem_string("tag"), gem_string("EXIT"));
                gem_table_set(msg, gem_string("pid"), gem_int(gem_pid_of_slot(pid)));
                gem_table_set(msg, gem_string("reason"), gem_string(r));
                gem_send_msg(lpid, msg);
            } else if (strcmp(r, "normal") == 0) {
                continue;
            } else if (lpid == self_pid) {
                self_kill_pending = 1;
                self_kill_reason = r;
                self_kill_from = gem_pid_of_slot(pid);
            } else if (lpid == gem_main_pid) {
                gem_report_main_killed(gem_pid_of_slot(pid), r, 1);
            } else {
                lproc->exit_reason = gem_xstrdup(r);
                if (lproc->coro) {
                    mco_destroy(lproc->coro);
                    lproc->coro = NULL;
                }
                gem_deliver_down_messages(lpid, r);
                gem_unregister_name_for_pid(lpid);
                gem_proc_set_state(lpid, GEM_PROC_DEAD);
                if (wl_tail < gem_proc_committed) {
                    worklist[wl_tail] = lpid;
                    reasons[wl_tail] = r;
                    wl_tail++;
                }
            }
        }
    }

    for (int i = 0; i < wl_tail; i++) {
        gem_free_proc_slot(worklist[i]);
    }

    if (self_kill_pending) {
        if (self_pid == gem_main_pid)
            gem_report_main_killed(self_kill_from, self_kill_reason, 1);
        gem_exit_self(self_kill_reason);
    }
}


void gem_register_name(const char *name, int pid) {
    if (pid < 0 || pid >= gem_proc_hwm) {
        gem_error("register: invalid pid");
        return;
    }
    ptrdiff_t idx = shgeti(gem_name_registry, name);
    if (idx >= 0) {
        gem_error("register: name already taken");
        return;
    }
    shput(gem_name_registry, name, pid);
}

int gem_whereis_name(const char *name) {
    ptrdiff_t idx = shgeti(gem_name_registry, name);
    if (idx >= 0) return gem_name_registry[idx].value;
    return -1;
}

void gem_unregister_name_for_pid(int pid) {
    for (int i = (int)shlen(gem_name_registry) - 1; i >= 0; i--) {
        if (gem_name_registry[i].value == pid) {
            (void)shdel(gem_name_registry, gem_name_registry[i].key);
        }
    }
}

/* uncaught error in a spawned process (Erlang's error logger), called before it unwinds so the trace is
   still its own; kill/exit and link signals aren't reported */
void gem_report_process_crash(int slot, const char *msg) {
    char head[192];
    const char *name = NULL;
    for (int i = 0; i < (int)shlen(gem_name_registry); i++) {
        if (gem_name_registry[i].value == slot) { name = gem_name_registry[i].key; break; }
    }
    if (name)
        snprintf(head, sizeof head, "Runtime Error in process %lld \"%.100s\"",
                 (long long)gem_pid_of_slot(slot), name);
    else
        snprintf(head, sizeof head, "Runtime Error in process %lld",
                 (long long)gem_pid_of_slot(slot));
    gem_print_runtime_error_as(head, msg);
}

GemVal gem_spawn_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_FN) {
        gem_error("spawn: expected function argument");
    }
    int pid = gem_spawn_fn(args[0].fn, args[0].env);
    return gem_int(gem_pid_of_slot(pid));
}

GemVal gem_send_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 2) {
        gem_error("send: expected (pid_or_name, value)");
    }
    int pid;
    if (args[0].type == VAL_INT) {
        pid = gem_slot_of_pid(args[0].ival);
        if (pid < 0) return GEM_NIL;  /* process is gone: drop */
    } else if (args[0].type == VAL_STRING) {
        pid = gem_whereis_name(args[0].sval);
        if (pid < 0) {
            gem_error("send: no process registered with that name");
            return GEM_NIL;
        }
    } else {
        gem_error("send: first argument must be pid (int) or name (string)");
        return GEM_NIL;
    }
    gem_send_msg(pid, args[1]);
    return GEM_NIL;
}

GemVal gem_receive_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    (void)args;
    (void)argc;
    return gem_receive_msg();
}

GemVal gem_self_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    (void)args;
    (void)argc;
    return gem_int(gem_pid_of_slot(gem_self_pid()));
}

GemVal gem_monitor_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_INT) {
        gem_error("monitor: expected pid (int) argument");
    }
    return gem_bool(gem_monitor_fn(args[0].ival));
}

GemVal gem_demonitor_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_INT) {
        gem_error("demonitor: expected pid (int) argument");
    }
    return gem_bool(gem_demonitor_fn(args[0].ival));
}

GemVal gem_spawn_monitor_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_FN) {
        gem_error("spawn_monitor: expected function argument");
    }
    int pid = gem_spawn_fn(args[0].fn, args[0].env);

    /* before the child can run */
    int caller = gem_current_pid;
    if (caller >= 0) {
        GemMonitorNode *mn = (GemMonitorNode *)gem_xmalloc(sizeof(GemMonitorNode));
        mn->pid = gem_pid_of_slot(caller);
        mn->next = gem_proc_table[pid].monitors;
        gem_proc_table[pid].monitors = mn;
    }

    GemVal result = gem_table_new();
    gem_table_set(result, gem_string("pid"), gem_int(gem_pid_of_slot(pid)));
    return result;
}

GemVal gem_register_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 2 || args[0].type != VAL_STRING || args[1].type != VAL_INT) {
        gem_error("register: expected (name, pid)");
    }
    int slot = gem_slot_of_pid(args[1].ival);
    if (slot < 0) gem_error("register: invalid pid");
    gem_register_name(args[0].sval, slot);
    return gem_bool(1);
}

GemVal gem_whereis_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_STRING) {
        gem_error("whereis: expected name (string) argument");
    }
    int pid = gem_whereis_name(args[0].sval);
    if (pid < 0) return GEM_NIL;
    return gem_int(gem_pid_of_slot(pid));
}

GemVal gem_time_ms_builtin(void *_env, GemVal *args, int argc) {
    (void)_env; (void)args; (void)argc;
    return gem_int(gem_now_ms());
}

GemVal gem_link_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_INT) {
        gem_error("link: expected pid (int) argument");
    }
    gem_link_fn(args[0].ival);
    return gem_bool(1);
}

GemVal gem_unlink_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_INT) {
        gem_error("unlink: expected pid (int) argument");
    }
    gem_unlink_fn(args[0].ival);
    return gem_bool(1);
}

GemVal gem_spawn_link_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_FN) {
        gem_error("spawn_link: expected function argument");
    }
    int pid = gem_spawn_fn(args[0].fn, args[0].env);

    /* before the child can run */
    int caller = gem_current_pid;
    if (caller >= 0 && caller != pid) {
        gem_link_add(&gem_proc_table[caller], pid);
        gem_link_add(&gem_proc_table[pid], caller);
    }
    return gem_int(gem_pid_of_slot(pid));
}

GemVal gem_process_flag_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 2 || args[0].type != VAL_STRING) {
        gem_error("process_flag: expected (flag_name, value)");
    }
    int caller = gem_current_pid;
    if (caller < 0) {
        gem_error("process_flag: not inside a spawned process");
    }
    GemProcess *proc = &gem_proc_table[caller];
    if (strcmp(args[0].sval, "trap_exit") == 0) {
        int old = proc->trap_exit;
        proc->trap_exit = gem_truthy(args[1]) ? 1 : 0;
        return gem_bool(old);
    }
    if (strcmp(args[0].sval, "max_memory") == 0) {
        if (!(args[1].type == VAL_NIL || (args[1].type == VAL_INT && args[1].ival > 0)))
            gem_error("process_flag: \"max_memory\" takes a number of bytes above 0, or nil for no limit");
        size_t old = proc->arena.max_memory;
        proc->arena.max_memory = args[1].type == VAL_NIL ? 0 : (size_t)args[1].ival;
        /* setting a limit again doesn't renew the grace */
        if (proc->arena.mapped <= proc->arena.max_memory || !proc->arena.max_memory) proc->arena.over_memory = 0;
        if (proc->arena.max_memory < old || !proc->arena.max_memory) proc->arena.over_from = 0;
        gem_arena_check_limit(&proc->arena);
        return old ? gem_int((int64_t)old) : GEM_NIL;
    }
    char buf[200];
    snprintf(buf, sizeof(buf), "process_flag: unknown flag \"%.60s\" (the flags are \"trap_exit\" and \"max_memory\")", args[0].sval);
    gem_error(buf);
    return GEM_NIL;
}

GemVal gem_exit_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 2 || args[0].type != VAL_INT || args[1].type != VAL_STRING) {
        gem_error("kill: expected (pid, reason)");
    }
    int pid = gem_slot_of_pid(args[0].ival);
    const char *reason = args[1].sval;
    if (pid < 0) return GEM_NIL;
    GemProcess *proc = &gem_proc_table[pid];
    if (proc->state == GEM_PROC_DEAD || proc->state == GEM_PROC_FREE) return GEM_NIL;

    /* Erlang rules: "kill" can't be trapped and the target dies with
       "killed", which links then pass on as an ordinary, trappable reason */
    int untrappable = strcmp(reason, "kill") == 0;
    if (untrappable) reason = "killed";

    if (proc->trap_exit && !untrappable) {
        GemVal msg = gem_table_new();
        gem_table_set(msg, gem_string("tag"), gem_string("EXIT"));
        gem_table_set(msg, gem_string("pid"), gem_int(gem_pid_of_slot(gem_current_pid)));
        gem_table_set(msg, gem_string("reason"), gem_string(reason));
        gem_send_msg(pid, msg);
        return gem_bool(1);
    }

    /* a coroutine can't destroy itself */
    if (pid == gem_current_pid) gem_exit_self(reason);
    /* "normal" from another process is ignored unless trapped */
    if (strcmp(reason, "normal") == 0) return gem_bool(1);
    if (pid == gem_main_pid)
        gem_report_main_killed(gem_pid_of_slot(gem_current_pid), reason, 0);

    gem_kill_slot(pid, reason);
    return gem_bool(1);
}

GemVal gem_sleep_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_INT) {
        gem_error("sleep: expected (ms)");
    }
    int64_t delay_ms = args[0].ival;
    if (gem_current_pid < 0) {
        gem_error("sleep: must be called inside a spawned process");
    }
    GemProcess *proc = &gem_proc_table[gem_current_pid];
    /* a message makes a WAITING process READY, so loop until the deadline; always yields once, so sleep(0) yields */
    int64_t deadline = gem_deadline_in(delay_ms);
    do {
        proc->deadline_ms = deadline;
        proc->timed_out = 0;
        gem_proc_set_state(gem_current_pid, GEM_PROC_WAITING);
        mco_yield(proc->coro);
    } while (gem_now_ms() < deadline);
    proc->timed_out = 0;
    proc->deadline_ms = -1;
    return GEM_NIL;
}

GemVal gem_send_after_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 3 || args[0].type != VAL_INT || args[2].type != VAL_INT) {
        gem_error("send_after: expected (pid, msg, delay_ms)");
    }
    int64_t pid = args[0].ival;
    GemVal msg = args[1];
    int64_t delay_ms = args[2].ival;

    if (gem_timer_count >= gem_timer_cap) gem_timer_heap_grow();

    GemVal ref = gem_make_ref();
    /* dead target: it would never deliver */
    int slot = gem_slot_of_pid(pid);
    if (slot < 0 || gem_proc_table[slot].state == GEM_PROC_DEAD) return ref;
    gem_proc_table[slot].pending_timers++;
    int i = gem_timer_count++;
    gem_timers[i].ref = ref.rval;
    gem_timers[i].target_pid = pid;
    gem_timers[i].msg = gem_deep_copy_malloc(msg);
    gem_timers[i].deadline_ms = gem_deadline_in(delay_ms);
    gem_timers[i].seq = gem_timer_next_seq++;
    gem_timer_sift_up(i);
    return ref;
}

GemVal gem_cancel_timer_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_REF) {
        gem_error("cancel_timer: expected ref argument");
    }
    int64_t ref = args[0].rval;
    for (int i = 0; i < gem_timer_count; i++) {
        if (gem_timers[i].ref == ref) {
            gem_timer_untrack(&gem_timers[i]);
            gem_deep_free(gem_timers[i].msg);
            gem_timer_remove_at(i);
            return gem_bool(1);
        }
    }
    return gem_bool(0);
}

GemVal gem_processes_builtin(void *_env, GemVal *args, int argc) {
    (void)_env; (void)args; (void)argc;
    GemVal list = gem_table_new();
    GemTable *t = list.table;
    for (int i = 0; i < gem_proc_hwm; i++) {
        if (gem_proc_table[i].state != GEM_PROC_FREE &&
            gem_proc_table[i].state != GEM_PROC_DEAD) {
            if (t->len >= t->cap) gem_table_grow(t);
            gem_table_written_at(t, t->len);
            t->keys[t->len] = gem_int(t->len);
            t->vals[t->len] = gem_int(gem_pid_of_slot(i));
            t->len++;
        }
    }
    return list;
}

GemVal gem_process_info_builtin(void *_env, GemVal *args, int argc) {
    (void)_env;
    if (argc < 1 || args[0].type != VAL_INT) {
        gem_error("process_info: expected pid (int) argument");
    }
    int pid = gem_slot_of_pid(args[0].ival);
    if (pid < 0) return GEM_NIL;

    GemProcess *proc = &gem_proc_table[pid];

    GemVal info = gem_table_new();

    const char *state_str;
    switch (proc->state) {
        case GEM_PROC_READY:    state_str = "ready"; break;
        case GEM_PROC_WAITING:  state_str = "waiting"; break;
        case GEM_PROC_IO_WAIT:  state_str = "waiting"; break;
        case GEM_PROC_DEAD:     state_str = "dead"; break;
        default:                state_str = "free"; break;
    }
    gem_table_set(info, gem_string("state"), gem_string(state_str));

    int mlen = 0;
    GemMsgNode *node = proc->mailbox.head;
    while (node) { mlen++; node = node->next; }
    gem_table_set(info, gem_string("mailbox_len"), gem_int(mlen));

    GemVal links = gem_table_new();
    GemLinkNode *lnode = proc->links;
    int li = 0;
    while (lnode) {
        gem_table_set(links, gem_int(li++), gem_int(gem_pid_of_slot(lnode->pid)));
        lnode = lnode->next;
    }
    gem_table_set(info, gem_string("links"), links);

    /* the list keeps dead watchers until the next monitor() prunes it */
    GemVal monitors = gem_table_new();
    GemMonitorNode *mnode = proc->monitors;
    int mi = 0;
    while (mnode) {
        int watcher = gem_slot_of_pid(mnode->pid);
        if (watcher >= 0 && gem_proc_table[watcher].state != GEM_PROC_DEAD)
            gem_table_set(monitors, gem_int(mi++), gem_int(mnode->pid));
        mnode = mnode->next;
    }
    gem_table_set(info, gem_string("monitors"), monitors);

    gem_table_set(info, gem_string("trap_exit"), gem_bool(proc->trap_exit));

    if (proc->exit_reason) {
        gem_table_set(info, gem_string("exit_reason"), gem_string(proc->exit_reason));
    } else {
        gem_table_set(info, gem_string("exit_reason"), GEM_NIL);
    }

    gem_table_set(info, gem_string("resources"), gem_int(proc->res_count));

    gem_table_set(info, gem_string("memory"), gem_int((int64_t)gem_arena_mapped_bytes(&proc->arena)));
    gem_table_set(info, gem_string("max_memory"),
                  proc->arena.max_memory ? gem_int((int64_t)proc->arena.max_memory) : GEM_NIL);

    return info;
}

/* reset figures and spawn_refused are cumulative, the rest are current */
GemVal gem_runtime_stats_builtin(void *_env, GemVal *args, int argc) {
    (void)_env; (void)args; (void)argc;
    GemResetStats r;
    gem_reset_stats_get(&r);
    int procs = 0;
    size_t memory = 0;
    for (int i = 0; i < gem_proc_hwm; i++) {
        GemProcess *p = &gem_proc_table[i];
        if (p->state == GEM_PROC_FREE || p->state == GEM_PROC_DEAD) continue;
        procs++;
        memory += gem_arena_mapped_bytes(&p->arena);
    }
    int res_open, res_ownerless;
    gem_res_diag_counts(&res_open, &res_ownerless);
    GemVal t = gem_table_new();
    gem_table_set(t, gem_string("resets"), gem_int((int64_t)r.resets));
    gem_table_set(t, gem_string("full_resets"), gem_int((int64_t)r.full));
    gem_table_set(t, gem_string("return_resets"), gem_int((int64_t)r.ret));
    gem_table_set(t, gem_string("reset_copied"), gem_int((int64_t)r.copied));
    gem_table_set(t, gem_string("reset_freed"), gem_int((int64_t)r.freed));
    gem_table_set(t, gem_string("reset_ms"), gem_float(r.t_total * 1e3));
    gem_table_set(t, gem_string("reset_max_ms"), gem_float(r.t_max * 1e3));
    gem_table_set(t, gem_string("resets_over_1ms"), gem_int((int64_t)r.over_1ms));
    gem_table_set(t, gem_string("resets_over_10ms"), gem_int((int64_t)r.over_10ms));
    gem_table_set(t, gem_string("resets_over_100ms"), gem_int((int64_t)r.over_100ms));
    gem_table_set(t, gem_string("procs"), gem_int(procs));
    gem_table_set(t, gem_string("proc_hwm"), gem_int(gem_proc_hwm));
    gem_table_set(t, gem_string("max_procs"), gem_int(gem_proc_cap));
    gem_table_set(t, gem_string("spawn_refused"), gem_int((int64_t)gem_spawn_overflow_count));
    gem_table_set(t, gem_string("memory"), gem_int((int64_t)memory));
    gem_table_set(t, gem_string("resources_open"), gem_int(res_open));
    gem_table_set(t, gem_string("resources_ownerless"), gem_int(res_ownerless));
    return t;
}
