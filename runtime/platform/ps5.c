// PS5 host layer (runtime/platform.h).
// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <ps5platform/context.h>
#include <ps5platform/heap.h>
#include <ps5platform/kernel.h>
#include <ps5platform/klog.h>

#include "../diagnostics.h"
#include "../platform.h"
#include "../rt.h"

#define CHUNK (1ull << 20)
// Guest and stack backing retain the original 1 MiB direct-memory mapping granularity.
#define GUEST_UNIT CHUNK
#define STACK_BYTES (256ull << 20)
#define MAX_STACKS 256
// Guest stacks are reserved at fixed addresses in [STACK_AREA, STACK_AREA + MAX_STACKS * STACK_BYTES): 64 GiB below
// the platform heap (0x2000000000), above where the kernel places mappings given no address. Left to the kernel,
// 256 MiB reservations filled RADV's 4 GiB shader address window [0x200000000, 0x300000000), where every descriptor
// pool, push constant and shader buffer must go (PS5_Mesa radv_ps5_platform.h), and descriptor pools failed with
// VK_ERROR_OUT_OF_DEVICE_MEMORY (ps5/evidence/m3/run2.klog: a guest stack at 0x210000000).
#define STACK_AREA 0x1000000000ull
#define MAX_GUEST_CHUNKS (16 * 1024)

typedef struct {
    _Atomic unsigned char state;  // 0 reserved, 1 changing, 2 mapped
    int64_t physical;
} DirectUnit;

typedef struct {
    uint64_t lo;
    DirectUnit chunks[STACK_BYTES / CHUNK];
    // (stack_lock) the guest thread on it, or the last one that was
    pthread_t thread;
    void *(*entry)(void *);
    void *arg;
    bool gone;                  // nothing is left of that thread: waited for already, or never made
    _Atomic uint64_t finished;  // that thread's place among the ones that ended (0: it runs)
} StackRange;

static uint64_t guest_lo, guest_hi;
uint64_t g_guest_hi = GUEST_HI_DEFAULT, g_heap_max = HEAP_MAX_DEFAULT;  // (rt.h: fixed on the PS5, plat_extend_guest)
static DirectUnit guest_units[MAX_GUEST_CHUNKS];
// Bits set by decommit, cleared on explicit recommit; protected by guest_access_lock.
static uint64_t guest_freed[MAX_GUEST_CHUNKS][CHUNK / 4096 / 64];
static StackRange stacks[MAX_STACKS];
static _Atomic unsigned stack_count;
static _Atomic uint64_t stacks_finished, stacks_reused;
static pthread_mutex_t stack_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t guest_access_lock = PTHREAD_MUTEX_INITIALIZER;
// Fault-watch handling can call plat_protect from a synchronous signal raised while this thread holds the lock.
// Permit that same thread to reenter; other threads still serialize guest mapping and protection changes.
static _Thread_local unsigned guest_access_depth;
void plat_guest_access_lock(void) {
    if (guest_access_depth) { guest_access_depth++; return; }
    pthread_mutex_lock(&guest_access_lock);
    guest_access_depth = 1;
}
void plat_guest_access_unlock(void) {
    if (--guest_access_depth == 0) pthread_mutex_unlock(&guest_access_lock);
}

// The state serializes a fault, explicit commit and decommit of the same allocation.
static bool map_chunk(uint64_t address, uint64_t size, DirectUnit *unit) {
    unsigned char expected = 0;
    while (!atomic_compare_exchange_weak(&unit->state, &expected, 1)) {
        if (expected == 2) return true;
        expected = 0;
    }
    int64_t physical = 0;
    int rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size,
                                           PS5_KERNEL_DIRECT_ALIGNMENT, PS5_KERNEL_DIRECT_TYPE_CPU, &physical);
    if (!rc) {
        void *p = (void *)(uintptr_t)address;
        rc = sceKernelMapDirectMemory(&p, size, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                      PS5_KERNEL_MAP_FIXED, physical, 0);
        if (rc || p != (void *)(uintptr_t)address) {
            sceKernelReleaseDirectMemory(physical, size);
            rc = rc ? rc : -1;
        }
        if (!rc) {
            memset(p, 0, size);  // Direct memory can contain data from a released allocation.
            unit->physical = physical;
        }
    }
    atomic_store(&unit->state, rc ? 0 : 2);
    return rc == 0;
}

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    if (lo >= hi || (lo & (CHUNK - 1)) || (hi & (CHUNK - 1)) ||
        (hi - lo) / CHUNK > MAX_GUEST_CHUNKS) return false;
    plat_guest_access_lock();
    void *p = (void *)(uintptr_t)lo;
    int rc = sceKernelReserveVirtualRange(&p, hi - lo, PS5_KERNEL_MAP_FIXED, 0);
    if (rc || p != (void *)(uintptr_t)lo) {
        plat_guest_access_unlock();
        return false;
    }
    guest_lo = lo;
    guest_hi = hi;
    plat_guest_access_unlock();
    char line[160];
    snprintf(line, sizeof line, "odyssey: guest reserved %#llx-%#llx\n",
             (unsigned long long)lo, (unsigned long long)hi);
    sceKernelDebugOutText(0, line);
    return true;
}

void plat_commit(uint64_t addr, uint64_t size) {
    if (!size) return;
    if (addr < guest_lo || addr >= guest_hi || size > guest_hi - addr) {
        fprintf(stderr, "PS5: invalid guest commit\n");
        abort();
    }
    plat_guest_access_lock();
    uint64_t end = (addr + size + GUEST_UNIT - 1) & ~(GUEST_UNIT - 1);
    for (uint64_t p = addr & ~(GUEST_UNIT - 1); p < end; p += GUEST_UNIT) {
        if (!map_chunk(p, GUEST_UNIT, &guest_units[(p - guest_lo) / GUEST_UNIT])) {
            fprintf(stderr, "PS5: guest direct-memory allocation failed at %llx\n", (unsigned long long)p);
            abort();
        }
        uint64_t start = addr > p ? addr : p;
        uint64_t stop = addr + size < p + GUEST_UNIT ? addr + size : p + GUEST_UNIT;
        uint64_t *freed = guest_freed[(p - guest_lo) / GUEST_UNIT];
        unsigned first = (unsigned)((start - p) / 4096);
        unsigned last = (unsigned)((stop - p + 4095) / 4096);
        for (unsigned i = first; i < last; i++) freed[i / 64] &= ~(1ull << (i % 64));
    }
    plat_guest_access_unlock();
}

// The upstream contract rounds inward to 4 KiB pages. Keep a bitmap of decommitted pages in each 1 MiB mapping;
// release its direct memory once every page has been decommitted. Partial chunks are zeroed and stay backed.
void plat_decommit(uint64_t addr, uint64_t size) {
    if (!size) return;
    if (addr < guest_lo || addr >= guest_hi || size > guest_hi - addr) {
        fprintf(stderr, "PS5: invalid guest decommit\n");
        abort();
    }
    uint64_t a = (addr + 0xfff) & ~0xfffull, end = (addr + size) & ~0xfffull;
    plat_guest_access_lock();
    while (a < end) {
        uint64_t base = a & ~(GUEST_UNIT - 1);
        uint64_t stop = base + GUEST_UNIT < end ? base + GUEST_UNIT : end;
        DirectUnit *u = &guest_units[(base - guest_lo) / GUEST_UNIT];
        uint64_t *freed = guest_freed[(base - guest_lo) / GUEST_UNIT];
        unsigned char state;
        do {
            state = atomic_load(&u->state);
            if (state == 0) break;
        } while (state == 1 || !atomic_compare_exchange_weak(&u->state, &state, 1));
        if (state == 2) {
            unsigned first = (unsigned)((a - base) / 4096), last = (unsigned)((stop - base) / 4096);
            for (unsigned i = first; i < last; i++) freed[i / 64] |= 1ull << (i % 64);
            bool all_freed = true;
            for (unsigned i = 0; i < CHUNK / 4096 / 64; i++)
                if (freed[i] != UINT64_MAX) { all_freed = false; break; }
            if (all_freed) {
                void *p = (void *)(uintptr_t)base;
                int rc = sceKernelMunmap(p, GUEST_UNIT);
                if (!rc) rc = sceKernelReleaseDirectMemory(u->physical, GUEST_UNIT);
                if (!rc) rc = sceKernelReserveVirtualRange(&p, GUEST_UNIT, PS5_KERNEL_MAP_FIXED, 0);
                if (rc || p != (void *)(uintptr_t)base) {
                    fprintf(stderr, "PS5: guest decommit failed at %llx (%#x)\n", (unsigned long long)base, rc);
                    abort();
                }
                memset(freed, 0, sizeof guest_freed[0]);
                atomic_store(&u->state, 0);
            } else {
                memset((void *)(uintptr_t)a, 0, stop - a);
                atomic_store(&u->state, 2);
            }
        }
        a = stop;
    }
    plat_guest_access_unlock();
}

bool plat_guest_is_committed(uint64_t addr, size_t size) {
    if (addr < guest_lo || addr > guest_hi || size > guest_hi - addr) return false;
    if (!size) return true;
    uint64_t end = addr + size;
    for (uint64_t p = addr & ~(GUEST_UNIT - 1); p < end; p += GUEST_UNIT)
        if (atomic_load(&guest_units[(p - guest_lo) / GUEST_UNIT].state) != 2) return false;
    return true;
}

// No write tracking (as on Linux): the Vulkan heap copy is unnecessary on PS5 unified memory.
int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    (void)addr; (void)size; (void)pages; (void)max; (void)page;
    return -1;
}

// The whole window at start-up. A title can't re-exec for a fresh layout: failing here is fatal (runtime/main.c).
bool plat_reserve_guest_space(uint64_t lo, uint64_t hi) { return plat_reserve_guest(lo, hi); }
bool plat_extend_guest(uint64_t lo, uint64_t hi, uint64_t new_hi) { (void)lo, (void)hi, (void)new_hi; return false; }
// No shared pages or aliases: the code mod (svcMapProcessMemory) is off on the PS5
bool plat_share(uint64_t addr, uint64_t size) { (void)addr, (void)size; return false; }
bool plat_alias(uint64_t dst, uint64_t src, uint64_t size) { (void)dst, (void)src, (void)size; return false; }
bool plat_unalias(uint64_t dst, uint64_t size) { (void)dst, (void)size; return false; }

bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    // In-process reboot is not implemented in the M2 title.
    (void)lo; (void)hi;
    fprintf(stderr, "PS5: guest reset is unavailable\n");
    return false;
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? 0 : prot == PLAT_PROT_READ ? PS5_KERNEL_PROT_CPU_READ :
            PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;
    plat_guest_access_lock();
    int rc = sceKernelMprotect((void *)(uintptr_t)addr, size, p);
    plat_guest_access_unlock();
    return rc;
}

// ---- guest threads
// The game starts eight threads and more for every area it loads, and lets them end. Each took a stack range for good, and
// the 257th was the end of the game ("guest thread creation failed: 35"): an hour and a half into a session (14.42,
// 2026-12-30: 48 threads at the title, eight more with every change of area). So once every range has had its thread, a new
// one takes the range of the thread that ended first, zeroed as a new one is. (Not sooner, and never unmapped: see
// kernel.c thread_main, whose loads went wrong when a finished thread's stack was freed at once.)
static void *stack_thread_main(void *arg) {
    StackRange *s = arg;
    ps5_thread_level(PS5_THREAD_LEVEL);  // (not what the thread that made it has; kernel.c raises the ones to raise)
    void *r = s->entry(s->arg);
    atomic_store(&s->finished, atomic_fetch_add(&stacks_finished, 1) + 1);
    return r;
}

// (stack_lock) a range not used yet; NULL: none left, or no memory for one
static StackRange *stack_new(void) {
    unsigned n = atomic_load(&stack_count);
    if (n == MAX_STACKS) return NULL;
    void *base = (void *)(uintptr_t)(STACK_AREA + (uint64_t)n * STACK_BYTES);
    int rc = sceKernelReserveVirtualRange(&base, STACK_BYTES, PS5_KERNEL_MAP_FIXED, 0);
    if (rc || base != (void *)(uintptr_t)(STACK_AREA + (uint64_t)n * STACK_BYTES)) {
        ps5_logf("[ps5] guest stack %u: reserving %#llx failed (%#x)\n", n,
                 (unsigned long long)(STACK_AREA + (uint64_t)n * STACK_BYTES), (unsigned)rc);
        return NULL;
    }
    StackRange *s = &stacks[n];
    s->lo = (uintptr_t)base;
    s->gone = true;
    if (!map_chunk(s->lo + STACK_BYTES - CHUNK, CHUNK, &s->chunks[STACK_BYTES / CHUNK - 1])) {
        ps5_logf("[ps5] guest stack %u: no memory for it\n", n);
        sceKernelMunmap(base, STACK_BYTES);
        s->lo = 0;
        return NULL;
    }
    // A published range is kept until process exit: a live signal handler may be reading the registry.
    atomic_store(&stack_count, n + 1);
    if ((n + 1) % 32 == 0) ps5_logf("[ps5] guest threads: %u of %d stacks used\n", n + 1, MAX_STACKS);
    return s;
}

// (stack_lock) waits for an ended thread: it has nothing left to do but end, and the system lets go of what it kept for it
static void stack_let_go(StackRange *s) {
    if (s->gone) return;
    pthread_join(s->thread, NULL);
    s->gone = true;
}

// (stack_lock) the range of the thread that ended first; NULL: every one still runs
static StackRange *stack_reuse(void) {
    StackRange *s = NULL;
    uint64_t first = UINT64_MAX;
    for (unsigned i = 0, n = atomic_load(&stack_count); i < n; i++) {
        uint64_t f = atomic_load(&stacks[i].finished);
        if (f && f < first) first = f, s = &stacks[i];
    }
    if (!s) return NULL;
    stack_let_go(s);
    for (unsigned i = 0; i < STACK_BYTES / CHUNK; i++)
        if (atomic_load(&s->chunks[i].state) == 2) memset((void *)(uintptr_t)(s->lo + i * CHUNK), 0, CHUNK);
    uint64_t k = atomic_fetch_add(&stacks_reused, 1) + 1;
    if (k == 1 || k % 32 == 0)
        ps5_logf("[ps5] guest threads: %u stacks, an ended thread's used again %llu times\n", atomic_load(&stack_count),
                 (unsigned long long)k);
    return s;
}

int plat_guest_thread_create(pthread_t *thread, void *(*entry)(void *), void *arg) {
    pthread_mutex_lock(&stack_lock);
    StackRange *s = stack_new();
    if (!s) s = stack_reuse();
    if (!s) {
        ps5_logf("[ps5] guest threads: no stack for another one, %u run\n", atomic_load(&stack_count));
        pthread_mutex_unlock(&stack_lock);
        return EAGAIN;
    }
    s->entry = entry;
    s->arg = arg;
    atomic_store(&s->finished, 0);
    int rc = 0;
    for (int again = 0; again < 2; again++) {
        pthread_attr_t attr;
        rc = pthread_attr_init(&attr);
        if (!rc) {
            rc = pthread_attr_setstack(&attr, (void *)(uintptr_t)s->lo, STACK_BYTES);
            if (!rc) rc = pthread_create(&s->thread, &attr, stack_thread_main, s);
            pthread_attr_destroy(&attr);
        }
        if (!rc) break;
        ps5_logf("[ps5] guest thread creation: %d (%u stacks, used again %llu times)\n", rc, atomic_load(&stack_count),
                 (unsigned long long)atomic_load(&stacks_reused));
        // (the system has nothing left for another thread: let go of every one that ended, then once more)
        for (unsigned i = 0, n = atomic_load(&stack_count); !again && i < n; i++)
            if (atomic_load(&stacks[i].finished)) stack_let_go(&stacks[i]);
    }
    if (!rc) {
        s->gone = false;
        *thread = s->thread;
    } else {
        atomic_store(&s->finished, atomic_fetch_add(&stacks_finished, 1) + 1);  // (the range is free for the next one)
    }
    pthread_mutex_unlock(&stack_lock);
    return rc;
}

static void print_frames(uint64_t pc, uint64_t fp);
static void crash_handler(int sig, siginfo_t *si, void *context) {
    static _Atomic int aborts;
    if (sig == SIGABRT && atomic_fetch_add(&aborts, 1)) { signal(SIGABRT, SIG_DFL); abort(); }  // (nested: just die)
    uint64_t a = (uintptr_t)si->si_addr;
    uint64_t chunk = a & ~(CHUNK - 1);
    if ((sig == SIGSEGV || sig == SIGBUS) && a >= guest_lo && a < guest_hi) {
        uint64_t base = a & ~(GUEST_UNIT - 1);
        DirectUnit *unit = &guest_units[(base - guest_lo) / GUEST_UNIT];
        if (atomic_load(&unit->state) != 2) {
            plat_guest_access_lock();
            unsigned char state = atomic_load(&unit->state);
            // State 1 here means this signal interrupted this thread's own mutation; let the watch handler run.
            bool mapped = state == 0 ? map_chunk(base, GUEST_UNIT, unit) : state == 2;
            plat_guest_access_unlock();
            if (mapped) return;
        }
    }
    unsigned count = atomic_load(&stack_count);
    for (unsigned i = 0; i < count; i++) {
        StackRange *s = &stacks[i];
        if ((sig == SIGSEGV || sig == SIGBUS) && a >= s->lo && a < s->lo + STACK_BYTES) {
            DirectUnit *unit = &s->chunks[(chunk - s->lo) / CHUNK];
            if (atomic_load(&unit->state) != 2 && map_chunk(chunk, CHUNK, unit)) return;
            break;
        }
    }
    ucontext_t *uc = context;
    uint64_t pc = uc->uc_mcontext.mc_rip;
    if (rt_fault_watch(a, pc)) return;
    char what[64];  // (si_code: SEGV_MAPERR 1 / SEGV_ACCERR 2; err: the CPU's page-fault error code, bit 1 a write)
    snprintf(what, sizeof what, "signal %d (si_code %d, err %#llx)", sig, si->si_code,
             (unsigned long long)uc->uc_mcontext.mc_err);
    print_frames(pc, uc->uc_mcontext.mc_rbp);
    rt_fault_report(what, a, pc, 0);
}

void plat_crash_handler_install(void) {
    static __thread unsigned char alt_stack[64 * 1024];
    stack_t ss = {.ss_sp = alt_stack, .ss_size = sizeof alt_stack};
    if (sigaltstack(&ss, NULL)) abort();
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, NULL) || sigaction(SIGBUS, &sa, NULL) ||
        sigaction(SIGILL, &sa, NULL) || sigaction(SIGFPE, &sa, NULL)) abort();
    sigaction(SIGABRT, &sa, NULL);
}

uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = t / 1000000000ull, .tv_nsec = t % 1000000000ull};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}
void plat_wait_until_ns(uint64_t t) { plat_sleep_until_ns(t); }  // Absolute OS wait, no spin.

int plat_cpu_count(void) {
    uint64_t mask = 0;
    if (!scePthreadGetaffinity(pthread_self(), &mask)) {
        int n = __builtin_popcountll(mask);
        if (n) return n;
    }
    // Observed title affinity is 0x1fff (13 logical CPUs), but do not claim that if the query failed.
    return 1;
}
void plat_cpu_placement(void) {
    // Preserve the title's kernel-provided affinity; physical-core topology is not exposed here.
    const char *one = getenv("SAVAGEWIND_ONE_PER_CORE");
    if (one && atoi(one))
        fprintf(stderr, "[cpu] one-per-core placement unavailable on PS5; keeping the title affinity\n");
}
// The threads whose time is the point - the vsync clock, the pictures' presenter, the sound - ahead of all the others; the
// ones the picture waits for - the game's main thread and its time-critical ones, the renderer's - just ahead of the rest
// (the system's own scale: runtime/ps5/sdl_shim_odyssey.c).
void plat_thread_realtime(uint64_t period_ns) { (void)period_ns; ps5_thread_level(PS5_THREAD_REALTIME); }
int plat_thread_boost_begin(void) { return 0; }
void plat_thread_boost_end(int old) { (void)old; }
void plat_thread_guest_priority(bool high) { ps5_thread_level(high ? PS5_THREAD_AHEAD : PS5_THREAD_LEVEL); }
bool plat_is_steam_deck(void) { return false; }
uint64_t plat_process_cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
// One pool of direct memory (12 GB) is all there is: the guest's, its threads' stacks, malloc's heap - counted here - and
// the GPU's (VMA's budgets count that). plat_memory_left is what is left of it in one piece, whoever took the rest.
uint64_t plat_guest_bytes(void) {
    uint64_t n = 0;
    for (uint64_t i = 0; guest_hi && i < (guest_hi - guest_lo) / GUEST_UNIT; i++)
        n += atomic_load(&guest_units[i].state) == 2 ? GUEST_UNIT : 0;
    return n;
}
uint64_t plat_heap_bytes(void) {
    struct ps5_heap_stats h;
    ps5_heap_stats(&h);
    return h.mapped_bytes;
}
uint64_t plat_private_bytes(void) { return plat_guest_bytes() + plat_heap_bytes() + (uint64_t)atomic_load(&stack_count) * CHUNK; }
uint64_t plat_resident_bytes(void) { return plat_private_bytes(); }
uint64_t plat_total_ram(void) { return (uint64_t)sceKernelGetDirectMemorySize(); }
uint64_t plat_memory_left(void) {
    int64_t start = 0;
    size_t left = 0;
    if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), PS5_KERNEL_DIRECT_ALIGNMENT, &start, &left)) return 0;
    return left;
}
void plat_heap_histogram(void) {}
void plat_heap_check(const char *where) { (void)where; }
void plat_sample_this_thread(uint64_t now_ms) { (void)now_ms; }
const char *plat_log_path(void) { return ps5_log_file(); }
void plat_parent_line(const char *line) { ps5_logf("%s\n", line); }
uint64_t plat_thread_cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void plat_init(void) {}
bool plat_exe_path(char *buf, size_t size) {  // (the title's files: /app0, read-only)
    snprintf(buf, size, "/app0/eboot.bin");
    return true;
}
void plat_exec(char *const argv[]) { (void)argv; fprintf(stderr, "PS5: exec is unavailable\n"); }
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    (void)argv; (void)log_path; (void)append_log;
    fprintf(stderr, "PS5: child processes are unavailable\n");
    return 0;
}
int plat_proc_wait(PlatProc p, bool block) { (void)p; (void)block; return 255; }
void plat_proc_kill(PlatProc p) { (void)p; fprintf(stderr, "PS5: child processes are unavailable\n"); abort(); }
bool plat_remove_tree(const char *dir) { (void)dir; return false; }
const char *plat_symbol(uint64_t pc, uint64_t *offset) { (void)pc; (void)offset; return NULL; }
// The host's calls, by the frame pointers (the runtime keeps them, the game code need not: the chain can end there). In the
// title: the address from its first byte, which the build's symbol list names (ps5/tools/build-odyssey.sh); in the game
// code: f_<guest address>.
extern char __title_start[], __title_text_end[];
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c
static void print_frame(uint64_t pc) {
    uint64_t base = (uintptr_t)__title_start, off = 0;
    const char *game;
    if (pc >= base && pc < (uintptr_t)__title_text_end) fprintf(stderr, " %#llx", (unsigned long long)(pc - base));
    else if ((game = rt_host_fn_name(pc, &off))) fprintf(stderr, " %s+%#llx", game, (unsigned long long)off);
    else fprintf(stderr, " (%#llx)", (unsigned long long)pc);
}
static bool readable(uint64_t p) {
    void *lo, *hi;
    uint32_t prot = 0;
    return p > 0x10000 && p < 1ull << 47 && !(p & 7) &&
           !sceKernelQueryMemoryProtection((void *)(uintptr_t)p, &lo, &hi, &prot) && (prot & PS5_KERNEL_PROT_CPU_READ);
}
static void print_frames(uint64_t pc, uint64_t fp) {
    fprintf(stderr, "[calls] title at %#llx:", (unsigned long long)(uintptr_t)__title_start);
    if (pc) print_frame(pc);
    for (int i = 0; i < 40 && readable(fp) && readable(fp + 8); i++) {
        uint64_t next = ((uint64_t *)(uintptr_t)fp)[0], ret = ((uint64_t *)(uintptr_t)fp)[1];
        if (!ret) break;
        print_frame(ret);
        if (next <= fp) break;
        fp = next;
    }
    fprintf(stderr, "\n");
}
void plat_print_backtrace(void) { print_frames(0, (uintptr_t)__builtin_frame_address(0)); }
void plat_fatal_apart(void (*report)(void)) {
    fflush(stderr);
    usleep(100 * 1000);  // (the log file ends with the reason by then, which the report quotes: diagnostics.c)
    report();
}
void plat_fatal_notice(void) {
    // stderr reaches klog through the SDK's pipe thread (ps5_klog_capture_stderr): abort() would cut the report off
    // shortcut: a fixed wait for that thread to drain, no handshake; lengthen if fatal reports still end early
    fflush(stderr);
    char head[256], advice[512], detail[480];
    diagnostics_reason(head, sizeof head, advice, sizeof advice, detail, sizeof detail);
    ps5_notify("Super Odyssey stopped: %s\nWhat happened is in %s", head, plat_log_path());
    usleep(500 * 1000);
}
