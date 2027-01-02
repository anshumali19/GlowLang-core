#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* pthread_getattr_np, for the thread's stack bounds */
#endif
#include "glowlang.h"
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#ifdef _WIN32
#include "win_pthread.h"
#else
#include <pthread.h>
#include <unistd.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif
#endif
#include <math.h>
#include <sqlite3.h>
#include "jit.h"
#ifdef __EMSCRIPTEN__
#include <emscripten/stack.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <limits.h>
#endif
#include "opt.h"

THREAD_LOCAL Bytecode *g_dbg_bc = NULL;
THREAD_LOCAL Instruction *g_dbg_pc = NULL;

/* Cached debug environment flags – checked once at startup */
static int glow_dbg_flags_init = 0;
int glow_jit_debug = 0;
int glow_nojitexec = 0;
int glow_nobaseexec = 0;
static int glow_entrydbg = 0;
static int glow_topprobe = 0;
int glow_jitdbg = 0;
static int glow_no_baseline = 0;
static int glow_optgate = 0;
int glow_calldbg = 0;
int glow_noarenafree = 0;
static const char *glow_base_only = NULL;

static void glow_init_debug_flags(void) {
    if (glow_dbg_flags_init) return;
    glow_dbg_flags_init = 1;
    glow_jit_debug = (getenv("GLOW_JIT_DEBUG") != NULL);
    glow_nojitexec = (getenv("GLOW_NOJITEXEC") != NULL);
    glow_nobaseexec = (getenv("GLOW_NOBASEEXEC") != NULL);
    glow_entrydbg = (getenv("GLOW_ENTRYDBG") != NULL);
    glow_topprobe = (getenv("GLOW_TOPPROBE") != NULL);
    glow_jitdbg = (getenv("GLOW_JITDBG") != NULL);
    glow_no_baseline = (getenv("GLOW_NO_BASELINE") != NULL);
    glow_optgate = (getenv("GLOW_OPTGATE") != NULL);
    glow_calldbg = (getenv("GLOW_CALLDBG") != NULL);
    glow_noarenafree = (getenv("GLOW_NOARENAFREE") != NULL);
    glow_base_only = getenv("GLOW_BASE_ONLY");
    glow_jit_init();
}

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
extern const char *op_names[];
static int g_veh_registered = 0;

/* Native backtrace of a crash, symbolized when glowlang.pdb is next to the
   executable. Frames inside JIT-generated code have no unwind data, so the
   walk usually ends at the first one. */
static void glow_print_native_backtrace(CONTEXT *ctx) {
    HANDLE proc = GetCurrentProcess(), thr = GetCurrentThread();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(proc, NULL, TRUE);
    CONTEXT c = *ctx;
    STACKFRAME64 f;
    memset(&f, 0, sizeof(f));
    f.AddrPC.Offset = c.Rip; f.AddrPC.Mode = AddrModeFlat;
    f.AddrFrame.Offset = c.Rbp; f.AddrFrame.Mode = AddrModeFlat;
    f.AddrStack.Offset = c.Rsp; f.AddrStack.Mode = AddrModeFlat;
    fprintf(stderr, "Native stack:\n");
    for (int i = 0; i < 32; i++) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thr, &f, &c, NULL,
                         SymFunctionTableAccess64, SymGetModuleBase64, NULL)) break;
        DWORD64 pc = f.AddrPC.Offset;
        if (!pc) break;
        char buf[sizeof(SYMBOL_INFO) + 256];
        SYMBOL_INFO *si = (SYMBOL_INFO*)buf;
        si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
        DWORD64 disp = 0;
        IMAGEHLP_LINE64 line; line.SizeOfStruct = sizeof(line);
        DWORD ldisp = 0;
        if (SymFromAddr(proc, pc, &disp, si)) {
            if (SymGetLineFromAddr64(proc, pc, &ldisp, &line))
                fprintf(stderr, "  #%d %s+0x%llx (%s:%lu)\n", i, si->Name, (unsigned long long)disp, line.FileName, (unsigned long)line.LineNumber);
            else
                fprintf(stderr, "  #%d %s+0x%llx\n", i, si->Name, (unsigned long long)disp);
        } else {
            fprintf(stderr, "  #%d 0x%llx\n", i, (unsigned long long)pc);
        }
    }
}

static LONG CALLBACK glow_veh(EXCEPTION_POINTERS *ep) {
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        void *addr = (void*)ep->ExceptionRecord->ExceptionInformation[1];
        fprintf(stderr, "\n[AV] faulting addr=%p at pc=%p thread=%lu\n", addr,
                ep->ExceptionRecord->ExceptionAddress, (unsigned long)GetCurrentThreadId());
        glow_print_native_backtrace(ep->ContextRecord);
        if (g_dbg_bc) {
            const char *fname = (g_dbg_bc->owner && g_dbg_bc->owner->name) ? g_dbg_bc->owner->name : "(null)";
            long idx = g_dbg_pc ? (long)(g_dbg_pc - g_dbg_bc->code) : -1;
            const char *op = (g_dbg_pc && g_dbg_pc->op >= 0 && g_dbg_pc->op < 256) ? op_names[g_dbg_pc->op] : "?";
            fprintf(stderr, "[AV] func=%s op_index=%ld op=%s\n", fname, idx, op);
            fprintf(stderr, "--- bytecode of %s (count=%d) ---\n", fname, g_dbg_bc->count);
            int n = g_dbg_bc->count < 0 ? 0 : (g_dbg_bc->count > 45 ? 45 : g_dbg_bc->count);
            for (int _i = 0; _i < n; _i++) {
                Instruction *_pc = &g_dbg_bc->code[_i];
                const char *_nm = (_pc->op >= 0 && _pc->op < 256) ? op_names[_pc->op] : "UNKNOWN";
                fprintf(stderr, "%04d: %-15s r0:%d r1:%d r2:%d arg:%d\n", _i, _nm, _pc->r0, _pc->r1, _pc->r2, _pc->arg);
            }
        }
        fprintf(stderr, "Call stack (depth=%d):\n", call_stack_ptr);
        for (int _c = 0; _c < call_stack_ptr && _c < 32; _c++) {
            const char *fn = (call_stack[_c].fe && call_stack[_c].fe->name) ? call_stack[_c].fe->name : "<unknown>";
            fprintf(stderr, "  frame [%d]: %s\n", _c, fn);
        }
        FuncEntry *top_fe = (call_stack_ptr > 0) ? call_stack[call_stack_ptr - 1].fe : NULL;
        if (top_fe && top_fe->body) {
            fprintf(stderr, "--- Bytecode of top frame %s (count=%d) ---\n", top_fe->name, top_fe->body->count);
            for (int _i = 0; _i < top_fe->body->count; _i++) {
                Instruction *_pc = &top_fe->body->code[_i];
                const char *_nm = (_pc->op >= 0 && _pc->op < 256) ? op_names[_pc->op] : "UNKNOWN";
                fprintf(stderr, "%04d: %-15s r0:%d r1:%d r2:%d arg:%d\n", _i, _nm, _pc->r0, _pc->r1, _pc->r2, _pc->arg);
            }
        }
        fflush(stderr);
        abort();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void glow_ensure_veh(void) {
    if (!g_veh_registered) { AddVectoredExceptionHandler(1, glow_veh); g_veh_registered = 1; }
}
#endif

/* Portable signed-64-bit overflow builtins for compilers that lack the
   __builtin_*_overflow intrinsics (e.g. MSVC). GCC/Clang use the natives. */
#if !defined(__GNUC__) && !defined(__clang__)
static inline int glow_add_overflow_i64(int64_t a, int64_t b, int64_t *res) {
    uint64_t ur = (uint64_t)a + (uint64_t)b;
    int64_t r = (int64_t)ur;
    *res = r;
    return (((a ^ r) & (b ^ r)) < 0);
}
static inline int glow_sub_overflow_i64(int64_t a, int64_t b, int64_t *res) {
    uint64_t ur = (uint64_t)a - (uint64_t)b;
    int64_t r = (int64_t)ur;
    *res = r;
    return (((a ^ b) & (a ^ r)) < 0);
}
static inline int glow_mul_overflow_i64(int64_t a, int64_t b, int64_t *res) {
    if (a == 0 || b == 0) { *res = 0; return 0; }
    if ((a == INT64_MIN && b == -1) || (b == INT64_MIN && a == -1)) { *res = INT64_MIN; return 1; }
    int64_t r = (int64_t)((uint64_t)a * (uint64_t)b);
    *res = r;
    return (r / a) != b;
}
#define __builtin_add_overflow glow_add_overflow_i64
#define __builtin_sub_overflow glow_sub_overflow_i64
#define __builtin_mul_overflow glow_mul_overflow_i64
#endif


// VM Thread local Stack and frames
THREAD_LOCAL Value *vm_stack = NULL;
THREAD_LOCAL int vm_stack_size = 0;
THREAD_LOCAL int sp = 0;
THREAD_LOCAL int vm_stack_top = 0;

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
volatile int in_fuzz_timeout = 0;
#endif

/* MAX_CALL_STACK frames, allocated by vm_stack_init. Large per-thread arrays
   live on the heap, not in thread-local storage: a new thread's thread-local
   block is zeroed whole by the thread that creates it, so 4 MB there made
   every pthread_create cost about 1 ms. */
THREAD_LOCAL CallFrame *call_stack;
THREAD_LOCAL int call_stack_ptr = 0;

/* ---- Global interpreter lock -------------------------------------------
   A lock any thread may take while it is free (so a thread whose blocking
   call just returned goes on at once, instead of queueing behind threads
   that are still asleep), plus a switch interval for fairness: a thread
   that has waited GIL_SWITCH_MS sets gil.waiters, and the holder hands
   the lock over at its next poll (a call or a loop back-edge: GLOW_GIL_POLL
   and the JIT's gil poll) and does not take it back until another thread
   has had it. This is CPython's design since 3.2. The FIFO ticket lock used
   before handed over at every poll whenever anyone waited and woke every
   waiter each time: with 8 busy web connections a server ran 4x slower
   than with one.
   Before releasing, a thread records its stack pointer and callee-saved
   registers so the GC (which only ever runs on the thread holding the lock)
   can scan the parked thread's C stack.
   Each interpreter (GlowVM) has its own lock; its fields are in GlowVM.gil. */
#define GIL_SWITCH_MS 1
THREAD_LOCAL GlowThreadCtx glow_thread_ctx;

void glow_thread_ctx_init(void) {
    char *here = GLOW_STACK_POS();
    void *hi = NULL;
#if defined(_WIN32)
    hi = ((NT_TIB*)NtCurrentTeb())->StackBase;
#elif defined(__APPLE__)
    hi = pthread_get_stackaddr_np(pthread_self());
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void *addr; size_t size;
        if (pthread_attr_getstack(&attr, &addr, &size) == 0) hi = (char*)addr + size;
        pthread_attr_destroy(&attr);
    }
#elif defined(__EMSCRIPTEN__)
    hi = (void*)emscripten_stack_get_base();
#endif
    /* Fallback: everything above this frame is the thread's live stack. Give
       it some headroom so caller frames of the entry point are included. */
    if (!hi) hi = here + 4096;
    glow_thread_ctx.stack_hi = hi;
    glow_thread_ctx.stack_lo = here;

    /* Lowest usable stack address. Recursion stops with a recursion error
       once less than a quarter of the stack (at most 1 MB) is left, which
       leaves room for natives called from the deepest frame. */
    char *lo = NULL;
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(here, &mbi, sizeof(mbi))) lo = (char*)mbi.AllocationBase;
#elif defined(__APPLE__)
    lo = (char*)hi - pthread_get_stacksize_np(pthread_self());
#elif defined(__linux__)
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void *addr; size_t size;
        if (pthread_attr_getstack(&attr, &addr, &size) == 0) lo = (char*)addr;
        pthread_attr_destroy(&attr);
    }
#elif defined(__EMSCRIPTEN__)
    lo = (char*)emscripten_stack_get_end();
#endif
    if (!lo || lo >= here) lo = here - 512 * 1024;
    size_t margin = (size_t)((char*)hi - lo) / 4;
    if (margin > 1024 * 1024) margin = 1024 * 1024;
    glow_thread_ctx.stack_limit = lo + margin;
    glow_thread_ctx.compile_limit = lo + margin / 2;
}

#if !defined(_WIN32) && !defined(__APPLE__)
static struct timespec time_after(clockid_t clock, long ms) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return ts;
}
#endif

/* Waits on c for at most ms; nonzero when it timed out. The wait is timed
   on a clock that setting the date does not move, so a clock change can
   neither end it early nor stretch it. */
int glow_cond_timed_wait(pthread_cond_t *c, pthread_mutex_t *m, long ms) {
#ifdef _WIN32
    return !SleepConditionVariableSRW(c, m, (DWORD)ms, 0);
#elif defined(__APPLE__)
    struct timespec rel = { ms / 1000, (ms % 1000) * 1000000L };
    return pthread_cond_timedwait_relative_np(c, m, &rel) != 0;
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 30)
    struct timespec ts = time_after(CLOCK_MONOTONIC, ms);
    return pthread_cond_clockwait(c, m, CLOCK_MONOTONIC, &ts) != 0;
#else
    /* shortcut: without pthread_cond_clockwait (musl, Emscripten) the wait
       is timed on the date clock. A condition variable made with a monotonic
       pthread_condattr would avoid that, but the VM's are static. */
    struct timespec ts = time_after(CLOCK_REALTIME, ms);
    return pthread_cond_timedwait(c, m, &ts) != 0;
#endif
}

/* Takes the lock; gil.mutex is held. */
static void gil_take(GlowVM *vm) {
    vm->gil.waiting++;
    while (vm->gil.locked)
        if (glow_cond_timed_wait(&vm->gil.freed, &vm->gil.mutex, GIL_SWITCH_MS) && vm->gil.locked)
            GLOW_STORE_RELAXED(&vm->gil.waiters, 1);
    vm->gil.waiting--;
    vm->gil.locked = 1;
    vm->gil.switches++;
    /* The new holder gets a full interval before anyone asks again. */
    GLOW_STORE_RELAXED(&vm->gil.waiters, 0);
    pthread_cond_broadcast(&vm->gil.taken);
}

/* A thread is about to run code that may change variables. */
static void gil_note_run(GlowVM *vm) {
    vm->gil.runs++;
    if (vm->gil.idle) pthread_cond_broadcast(&vm->gil.ran);
}

void glow_gil_acquire(void) {
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->gil.mutex);
    gil_take(vm);
    gil_note_run(vm);
    pthread_mutex_unlock(&vm->gil.mutex);
}

/* Takes the lock for a `whenever` monitor to check its condition again, once
   another thread has had it since the last check: until then nothing the
   condition reads can have changed, and the monitor sleeps instead of waking
   the CPU every millisecond. ran: the monitor's own body ran since then. */
void glow_gil_wait_run(int ran) {
    static THREAD_LOCAL unsigned long seen;   /* gil.runs at the last check */
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->gil.mutex);
    if (ran) gil_note_run(vm);
    vm->gil.idle++;
    while (vm->gil.runs == seen) pthread_cond_wait(&vm->gil.ran, &vm->gil.mutex);
    vm->gil.idle--;
    gil_take(vm);
    seen = vm->gil.runs;
    pthread_mutex_unlock(&vm->gil.mutex);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#elif defined(_MSC_VER)
__declspec(noinline)
#endif
void glow_gil_release(void) {
    char *here = GLOW_STACK_POS();
    setjmp(glow_thread_ctx.regs);
    glow_thread_ctx.stack_lo = here;
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->gil.mutex);
    vm->gil.locked = 0;
    pthread_cond_signal(&vm->gil.freed);
    pthread_mutex_unlock(&vm->gil.mutex);
}

/* At a poll, after another thread asked for the lock: hand it over, and
   take it back only once another thread has had it. */
void glow_gil_yield(void) {
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->gil.mutex);
    unsigned long seen = vm->gil.switches;
    pthread_mutex_unlock(&vm->gil.mutex);
    glow_gil_release();
    pthread_mutex_lock(&vm->gil.mutex);
    while (vm->gil.switches == seen && vm->gil.waiting > 0)
        glow_cond_timed_wait(&vm->gil.taken, &vm->gil.mutex, GIL_SWITCH_MS);
    pthread_mutex_unlock(&vm->gil.mutex);
    glow_gil_acquire();
}

/* Spawned-thread bookkeeping so the program (and `threads.join_all()`) can
   wait for every thread of this interpreter to finish. */
int glow_threads_alive(void) { return glow_vm->threads.alive; }

void glow_threads_join_all(void) {
    /* Called with the GIL held; drop it while waiting so the threads can run. */
    GlowVM *vm = glow_vm;
    while (1) {
        pthread_mutex_lock(&vm->threads.done_mutex);
        int alive = vm->threads.alive;
        pthread_mutex_unlock(&vm->threads.done_mutex);
        if (alive == 0) return;
        glow_gil_release();
        pthread_mutex_lock(&vm->threads.done_mutex);
        while (vm->threads.alive == alive) pthread_cond_wait(&vm->threads.done, &vm->threads.done_mutex);
        pthread_mutex_unlock(&vm->threads.done_mutex);
        glow_gil_acquire();
    }
}

/* Values handed to a thread that has not started yet live only in malloc'd
   ThreadData, so they are GC roots (threads.pending) until the thread has
   copied them onto its own VM stack. */
void gc_mark_pending_spawn_roots(void (*mark)(Value)) {
    GlowVM *vm = glow_vm;
    for (int i = 0; i < vm->threads.pending_count; i++) {
        ThreadData *td = vm->threads.pending[i];
        mark(td->callee);
        for (int j = 0; j < td->argc; j++) mark(td->args[j]);
    }
}

static void pending_spawn_remove(ThreadData *td) {
    GlowVM *vm = td->vm;
    for (int i = 0; i < vm->threads.pending_count; i++) {
        if (vm->threads.pending[i] == td) { vm->threads.pending[i] = vm->threads.pending[--vm->threads.pending_count]; return; }
    }
}

THREAD_LOCAL Value pending_exception = 0;
THREAD_LOCAL int has_exception = 0;
THREAD_LOCAL int runtime_error_thrown = 0;
THREAD_LOCAL int glow_quiet_errors = 0;

THREAD_LOCAL int profiling_active = 0;
THREAD_LOCAL int trace_mode = 0;
int next_free_reg = 0;
THREAD_LOCAL StackTrace *exception_stack_trace = NULL;
THREAD_LOCAL const char *error_file = NULL;
THREAD_LOCAL int error_line = 0;
/* Where the error a catch most recently took was raised, kept so that code
   which catches an error only to raise it again (a with block) can report
   it where it happened (see __glow_caught / __glow_rethrow). */
THREAD_LOCAL StackTrace *caught_stack_trace = NULL;
THREAD_LOCAL const char *caught_error_file = NULL;
THREAD_LOCAL int caught_error_line = 0;



void call_stack_push(FuncEntry *fe, Instruction *pc) {
    call_stack[call_stack_ptr].fe = fe;
    call_stack[call_stack_ptr].pc = pc;
    if (__builtin_expect(profiling_active, 0)) glow_prof_enter(fe, call_stack_ptr);
    call_stack_ptr++;
}

void call_stack_pop(void) {
    if (call_stack_ptr > 0) {
        call_stack_ptr--;
        if (__builtin_expect(profiling_active, 0)) glow_prof_leave(call_stack[call_stack_ptr].fe, call_stack_ptr);
    }
}

/* A string's bytes and length. A flat string is read in place; only a rope
   goes through rope_flatten, which is a call. */
static inline const char *str_bytes(Value v, size_t *len) {
    GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    if (!o) { *len = 0; return ""; }
    if (o->type == OBJ_STRING) { *len = (size_t)((GCString*)o)->size; return ((GCString*)o)->chars; }
    *len = rope_length(v);
    return rope_flatten(v);
}

/* Two strings in byte order, which is code point order for UTF-8: -1, 0, 1. */
static inline int str_cmp(Value a, Value b) {
    size_t la, lb;
    const char *sa = str_bytes(a, &la), *sb = str_bytes(b, &lb);
    int c = memcmp(sa, sb, la < lb ? la : lb);
    if (c) return c < 0 ? -1 : 1;
    return (la > lb) - (la < lb);
}

/* Most texts that differ differ in length or in the first byte: no call for those. */
static inline int str_same(Value a, Value b) {
    size_t la, lb;
    if (a == b) return 1;
    const char *sa = str_bytes(a, &la), *sb = str_bytes(b, &lb);
    return la == lb && sa[0] == sb[0] && memcmp(sa, sb, la) == 0;
}

static int string_equal_simd(const char *s1, size_t l1, const char *s2, size_t l2) {
    if (s1 == s2) return 1;
    if (!s1 || !s2) return 0;
    if (l1 != l2) return 0;
    /* memcmp is vectorised by the C runtime for the running CPU. */
    return memcmp(s1, s2, l1) == 0;
}

/* Frozen, GC-rooted canonical strings for OP_CONST_STRING. The same literal
   string is shared instead of re-allocating a fresh GCString on every load.
   Keyed by the interned char* in pc->ptr (stable for the process lifetime),
   so pc->ptr keeps its original meaning and the JIT is unaffected. An open-
   addressed pointer hash keeps each load O(1). */

static inline uint32_t const_cache_hash(const char *s) {
    uint64_t x = (uint64_t)(uintptr_t)s;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (uint32_t)x;
}

static void const_cache_grow(GlowVM *vm) {
    uint32_t ncap = vm->const_cap ? vm->const_cap * 2 : 256;
    const char **nk = calloc(ncap, sizeof(const char*));
    Value *nv = calloc(ncap, sizeof(Value));
    for (uint32_t i = 0; i < vm->const_cap; i++) {
        if (!vm->const_keys[i]) continue;
        uint32_t j = const_cache_hash(vm->const_keys[i]) & (ncap - 1);
        while (nk[j]) j = (j + 1) & (ncap - 1);
        nk[j] = vm->const_keys[i]; nv[j] = vm->const_vals[i];
    }
    free(vm->const_keys); free(vm->const_vals);
    vm->const_keys = nk; vm->const_vals = nv; vm->const_cap = ncap;
}

static Value vm_get_const_string(const char *s) {
    GlowVM *vm = glow_vm;
    if (vm->const_cap) {
        uint32_t j = const_cache_hash(s) & (vm->const_cap - 1);
        while (vm->const_keys[j]) {
            if (vm->const_keys[j] == s) return vm->const_vals[j];
            j = (j + 1) & (vm->const_cap - 1);
        }
    }
    Value v = value_string_copy(s);
    gc_register_constant_root(v);
    if ((vm->const_len + 1) * 2 > vm->const_cap) const_cache_grow(vm);
    uint32_t j = const_cache_hash(s) & (vm->const_cap - 1);
    while (vm->const_keys[j]) j = (j + 1) & (vm->const_cap - 1);
    vm->const_keys[j] = s;
    vm->const_vals[j] = v;
    vm->const_len++;
    return v;
}

/* The character of len bytes at s, as text. An ASCII character is the same
   object as its literal, so reading a text by character allocates nothing. */
Value value_char(const char *s, size_t len) {
    unsigned char c = (unsigned char)s[0];
    if (c == 0 || c >= 0x80) return value_string_copy_len(s, len);
    Value *shared = &glow_vm->ascii_chars[c];
    if (!*shared) {
        char text[2] = { (char)c, 0 };
        *shared = vm_get_const_string(intern_string(text));
    }
    return *shared;
}

Value glow_number_key_new(int64_t n) {
    char text[GLOW_INT_TEXT];
    glow_int_to_text(n, text);
    Value v = vm_get_const_string(intern_string(text));
    glow_string_key_hash(v);   /* kept in it */
    return glow_vm->number_keys[n] = v;
}

/* Forward declarations for the numeric-tower helpers defined below (used by
   val_eq / comparisons which appear earlier in this file). */
static inline int value_exact_int64(Value v, int64_t *out);
static inline int is_inexact_double(Value v);
static inline BigInt* value_to_bigint(Value v);
static inline int value_cmp(Value a, Value b);

/* The pairs of lists and dicts a walk has met, as a hash set. */
typedef struct { Value *slots; size_t cap, len; } PairSet;
/* Where a pair is in slots, or where it belongs. */
static size_t pair_slot(const Value *slots, size_t cap, Value a, Value b) {
    size_t i = ((a * 0x9E3779B97F4A7C15ull ^ b) * 0x9E3779B97F4A7C15ull >> 32) & (cap - 1);
    while (slots[2 * i] && (slots[2 * i] != a || slots[2 * i + 1] != b)) i = (i + 1) & (cap - 1);
    return 2 * i;
}
static int pair_add(PairSet *s, Value a, Value b) {       /* 0: it was there already */
    if (s->len * 2 >= s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 1024;
        Value *slots = calloc(cap, 2 * sizeof(Value));
        if (!slots) { fprintf(stderr, "Fatal: out of memory (comparing)\n"); abort(); }
        for (size_t i = 0; i < 2 * s->cap; i += 2) {
            if (!s->slots[i]) continue;
            size_t j = pair_slot(slots, cap, s->slots[i], s->slots[i + 1]);
            slots[j] = s->slots[i]; slots[j + 1] = s->slots[i + 1];
        }
        free(s->slots);
        s->slots = slots; s->cap = cap;
    }
    size_t i = pair_slot(s->slots, s->cap, a, b);
    if (s->slots[i]) return 0;
    s->slots[i] = a; s->slots[i + 1] = b;
    s->len++;
    return 1;
}
/* Finds the first items that differ in two lists, or two dicts, nested more
   than EQ_LEVELS deep, and puts them in *a and *b; returns 0 when there are
   none. With `ordered` (for <) a longer list differs only after its common
   items, and the two lengths take the place of the items.
   It keeps its own stack, so nesting cannot use up the C stack, and looks at
   each pair once, so it ends for lists that contain themselves. Once is
   enough: a difference in the pair would have ended the walk. */
#define EQ_LEVELS 200
static GLOW_NOINLINE int first_difference(Value *a, Value *b, int ordered) {
    typedef struct { Value a, b; int i; } Level;
    Level *up = NULL;                                       /* the levels above this one */
    int cap = 0, n = 0, i = 0, found = 0;
    PairSet seen = { NULL, 0, 0 };
    Value la = *a, lb = *b, x = la, y = lb;
    for (;;) {
        List *p = NULL, *q = NULL;
        Dict *d = NULL, *e = NULL;
        int inner = 0, end;
        if (GET_TYPE(la) == VAL_LIST) {
            p = AS_LIST(la); q = AS_LIST(lb);
            if (p->size != q->size && !ordered) { found = 1; break; }
            end = p->size < q->size ? p->size : q->size;
        } else {
            d = AS_DICT(la); e = AS_DICT(lb);
            if (d->size != e->size) { found = 1; break; }
            end = d->capacity;
        }
        for (; i < end && !found && !inner; i++) {
            if (p) { x = p->items[i]; y = q->items[i]; }
            else {
                if (GET_TYPE(d->keys[i]) == VAL_NONE) continue;
                int j = dict_get_idx_v(e, d->keys[i]);
                if (j < 0) { found = 1; break; }
                x = d->values[i]; y = e->values[j];
            }
            if (x != y && GET_TYPE(x) == GET_TYPE(y) && (GET_TYPE(x) == VAL_LIST || (GET_TYPE(x) == VAL_DICT && !ordered)))
                inner = pair_add(&seen, x, y);
            else found = !val_eq(x, y);
        }
        if (p && !found && !inner && p->size != q->size) { found = 1; x = value_int(p->size); y = value_int(q->size); }
        if (found) break;
        if (inner) {
            if (n == cap) {
                cap = cap ? cap * 2 : 1024;
                up = realloc(up, (size_t)cap * sizeof *up);
                if (!up) { fprintf(stderr, "Fatal: out of memory (comparing)\n"); abort(); }
            }
            up[n++] = (Level){ la, lb, i };
            la = x; lb = y; i = 0;
        } else {
            if (n == 0) break;
            la = up[--n].a; lb = up[n].b; i = up[n].i;
        }
    }
    free(up);
    free(seen.slots);
    *a = x; *b = y;
    return found;
}

/* Set when the last lists or dicts compared were nested more than EQ_LEVELS deep. */
static THREAD_LOCAL int eq_deep = 0;
int val_eq(Value a, Value b) {
    /* Every NaN is CANON_NAN, and a NaN equals nothing, not even itself. */
    if (a == b) return a != CANON_NAN;
    if (IS_FLOAT_BITS(a) && IS_FLOAT_BITS(b)) return AS_FLOAT(a) == AS_FLOAT(b);
    if (is_bigint(a) || is_bigint(b)) {
        int64_t ia, ib;
        if (value_exact_int64(a, &ia) && value_exact_int64(b, &ib)) return ia == ib;
        if (is_bigint(a) && is_bigint(b)) return bigint_cmp(AS_BIGINT(a), AS_BIGINT(b)) == 0;
        /* A big int equals a double only when the double is that exact
           whole number (2 ** 64 == 18446744073709551616.0). */
        Value f = is_bigint(a) ? b : a;
        if (GET_TYPE(f) != VAL_FLOAT || !isfinite(AS_FLOAT(f)) || AS_FLOAT(f) != floor(AS_FLOAT(f))) return 0;
        return bigint_cmp(value_to_bigint(a), value_to_bigint(b)) == 0;
    }
    uint64_t ta = IS_FLOAT_BITS(a) ? VAL_FLOAT : ((a) & MASK_TYPE) >> 48;
    uint64_t tb = IS_FLOAT_BITS(b) ? VAL_FLOAT : ((b) & MASK_TYPE) >> 48;
    if (ta == VAL_INT && tb == VAL_FLOAT) return (double)AS_INT(a) == AS_FLOAT(b);
    if (ta == VAL_FLOAT && tb == VAL_INT) return AS_FLOAT(a) == (double)AS_INT(b);
    if (ta == VAL_STRING && tb == VAL_STRING) {
        size_t l1, l2;
        const char *s1 = str_bytes(a, &l1), *s2 = str_bytes(b, &l2);
        return string_equal_simd(s1, l1, s2, l2);
    }
    /* Lists and dicts compare by contents ([1, 2] == [1, 2]). Past EQ_LEVELS
       every level returns, and the first one starts over with first_difference. */
    static THREAD_LOCAL int eq_depth = 0;
    if (eq_depth > EQ_LEVELS) { eq_deep = 1; return 0; }
    if (is_set(a) && is_set(b)) return glow_set_eq(a, b);
    if (ta == VAL_LIST && tb == VAL_LIST) {
        List *la = AS_LIST(a), *lb = AS_LIST(b);
        if (la->size != lb->size) return 0;
        if (!eq_depth++) eq_deep = 0;
        int same = 1;
        for (int i = 0; i < la->size && same; i++) {
            Value x = la->items[i], y = lb->items[i];
            same = (x == y && x != CANON_NAN) || val_eq(x, y);   /* most are the same bits: no call */
        }
        if (!--eq_depth && eq_deep) return !first_difference(&a, &b, 0);
        return same;
    }
    if (ta == VAL_DICT && tb == VAL_DICT) {
        Dict *da = AS_DICT(a), *db = AS_DICT(b);
        if (da->size != db->size) return 0;
        if (!eq_depth++) eq_deep = 0;
        int same = 1;
        for (int i = 0; i < da->capacity && same; i++) {
            if (GET_TYPE(da->keys[i]) == VAL_NONE) continue;
            int j = dict_get_idx_v(db, da->keys[i]);
            same = (j >= 0) && val_eq(da->values[i], db->values[j]);
        }
        if (!--eq_depth && eq_deep) return !first_difference(&a, &b, 0);
        return same;
    }
    return 0;
}



int value_truthy(Value v) {
    if ((v & ~(Value)1) == value_bool(0)) return (int)(v & 1);   /* first: conditions are mostly bools */
    if (IS_FLOAT_BITS(v)) return AS_FLOAT(v) != 0.0;
    uint64_t type = (v & MASK_TYPE) >> 48;
    if (type == VAL_INT) return AS_INT(v) != 0;
    if (type == VAL_STRING) return rope_length(v) > 0;
    if (type == VAL_LIST) return AS_LIST(v) && AS_LIST(v)->size > 0;
    if (type == VAL_DICT) return AS_DICT(v) && AS_DICT(v)->size > 0;
    if (type != VAL_OBJECT || !(v & MASK_PAYLOAD)) return 0;
    switch (GET_OBJ_TYPE(v)) {
        case OBJ_SET: return AS_SET(v)->size > 0;
        case OBJ_BUFFER: return AS_BUFFER(v)->count > 0;
        case OBJ_PACKED_ARRAY: return AS_PACKED_ARRAY(v)->size > 0;
        case OBJ_BIGINT: return AS_BIGINT(v)->nlimbs > 1 || AS_BIGINT(v)->limbs[0] != 0;
        default: return 1;
    }
}

/* ---- Numeric tower (stage 1): keep exact integers inline when they fit the
   48-bit payload, otherwise promote to a double. Never truncates. ---- */
static inline Value num_from_double(double r) {
    if (isfinite(r) && r == floor(r) && fabs(r) < 9.0e18) {
        int64_t i = (int64_t)r;
        if (fits_int48(i)) return value_int(i);
    }
    return value_float(r);
}
static inline int64_t num_payload_int(Value v) {
    return (int64_t)((v & MASK_PAYLOAD) << 16) >> 16;
}
/* 2^53: the largest integer a double represents exactly. Beyond this we keep
   the value exact with a heap big-int instead of an (inexact) double. */
#define INT53_MAX ((int64_t)9007199254740992LL)

/* Is v an exact integer that fits in int64 (inline int, small bigint, or
   integer-valued double)? */
static inline int value_exact_int64(Value v, int64_t *out) {
    if (GET_TYPE(v) == VAL_INT) { *out = num_payload_int(v); return 1; }
    if (is_bigint(v)) return bigint_fits_int64(AS_BIGINT(v), out);
    if (GET_TYPE(v) == VAL_FLOAT) {
        double d = AS_FLOAT(v);
        if (isfinite(d) && d == floor(d) && fabs(d) < 9.2233720368547758e18)
            { *out = (int64_t)d; return 1; }
    }
    return 0;
}
/* A double that is not exactly an int64: it has a fraction, is NaN or
   infinite, or is too big (|d| >= 2^63). Arithmetic with one is done in
   doubles; converting it to an int64 (as the big-int path used to) gave
   garbage such as 1e300 * 2 == -18446744073709551616. */
static inline int is_inexact_double(Value v) {
    int64_t i;
    return GET_TYPE(v) == VAL_FLOAT && !value_exact_int64(v, &i);
}
/* The exact big integer equal to a finite whole double: its 53-bit
   mantissa times a power of two. */
static BigInt* bigint_from_whole_double(double d) {
    int e;
    double frac = frexp(d, &e);              /* d = frac * 2^e, 0.5 <= |frac| < 1 */
    BigInt *r = bigint_from_int64((int64_t)ldexp(frac, 53));
    e -= 53;
    if (e < 0) return bigint_from_int64((int64_t)d); /* small: already exact */
    BigInt *two62 = bigint_from_int64((int64_t)1 << 62);
    while (e >= 62) { r = bigint_mul(r, two62); e -= 62; }
    if (e > 0) r = bigint_mul(r, bigint_from_int64((int64_t)1 << e));
    return r;
}
/* Only reached for big ints and whole numbers (doubles included). */
static inline BigInt* value_to_bigint(Value v) {
    if (is_bigint(v)) return AS_BIGINT(v);
    int64_t i;
    if (value_exact_int64(v, &i)) return bigint_from_int64(i);
    return bigint_from_whole_double(trunc(val_to_double(v)));
}
/* Exact three-way comparison of two values (int/bigint vs double). */
int glow_value_cmp(Value a, Value b);
/* Can a and b be ordered with < and >? Numbers (and booleans) with numbers,
   strings with strings, lists with lists. */
static int values_comparable(Value a, Value b) {
    ValueType ta = GET_TYPE(a), tb = GET_TYPE(b);
    int na = ta == VAL_INT || ta == VAL_FLOAT || ta == VAL_BOOL || is_bigint(a);
    int nb = tb == VAL_INT || tb == VAL_FLOAT || tb == VAL_BOOL || is_bigint(b);
    if (na && nb) return 1;
    if (ta == VAL_STRING && tb == VAL_STRING) return 1;
    if (ta == VAL_LIST && tb == VAL_LIST) return 1;
    return 0;
}
int glow_values_comparable(Value a, Value b) { return values_comparable(a, b); }
/* Lists are ordered by their first items that differ, which may be lists too,
   or by length if one list ends first. 0 also for lists that cannot be
   ordered. */
static GLOW_NOINLINE int deep_list_cmp(Value a, Value b) {
    return first_difference(&a, &b, 1) && values_comparable(a, b) ? value_cmp(a, b) : 0;
}
static GLOW_NOINLINE int list_cmp(Value a, Value b) {
    do {
        List *x = AS_LIST(a), *y = AS_LIST(b);
        int n = x->size < y->size ? x->size : y->size, i = 0;
        eq_deep = 0;
        while (i < n && ((x->items[i] == y->items[i] && x->items[i] != CANON_NAN) || val_eq(x->items[i], y->items[i]))) i++;
        if (eq_deep) return deep_list_cmp(a, b);
        a = i < n ? x->items[i] : value_int(x->size);
        b = i < n ? y->items[i] : value_int(y->size);
        if (!values_comparable(a, b)) return 0;
    } while (GET_TYPE(a) == VAL_LIST);
    return value_cmp(a, b);
}
static GLOW_NOINLINE int number_cmp(Value a, Value b) {
    int64_t ia, ib;
    if (GET_TYPE(a) == VAL_BOOL) a = value_int(AS_BOOL(a));
    if (GET_TYPE(b) == VAL_BOOL) b = value_int(AS_BOOL(b));
    if (value_exact_int64(a, &ia) && value_exact_int64(b, &ib))
        return (ia > ib) ? 1 : (ia < ib) ? -1 : 0;
    if ((is_bigint(a) || is_bigint(b)) &&
        !(GET_TYPE(a) == VAL_FLOAT && !isfinite(AS_FLOAT(a))) &&
        !(GET_TYPE(b) == VAL_FLOAT && !isfinite(AS_FLOAT(b))))
        return bigint_cmp(value_to_bigint(a), value_to_bigint(b));
    double da = val_to_double(a), db = val_to_double(b);
    return (da > db) ? 1 : (da < db) ? -1 : 0;
}
/* Deep lists and the other numbers are compared in functions of their own, so
   that comparing two small integers, texts or lists needs no stack. */
static inline int value_cmp(Value a, Value b) {
    if (GET_TYPE(a) == VAL_STRING && GET_TYPE(b) == VAL_STRING) return str_cmp(a, b);
    if (GET_TYPE(a) == VAL_LIST && GET_TYPE(b) == VAL_LIST) return list_cmp(a, b);
    if (IS_INT(a) && IS_INT(b)) {
        int64_t ia = num_payload_int(a), ib = num_payload_int(b);
        return (ia > ib) - (ia < ib);
    }
    return number_cmp(a, b);
}
/* <= and >= are false when either side is NaN (value_cmp says "equal" for
   values it cannot order). */
static inline int either_nan(Value a, Value b) { return a == CANON_NAN || b == CANON_NAN; }
/* Ordering used by sorted(), min() and max(). */
int glow_value_cmp(Value a, Value b) { return value_cmp(a, b); }
/* For sets, which file equal numbers under one hash. */
int glow_exact_int64(Value v, int64_t *out) { return value_exact_int64(v, out); }
BigInt *glow_to_bigint(Value v) { return value_to_bigint(v); }

/* A BigInt result as the smallest value that holds it. */
static Value bigint_result(BigInt *b) {
    if (b->nlimbs <= 2) {
        uint64_t m = b->limbs[0] | (b->nlimbs == 2 ? (uint64_t)b->limbs[1] << 32 : 0);
        if (m <= (uint64_t)INT48_MAX) return value_int(b->neg ? -(int64_t)m : (int64_t)m);
    }
    return value_bigint(b);
}

// Numeric tower: inline int (48-bit) -> double (exact to 2^53) -> heap big-int
// (exact beyond 2^53).
static inline Value num_add(Value a, Value b) {
    int64_t ia, ib;
    if (value_exact_int64(a, &ia) && value_exact_int64(b, &ib)) {
        int64_t r;
        if (__builtin_add_overflow(ia, ib, &r))
            return value_bigint(bigint_add(bigint_from_int64(ia), bigint_from_int64(ib)));
        if (r >= (int64_t)INT48_MIN && r <= (int64_t)INT48_MAX) return value_int(r);
        if (r >= -INT53_MAX && r <= INT53_MAX) return value_float((double)r);
        return value_bigint(bigint_from_int64(r));
    }
    if (is_inexact_double(a) || is_inexact_double(b))
        return num_from_double(val_to_double(a) + val_to_double(b));
    return bigint_result(bigint_add(value_to_bigint(a), value_to_bigint(b)));
}
static inline Value num_sub(Value a, Value b) {
    int64_t ia, ib;
    if (value_exact_int64(a, &ia) && value_exact_int64(b, &ib)) {
        int64_t r;
        if (__builtin_sub_overflow(ia, ib, &r))
            return value_bigint(bigint_sub(bigint_from_int64(ia), bigint_from_int64(ib)));
        if (r >= (int64_t)INT48_MIN && r <= (int64_t)INT48_MAX) return value_int(r);
        if (r >= -INT53_MAX && r <= INT53_MAX) return value_float((double)r);
        return value_bigint(bigint_from_int64(r));
    }
    if (is_inexact_double(a) || is_inexact_double(b))
        return num_from_double(val_to_double(a) - val_to_double(b));
    return bigint_result(bigint_sub(value_to_bigint(a), value_to_bigint(b)));
}
static inline Value num_mul(Value a, Value b) {
    int64_t ia, ib;
    if (value_exact_int64(a, &ia) && value_exact_int64(b, &ib)) {
        int64_t r;
        if (__builtin_mul_overflow(ia, ib, &r))
            return value_bigint(bigint_mul(bigint_from_int64(ia), bigint_from_int64(ib)));
        if (r >= (int64_t)INT48_MIN && r <= (int64_t)INT48_MAX) return value_int(r);
        if (r >= -INT53_MAX && r <= INT53_MAX) return value_float((double)r);
        return value_bigint(bigint_from_int64(r));
    }
    if (is_inexact_double(a) || is_inexact_double(b))
        return num_from_double(val_to_double(a) * val_to_double(b));
    return bigint_result(bigint_mul(value_to_bigint(a), value_to_bigint(b)));
}
static inline Value num_div(Value a, Value b) {
    /* Whole numbers a double cannot hold are not rounded before the division. */
    if ((is_bigint(a) || is_bigint(b)) && !is_inexact_double(a) && !is_inexact_double(b))
        return num_from_double(bigint_divide(value_to_bigint(a), value_to_bigint(b)));
    return num_from_double(val_to_double(a) / val_to_double(b));
}
/* `a ** b`: exact for integer bases and non-negative integer exponents
   (repeated squaring through the numeric tower, so 2 ** 100 is a big
   integer) while the result has at most 2 ** 24 bits, which
   takes about a second; otherwise floating point. */
static int pow_divides_by_zero(Value a, Value b) { return val_to_double(a) == 0.0 && val_to_double(b) < 0.0; }
static Value num_pow(Value a, Value b) {
    int64_t base, e;
    int small_a = value_exact_int64(a, &base);
    if ((small_a || is_bigint(a)) && value_exact_int64(b, &e) && e >= 0) {
        if (small_a && (base == 0 || base == 1)) return value_int(e == 0 ? 1 : base);
        if (small_a && base == -1) return value_int((e & 1) ? -1 : 1);
        int exact = small_a && e <= 65536;
        if (!exact) {
            int64_t bits = small_a ? 64 - __builtin_clzll(base < 0 ? 0 - (uint64_t)base : (uint64_t)base) : (int64_t)AS_BIGINT(a)->nlimbs * 32;
            exact = e <= ((int64_t)1 << 24) / bits;
        }
        if (exact) {
            Value result = value_int(1), sq = a;
            while (e > 0) {
                if (e & 1) result = num_mul(result, sq);
                e >>= 1;
                if (e) sq = num_mul(sq, sq);
            }
            return result;
        }
    }
    return num_from_double(pow(val_to_double(a), val_to_double(b)));
}

static inline int is_numeric(Value v) {
    ValueType t = GET_TYPE(v);
    return t == VAL_INT || t == VAL_FLOAT || is_bigint(v);
}

/* Arithmetic on values that are not numbers raises an error instead of
   treating them as 0 (`none * 2` used to give 0). */
static void arith_type_error(const char *op, Value a, Value b) {
    Value ta = native_type(1, &a), tb = native_type(1, &b);
    char msg[160];
    snprintf(msg, sizeof(msg), "Cannot apply '%s' to %s and %s", op, AS_STRING(ta), AS_STRING(tb));
    pending_exception = value_string_copy(msg);
    has_exception = 1;
}

static void compare_type_error(const char *op, Value a, Value b) {
    Value ta = native_type(1, &a), tb = native_type(1, &b);
    char msg[160];
    snprintf(msg, sizeof(msg), "Cannot compare %s and %s with '%s'", AS_STRING(ta), AS_STRING(tb), op);
    pending_exception = value_string_copy(msg);
    has_exception = 1;
}

/* `text * n` and `list * n` repeat the sequence; returns 0 when a and b are
   not a sequence and an integer. */
static int seq_repeat(Value a, Value b, Value *out) {
    int64_t n;
    Value seq = a, times = b;
    if (GET_TYPE(b) == VAL_STRING || GET_TYPE(b) == VAL_LIST) { seq = b; times = a; }
    if ((GET_TYPE(seq) != VAL_STRING && GET_TYPE(seq) != VAL_LIST) || (GET_TYPE(times) != VAL_INT && !is_bigint(times))) return 0;
    if (!value_exact_int64(times, &n)) n = value_cmp(times, value_int(0)) < 0 ? 0 : INT64_MAX;
    if (n < 0 || (GET_TYPE(seq) == VAL_STRING ? rope_length(seq) : (size_t)AS_LIST(seq)->size) == 0) n = 0;
    if (GET_TYPE(seq) == VAL_STRING) {
        size_t len = rope_length(seq);
        if (len && (uint64_t)n > (size_t)0x7fffffff / len) { pending_exception = value_string_copy("Repeated string is too long"); has_exception = 1; *out = value_none(); return 1; }
        const char *src = AS_STRING(seq);
        char *buf;
        *out = value_string_alloc(len * (size_t)n, &buf);
        if (!buf) return 1;
        for (int64_t i = 0; i < n; i++) memcpy(buf + (size_t)i * len, src, len);
    } else {
        List *src = AS_LIST(seq);
        if (src->size && (uint64_t)n > (uint64_t)0x7fffffff / (uint64_t)src->size) { pending_exception = value_string_copy("Repeated list is too long"); has_exception = 1; *out = value_none(); return 1; }
        int count = src->size;
        List *l = list_new((int)(count * n) + 1);
        Value lv = value_list(l);
        if (!l->items) { *out = value_none(); return 1; }
        for (int64_t i = 0; i < n; i++) for (int j = 0; j < count; j++) list_push(l, src->items[j]);
        *out = lv;
    }
    return 1;
}

/* Floor modulo, like Python: the result has the sign of the divisor
   (-7 % 3 == 2). Exact for integers. */
/* Is v a whole number for // and %: an int, a big int, or one of the size
   between them that num_add and the others keep in a double? */
static int is_whole_operand(Value v) {
    int64_t i;
    if (GET_TYPE(v) == VAL_FLOAT) return value_exact_int64(v, &i) && !fits_int48(i) && i >= -INT53_MAX && i <= INT53_MAX;
    return GET_TYPE(v) == VAL_INT || is_bigint(v);
}
/* Must a // b or a % b be worked out in big integers? */
static int needs_bigint(Value a, Value b) {
    return (is_bigint(a) || is_bigint(b)) && is_whole_operand(a) && is_whole_operand(b);
}
/* a // b: the largest whole number not above a / b (-7 // 2 is -4).
   Exact for integers of any size; for floats, floor(a / b). */
int glow_compiling_module = 0;

static Value glow_floordiv(Value a, Value b) {
    if (IS_INT(a) && IS_INT(b) && AS_INT(b) > 0) {   /* the usual case; the result always fits */
        int64_t x = AS_INT(a), y = AS_INT(b), q = x / y;
        return value_int(q - (q * y > x));
    }
    if (!is_numeric(a) || !is_numeric(b)) {
        char msg[160];
        snprintf(msg, sizeof msg, "Cannot apply '//' to %s and %s", glow_type_name(a), glow_type_name(b));
        pending_exception = value_string_copy(msg); has_exception = 1; return value_none();
    }
    int64_t ia, ib;
    if (is_bigint(b) ? value_exact_int64(b, &ib) && ib == 0 : val_to_double(b) == 0.0) {
        pending_exception = value_string_copy("Division by zero"); has_exception = 1; return value_none();
    }
    if (value_exact_int64(a, &ia) && value_exact_int64(b, &ib) && GET_TYPE(a) != VAL_FLOAT && GET_TYPE(b) != VAL_FLOAT) {
        if (!(ia == INT64_MIN && ib == -1)) {
            int64_t q = ia / ib;
            if ((ia % ib != 0) && ((ia < 0) != (ib < 0))) q--;
            if (q >= (int64_t)INT48_MIN && q <= (int64_t)INT48_MAX) return value_int(q);
            return value_bigint(bigint_from_int64(q));
        }
    }
    if (needs_bigint(a, b)) {
        BigInt *q;
        bigint_floor_divmod(value_to_bigint(a), value_to_bigint(b), &q, NULL);
        return bigint_result(q);
    }
    /* Floats, the way Python does it: through the remainder, so that
       (a // b) * b + a % b == a holds. A plain floor(a / b) can be off by
       one when the division rounds up (0.5 // 0.1 is 4, not 5). */
    double x = val_to_double(a), y = val_to_double(b);
    double mod = fmod(x, y);
    double div = (x - mod) / y;
    if (mod != 0.0 && ((y < 0) != (mod < 0))) div -= 1.0;
    double q;
    if (div != 0.0) {
        q = floor(div);
        if (div - q > 0.5) q += 1.0;
    } else {
        q = copysign(0.0, x / y);
    }
    return num_from_double(q);
}

/* ---- Bitwise operators: & | ^ << >> ~ ----
   On whole numbers of any size, with Python's rules: a negative number acts
   as two's complement with endless sign bits, x >> n rounds down
   (-5 >> 1 is -3), and x << n never overflows (it grows into a big int).
   An operand must be what type() calls "int": an inline int, a big int, or
   a whole number past 2^47 that the numeric tower keeps as an exact double.
   Anything else (floats, bools, text) raises an error. */
static int bit_int_operand(Value v) {
    if (GET_TYPE(v) == VAL_INT || is_bigint(v)) return 1;
    return GET_TYPE(v) == VAL_FLOAT && strcmp(glow_type_name(v), "int") == 0;
}
/* An int64 result in the numeric tower's form, as num_add makes it. */
static Value int64_result(int64_t r) {
    if (r >= (int64_t)INT48_MIN && r <= (int64_t)INT48_MAX) return value_int(r);
    if (r >= -INT53_MAX && r <= INT53_MAX) return value_float((double)r);
    return value_bigint(bigint_from_int64(r));
}
static Value glow_bitop(Value a, Value b, char op) {
    char name[2] = { op, 0 };
    if (is_set(a) && is_set(b)) return glow_set_op(a, b, op);   /* union, intersection, symmetric difference */
    if (!bit_int_operand(a) || !bit_int_operand(b)) { arith_type_error(name, a, b); return value_none(); }
    int64_t x, y;
    if (value_exact_int64(a, &x) && value_exact_int64(b, &y))
        return int64_result(op == '&' ? (x & y) : op == '|' ? (x | y) : (x ^ y));
    return bigint_result(bigint_bitop(value_to_bigint(a), value_to_bigint(b), op));
}
/* The largest shift accepted: 2 ** 26 bits is an 8 MB number. */
#define GLOW_MAX_SHIFT ((int64_t)1 << 26)
static Value glow_shift(Value a, Value b, int left) {
    const char *name = left ? "<<" : ">>";
    if (!bit_int_operand(a) || !bit_int_operand(b)) { arith_type_error(name, a, b); return value_none(); }
    int64_t x, n;
    int small_x = value_exact_int64(a, &x);
    int small_n = value_exact_int64(b, &n);
    if ((small_n && n < 0) || (!small_n && AS_BIGINT(b)->neg)) {
        pending_exception = value_string_copy("Negative shift count"); has_exception = 1; return value_none();
    }
    if (small_x && x == 0) return value_int(0);
    if (!left) {
        if (!small_n || n >= 64) {
            /* Every bit shifted out: what is left is the sign. */
            int neg = small_x ? x < 0 : AS_BIGINT(a)->neg;
            if (small_x || !small_n || n / 32 >= AS_BIGINT(a)->nlimbs) return value_int(neg ? -1 : 0);
        } else if (small_x) {
            return int64_result(x < 0 ? ~(~x >> n) : (x >> n));
        }
        BigInt *q;
        bigint_floor_divmod(value_to_bigint(a), bigint_pow2(n), &q, NULL);
        return bigint_result(q);
    }
    if (!small_n || n > GLOW_MAX_SHIFT) {
        pending_exception = value_string_copy("Shift count too large"); has_exception = 1; return value_none();
    }
    if (small_x && n < 63 && (x >= 0 ? x <= (INT64_MAX >> n) : x >= (INT64_MIN >> n)))
        return int64_result((int64_t)((uint64_t)x << n));
    return bigint_result(bigint_mul(value_to_bigint(a), bigint_pow2(n)));
}
static Value glow_bitnot(Value v) {
    if (GET_TYPE(v) == VAL_INT) return value_int(~AS_INT(v));   /* ~x == -x - 1 stays in range */
    int64_t x;
    if (bit_int_operand(v) && value_exact_int64(v, &x)) return int64_result(~x);
    if (is_bigint(v)) return bigint_result(bigint_sub(bigint_negate(AS_BIGINT(v)), bigint_from_int64(1)));
    Value t = native_type(1, &v); char msg[96];
    snprintf(msg, sizeof(msg), "Cannot apply '~' to %s", AS_STRING(t));
    pending_exception = value_string_copy(msg); has_exception = 1;
    return value_none();
}

/* x << n and x >> n, with the common small cases inline. */
static inline Value glow_shl_value(Value a, Value b) {
    if (IS_INT(a) && IS_INT(b)) {
        int64_t x = AS_INT(a), n = AS_INT(b);
        if (n >= 0 && n < 48 && (x >= 0 ? x <= (INT48_MAX >> n) : x >= (INT48_MIN >> n)))
            return value_int((int64_t)((uint64_t)x << n));
    }
    return glow_shift(a, b, 1);
}
static inline Value glow_shr_value(Value a, Value b) {
    if (IS_INT(a) && IS_INT(b)) {
        int64_t x = AS_INT(a), n = AS_INT(b);
        if (n >= 0) return value_int(n >= 63 ? (x < 0 ? -1 : 0) : (x < 0 ? ~(~x >> n) : (x >> n)));
    }
    return glow_shift(a, b, 0);
}
/* The JIT's helpers: an error becomes a deopt, and the interpreter then
   runs the instruction again and raises it. */
static Value jit_bit_result(Value r) {
    if (has_exception) { has_exception = 0; pending_exception = value_none(); return VAL_DEOPT_SENTINEL; }
    return r;
}
Value jit_bitand_helper(Value a, Value b) { return IS_INT(a) && IS_INT(b) ? value_int(AS_INT(a) & AS_INT(b)) : jit_bit_result(glow_bitop(a, b, '&')); }
Value jit_bitor_helper(Value a, Value b)  { return IS_INT(a) && IS_INT(b) ? value_int(AS_INT(a) | AS_INT(b)) : jit_bit_result(glow_bitop(a, b, '|')); }
Value jit_bitxor_helper(Value a, Value b) { return IS_INT(a) && IS_INT(b) ? value_int(AS_INT(a) ^ AS_INT(b)) : jit_bit_result(glow_bitop(a, b, '^')); }
Value jit_shl_helper(Value a, Value b)    { return jit_bit_result(glow_shl_value(a, b)); }
Value jit_shr_helper(Value a, Value b)    { return jit_bit_result(glow_shr_value(a, b)); }
Value jit_floordiv_helper(Value a, Value b) { return jit_bit_result(glow_floordiv(a, b)); }
Value jit_bitnot_helper(Value v)          { return IS_INT(v) ? value_int(~AS_INT(v)) : jit_bit_result(glow_bitnot(v)); }

/* let a, b = value: value must be a list of exactly n items (OP_CHECK_UNPACK). */
static void unpack_error(Value v, int64_t n) {
    char msg[160];
    if (GET_TYPE(v) == VAL_LIST) {
        int64_t size = AS_LIST(v)->size;
        snprintf(msg, sizeof msg, "Cannot unpack %lld item%s into %lld names", (long long)size, size == 1 ? "" : "s", (long long)n);
    } else {
        snprintf(msg, sizeof msg, "Cannot unpack %s into %lld names: it needs a list", glow_type_name(v), (long long)n);
    }
    pending_exception = value_string_copy(msg); has_exception = 1;
}
/* In compiled code: a wrong value goes back to the interpreter, which raises. */
Value jit_check_unpack(Value v, int64_t n) {
    return GET_TYPE(v) == VAL_LIST && AS_LIST(v)->size == n ? v : VAL_DEOPT_SENTINEL;
}

/* let a, ...rest, z = value: a list with the items rearranged so that item r
   is the list of what a and z leave. */
Value native_glow_unpack(int argc, Value *args) {
    if (argc < 3) return value_none();
    Value v = args[0];
    int64_t n = AS_INT(args[1]);
    char msg[160];
    if (GET_TYPE(v) == VAL_LIST) {
        int64_t r = AS_INT(args[2]), size = AS_LIST(v)->size, others = n - 1;
        if (GET_TYPE(args[1]) != VAL_INT || GET_TYPE(args[2]) != VAL_INT || r < 0 || r > others) return value_none();
        if (size < others) {
            snprintf(msg, sizeof msg, "Cannot unpack %lld item%s: the names besides ...rest need %lld", (long long)size, size == 1 ? "" : "s", (long long)others);
            pending_exception = value_string_copy(msg); has_exception = 1;
            return value_none();
        }
        int64_t after = others - r;
        List *out = list_new((int)n);
        Value outv = value_list(out);
        List *mid = list_new((int)(size - others > 0 ? size - others : 1));
        Value midv = value_list(mid);
        List *src = AS_LIST(v);
        for (int64_t i = 0; i < r; i++) list_push(out, src->items[i]);
        for (int64_t i = r; i < size - after; i++) list_push(mid, src->items[i]);
        list_push(out, midv);
        for (int64_t i = size - after; i < size; i++) list_push(out, src->items[i]);
        return outv;
    }
    unpack_error(v, n);
    return value_none();
}

static Value num_mod(Value a, Value b) {
    int64_t ia, ib;
    if (value_exact_int64(a, &ia) && value_exact_int64(b, &ib) && ib != 0) {
        int64_t r = (ib == -1) ? 0 : ia % ib;
        if (r != 0 && ((r < 0) != (ib < 0))) r += ib;
        if (r >= (int64_t)INT48_MIN && r <= (int64_t)INT48_MAX) return value_int(r);
        return value_bigint(bigint_from_int64(r));
    }
    /* Integers beyond 64 bits: exact (this used to go through doubles). */
    if (value_truthy(b) && needs_bigint(a, b)) {
        BigInt *r;
        bigint_floor_divmod(value_to_bigint(a), value_to_bigint(b), NULL, &r);
        return bigint_result(r);
    }
    double x = val_to_double(a), y = val_to_double(b);
    double r = fmod(x, y);
    if (r != 0 && ((r < 0) != (y < 0))) r += y;
    return num_from_double(r);
}

/* JIT helpers (defined here, called from jit.c). */
Value jit_int_add(Value a, Value b) {
    if (GET_TYPE(a) == VAL_STRING || GET_TYPE(b) == VAL_STRING) return jit_bit_result(glow_string_concat(a, b));
    if (GET_TYPE(a) == VAL_LIST && GET_TYPE(b) == VAL_LIST) {
        return value_list(list_joined(AS_LIST(a), AS_LIST(b)));
    }
    if (!is_numeric(a) || !is_numeric(b)) return VAL_DEOPT_SENTINEL;
    return num_add(a, b);
}
Value jit_int_sub(Value a, Value b) {
    if (is_set(a) && is_set(b)) return glow_set_op(a, b, '-');
    if (!is_numeric(a) || !is_numeric(b)) return VAL_DEOPT_SENTINEL;
    return num_sub(a, b);
}
/* Division for compiled code. Division by zero is declined (deopt sentinel)
   so the interpreter raises the same error it always does. */
Value jit_div_helper(Value a, Value b) {
    if (!is_numeric(a) || !is_numeric(b) || val_to_double(b) == 0.0) return VAL_DEOPT_SENTINEL;
    return num_div(a, b);
}
Value jit_int_mul(Value a, Value b) {
    if (!is_numeric(a) || !is_numeric(b)) return VAL_DEOPT_SENTINEL;
    return num_mul(a, b);
}
/* Compiled code calls these when its inline number compare does not apply.
   Two strings, the common case there, are compared before anything else. */
#define BOTH_STRINGS(a, b) (GET_TYPE(a) == VAL_STRING && GET_TYPE(b) == VAL_STRING)
Value jit_int_lt(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) < 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(value_cmp(a, b) < 0); }
Value jit_int_gt(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) > 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(value_cmp(a, b) > 0); }
Value jit_int_lte(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) <= 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(!either_nan(a, b) && value_cmp(a, b) <= 0); }
Value jit_int_gte(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) >= 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(!either_nan(a, b) && value_cmp(a, b) >= 0); }
Value jit_int_eq(Value a, Value b)  { if (BOTH_STRINGS(a, b)) return value_bool(str_same(a, b)); return value_bool(val_eq(a, b)); }

/* Generic value comparison helpers for JIT (non-specialized paths). */
Value jit_val_lt(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) < 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(value_cmp(a, b) < 0); }
Value jit_val_gt(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) > 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(value_cmp(a, b) > 0); }
Value jit_val_lte(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) <= 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(!either_nan(a, b) && value_cmp(a, b) <= 0); }
Value jit_val_gte(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(str_cmp(a, b) >= 0); if (!values_comparable(a, b)) return VAL_DEOPT_SENTINEL; return value_bool(!either_nan(a, b) && value_cmp(a, b) >= 0); }
Value jit_val_eq(Value a, Value b)  { if (BOTH_STRINGS(a, b)) return value_bool(str_same(a, b)); return value_bool(val_eq(a, b)); }
Value jit_val_neq(Value a, Value b) { if (BOTH_STRINGS(a, b)) return value_bool(!str_same(a, b)); return value_bool(!val_eq(a, b)); }


pthread_mutex_t gc_mutex = PTHREAD_MUTEX_INITIALIZER;

void print_error_trace(Value exception);
#define GLOW_MAX_VM_FRAMES 65536

/* Frames of the calls run_bytecode makes without recursing in C. All
   run_bytecode activations on a thread share one pool; each uses the slice
   that starts where the activations below it stopped, so a nested activation
   (native code calling back, a runtime helper finishing a deopt) never
   overwrites its caller's frames. */
static THREAD_LOCAL VMFrame *frame_pool;
static THREAD_LOCAL int frame_pool_used = 0;

static THREAD_LOCAL ThreadStack thread_stack;   /* this thread's entry in threads.stacks */

void vm_stack_init(void) {
    glow_init_debug_flags();
    glow_thread_ctx_init();
    const char *vs = getenv("GLOW_VM_STACK");
    /* 1M slots = 8MB. The stack never moves (JIT frames hold raw pointers into
       it); frame pushes check the bound and raise a recursion error instead. */
    vm_stack_size = vs ? atoi(vs) : (1024 * 1024);
    if (vm_stack_size < 65536) vm_stack_size = 65536;
    vm_stack = calloc(vm_stack_size, sizeof(Value));
    call_stack = calloc(MAX_CALL_STACK, sizeof(CallFrame));
    frame_pool = calloc(GLOW_MAX_VM_FRAMES, sizeof(VMFrame));
    sp = 0;
    vm_stack_top = 0;
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->threads.mutex);
    thread_stack = (ThreadStack){ vm->threads.stacks, &vm_stack, &vm_stack_top, &pending_exception, &glow_thread_ctx, &frame_pool, &frame_pool_used };
    vm->threads.stacks = &thread_stack;
    vm->threads.count++;
    pthread_mutex_unlock(&vm->threads.mutex);
}

void vm_stack_cleanup(void) {
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->threads.mutex);
    for (ThreadStack **s = &vm->threads.stacks; *s; s = &(*s)->next) {
        if (*s == &thread_stack) {
            *s = thread_stack.next;
            vm->threads.count--;
            break;
        }
    }
    pthread_mutex_unlock(&vm->threads.mutex);
    free(vm_stack);
    vm_stack = NULL;
    free(call_stack);
    call_stack = NULL;
    free(frame_pool);
    frame_pool = NULL;
}


/* What a spawned callee runs: its bytecode, how many parameters it takes and
   its name (for arity errors). body is NULL for a native function, or when
   nothing callable was found. */
static Bytecode *spawn_target(Value callee, const char *name, int *params, const char **fname) {
    *params = -1; *fname = name ? name : "function";
    if (GET_TYPE(callee) == VAL_OBJECT && (callee & MASK_PAYLOAD)) {
        ObjType ot = GET_OBJ_TYPE(callee);
        if (ot == OBJ_BOUND_METHOD) {
            BoundMethod *bm = AS_BOUND_METHOD(callee);
            if (!bm->method || !bm->method->body) return NULL;
            *params = bm->method->param_count; *fname = bm->method->name;
            return bm->method->body;
        }
        if (ot == OBJ_CLOSURE) {
            Closure *c = AS_CLOSURE(callee);
            if (!c->body) return NULL;
            *params = c->param_count; *fname = c->body->owner ? c->body->owner->name : "function";
            return c->body;
        }
        return NULL;
    }
    if (name) {
        FuncEntry *fe = func_get(name);
        if (fe && fe->body) { *params = fe->param_count; *fname = fe->name; return fe->body; }
    }
    return NULL;
}

/* Threads whose spawned function has returned wait here for the next
   spawn, which then reuses the OS thread and its VM stack: making both
   cost about 0.5 ms (most of a small web request, as GlowWeb spawns one per
   connection), handing a task to a waiting thread a few microseconds. A
   thread that has waited SPAWN_IDLE_MS with nothing to do ends. */
#define SPAWN_IDLE_MS 10000

/* Gives td to a waiting thread of its interpreter; false when none is free. */
static int spawn_reuse(ThreadData *td) {
    GlowVM *vm = td->vm;
    pthread_mutex_lock(&vm->pool.mutex);
    int ok = vm->pool.idle > vm->pool.queue_len && vm->pool.queue_len < MAX_PENDING_SPAWNS;
    if (ok) {
        vm->pool.queue[vm->pool.queue_len++] = td;
        pthread_cond_signal(&vm->pool.ready);
    }
    pthread_mutex_unlock(&vm->pool.mutex);
    return ok;
}

/* Called without the GIL: the next task, or NULL after SPAWN_IDLE_MS. */
static ThreadData *spawn_next_task(void) {
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->pool.mutex);
    vm->pool.idle++;
    while (vm->pool.queue_len == 0)
        if (glow_cond_timed_wait(&vm->pool.ready, &vm->pool.mutex, SPAWN_IDLE_MS) && vm->pool.queue_len == 0) break;
    ThreadData *td = NULL;
    if (vm->pool.queue_len > 0) {
        td = vm->pool.queue[0];
        memmove(vm->pool.queue, vm->pool.queue + 1, sizeof(vm->pool.queue[0]) * (size_t)--vm->pool.queue_len);
    }
    vm->pool.idle--;
    pthread_mutex_unlock(&vm->pool.mutex);
    return td;
}

static void run_spawned(ThreadData *td);

static void* thread_wrapper(void *arg) {
    ThreadData *td = (ThreadData*)arg;
    /* The thread runs in the interpreter and heap that spawned it, and only
       while it holds their GIL, exactly like the thread that spawned it. */
    glow_vm = td->vm;
    glow_heap = td->heap;
    glow_gil_acquire();
    vm_stack_init();
    while (td) {
        run_spawned(td);
        /* Nothing the task left on the VM stack may keep objects alive (the
           GC scans 65536 slots above the top) while the thread waits. */
        int used = vm_stack_top + 65536 < vm_stack_size ? vm_stack_top + 65536 : vm_stack_size;
        memset(vm_stack, 0, sizeof(Value) * (size_t)used);
        vm_stack_top = 0;
        sp = 0;
        glow_gil_release();
        td = spawn_next_task();
        glow_gil_acquire();
    }
    vm_stack_cleanup();
    glow_gil_release();
    return NULL;
}

static void run_spawned(ThreadData *td) {
    glow_thread_perms = td->perms;
    glow_thread_perms_count = td->perms_count;
    // Push arguments onto the new thread's vm_stack
    if (GET_TYPE(td->callee) == VAL_OBJECT && (td->callee & MASK_PAYLOAD) && GET_OBJ_TYPE(td->callee) == OBJ_BOUND_METHOD) {
        BoundMethod *bm = AS_BOUND_METHOD(td->callee);
        if (GET_TYPE(bm->instance) != VAL_NONE) {
            vm_stack[0] = bm->instance;
            for (int i = 0; i < td->argc; i++) {
                vm_stack[i + 1] = td->args[i];
            }
        } else {
            for (int i = 0; i < td->argc; i++) {
                vm_stack[i] = td->args[i];
            }
        }
    } else {
        for (int i = 0; i < td->argc; i++) {
            vm_stack[i] = td->args[i];
        }
    }
    /* Parameters that got no argument are none, as in an ordinary call
       (they used to keep whatever the register held: 0, or the callee). */
    int has_self = GET_TYPE(td->callee) == VAL_OBJECT && (td->callee & MASK_PAYLOAD) &&
                   GET_OBJ_TYPE(td->callee) == OBJ_BOUND_METHOD &&
                   GET_TYPE(AS_BOUND_METHOD(td->callee)->instance) != VAL_NONE;
    int sp_params; const char *sp_name;
    Bytecode *sp_body = spawn_target(td->callee, td->name, &sp_params, &sp_name);
    int filled = td->argc + (has_self ? 1 : 0);
    int locals = sp_body ? sp_body->preserved_locals : 0;
    for (int k = filled; k < locals; k++) vm_stack[k] = value_none();
    /* The callee and arguments are now rooted by this thread's VM stack (and
       the callee by td, which stays on our C stack), so stop treating them as
       pending roots. The callee goes above the parameters and locals. */
    int root = (locals > filled ? locals : filled) + 1;
    vm_stack[root] = td->callee;
    vm_stack_top = root + 1;
    pending_spawn_remove(td);

    if (GET_TYPE(td->callee) == VAL_OBJECT && (td->callee & MASK_PAYLOAD)) {
        ObjType ot = GET_OBJ_TYPE(td->callee);
        if (ot == OBJ_NATIVE_FUNC) {
            glow_call_native(AS_NATIVE_FUNC(td->callee), td->argc, td->args);
        } else if (ot == OBJ_BOUND_METHOD) {
            BoundMethod *bm = AS_BOUND_METHOD(td->callee);
            if (bm->method && bm->method->body) {
                run_bytecode(bm->method->body, NULL, NULL, 0);
            }
        } else if (ot == OBJ_CLOSURE) {
            Closure *c = AS_CLOSURE(td->callee);
            if (c->body) {
                run_bytecode(c->body, NULL, c, 0);
            }
        }
    } else if (td->name) {
        FuncEntry *fe = func_get(td->name);
        if (fe && fe->body) {
            run_bytecode(fe->body, NULL, NULL, 0);
        }
    }

    if (__builtin_expect(has_exception, 0)) {
        if (!glow_quiet_errors) print_error_trace(pending_exception);
        runtime_error_thrown = 1;
        has_exception = 0;
    }
    fflush(stdout);

    int counted = !td->daemon;
    glow_thread_perms = NULL;
    glow_thread_perms_count = 0;
    free(td->perms); free(td->args); free(td);
    GlowVM *vm = glow_vm;
    pthread_mutex_lock(&vm->threads.done_mutex);
    vm->threads.alive -= counted;
    pthread_cond_broadcast(&vm->threads.done);
    pthread_mutex_unlock(&vm->threads.done_mutex);
}


/* The calls that are running now. */
StackTrace *stack_trace_take(void) {
    int shown = call_stack_ptr > 30 ? 30 : call_stack_ptr;
    StackTrace *t = malloc(sizeof(StackTrace) + (size_t)shown * sizeof(t->frames[0]));
    if (!t) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    t->depth = call_stack_ptr;
    t->shown = shown;
    t->text = NULL;
    for (int i = 0; i < shown; i++) {
        const CallFrame *f = &call_stack[call_stack_ptr - 1 - i];
        t->frames[i].name = f->fe && f->fe->name ? f->fe->name : "<unknown>";
        t->frames[i].file = f->pc && f->pc->file ? f->pc->file : "<unknown>";
        t->frames[i].line = f->pc ? f->pc->line : 0;
    }
    return t;
}
StackTrace *stack_trace_from_text(const char *text) {
    size_t n = strlen(text) + 1;
    StackTrace *t = malloc(sizeof(StackTrace) + n);
    if (!t) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    t->depth = t->shown = 0;
    t->text = memcpy(t->frames, text, n);
    return t;
}
char *stack_trace_text(const StackTrace *t) {
    if (t->text) return strdup(t->text);
    char *buf = glow_must(malloc(((size_t)t->shown + 3) * 256));
    buf[0] = '\0';
    strcat(buf, "Stack Trace:\n");
    for (int i = 0; i < t->shown; i++) {
        int line = t->frames[i].line;
        const char *file = t->frames[i].file, *func_name = t->frames[i].name;
        if (func_name[0] == '@') func_name++;   /* a decorated function */
        /* A decorated method "C::@m" shows as C::m. */
        const char *dm = strstr(func_name, "::@");
        char frame[256];
        if (dm) snprintf(frame, 256, "  at %.*s::%.120s (%s:%d)\n", (int)(dm - func_name), func_name, dm + 3, file, line);
        else snprintf(frame, 256, "  at %s (%s:%d)\n", func_name, file, line);
        strcat(buf, frame);
    }
    if (t->depth > t->shown) {
        char extra[128];
        snprintf(extra, 128, "  ... and %d more frames\n", t->depth - t->shown);
        strcat(buf, extra);
    }
    return buf;
}

static void print_trace(const StackTrace *t) {
    char *s = stack_trace_text(t);
    fprintf(stderr, "%s", s);
    free(s);
}
void print_stack_trace(void) {
    StackTrace *t = stack_trace_take();
    print_trace(t);
    free(t);
}

void print_error_line(const char *file, int line) {
    if (!file || line <= 0) return;
    DiagnosticSource src;
    if (!diagnostic_open(&src, file)) return;
    char buf[1024];
    int curr = 1;
    while (diagnostic_read(&src, buf, sizeof buf)) {
        if (curr == line) {
            fprintf(stderr, "  %4d | %s", line, buf);
            break;
        }
        curr++;
    }
    if (src.file) fclose(src.file);
}

/* Runs the program itself. Only here is an error that comes out certain to have
   no try around it: run_bytecode cannot tell, as compiled code or C may have
   called it. */
void glow_run_main(Bytecode *bc) {
    run_bytecode(bc, NULL, NULL, 0);
    if (!has_exception) return;
    if (!glow_quiet_errors) print_error_trace(pending_exception);
    runtime_error_thrown = 1;
    has_exception = 0;
}

void print_error_trace(Value exception) {
    fprintf(stderr, "\033[31mRuntimeError:\033[0m ");
    if (exception == 0) { fprintf(stderr, "none"); }
    else if (IS_FLOAT_BITS(exception)) { char _b[64]; format_double(_b, sizeof(_b), AS_FLOAT(exception)); fprintf(stderr, "%s", _b); }
    else {
        uint64_t type = ((exception) & MASK_TYPE) >> 48;
        if (type == VAL_INT) fprintf(stderr, "%lld", (long long)AS_INT(exception));
        else if (type == VAL_BOOL) fprintf(stderr, AS_BOOL(exception) ? "true" : "false");
        else if (type == VAL_STRING) fprintf(stderr, "%s", AS_STRING(exception));
        else if (type == VAL_OBJECT && (exception & MASK_PAYLOAD)) {
            ObjType ot = GET_OBJ_TYPE(exception);
            if (ot == OBJ_CLASS) fprintf(stderr, "<class %s>", AS_CLASS(exception)->name);
            else if (ot == OBJ_INSTANCE) fprintf(stderr, "<instance of %s>", AS_INSTANCE(exception)->klass->name);
            else fprintf(stderr, "<object>");
        } else {
            fprintf(stderr, "<unknown value type>");
        }
    }
    fprintf(stderr, "\n\n");

    // Print source context for the actual error location
    if (error_file && error_line > 0) {
        print_error_line(error_file, error_line);
        fprintf(stderr, "\n  in %s:%d\n\n", error_file, error_line);
    } else {
        fprintf(stderr, "\n");
    }

    if (exception_stack_trace) {
        print_trace(exception_stack_trace);
        free(exception_stack_trace);
        exception_stack_trace = NULL;
    } else {
        print_stack_trace();
    }
}

const char *op_names[] = {
    "CONST_INT", "CONST_FLOAT", "CONST_STRING", "CONST_BOOL", "LOAD_VAR", "STORE_VAR",
    "ADD", "SUB", "MUL", "DIV", "MOD", "POW", "NEG", "LT", "GT", "LTE", "GTE", "EQ", "NEQ",
    "AND", "OR", "NOT", "JUMP", "JUMP_IF_FALSE", "JUMP_IF_TRUE", "LEN", "RANGE", "TYPE",
    "APPEND", "INPUT", "SHOW", "WRITE", "LIST_LITERAL", "DICT_LITERAL", "INDEX", "SLICE",
    "STORE_INDEX", "FUNC_DEF", "CALL", "CALL_SELF_FAST", "TAIL_CALL", "RETURN",
    "FOR_EACH", "FOR_EACH_PAIR", "STOP", "SKIP", "POP", "PUSH_SCOPE", "POP_SCOPE",
    "STORE_LET", "LOAD_LOCAL", "STORE_LOCAL", "DICT_KEYS", "DICT_VALUES", "DICT_HAS",
    "DICT_REMOVE", "DICT_MERGE", "MATH_ABS", "MATH_MIN", "MATH_MAX", "MATH_ROUND",
    "MATH_FLOOR", "MATH_CEIL", "MATH_SQRT", "MATH_CALL", "STR_UPPER", "STR_LOWER", "STR_TRIM",
    "STR_FIND", "STR_REPLACE", "STR_STARTSWITH", "STR_ENDSWITH", "STR_SPLIT",
    "LIST_PUSH", "LIST_POP", "LIST_INSERT", "LIST_REMOVE", "LIST_CONTAINS", "LIST_SORT",
    "LIST_REVERSE", "FILE_READ", "FILE_WRITE", "FILE_APPEND", "JOIN_TEXT", "LIST_COMP",
    "THROW", "TRY_START", "TRY_END", "LAMBDA", "CALL_VALUE", "CLASS_DEF", "METHOD_DEF",
    "TRAIT_DEF", "USE_TRAIT", "GET_PROPERTY", "SET_PROPERTY", "SPAWN", "MOVE", "NOP",
    "TRACE_ENTER", "PACKED_ADD", "PACKED_SUB", "PACKED_MUL", "PACKED_LOAD", "PACKED_STORE",
    "PACKED_FUSED_MUL_ADD", "MATRIX_MUL", "USE_FILE", "ITER_START", "ITER_NEXT",
    "IN", "ADD_INT", "SUB_INT", "MUL_INT", "LT_INT", "GT_INT", "LTE_INT", "GTE_INT", "EQ_INT",
    "CALL_METHOD", "ITER_NEXT2", "BITAND", "BITOR", "BITXOR", "SHL", "SHR", "FLOORDIV", "BITNOT", "CHECK_UNPACK",
    "YIELD", "CHECK_TYPE", "C_BODY", "TO_TEXT"
};

void print_bytecode(Bytecode *bc) {
    if (!bc) return;
    for (int i = 0; i < bc->count; i++) {
        Instruction *pc = &bc->code[i];
        const char *name = (pc->op < sizeof(op_names)/sizeof(op_names[0])) ? op_names[pc->op] : "UNKNOWN";
        printf("%04d: %-15s r0:%d r1:%d r2:%d arg:%d ptr:%p\n", i, name, pc->r0, pc->r1, pc->r2, pc->arg, (void*)pc->ptr);
    }
}

#define VM_STACK_HEADROOM_ENTRY 512
#define GLOW_MAX_BYTECODE (1 << 26)   /* instructions in one function or script */
/* Run a callee's compiled code from the interpreter. The callee gets a fresh
   frame above vm_stack_top (compiled code may use slots past the caller's
   argument window) and *frame_base reports where it ran, so a deopt can be
   resumed in that same frame. When compiled code must not run (interpreter-only
   mode, machine stack nearly exhausted, VM stack full) this returns the deopt
   sentinel without running anything and without touching *deopt_pc; the
   interpreter then makes the call itself, which needs no native stack. */
Value vm_call_jit_direct(void *code, FuncEntry *fe, Closure *c, int callee_base,
                         int *deopt_pc, int *frame_base) {
    if (glow_nojitexec || glow_stack_low()) return VAL_DEOPT_SENTINEL;
    int new_base = vm_stack_top;
    int need = new_base + fe->body->local_count + 4;
    if (need + VM_STACK_HEADROOM_ENTRY >= vm_stack_size) return VAL_DEOPT_SENTINEL;
    int saved_top = vm_stack_top;
    /* The parameters, after self for a method. */
    memmove(&vm_stack[new_base], &vm_stack[callee_base], (size_t)fe->body->preserved_locals * sizeof(Value));
    vm_stack_top = need;
    *frame_base = new_base;
    call_stack_push(fe, fe->body->code);
    Value res = jit_enter(fe->body->captures, c, code, &vm_stack[new_base], deopt_pc);
    call_stack_pop();
    vm_stack_top = saved_top;
    return res;
}

THREAD_LOCAL int debug_mode = 0;
static THREAD_LOCAL int dbg_single_step = 1;
static THREAD_LOCAL int dbg_breakpoints[64];
static THREAD_LOCAL int dbg_bp_count = 0;

static void glow_debug_hook(Bytecode *bc, Instruction *pc, int base_reg) {
    if (!debug_mode) return;
    int line = pc->line;
    int is_bp = 0;
    for (int i = 0; i < dbg_bp_count; i++) {
        if (dbg_breakpoints[i] == line) { is_bp = 1; break; }
    }
    if (!dbg_single_step && !is_bp) return;

    printf("\n[DEBUG] Line %d | PC %04d: %-14s (r0:%d r1:%d r2:%d arg:%d)\n",
           line, (int)(pc - bc->code), op_names[pc->op], pc->r0, pc->r1, pc->r2, pc->arg);
    while (1) {
        printf("(glowdb) ");
        fflush(stdout);
        char cmd[128];
        if (!fgets(cmd, sizeof(cmd), stdin)) exit(0);
        cmd[strcspn(cmd, "\r\n")] = '\0';
        if (strlen(cmd) == 0 || strcmp(cmd, "s") == 0 || strcmp(cmd, "step") == 0) {
            dbg_single_step = 1;
            break;
        } else if (strcmp(cmd, "c") == 0 || strcmp(cmd, "continue") == 0) {
            dbg_single_step = 0;
            break;
        } else if (strcmp(cmd, "r") == 0 || strcmp(cmd, "regs") == 0) {
            printf("--- Virtual Registers (Base %d) ---\n", base_reg);
            for (int r = 0; r < 8 && r < bc->local_count; r++) {
                printf("  R%d = ", r);
                print_value(vm_stack[base_reg + r]);
                printf("\n");
            }
        } else if (strncmp(cmd, "b ", 2) == 0) {
            int bp = atoi(cmd + 2);
            if (bp > 0 && dbg_bp_count < 64) {
                dbg_breakpoints[dbg_bp_count++] = bp;
                printf("Breakpoint set at line %d\n", bp);
            }
        } else if (strcmp(cmd, "q") == 0 || strcmp(cmd, "quit") == 0) {
            printf("Exiting debugger.\n");
            exit(0);
        } else {
            printf("Commands: s (step), c (continue), r (print regs), b <line> (set breakpoint), q (quit)\n");
        }
    }
}

/* Directory part of a path ("" when there is none), with a trailing slash. */
int glow_self_exe_path(char *out, size_t outsz) {
    if (!out || outsz < 2) return -1;
    out[0] = '\0';
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)outsz);
    if (n == 0 || n >= outsz) { out[0] = '\0'; return -1; }
    return (int)n;
#elif defined(__APPLE__)
    char raw[PATH_MAX], real[PATH_MAX];
    uint32_t sz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0) return -1;
    const char *p = realpath(raw, real) ? real : raw;  /* resolve symlinks, like /proc/self/exe */
    size_t n = strlen(p);
    if (n >= outsz) return -1;
    memcpy(out, p, n + 1);
    return (int)n;
#else
    ssize_t n = readlink("/proc/self/exe", out, outsz - 1);
    if (n <= 0) { out[0] = '\0'; return -1; }
    out[n] = '\0';
    return (int)n;
#endif
}

static void path_dir(const char *path, char *out, size_t outsz) {
    out[0] = '\0';
    if (!path) return;
    const char *slash = NULL;
    for (const char *c = path; *c; c++) if (*c == '/' || *c == '\\') slash = c;
    if (!slash) return;
    size_t n = (size_t)(slash - path) + 1;
    if (n >= outsz) n = outsz - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

/* d.n for a dict, or none. cache[1] of the instruction holds the shared string
   of the name and the entry number + 1 where it was the key last time (see
   dict_get_idx_shared). cache[2].val: the name is no dict method, so what is in
   the entry is the answer even when it is none. */
static Value dict_get_named(Dict *d, const char *n, Instruction *pc) {
    if (!pc) return dict_get(d, n);
    CacheEntry *c = &pc->cache[1];
    if (c->key == (void*)-1) {
        Value name = jit_const_string(intern_string(n));
        pc->cache[2].val = !glow_is_builtin_method_name(n);
        c->key = (void*)(uintptr_t)(name & MASK_PAYLOAD);
    }
    Value k = make_value(VAL_STRING, (uintptr_t)c->key);
    if (c->val > 0 && c->val <= d->capacity && d->keys[c->val - 1] == k) return d->values[c->val - 1];
    int e = dict_get_idx_shared(d, k);
    if (e < 0) return value_none();
    if (pc->cache[2].val) c->val = e + 1;
    return d->values[e];
}

/* o.n for the interpreter and the JIT alike. Sets *missing when o has no
   such property, which the caller reports as an error (it used to read as
   none, so a typo such as s.length silently gave none). A dict's missing key
   is not an error: dicts double as option bags, read as opts.timeout. */
Value glow_get_property(Value o, const char *n, Instruction *pc, int *missing) {
    *missing = 0;
    if (GET_TYPE(o) == VAL_OBJECT && (o & MASK_PAYLOAD) && GET_OBJ_TYPE(o) == OBJ_INSTANCE) {
        Instance *inst = AS_INSTANCE(o);
        Dict *d = inst->properties;
        intptr_t idx = (pc && pc->cache[0].val) ? pc->cache[0].val - 1 : -1;
        Value v;
        int from_class = 0;
        if (idx >= 0 && idx < d->capacity && GET_TYPE(d->keys[idx]) == VAL_STRING && pc->cache[0].key == (void*)(uintptr_t)(d->keys[idx] & MASK_PAYLOAD)) {
            v = d->values[idx];
        } else {
            int new_idx = instance_field(inst, n);
            if (new_idx != -1) {
                if (pc) {
                    pc->cache[0].val = new_idx + 1;
                    pc->cache[0].key = (void*)(uintptr_t)(d->keys[new_idx] & MASK_PAYLOAD);
                }
                v = d->values[new_idx];
            } else {
                v = class_get_method(inst->klass, n);
                if (GET_TYPE(v) == VAL_NONE) { *missing = 1; return v; }
                from_class = 1;
            }
        }
        /* A method of the class is bound to the object. A function kept in a
           field (self.handler = some_function) is returned as it is: binding
           it made h = o.handler; h(1, 2) call some_function(o, 1). */
        if (from_class && GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_BOUND_METHOD && GET_TYPE(AS_BOUND_METHOD(v)->instance) == VAL_NONE) {
            v = bound_method_new(o, AS_BOUND_METHOD(v)->method);
        }
        return v;
    }
    if (GET_TYPE(o) == VAL_DICT) {
        Value v = dict_get_named(AS_DICT(o), n, pc);
        if (GET_TYPE(v) != VAL_NONE) return v;
        NativeFuncPtr bfn = glow_builtin_method(o, n);
        if (bfn) return bound_native_method_new(o, bfn);
        if (strcmp(n, "has") == 0) return bound_native_method_new(o, native_dict_has);
        if (strcmp(n, "keys") == 0) return bound_native_method_new(o, native_dict_keys);
        if (strcmp(n, "values") == 0) return bound_native_method_new(o, native_dict_values);
        if (strcmp(n, "remove") == 0) return bound_native_method_new(o, native_dict_remove);
        if (strcmp(n, "merge") == 0) return bound_native_method_new(o, native_dict_merge);
        return v;
    }
    if (glow_is_generator(o) && strcmp(n, "close") == 0) return bound_native_method_new(o, glow_native_gen_close);
    if (GET_TYPE(o) == VAL_OBJECT && (o & MASK_PAYLOAD) && GET_OBJ_TYPE(o) == OBJ_PACKED_ARRAY && strcmp(n, "shape") == 0) {
        return native_tensor_shape(1, &o); /* t.shape, as tensor.shape(t) */
    }
    if (is_buffer(o) && strcmp(n, "dtype") == 0) return value_string_copy(glow_buffer_dtype_name(AS_BUFFER(o)->dtype));
    if (GET_TYPE(o) == VAL_LIST || is_set(o) || is_buffer(o)) {
        NativeFuncPtr bfn = glow_builtin_method(o, n);
        if (bfn) return bound_native_method_new(o, bfn);
    } else if (GET_TYPE(o) == VAL_STRING) {
        NativeFuncPtr bfn = glow_builtin_method(o, n);
        if (bfn) return bound_native_method_new(o, bfn);
        if (strcmp(n, "contains") == 0) return bound_native_method_new(o, native_str_contains);
        if (strcmp(n, "find") == 0) return bound_native_method_new(o, native_str_find);
        if (strcmp(n, "slice") == 0) return bound_native_method_new(o, native_str_slice);
        if (strcmp(n, "split") == 0) return bound_native_method_new(o, native_str_split);
    }
    *missing = 1;
    return value_none();
}

/* The error for reading a property o does not have. */
Value glow_property_error(Value o, const char *n) {
    char msg[320];
    const char *t = glow_type_name(o);
    if (GET_TYPE(o) == VAL_NONE) {
        snprintf(msg, sizeof(msg), "cannot read property '%.100s' of none", n);
    } else if (GET_TYPE(o) == VAL_OBJECT && (o & MASK_PAYLOAD) && GET_OBJ_TYPE(o) == OBJ_INSTANCE) {
        const char *cn = AS_INSTANCE(o)->klass && AS_INSTANCE(o)->klass->name ? AS_INSTANCE(o)->klass->name : "instance";
        snprintf(msg, sizeof(msg), "%.100s has no property or method '%.100s'", cn, n);
    } else if ((GET_TYPE(o) == VAL_STRING || GET_TYPE(o) == VAL_LIST) &&
               (strcmp(n, "length") == 0 || strcmp(n, "size") == 0 || strcmp(n, "len") == 0)) {
        snprintf(msg, sizeof(msg), "%s has no property '%.100s' (use len(x) for its length)", t, n);
    } else {
        snprintf(msg, sizeof(msg), "%s has no property '%.100s'", t, n);
    }
    return value_string_copy(msg);
}

/* Find a module for `use`/`import`. A relative path is tried, in order:
   next to the importing file, from the current directory, under lib/, and
   under the lib/ folder beside the glowlang executable (so the standard
   libraries work from any directory). *found gets the path that opened. */
/* fopen for reading that refuses folders: on Linux and macOS fopen opens a
   directory, so lib/bridge/ was taken for the module "bridge". */
static FILE *open_module_file(const char *p) {
    struct stat st;
    if (stat(p, &st) != 0 || (st.st_mode & S_IFMT) == S_IFDIR) return NULL;
    return fopen(p, "r");
}

/* Edit distance between a and b (insert, delete, change, or swap two
   neighbouring letters; letters compared ignoring case), or limit + 1
   when it is more than limit. */
static int edit_distance(const char *a, const char *b, int limit) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (la > 63 || lb > 63 || abs(la - lb) > limit) return limit + 1;
    int d[64][64];
    for (int i = 0; i <= la; i++) d[i][0] = i;
    for (int j = 0; j <= lb; j++) d[0][j] = j;
    for (int i = 1; i <= la; i++) {
        int row_min = limit + 1;
        for (int j = 1; j <= lb; j++) {
            int cost = tolower((unsigned char)a[i - 1]) != tolower((unsigned char)b[j - 1]);
            int v = d[i - 1][j] + 1;
            if (d[i][j - 1] + 1 < v) v = d[i][j - 1] + 1;
            if (d[i - 1][j - 1] + cost < v) v = d[i - 1][j - 1] + cost;
            if (i > 1 && j > 1 && tolower((unsigned char)a[i - 1]) == tolower((unsigned char)b[j - 2]) &&
                tolower((unsigned char)a[i - 2]) == tolower((unsigned char)b[j - 1]) && d[i - 2][j - 2] + 1 < v)
                v = d[i - 2][j - 2] + 1;
            d[i][j] = v;
            if (v < row_min) row_min = v;
        }
        if (row_min > limit) return limit + 1;
    }
    return d[la][lb];
}

/* One edit away for names of up to 4 letters, two for longer ones. */
const char *glow_closest(const char *word, const char *const *cands, int n) {
    int wl = (int)strlen(word);
    if (wl < 2) return NULL;
    int limit = wl <= 4 ? 1 : 2, best = limit + 1;
    const char *pick = NULL;
    for (int i = 0; i < n; i++) {
        /* Names starting with _ are private to a library: suggested only for
           a word that starts with _ too. */
        if (!cands[i] || strcmp(cands[i], word) == 0 || (cands[i][0] == '_' && word[0] != '_')) continue;
        int dist = edit_distance(word, cands[i], limit);
        if (dist < best) { best = dist; pick = cands[i]; }
    }
    return pick;
}

/* The defined global or function nearest to an undefined name. */
static const char *glow_suggest_name(const char *word) {
    int cap = glow_vm->globals.count + glow_vm->func_count + 1, n = 0;
    const char **cands = malloc(sizeof(char *) * (size_t)cap);
    if (!cands) return NULL;
    for (int i = 0; i < glow_vm->globals.count; i++)
        if (glow_vm->globals.names[i] && (global_slot_declared(i) || GET_TYPE(glow_vm->globals.values[i]) != VAL_NONE))
            cands[n++] = glow_vm->globals.names[i];
    for (int i = 0; glow_vm->funcs && i < glow_vm->func_cap; i++)
        if (glow_vm->funcs[i] && glow_vm->funcs[i]->name) cands[n++] = glow_vm->funcs[i]->name;
    const char *pick = glow_closest(word, cands, n);
    free(cands);
    return pick;
}

static FILE *glow_open_module_path(const char *path, const char *importer, const char **found) {
    char cand[1024], dir[768];
    int absolute = path[0] == '/' || path[0] == '\\' || (path[0] && path[1] == ':');
    if (!absolute) {
        path_dir(importer, dir, sizeof(dir));
        if (dir[0]) {
            snprintf(cand, sizeof(cand), "%s%s", dir, path);
            FILE *f = open_module_file(cand);
            if (f) { *found = intern_string(cand); return f; }
        }
    }
    FILE *f = open_module_file(path);
    if (f) { *found = path; return f; }
    if (absolute) return NULL;
    snprintf(cand, sizeof(cand), "lib/%s", path);
    if ((f = open_module_file(cand))) { *found = intern_string(cand); return f; }
    char exe[768] = "";
    glow_self_exe_path(exe, sizeof(exe));
    path_dir(exe, dir, sizeof(dir));
    if (dir[0]) {
        const char *rel = strncmp(path, "lib/", 4) == 0 ? path + 4 : path;
        snprintf(cand, sizeof(cand), "%s../lib/%s", dir, rel);
        if ((f = open_module_file(cand))) { *found = intern_string(cand); return f; }
        snprintf(cand, sizeof(cand), "%slib/%s", dir, rel);
        if ((f = open_module_file(cand))) { *found = intern_string(cand); return f; }
    }
    return NULL;
}

/* `use "name"` without the .glow extension looks for, in order:
   name.glow next to the importing file or in the current directory; a
   package that `gdu install name` placed in .glow_pkg/; then name.glow in
   the standard library folders. So the program's own files come first and
   an installed package wins over the copy bundled with GlowLang. */
static FILE *glow_open_module(const char *path, const char *importer, const char **found) {
    FILE *f = glow_open_module_path(path, importer, found);
    if (f) return f;
    size_t n = strlen(path);
    if (n == 0 || n > 400 || (n > 5 && strcmp(path + n - 5, ".glow") == 0)) return NULL;
    char cand[1024], dir[768];
    path_dir(importer, dir, sizeof(dir));
    if (dir[0]) {
        snprintf(cand, sizeof(cand), "%s%s.glow", dir, path);
        if ((f = fopen(cand, "r"))) { *found = intern_string(cand); return f; }
    }
    snprintf(cand, sizeof(cand), "%s.glow", path);
    if ((f = fopen(cand, "r"))) { *found = intern_string(cand); return f; }
    snprintf(cand, sizeof(cand), ".glow_pkg/%s.glow", path);
    if ((f = glow_open_module_path(cand, importer, found))) { *found = intern_string(*found); return f; }
    snprintf(cand, sizeof(cand), "%s.glow", path);
    if ((f = glow_open_module_path(cand, importer, found))) { *found = intern_string(*found); return f; }
    return NULL;
}

FILE *glow_find_module(const char *path, const char *importer, const char **found) {
    return glow_open_module(path, importer, found);
}

/* Modules packed into a program by `glowlang package`, by the path written
   in its use/import. They win over files on disk. */
static struct { const char *name; const char *data; size_t len; } *embedded_mods;
static int embedded_count;
void glow_embed_module(const char *name, const char *data, size_t len) {
    embedded_mods = glow_must(realloc(embedded_mods, sizeof(*embedded_mods) * (size_t)(embedded_count + 1)));
    embedded_mods[embedded_count].name = name;
    embedded_mods[embedded_count].data = data;
    embedded_mods[embedded_count].len = len;
    embedded_count++;
}
static const char *embedded_module(const char *name, size_t *len) {
    for (int i = 0; i < embedded_count; i++)
        if (strcmp(embedded_mods[i].name, name) == 0) { *len = embedded_mods[i].len; return embedded_mods[i].data; }
    return NULL;
}

/* The main entry is a diagnostic source, not an importable module. */
static const char *packed_main_name, *packed_main_text;
static size_t packed_main_size;
void glow_pack_main_source(const char *name, const char *data, size_t len) {
    packed_main_name = name;
    packed_main_text = data;
    packed_main_size = len;
}

int diagnostic_open(DiagnosticSource *src, const char *name) {
    src->file = NULL;
    if (packed_main_name && strcmp(name, packed_main_name) == 0) {
        src->data = packed_main_text;
        src->left = packed_main_size;
    } else {
        src->data = embedded_module(name, &src->left);
        if (!src->data) src->file = fopen(name, "r");
    }
    return src->data || src->file;
}

/* Match fgets for entries stored back-to-back without terminators. */
int diagnostic_read(DiagnosticSource *src, char *buf, size_t cap) {
    if (src->file) return fgets(buf, (int)cap, src->file) != NULL;
    if (!src->left) return 0;
    size_t n = src->left < cap - 1 ? src->left : cap - 1;
    const char *end = memchr(src->data, '\n', n);
    if (end) n = (size_t)(end - src->data) + 1;
    memcpy(buf, src->data, n);
    buf[n] = '\0';
    src->data += n;
    src->left -= n;
    return 1;
}

/* The local file that `file` (Glow.lock or Glow.deps) gives for the module
   path, or NULL. Each line has the path and, last of its quoted fields, the
   local file. */
static const char *locked_module(const char *file, int fields, const char *path) {
    FILE *f = fopen(file, "r");
    if (!f) return NULL;
    const char *found = NULL;
    char line[512], a[256], b[256], c[256];
    while (!found && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "\"%255[^\"]\" \"%255[^\"]\" \"%255[^\"]\"", a, b, c) >= fields && strcmp(a, path) == 0)
            found = intern_string(fields == 3 ? c : b);
    }
    fclose(f);
    return found;
}
/* The text of the module that code in importer uses as path (free it), and in
   *file the name it is known by. NULL with the reason in err. */
static char *module_text(const char *path, const char *importer, const char **file, char *err, size_t errn) {
    size_t len;
    const char *packed = embedded_module(path, &len);
    char *text;
    *file = path;
    if (packed) {
        text = glow_must(malloc(len + 1));
        memcpy(text, packed, len);
    } else {
        const char *local = locked_module("Glow.lock", 3, path);
        if (!local) local = locked_module("Glow.deps", 2, path);
        FILE *f = glow_open_module(local ? local : path, importer, file);
        if (!f) { snprintf(err, errn, "Could not open file: %s", path); return NULL; }
        fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
        if (sz < 0 || sz > 64 * 1024 * 1024) {
            fclose(f);
            snprintf(err, errn, "File too large or invalid: %s", path);
            return NULL;
        }
        text = glow_must(malloc((size_t)sz + 1));
        len = fread(text, 1, (size_t)sz, f);
        fclose(f);
    }
    text[len] = '\0';
    return text;
}
/* Compile a module's text; its functions and classes are defined at once, its
   top level is the result. NULL after a syntax error. */
static Bytecode *compile_module(const char *text, const char *file, const GlowPerms *perms) {
    glow_compile_begin();
    const GlowPerms *old_perms = glow_compiling_perms;
    Node *old_root = root;
    const char *old_file = compiling_file;
    Bytecode *old_bc = compiling_bc;
    int old_reg = next_free_reg, old_line = line_num;
    FuncEntry *old_func = compiling_func;
    Class *old_class = last_compiling_class; Trait *old_trait = last_compiling_trait;

    glow_compiling_perms = perms;
    compiling_file = file;
    line_num = 1;
    YY_BUFFER_STATE old_bp = get_current_buffer();
    YY_BUFFER_STATE bp = yy_scan_string(text);
    root = NULL;
    int failed = yyparse();
    yy_delete_buffer(bp);
    if (old_bp) yy_switch_to_buffer(old_bp);
    line_num = old_line;

    Bytecode *use_bc = NULL;
    if (!failed) {
        FuncEntry *fe = arena_alloc(sizeof(FuncEntry)); memset(fe, 0, sizeof(FuncEntry));
        fe->name = "use_file";
        use_bc = bc_new(fe); compiling_bc = use_bc; next_free_reg = 0;
        fe->body = use_bc;   /* the permission check finds the module's limits through it */
        last_compiling_class = NULL; last_compiling_trait = NULL;
        /* A module's top level is top-level code: its `let`s are globals
           its functions (and the importer) can see. */
        compiling_func = NULL;
        int old_peak = compiler_reg_peak(); compiler_set_reg_peak(0);
        glow_compiling_module++;
        if (root) compile(root);
        failed = glow_compile_failed();
        bc_emit(use_bc, OP_RETURN, 0, 0);
        glow_compiling_module--;
        use_bc->local_count = compiler_reg_peak();
        compiler_set_reg_peak(old_peak);
    }
    glow_compiling_perms = old_perms;
    root = old_root; compiling_file = old_file; compiling_bc = old_bc;
    next_free_reg = old_reg; compiling_func = old_func;
    last_compiling_class = old_class; last_compiling_trait = old_trait;
    glow_compile_end();
    return failed ? NULL : use_bc;
}

/* ---- glowlang check: names that nothing defines ----
   Nothing runs. A name counts as defined when any code of the program or of a
   module it uses stores it, anywhere: a warning is then a mistake. */
typedef struct { int slot, line; const char *file; int use; } NameUse;   /* use: in `use name`, a trait or a module */
typedef struct {
    unsigned char *known; int nslots;            /* per global slot */
    NameUse *uses; int nuses;
    struct { const char *path, *importer; int line; char *text; } *mods; int nmods;
} NameCheck;
static void check_know(NameCheck *c, int slot) {
    if (slot < 0) return;
    if (slot >= c->nslots) {
        int n = slot + 256;
        c->known = glow_must(realloc(c->known, (size_t)n));
        memset(c->known + c->nslots, 0, (size_t)(n - c->nslots));
        c->nslots = n;
    }
    c->known[slot] = 1;
}
static void check_code(NameCheck *c, const Bytecode *bc, int program) {
    for (int i = 0; bc && i < bc->count; i++) {
        const Instruction *p = &bc->code[i];
        if (p->op == OP_STORE_VAR || p->op == OP_STORE_LET) check_know(c, p->arg);
        else if (p->op == OP_CLASS_DEF || p->op == OP_TRAIT_DEF) check_know(c, global_get_slot((const char*)p->ptr));
        else if ((p->op == OP_LOAD_VAR || p->op == OP_USE_TRAIT) && program) {
            int use = p->op == OP_USE_TRAIT;
            c->uses = glow_must(realloc(c->uses, sizeof(NameUse) * (size_t)(c->nuses + 1)));
            c->uses[c->nuses++] = (NameUse){ use ? global_get_slot((const char*)p->ptr) : p->arg, p->line, p->file, use };
        } else if (p->op == OP_USE_FILE && p->ptr) {
            int k = 0;
            while (k < c->nmods && (c->mods[k].importer != p->file || strcmp(c->mods[k].path, (const char*)p->ptr) != 0)) k++;
            if (k < c->nmods) continue;
            c->mods = glow_must(realloc(c->mods, sizeof(*c->mods) * (size_t)(c->nmods + 1)));
            c->mods[c->nmods].path = (const char*)p->ptr;
            c->mods[c->nmods].line = p->line;
            c->mods[c->nmods].text = NULL;
            c->mods[c->nmods++].importer = p->file;
        }
    }
}
static void check_all(NameCheck *c, const Bytecode *top, int program) {
    check_code(c, top, program);
    for (int i = 0; glow_vm->funcs && i < glow_vm->func_cap; i++) {
        FuncEntry *fe = glow_vm->funcs[i];
        if (!fe) continue;
        check_know(c, global_get_slot(fe->name));
        for (int k = 0; k < fe->local_count; k++) check_know(c, global_get_slot(fe->local_names[k]));
        check_code(c, fe->body, program);
    }
}
static int by_line(const void *a, const void *b) { return ((const NameUse*)a)->line - ((const NameUse*)b)->line; }
void glow_check_names(const Bytecode *main_bc) {
    NameCheck c = {0};
    int complete = 1;
    check_all(&c, main_bc, 1);
    for (int m = 0; m < c.nmods; m++) {   /* a module can add more of them */
        const char *file;
        char err[512];
        char *text = c.mods[m].text = module_text(c.mods[m].path, c.mods[m].importer, &file, err, sizeof err);
        int same = 0;   /* one file, used from several places or by itself */
        for (int k = 0; text && k < m && !same; k++) same = c.mods[k].text && strcmp(c.mods[k].text, text) == 0;
        if (same) continue;
        quiet_parse = 1;
        Bytecode *bc = text ? compile_module(text, file, NULL) : NULL;
        quiet_parse = 0;
        if (!bc) {
            if (text) snprintf(err, sizeof(err), "Failed to load module: %s (syntax error)", c.mods[m].path);
            fprintf(stderr, "Warning: %s:%d: %s\n", c.mods[m].importer ? c.mods[m].importer : "?", c.mods[m].line, err);
            complete = 0;   /* what it would define is not known */
            continue;
        }
        check_all(&c, bc, 0);
    }
    if (complete) {
        int n = 0, slots = glow_vm->globals.count;
        const char **cands = malloc(sizeof(char*) * (size_t)(slots + 1));
        for (int s = 0; s < slots; s++) {
            if (GET_TYPE(glow_vm->globals.values[s]) != VAL_NONE || global_slot_declared(s)) check_know(&c, s);
            if (s < c.nslots && c.known[s]) cands[n++] = glow_vm->globals.names[s];
        }
        qsort(c.uses, (size_t)c.nuses, sizeof(NameUse), by_line);
        for (int i = 0; i < c.nuses; i++) {
            const NameUse *u = &c.uses[i];
            if (u->slot < c.nslots && c.known[u->slot]) continue;
            if (i && u[-1].slot == u->slot && u[-1].line == u->line) continue;
            const char *name = glow_vm->globals.names[u->slot], *file;
            char err[512];
            char *text = u->use ? module_text(name, u->file, &file, err, sizeof err) : NULL;
            if (text) { free(text); continue; }   /* a module in a file, as in lib/ */
            const char *near_name = glow_closest(name, cands, n);
            fprintf(stderr, "Warning: %s:%d: %s '%s' is not defined", u->file ? u->file : "?", u->line, u->use ? "module or trait" : "name", name);
            if (near_name) fprintf(stderr, "; did you mean '%s'?", near_name);
            fputc('\n', stderr);
        }
        free(cands);
    }
    for (int m = 0; m < c.nmods; m++) free(c.mods[m].text);
    free(c.known); free(c.uses); free(c.mods);
}

/* An index as a whole number (ints and integral floats). */
int index_value(Value v, int64_t *out) {
    if (GET_TYPE(v) == VAL_INT) { *out = AS_INT(v); return 1; }
    if (GET_TYPE(v) == VAL_FLOAT) {
        double d = AS_FLOAT(v);
        if (d == floor(d) && fabs(d) < 9.0e15) { *out = (int64_t)d; return 1; }
    }
    return 0;
}

/* Raise "<what>: index i, size n" (or just <what> when size is 0 and i 0). */
void index_error(const char *what, int64_t i, int64_t size) {
    char msg[160];
    if (i == 0 && size == 0) snprintf(msg, sizeof(msg), "%s", what);
    else snprintf(msg, sizeof(msg), "%s (index %lld, length %lld)", what, (long long)i, (long long)size);
    pending_exception = value_string_copy(msg);
    has_exception = 1;
}

/* Lets compiled code ask whether a runtime call it just made raised. */
int jit_exception_pending(void) { return has_exception; }


/* ---- Helpers for compiled code (see glowlang.h) ---- */

Value jit_mod_helper(Value a, Value b) {
    if (!is_numeric(a) || !is_numeric(b) || val_to_double(b) == 0.0) return VAL_DEOPT_SENTINEL;
    return num_mod(a, b);
}

Value jit_pow_helper(Value a, Value b) {
    if (!is_numeric(a) || !is_numeric(b) || pow_divides_by_zero(a, b)) return VAL_DEOPT_SENTINEL;
    return num_pow(a, b);
}

/* OP_CHECK_TYPE in compiled code: one helper per type, so the call takes
   just the value. A mismatch deoptimizes; the interpreter then raises. */
static Value jit_check_int(Value v)    { return glow_type_check(v, GT_INT); }
static Value jit_check_float(Value v)  { return glow_type_check(v, GT_FLOAT); }
static Value jit_check_bool(Value v)   { return glow_type_check(v, GT_BOOL); }
static Value jit_check_string(Value v) { return glow_type_check(v, GT_STRING); }
static Value jit_check_list(Value v)   { return glow_type_check(v, GT_LIST); }
static Value jit_check_dict(Value v)   { return glow_type_check(v, GT_DICT); }
static Value jit_check_set(Value v)    { return glow_type_check(v, GT_SET); }
static Value jit_check_float32(Value v) { return glow_type_check(v, GT_BUFFER + BUF_FLOAT32); }
static Value jit_check_float16(Value v) { return glow_type_check(v, GT_BUFFER + BUF_FLOAT16); }
static Value jit_check_int32(Value v) { return glow_type_check(v, GT_BUFFER + BUF_INT32); }
static Value jit_check_int8(Value v) { return glow_type_check(v, GT_BUFFER + BUF_INT8); }
static Value jit_check_uint8(Value v) { return glow_type_check(v, GT_BUFFER + BUF_UINT8); }
JitUnaryHelper jit_type_check_helper(GlowType t) {
    static const JitUnaryHelper helpers[GT_COUNT] = { NULL, jit_check_int, jit_check_float, jit_check_bool,
                                                      jit_check_string, jit_check_list, jit_check_dict, jit_check_set,
        [GT_BUFFER + BUF_FLOAT32] = jit_check_float32,
        [GT_BUFFER + BUF_FLOAT16] = jit_check_float16,
        [GT_BUFFER + BUF_INT32] = jit_check_int32,
        [GT_BUFFER + BUF_INT8] = jit_check_int8,
        [GT_BUFFER + BUF_UINT8] = jit_check_uint8 };
    return t > 0 && t < GT_COUNT ? helpers[t] : NULL;
}

Value jit_neg_helper(Value v) {
    if (!is_numeric(v)) return VAL_DEOPT_SENTINEL;
    if (GET_TYPE(v) == VAL_INT) { int64_t x = AS_INT(v); return x == INT48_MIN ? value_float(-(double)x) : value_int(-x); }
    if (is_bigint(v)) return value_bigint(bigint_negate(AS_BIGINT(v)));
    return num_from_double(-val_to_double(v));
}

Value jit_const_string(const char *s) { return vm_get_const_string(s); }

/* show from compiled code: the interpreter's OP_SHOW. */
void jit_show(Value *regs, int n) {
    for (int i = 0; i < n; i++) { print_value(regs[i]); if (i < n - 1) printf(" "); }
    printf("\n"); fflush(stdout);
}

Value jit_list_literal(Value *regs, int n) {
    List *l = list_alloc(n, 0);
    for (int i = 0; i < n; i++) list_push(l, regs[i]);
    return value_list(l);
}

Value jit_join_text(Value *regs, int n) { return jit_bit_result(glow_join_text(regs, n)); }
Value jit_to_text(Value v) { return jit_bit_result(value_to_string_value(v)); }

/* Keys at regs[2i], values at regs[2i+1]; non-string keys are skipped. */
Value jit_dict_literal(Value *regs, int n) {
    Dict *d = dict_alloc(n, 0);
    for (int i = 0; i < n; i++) glow_dict_store(d, regs[2 * i], regs[2 * i + 1]);   /* raises for a bad key */
    return value_dict(d);
}

/* One item of a list comprehension: the interpreter's OP_APPEND. */
void jit_append(Value list, Value v) { if (GET_TYPE(list) == VAL_LIST) list_push(AS_LIST(list), v); }

Value jit_iter_start(Value coll) {
    if (GET_TYPE(coll) == VAL_OBJECT && (coll & MASK_PAYLOAD) && (GET_OBJ_TYPE(coll) == OBJ_COUNTER || GET_OBJ_TYPE(coll) == OBJ_SQLITE_ITER)) return coll;
    Iterator *it = gc_alloc(sizeof(Iterator), OBJ_ITERATOR);
    it->iterable = coll;
    it->index = 0;
    return make_value(VAL_OBJECT, (uintptr_t)it);
}

/* The next item of a for-each loop, or JIT_ITER_DONE. The interpreter's
   OP_ITER_NEXT uses it too. When a generator raises an error, the answer is
   VAL_DEOPT_SENTINEL; pc is the loop's line for the stack trace. */
Value jit_iter_next(Value vit, Instruction *pc) {
    if (GET_TYPE(vit) != VAL_OBJECT || !(vit & MASK_PAYLOAD)) return JIT_ITER_DONE;
    GCObject *obj = (GCObject*)(uintptr_t)(vit & MASK_PAYLOAD);
    if (obj->type == OBJ_ITERATOR) {
        Iterator *it = (Iterator*)obj;
        Value coll = it->iterable;
        int type = GET_TYPE(coll);
        if (type == VAL_LIST) {
            List *l = AS_LIST(coll);
            if (pc->type == ITER_NUMBERED) {
                /* __pairs_flat's snapshot [a0, b0, a1, b1, ...] of a list, dict
                   or text: this is b, and jit_iter_index gives a. */
                if (it->index + 1 >= l->size) return JIT_ITER_DONE;
                it->index += 2;
                return l->items[it->index - 1];
            }
            if (it->index < l->size) return l->items[it->index++];
        } else if (type == VAL_DICT) {
            Dict *d = AS_DICT(coll);
            while (it->index < d->capacity && (d->keys[it->index] == 0 || GET_TYPE(d->keys[it->index]) == VAL_NONE)) it->index++;
            if (it->index < d->capacity) return d->keys[it->index++];
        } else if (is_set(coll)) {
            /* The items in the order they were added. */
            int i = glow_set_next(AS_SET(coll), (int)it->index);
            if (i >= 0) { it->index = i + 1; return AS_SET(coll)->entries[i].item; }
        } else if (is_buffer(coll)) {
            GlowBuffer *b = AS_BUFFER(coll);
            if (it->index < b->count) return glow_buffer_at(b, it->index++);
        } else if (type == VAL_STRING) {
            /* One character per step; it->index is a byte offset. An ASCII
               character that has its shared text already needs no more. */
            GCString *g = (GCString*)(uintptr_t)(coll & MASK_PAYLOAD);
            if (g && g->obj.type == OBJ_STRING && it->index < g->size) {
                unsigned char c = (unsigned char)g->chars[it->index];
                Value ch = c < 0x80 ? glow_vm->ascii_chars[c] : 0;
                if (ch) { it->index++; return ch; }
            }
            const char *s = AS_STRING(coll);
            size_t len = rope_length(coll);
            if ((size_t)it->index < len) {
                size_t start = (size_t)it->index, next = glow_utf8_step(s, start, len);
                it->index = (int64_t)next;
                return value_char(s + start, next - start);
            }
        } else if (glow_is_generator(coll)) {
            int done;
            call_stack[call_stack_ptr - 1].pc = pc;
            Value v = glow_gen_resume((Generator*)(uintptr_t)(coll & MASK_PAYLOAD), &done);
            return has_exception ? VAL_DEOPT_SENTINEL : done ? JIT_ITER_DONE : v;
        }
    } else if (obj->type == OBJ_COUNTER) {
        Counter *c = (Counter*)obj;
        int64_t now = c->next;
        if (now == c->stop) return JIT_ITER_DONE;
        c->next += c->step;
        return value_int(now >> 16);
    } else if (obj->type == OBJ_SQLITE_ITER) {
        SQLiteIter *it = (SQLiteIter*)obj;
        if (!it->done) {
            int rc = sqlite3_step(it->stmt);
            if (rc == SQLITE_ROW) return glow_sqlite_row(it->stmt);
            it->done = 1;
            sqlite3_finalize(it->stmt);
            it->stmt = NULL;
        }
    }
    return JIT_ITER_DONE;
}

int glow_is_generator(Value v) {
    return GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_GENERATOR;
}

/* The generator whose body this thread is running (the innermost one, when
   one generator's body steps another). OP_YIELD saves into it. */
static THREAD_LOCAL Generator *gen_running = NULL;

/* Run g's body to its next `yield`: put its registers back in a fresh
   window at the top of the VM stack and continue at the saved instruction
   (the first one, on the first call). The body runs in the interpreter
   only (its bytecode is marked so the JIT leaves it alone). */
/* ---- Closing generators ----
   close() raises the close signal at the yield a generator is paused at:
   its finally blocks run (a catch in a generator's body passes the signal
   on, see NODE_TRY_CATCH in compiler.c), and the generator is done. A
   generator paused inside a try that the program can no longer reach is
   closed too: the GC keeps it alive and queues it (gc_gen_register), and
   the next call the interpreter starts closes it. At the end of a program
   every generator still paused in a try is closed. */
static THREAD_LOCAL int gen_throw_now = 0;
static Value gen_exit_value(void) {
    if (!glow_vm->gen_exit) {
        glow_vm->gen_exit = value_string_copy("generator closed");
        gc_register_constant_root(glow_vm->gen_exit);
    }
    return glow_vm->gen_exit;
}
int glow_gen_is_exit(Value v) { return glow_vm->gen_exit && v == glow_vm->gen_exit; }
static int gen_in_try(Bytecode *bc, int idx) {
    for (int i = 0; i < bc->exception_count; i++)
        if (idx >= bc->exception_table[i].start_pc && idx < bc->exception_table[i].end_pc) return 1;
    return 0;
}
int glow_gen_needs_close(Generator *g) {
    return g->state == GEN_SUSPENDED && g->pc > 0 && gen_in_try(AS_CLOSURE(g->body)->body, g->pc - 1);
}
static void gen_done(Generator *g) {
    g->state = GEN_DONE;
    free(g->regs);
    g->regs = NULL;
    g->nregs = 0;
}
Value glow_gen_close(Generator *g) {
    if (g->state == GEN_CREATED) { gen_done(g); return value_none(); }
    if (g->state == GEN_RUNNING) {
        char msg[200];
        snprintf(msg, sizeof msg, "generator %.80s is running: its own body cannot close it", g->name ? g->name : "");
        pending_exception = value_string_copy(msg);
        has_exception = 1;
        return value_none();
    }
    if (g->state != GEN_SUSPENDED) return value_none();
    Value ex = gen_exit_value();
    StackTrace *saved_trace = exception_stack_trace;
    exception_stack_trace = NULL;
    g->closing = 1;
    int done;
    glow_gen_resume(g, &done);
    if (has_exception) {
        if (pending_exception == ex) {
            has_exception = 0;
            pending_exception = 0;
            free(exception_stack_trace);
            exception_stack_trace = saved_trace;
        } else {
            free(saved_trace);
        }
        return value_none();
    }
    exception_stack_trace = saved_trace;
    if (!done) {
        /* A yield in a finally block: it cannot pause again. */
        gen_done(g);
        char msg[200];
        snprintf(msg, sizeof msg, "generator %.80s yielded a value while being closed", g->name ? g->name : "");
        pending_exception = value_string_copy(msg);
        has_exception = 1;
    }
    return value_none();
}
Value glow_native_gen_close(int argc, Value *args) {
    if (argc < 1 || !glow_is_generator(args[0])) return value_none();
    return glow_gen_close((Generator*)(uintptr_t)(args[0] & MASK_PAYLOAD));
}
/* Close the generators the GC queued. An error from one of their finally
   blocks has no caller to go to: it is reported and the program goes on. */
void glow_gen_run_pending(void) {
    static THREAD_LOCAL int busy = 0;
    if (busy) return;
    busy = 1;
    while (glow_heap->gen_pending_count > 0) {
        Generator *g = gc_gen_pending_peek();
        glow_gen_close(g);
        gc_gen_pending_pop();
        if (has_exception) {
            char *m = value_to_new_cstring(pending_exception);
            fflush(stdout);
            fprintf(stderr, "Error in a finally block of generator %s, closed because nothing used it any more: %s\n", g->name ? g->name : "", m ? m : "");
            free(m);
            has_exception = 0;
            pending_exception = 0;
            free(exception_stack_trace);
            exception_stack_trace = NULL;
        }
    }
    busy = 0;
}
static void gen_close_registered(Generator *g) {
    if (!glow_gen_needs_close(g)) return;
    gc_gen_pending_add(g);
}
/* The end of the program: every generator still paused in a try is on the
   GC's list (reachable or not, as only a collection drops one), so close
   them all, without a collection. */
void glow_gen_close_all(void) {
    gc_gen_for_each_registered(gen_close_registered);
    if (glow_heap->gen_pending_count > 0) glow_gen_run_pending();
}

Value glow_gen_resume(Generator *g, int *done) {
    *done = 0;
    if (g->state == GEN_DONE) { *done = 1; return value_none(); }
    if (g->state == GEN_RUNNING) {
        char msg[200];
        snprintf(msg, sizeof msg, "generator %.80s is already running (its body cannot step it)", g->name ? g->name : "");
        pending_exception = value_string_copy(msg);
        has_exception = 1;
        return value_none();
    }
    Closure *c = AS_CLOSURE(g->body);
    Bytecode *bc = c->body;
    int base = vm_stack_top;
    int needed = base + bc->local_count + 16;
    if (glow_stack_low() || needed + 512 >= vm_stack_size) {
        pending_exception = value_string_copy("Maximum recursion depth exceeded");
        has_exception = 1;
        return value_none();
    }
    for (int i = 0; i < bc->local_count; i++)
        vm_stack[base + i] = i < g->nregs ? g->regs[i] : value_none();
    int saved_top = vm_stack_top;
    vm_stack_top = needed;
    Generator *outer = gen_running;
    gen_running = g;
    g->state = GEN_RUNNING;
    g->yielded = 0;
    Instruction *start = g->pc > 0 ? &bc->code[g->pc] : NULL;
    if (g->closing && g->pc > 0) {
        /* close(): go back to the yield it paused at, which raises the
           close signal there, so the try blocks around it see it. */
        g->closing = 0;
        start = &bc->code[g->pc - 1];
        gen_throw_now = 1;
    }
    Value v = run_bytecode(bc, start, c, base);
    gen_running = outer;
    vm_stack_top = saved_top;
    if (g->yielded && !has_exception) {
        g->state = GEN_SUSPENDED;
        return v;
    }
    /* Finished: returned, ran off its end, or raised. */
    g->state = GEN_DONE;
    free(g->regs);
    g->regs = NULL;
    g->nregs = 0;
    *done = 1;
    return value_none();
}

/* OP_YIELD: save the running generator's registers and the instruction
   after this one. Returns 0 when this frame is not a generator's body. */
static int gen_save(Bytecode *bc, Value *R, Instruction *next) {
    Generator *g = gen_running;
    if (!g || g->state != GEN_RUNNING || AS_CLOSURE(g->body)->body != bc) return 0;
    int n = bc->local_count;
    if (g->nregs != n) {
        Value *r = realloc(g->regs, sizeof(Value) * (n > 0 ? n : 1));
        if (!r) return 0;
        g->regs = r;
        g->nregs = n;
    }
    memcpy(g->regs, R, sizeof(Value) * (size_t)n);
    g->pc = (int)(next - bc->code);
    g->yielded = 1;
    if (!g->registered && gen_in_try(bc, g->pc - 1)) {
        g->registered = 1;
        gc_gen_register(g);
    }
    /* An old generator now holds young values. */
    gc_write_barrier((GCObject*)g, value_none());
    return 1;
}

/* The first value of `for each a, b in x`. Only reached after a successful
   numbered step, over a counter, a generator or a snapshot by __pairs_flat. */
Value jit_iter_index(Value vit) {
    GCObject *obj = (GCObject*)(uintptr_t)(vit & MASK_PAYLOAD);
    if (obj->type == OBJ_COUNTER) return value_int(((Counter*)obj)->index++);
    Iterator *it = (Iterator*)obj;
    if (GET_TYPE(it->iterable) == VAL_LIST) return AS_LIST(it->iterable)->items[it->index - 2];
    return value_int(it->index++);
}

/* `not`, `in` and slicing, shared by the interpreter and compiled code. */
Value glow_not(Value v) { return value_bool(!value_truthy(v)); }

/* "greet() takes 2 arguments but 3 were given". name is the function's
   internal name: "Class::method" shows as Class.method, "Class::init" as
   Class(), and "lambda_7" as lambda. Raises; returns 0. */
/* The arguments from fe's ...rest position on (args excludes self) become
   one list in that slot. Returns the new argument count. A **opts slot (the
   last) is never filled by position: it is left out of the count, so it
   reads as none and gets its default, an empty dict; name = value calls
   fill it in glow_call_kw (stdlib.c). Without a ...rest, more positional
   arguments than the other parameters is an error: the count returned is
   then one too high, so the arity check fails (glow_arity_error takes the
   one back off). */
int glow_pack_rest(FuncEntry *fe, Value *args, int argc) {
    int kw = (fe->rest_param & REST_KW) != 0;
    if (!(fe->rest_param & REST_LIST)) {
        int fixed = fe->param_count - kw;
        return argc > fixed ? argc + 1 : argc;
    }
    int r = fe->param_count - 1 - kw;   /* the ...rest slot */
    if (r < 0 || argc <= r) return argc;
    List *l = list_new(argc - r);
    Value lv = value_list(l);
    for (int i = r; i < argc; i++) list_push(l, args[i]);
    args[r] = lv;
    return r + 1;
}

/* Clear a C array of values a call path used. The collector scans the
   interpreter's C stack conservatively, and run_bytecode's frame lives as
   long as the program: a stale copy left in one of these arrays kept what
   it pointed to alive (binary_trees kept a 29 MB tree for its whole run).
   Volatile, so the compiler cannot drop the stores as dead. */
static inline void glow_wipe_values(Value *p, int n) {
    volatile Value *v = p;
    for (int i = 0; i < n; i++) v[i] = 0;
}

int glow_arity_error(const char *name, int given, int params) {
    char shown[160];
    const char *n = name ? name : "function";
    /* A function with a **opts parameter (and no ...rest): neither the
       count of what was given (see glow_pack_rest) nor the parameters
       include that slot. */
    FuncEntry *kfe = name ? func_get(name) : NULL;
    if (kfe && (kfe->rest_param & REST_KW) && !(kfe->rest_param & REST_LIST) && params == kfe->param_count) { given--; params--; }
    if (n[0] == '@') n++;   /* a decorated function (see decorate in glowlang.y) */
    const char *colon = strstr(n, "::");
    if (strncmp(n, "lambda_", 7) == 0) snprintf(shown, sizeof shown, "lambda");
    else if (colon && strcmp(colon + 2, "init") == 0) snprintf(shown, sizeof shown, "%.*s", (int)(colon - n), n);
    else if (colon) snprintf(shown, sizeof shown, "%.*s.%.80s", (int)(colon - n), n, colon + 2 + (colon[2] == '@'));
    else snprintf(shown, sizeof shown, "%.120s", n);
    char msg[300];
    snprintf(msg, sizeof msg, "%s() takes %d argument%s but %d %s given", shown, params, params == 1 ? "" : "s", given, given == 1 ? "was" : "were");
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return 0;
}
/* Dicts are keyed by text. A number or bool key is stored under its text
   form, so d[1] and d["1"] are the same entry (as str(1) is "1"). Any other
   key (none, a list, a dict, an object) raises and returns 0. The caller
   frees out->owned. */
int glow_dict_key(Value k, DictKey *out) {
    out->owned = NULL;
    k = glow_number_key(k);
    if (GET_TYPE(k) == VAL_STRING) {
        out->hash = glow_string_key_hash(k);
        out->text = (k & MASK_PAYLOAD) ? AS_STRING(k) : "";
        out->len = rope_length(k);
        return 1;
    }
    if (glow_is_dict_key(k)) {
        if (GET_TYPE(k) == VAL_INT) {
            out->len = (size_t)glow_int_to_text(AS_INT(k), out->num);
            out->text = out->num;
        } else {
            out->text = out->owned = value_to_new_cstring(k);
            out->len = strlen(out->text);
        }
        out->hash = glow_key_hash(out->text, out->len);
        return 1;
    }
    char msg[160];
    snprintf(msg, sizeof msg, "a dictionary key must be text, a number or true/false (got %s)", glow_type_name(k));
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return 0;
}

/* The dict method that key names, or NULL. */
NativeFuncPtr glow_dict_method(Value key) {
    if (GET_TYPE(key) != VAL_STRING) return NULL;
    const char *name = AS_STRING(key);
    NativeFuncPtr fn = NULL;
    switch (name[0]) {   /* most missing keys end here, after one byte */
        case 'h': if (strcmp(name, "has") == 0) fn = native_dict_has; break;
        case 'k': if (strcmp(name, "keys") == 0) fn = native_dict_keys; break;
        case 'v': if (strcmp(name, "values") == 0) fn = native_dict_values; break;
        case 'r': if (strcmp(name, "remove") == 0) fn = native_dict_remove; break;
        case 'm': if (strcmp(name, "merge") == 0) fn = native_dict_merge; break;
    }
    return fn && strlen(name) == rope_length(key) ? fn : NULL;
}

/* d[key] when the dict has no such key, or has none there: the dict method
   of that name, or none. */
Value glow_dict_missing(Value d, Value key) {
    NativeFuncPtr fn = glow_dict_method(key);
    return fn ? bound_native_method_new(d, fn) : value_none();
}

/* d[k] = v: a string key that is new becomes the key itself; a number or
   bool goes in as its text. Returns 0 with the error raised for a bad key, or
   when there is no memory. */
int glow_dict_store(Dict *d, Value k, Value v) {
    if (GET_TYPE(k) != VAL_STRING) k = glow_number_key(k);
    if (GET_TYPE(k) == VAL_STRING) { dict_set_v(d, k, v); return !has_exception; }
    if (GET_TYPE(k) == VAL_INT) {
        char text[GLOW_INT_TEXT];
        size_t len = (size_t)glow_int_to_text(AS_INT(k), text);
        dict_set_h(d, text, len, glow_key_hash(text, len), v);
        return !has_exception;
    }
    DictKey key;
    if (!glow_dict_key(k, &key)) return 0;
    dict_set_h(d, key.text, key.len, key.hash, v);
    free(key.owned);
    return !has_exception;
}

/* The position of the first item of l that equals v, or -1. */
int list_find(List *l, Value v) {
    const Value *items = l->items;
    int n = l->size;
    if (IS_INT(v)) {
        for (int i = 0; i < n; i++) if (items[i] == v || (!IS_INT(items[i]) && val_eq(items[i], v))) return i;
    } else if (GET_TYPE(v) == VAL_STRING) {
        for (int i = 0; i < n; i++) if (GET_TYPE(items[i]) == VAL_STRING && str_same(items[i], v)) return i;
    } else {
        for (int i = 0; i < n; i++) if (val_eq(items[i], v)) return i;
    }
    return -1;
}

Value glow_in(Value elem, Value coll) {
    int found = 0;
    if (GET_TYPE(coll) == VAL_LIST) {
        found = list_find(AS_LIST(coll), elem) >= 0;
    } else if (GET_TYPE(coll) == VAL_DICT) {
        /* A key whose value is none (JSON null) is still in the dict. A key
           that cannot be one (none, a list ...) is simply not in it. */
        if (glow_is_dict_key(elem)) {
            found = dict_get_idx_v(AS_DICT(coll), elem) >= 0;
        }
    } else if (GET_TYPE(coll) == VAL_STRING) {
        if (GET_TYPE(elem) == VAL_STRING && glow_text_find(coll, elem, 0) >= 0) found = 1;
    } else if (is_set(coll)) {
        found = glow_set_has(coll, elem);
    } else if (is_buffer(coll)) {
        GlowBuffer *b = AS_BUFFER(coll);
        if (GET_TYPE(elem) == VAL_INT || GET_TYPE(elem) == VAL_FLOAT) found = glow_buffer_has(b, val_to_double(elem));
        else for (int64_t i = 0; i < b->count && !found; i++) found = val_eq(glow_buffer_at(b, i), elem);
    }
    return value_bool(found);
}

/* VAL_DEOPT_SENTINEL when obj is not a string or a list: OP_SLICE raises. */
Value glow_slice(Value obj, Value startV, Value endV) {
    if (is_buffer(obj)) return VAL_DEOPT_SENTINEL;
    if (GET_TYPE(obj) != VAL_STRING && GET_TYPE(obj) != VAL_LIST) return VAL_DEOPT_SENTINEL;
    int slen = 0;
    if (GET_TYPE(obj) == VAL_STRING) {
        slen = (int)glow_str_len(obj);   /* characters */
    } else if (GET_TYPE(obj) == VAL_LIST) {
        slen = AS_LIST(obj)->size;
    }
    int s = 0;
    if (GET_TYPE(startV) == VAL_INT) {
        int val = (int)AS_INT(startV);
        if (val == -999999) s = 0;
        else if (val < 0) s = val + slen;
        else s = val;
    }
    int e = slen;
    if (GET_TYPE(endV) == VAL_INT) {
        int val = (int)AS_INT(endV);
        if (val == -999999) e = slen;
        else if (val < 0) e = val + slen;
        else e = val;
    }
    if (s < 0) s = 0;
    if (e > slen) e = slen;
    if (e < 0) e = 0;
    if (s > e) s = e;
    if (GET_TYPE(obj) == VAL_STRING) {
        size_t a = glow_str_byte_offset(obj, s), b = glow_str_byte_offset(obj, e);
        Value part = value_string_copy_len(AS_STRING(obj) + a, b - a);
        /* Cut between characters, so counted already. With stray bytes only a
           count can tell whether this part has some. */
        if (!glow_str_has_stray(obj)) ((GCString*)(uintptr_t)(part & MASK_PAYLOAD))->nchars1 = e - s + 1;
        return part;
    }
    if (GET_TYPE(obj) == VAL_LIST) {
        List *rl = list_new(e - s);
        if (!rl->items) return value_list(rl);   /* no memory: the error is raised */
        memcpy(rl->items, AS_LIST(obj)->items + s, sizeof(Value) * (size_t)(e - s));   /* new, so young: no write barrier */
        rl->size = e - s;
        return value_list(rl);
    }
    return VAL_DEOPT_SENTINEL;
}

/* The closure fe runs with when code running in `from` calls it by name: from
   itself when it calls itself, or the function nested beside it that `from`
   captured. NULL: fe runs without captured variables. */
static Closure *callee_closure(Closure *from, FuncEntry *fe) {
    if (!from || from->body == fe->body) return from;
    if (!fe->nested) return NULL;
    for (int i = 0; i < from->captured_count; i++) {
        if (strcmp(from->captured_names[i], fe->nested) != 0) continue;
        Value v = from->captured_values[i];
        int is_it = GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_CLOSURE && AS_CLOSURE(v)->body == fe->body;
        return is_it ? AS_CLOSURE(v) : NULL;
    }
    return NULL;
}

/* Where closure c holds the variable that instruction pc (OP_LOAD_VAR or
   OP_STORE_VAR) names, or NULL when it did not capture it. The place is the
   same for every closure that shares its body's names, so pc remembers it. */
static inline Value *captured_variable(Closure *c, Instruction *pc) {
    const char **names = c->captured_names;
    if (names && pc->cache[0].key == (void*)names)
        return pc->cache[0].val < 0 ? NULL : &c->captured_values[pc->cache[0].val];
    const char *name = glow_vm->globals.names[pc->arg];
    if (!name) return NULL;
    int i = 0;
    while (i < c->captured_count && strcmp(names[i], name) != 0) i++;
    if (i == c->captured_count) i = -1;
    if (names && !c->own_names) { pc->cache[0].key = (void*)names; pc->cache[0].val = i; }
    return i < 0 ? NULL : &c->captured_values[i];
}

/* The value of the global in slot, for code running with closure c (or NULL).
   Returns 0 when nothing anywhere declares its name (a typo, or a variable
   that does not exist); a declared global that holds none is fine. */
static int load_global(int slot, Closure *c, Value *out) {
    Value v = glow_vm->globals.values[slot];
    if (GET_TYPE(v) == VAL_NONE) {
        const char *name = glow_vm->globals.names[slot];
        FuncEntry *fe = name ? func_get(name) : NULL;
        if (fe) v = bound_method_new(value_none(), fe);
        else if (!global_slot_declared(slot)) return 0;
    }
    /* A nested function used as a value, not called by name. */
    if (c && GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_BOUND_METHOD &&
        AS_BOUND_METHOD(v)->method && AS_BOUND_METHOD(v)->method->nested) {
        Closure *nested = callee_closure(c, AS_BOUND_METHOD(v)->method);
        if (nested) v = value_closure(nested);
    }
    *out = v;
    return 1;
}

static void store_variable(Closure *c, Instruction *pc, Value v) {
    Value *at = c ? captured_variable(c, pc) : NULL;
    if (at) {
        *at = v;
        gc_write_barrier((GCObject*)c, v);
        return;
    }
    glow_vm->globals.values[pc->arg] = v;
    if (!global_slot_declared(pc->arg)) global_mark_declared(pc->arg); /* assigned, so defined */
}

/* OP_LOAD_VAR and OP_STORE_VAR in compiled code of a nested function. For an
   undefined name the load returns the deopt sentinel, and the interpreter
   raises the error. */
Value jit_load_captured(Instruction *pc) {
    Closure *c = glow_thread_ctx.closure;
    Value *at = c ? captured_variable(c, pc) : NULL;
    if (at) return *at;
    Value v;
    return load_global(pc->arg, c, &v) ? v : VAL_DEOPT_SENTINEL;
}
void jit_store_captured(Instruction *pc, Value v) { store_variable(glow_thread_ctx.closure, pc, v); }

/* A call by name in compiled code of a nested function: see callee_closure. */
Value jit_call_nested_helper(const char *name, int argc, Value *args, Instruction *pc) {
    FuncEntry *fe = func_get(name);
    Closure *c = fe && fe->body ? callee_closure(glow_thread_ctx.closure, fe) : NULL;
    if (c) {
        if (call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
        return jit_call_closure(c, argc, args, pc);
    }
    return jit_call_helper_name(name, argc, args, pc);
}

/* The nested function c was just defined, among the variables of parent (at
   regs). Those defined before it in the same run of parent captured nothing
   under its name, or, when it is written after them in a loop, what an earlier
   round defined: give them this one, so that they can call it too. */
static void show_nested_function(Closure *c, FuncEntry *parent, Value *regs) {
    const char *name = c->body->owner->nested;
    for (int i = 0; i < parent->local_count; i++) {
        Value v = regs[parent->local_regs[i]];
        if (GET_TYPE(v) != VAL_OBJECT || !(v & MASK_PAYLOAD) || GET_OBJ_TYPE(v) != OBJ_CLOSURE) continue;
        Closure *other = AS_CLOSURE(v);
        if (other->scope != c->scope || other == c || strcmp(other->body->owner->nested, parent->local_names[i]) != 0) continue;
        int later = c->body->owner->nested_at > other->body->owner->nested_at;
        for (int k = 0; k < other->captured_count; k++) {
            if (strcmp(other->captured_names[k], name) != 0) continue;
            Value old = other->captured_values[k];
            if (GET_TYPE(old) == VAL_NONE || (later && GET_TYPE(old) == VAL_OBJECT && (old & MASK_PAYLOAD) &&
                GET_OBJ_TYPE(old) == OBJ_CLOSURE && AS_CLOSURE(old)->body == c->body)) {
                other->captured_values[k] = value_closure(c);
                gc_write_barrier((GCObject*)other, value_closure(c));
            }
            break;
        }
    }
}

/* OP_LAMBDA: puts in its register the closure it makes, with the values that
   the enclosing function's variables (at regs) and those of the closure that
   function runs with (current, or NULL) have now. on_stack: it never leaves
   this activation, so it can live in its arena. */
static void make_closure(Instruction *pc, Value *regs, Closure *current, int on_stack) {
    FuncEntry *fe = func_get((const char*)pc->ptr);
    if (!fe) { pending_exception = value_string_copy("LAMBDA function not found"); has_exception = 1; return; }
    Closure *c = on_stack ? gc_alloc_stack(sizeof(Closure), OBJ_CLOSURE) : gc_alloc(sizeof(Closure), OBJ_CLOSURE);
    c->param_count = fe->param_count; c->params = fe->params; c->body = fe->body;
    FuncEntry *parent_fe = (FuncEntry*)pc->cache[0].key;
    int capture_size = 0;
    if (parent_fe) capture_size += parent_fe->local_count;
    if (current) capture_size += current->captured_count;
    c->captured_count = capture_size;
    c->own_names = 0;
    if (capture_size > 0) {
        /* Closures of one body nearly always capture the same names in
           the same order: the enclosing function's, then those of the
           closure it runs with, when that shares its names too. They
           share one array, which stays as long as the body. */
        const char **outer = current ? current->captured_names : NULL;
        int outer_shared = !current || !current->own_names;
        const char **names = NULL;
        if (outer_shared && fe->body->captured_names && fe->body->captured_count == capture_size && fe->body->captured_outer == outer)
            c->captured_names = fe->body->captured_names;
        else c->captured_names = names = malloc(sizeof(const char*) * capture_size);
        c->captured_values = malloc(sizeof(Value) * capture_size);
        /* Lookups take the first match, so the enclosing function's own
           variables come before the ones it inherited. */
        int idx = 0;
        if (parent_fe) {
            for (int i=0; i<parent_fe->local_count; i++) {
                if (names) names[idx] = parent_fe->local_names[i];
                c->captured_values[idx] = regs[parent_fe->local_regs ? parent_fe->local_regs[i] : i];
                idx++;
            }
        }
        if (current) {
            for (int i=0; i<current->captured_count; i++) {
                if (names) names[idx] = current->captured_names[i];
                c->captured_values[idx] = current->captured_values[i];
                idx++;
            }
        }
        if (names && outer_shared && !fe->body->captured_names) {
            fe->body->captured_names = names;
            fe->body->captured_count = capture_size;
            fe->body->captured_outer = outer;
        } else if (names) c->own_names = 1;
    } else {
        c->captured_names = NULL;
        c->captured_values = NULL;
    }
    regs[pc->r0] = value_closure(c);
    c->scope = 0;
    if (fe->nested && parent_fe) {
        if (GET_TYPE(regs[pc->r1]) != VAL_INT) regs[pc->r1] = value_int(++glow_vm->nested_scopes);
        c->scope = AS_INT(regs[pc->r1]);
        show_nested_function(c, parent_fe, regs);
    }
}
/* OP_LAMBDA in compiled code. glow_thread_ctx.closure is only this code's own
   when the code captures (see jit_enter). */
void jit_make_closure(Instruction *pc, Value *regs, int captures) {
    make_closure(pc, regs, captures ? glow_thread_ctx.closure : NULL, 0);
}

Value run_bytecode(Bytecode *bc, Instruction *start_pc, Closure *current_closure, int base_reg) {
     #ifdef _WIN32
     glow_ensure_veh();
     #endif
     if (glow_entrydbg) { fprintf(stderr, "[ENTER] owner=%s start_pc=%p count=%d jf=%d local_count=%d base_reg=%d\n", (bc->owner&&bc->owner->name)?bc->owner->name:"(null)", (void*)start_pc, bc->count, bc->jit_failed, bc->local_count, base_reg); fflush(stderr); }
     if (glow_stack_low() || base_reg + bc->local_count + VM_STACK_HEADROOM_ENTRY >= vm_stack_size) {
        pending_exception = value_string_copy("Maximum recursion depth exceeded");
        has_exception = 1;
        return value_none();
    }

    call_stack_push(bc->owner, start_pc ? start_pc : bc->code);
    int my_frame_idx = call_stack_ptr - 1;
    int entry_count = bc->count;
    /* A sanity check for corrupted bytecode. It used to stop at 100,000
       instructions, which a script of about 25,000 lines reaches. */
    if (entry_count <= 0 || entry_count > GLOW_MAX_BYTECODE) {
        fprintf(stderr, "[ENTRY-CORRUPT] bc->count=%d owner=%s calls=%d\n", entry_count,
                (bc->owner && bc->owner->name) ? bc->owner->name : "?", call_stack_ptr);
        for (int _s = call_stack_ptr - 1; _s >= 0; _s--)
            fprintf(stderr, "  frame[%d] fe=%s\n", _s,
                    (call_stack[_s].fe && call_stack[_s].fe->name) ? call_stack[_s].fe->name : "?");
        abort();
    }

    if (glow_topprobe) {
        if (vm_stack_top < 0 || vm_stack_top > vm_stack_size) {
            fprintf(stderr, "[TOPCORRUPT] vm_stack_top=%d size=%d owner=%s base_reg=%d lc=%d\n",
                    vm_stack_top, vm_stack_size, (bc->owner&&bc->owner->name)?bc->owner->name:"?", base_reg, bc->local_count);
            abort();
        }
    }

    size_t old_arena_used = stack_arena_used;
    int old_top = vm_stack_top;

    // Ensure the entire call frame and its incoming arguments are rooted for the GC
    if (base_reg + bc->local_count + 16 > vm_stack_top) {
        vm_stack_top = base_reg + bc->local_count + 16;
    }
    /* Generators the GC found unreachable while paused in a try: run their
       finally blocks now, above this frame (see glow_gen_run_pending). */
    if (__builtin_expect(glow_heap->gen_pending_count > 0, 0) && !has_exception) glow_gen_run_pending();

    // static THREAD_LOCAL long total_instructions = 0;
    // static THREAD_LOCAL Trace *recording_trace = NULL;


    int frame_base = frame_pool_used;
    VMFrame *frames = &frame_pool[frame_base];
    int internal_depth = 0;
    /* Value being returned by l_DO_RETURN (OP_RETURN, or a native OSR body
       that ran to completion). */
    Value vm_ret_val = 0;
    GlowVM *const vm = glow_vm;

    /* The VM register stack never moves (compiled code holds pointers into
       it), so running out of it is reported like any other deep recursion. */
#define VM_STACK_HEADROOM 512
/* Parameters the caller did not pass start as none, not as whatever an
   earlier call left in those stack slots. abs_base is the callee's first
   slot, filled the number of slots the caller wrote (self included) and
   total the callee's self and parameter slots. */
/* PACK_REST: before a call's argument count is checked, a callee with a
   ...rest parameter gets its extra arguments (from the rest position on)
   as one list in that slot; `count` becomes the new number of arguments.
   With no extra arguments the slot stays empty and its default, [], fills
   it. Every call path runs this, so it does not matter how the function is
   reached (by name, as a value, as a method or constructor, or spawned). */
#define PACK_REST(fe, args, count) do { \
    FuncEntry *_pf = (fe); \
    if (__builtin_expect(_pf != NULL && _pf->rest_param, 0)) (count) = glow_pack_rest(_pf, (args), (count)); \
} while (0)
#define CLOSURE_FE(c) ((c)->body ? (c)->body->owner : NULL)
#define CHECK_ARITY(name, given, params) do { \
    if ((given) > (params)) { glow_arity_error((name), (given), (params)); goto l_OP_THROW; } \
} while (0)
#define CLOSURE_NAME(c) ((c)->body && (c)->body->owner ? (c)->body->owner->name : "function")

#define CLEAR_MISSING_ARGS(abs_base, filled, total) do { \
    for (int _k = (filled); _k < (total); _k++) vm_stack[(abs_base) + _k] = value_none(); \
} while (0)
#define DO_CALL(target_bc, target_closure, new_base_reg, target_ret_reg) \
    DO_CALL_AT(target_bc, target_closure, new_base_reg, target_ret_reg, 0)
/* Push a frame and continue in the callee at instruction start_idx. A
   non-zero start_idx resumes a call that compiled code began, so the
   callee's locals already hold live values and are not cleared. */
#define DO_CALL_AT(target_bc, target_closure, new_base_reg, target_ret_reg, start_idx) do { \
    int _eval_new_base = (new_base_reg); \
    int _start_idx = (start_idx); \
    if (__builtin_expect(call_stack_ptr >= GLOW_MAX_CALLS || \
                         frame_base + internal_depth >= GLOW_MAX_VM_FRAMES - 1 || \
                         _eval_new_base + (target_bc)->local_count + VM_STACK_HEADROOM >= vm_stack_size, 0)) { \
        pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW; } \
    GLOW_GIL_POLL(vm); \
    call_stack[my_frame_idx].pc = pc;   /* the line a stack trace shows */ \
    frames[internal_depth].bc = bc; \
    frames[internal_depth].pc = pc; \
    frames[internal_depth].closure = current_closure; \
    frames[internal_depth].base_reg = base_reg; \
    frames[internal_depth].ret_reg = target_ret_reg; \
    frames[internal_depth].old_arena_used = old_arena_used; \
    frames[internal_depth].my_frame_idx = my_frame_idx; \
    frames[internal_depth].old_top = old_top; \
    internal_depth++; \
    frame_pool_used = frame_base + internal_depth; \
    call_stack_push((target_bc)->owner, (target_bc)->code + _start_idx); \
    bc = (target_bc); \
    pc = (target_bc)->code + _start_idx; \
    current_closure = (target_closure); \
    base_reg = _eval_new_base; \
    my_frame_idx = call_stack_ptr - 1; \
    old_arena_used = stack_arena_used; \
    old_top = vm_stack_top; \
    if (__builtin_expect(base_reg + bc->local_count > vm_stack_top, 0)) vm_stack_top = base_reg + bc->local_count; \
    if (_start_idx == 0) \
        for (int _i = bc->preserved_locals; _i < bc->local_count; _i++) vm_stack[base_reg + _i] = value_none(); \
    goto l_DISPATCH; \
} while(0)

/* Call `cfe` (a named function) through its compiled code `jf`. If the
   compiled code declines to run, the interpreter makes the call itself; if it
   stops part-way (deopt, or an exception it leaves to the interpreter), the
   interpreter resumes it in the frame it was using. Neither case nests a C
   level run_bytecode, so recursion depth is bounded by the VM stack only. */
#define CALL_VIA_JIT(jf, cfe, cclosure) do { \
    int _dpc = -1, _fbase = 0; \
    Value _res = vm_call_jit_direct((jf), (cfe), (cclosure), base_reg + pc->r2, &_dpc, &_fbase); \
    if (__builtin_expect(IS_DEOPT(_res), 0)) { \
        if (_dpc < 0) DO_CALL((cfe)->body, (cclosure), base_reg + pc->r2, pc->r0); \
        DO_CALL_AT((cfe)->body, (cclosure), _fbase, pc->r0, _dpc); \
    } \
    if (has_exception) { R(pc->r0) = pending_exception; goto l_OP_THROW; } \
    R(pc->r0) = _res; \
} while (0)

/* Call closure cc: through its compiled code when there is some. */
#define CALL_CLOSURE(cc) do { \
    Closure *_cc = (cc); \
    FuncEntry *_cfe = _cc->body->owner; \
    if (_cfe && _cfe->body == _cc->body && !glow_closure_stack_low()) { \
        func_maybe_tier_up(_cfe); \
        void *_code = _cc->body->jit_code ? _cc->body->jit_code : _cc->body->baseline_jit_code; \
        if (_code) { CALL_VIA_JIT(_code, _cfe, _cc); pc++; goto l_DISPATCH; } \
    } \
    DO_CALL(_cc->body, _cc, base_reg + pc->r2, pc->r0); \
} while (0)

/* Loop back-edge: let a waiting thread run, count iterations, and once the
   loop is hot switch into compiled code at the loop header (on-stack
   replacement). */
#define BACKEDGE(target_idx) do { \
    GLOW_GIL_POLL(vm); \
    if (__builtin_expect(++bc->loop_iterations > GLOW_OSR_THRESHOLD, 0) && !bc->osr_failed && !glow_nojitexec && \
        !(trace_mode | debug_mode | profiling_active)) { \
        if (!bc->osr_entries) jit_compile_osr(bc); \
        void *_osr = bc->osr_entries ? bc->osr_entries[(target_idx)] : NULL; \
        if (_osr) { \
            int _deopt_pc = 0; \
            Value _res = jit_enter(bc->captures, current_closure, _osr, &vm_stack[base_reg], &_deopt_pc); \
            if (IS_DEOPT(_res)) { \
                /* Exiting before doing any work: this entry cannot help. */ \
                if (_deopt_pc == (target_idx)) bc->osr_entries[(target_idx)] = NULL; \
                pc = &bc->code[_deopt_pc]; DISPATCH(); \
            } \
            vm_ret_val = _res; goto l_DO_RETURN; \
        } \
    } \
} while (0)

    Instruction *pc = start_pc ? start_pc : bc->code;

    if (!start_pc && bc->count > 0) {
        bc->exec_count++;
        if (bc->jit_tier == JIT_TIER_INTERP && !bc->baseline_jit_code && !bc->jit_failed) {
            if (glow_no_baseline) bc->jit_failed = 1;
            const char *only = glow_base_only;
            if (only) { fprintf(stderr, "[GATE] owner=%s only=%s jit_failed_before=%d\n", (bc->owner&&bc->owner->name)?bc->owner->name:"(null)", only, bc->jit_failed); fflush(stderr); }
            if (only && bc->owner && bc->owner->name && strcmp(only, bc->owner->name) != 0) bc->jit_failed = 1;
            if (bc->exec_count > 5) {
                if (bc->count <= 0 || bc->count > GLOW_MAX_BYTECODE) {
                    fprintf(stderr, "[CORRUPT] bc->count=%d (entry=%d) owner=%s exec_count=%d\n",
                            bc->count, entry_count, (bc->owner && bc->owner->name) ? bc->owner->name : "?", bc->exec_count);
                    for (int _s = call_stack_ptr - 1; _s >= 0; _s--)
                        fprintf(stderr, "  frame[%d] fe=%s\n", _s,
                                (call_stack[_s].fe && call_stack[_s].fe->name) ? call_stack[_s].fe->name : "?");
                    abort();
                }
                if (glow_optgate) jit_compile(bc); else jit_compile_baseline(bc);
            }
        }
        if (bc->jit_tier == JIT_TIER_BASELINE && !bc->jit_code && !bc->jit_failed) {
            if (bc->exec_count > 50) {
                jit_compile(bc);
            }
        }
    }

    /* Native entry: run the compiled body if there is one. A deopt hands back
       the instruction to resume at; the JIT has already written every local
       it computed into the register file, so those must not be cleared. */
    /* Resuming at instruction 0 is a fresh call (callers use it when the JIT
       declines to run), so its locals still start out as none. */
    int resumed_mid_function = (start_pc != NULL && start_pc != bc->code);
    if (!start_pc && !glow_nojitexec) {
        void *entry = bc->jit_code ? bc->jit_code : (glow_nobaseexec ? NULL : bc->baseline_jit_code);
        if (entry) {
            int deopt_pc = 0;
            Value res = jit_enter(bc->captures, current_closure, entry, &vm_stack[base_reg], &deopt_pc);
            if (__builtin_expect(IS_DEOPT(res), 0)) {
                pc = &bc->code[deopt_pc];
                resumed_mid_function = 1;
            } else {
                /* Always leave through l_FINISH so the call-stack entry, the
                   recursion depth and vm_stack_top are restored. */
                vm_stack[base_reg] = res;
                goto l_FINISH;
            }
        }
    }
    if (__builtin_expect(base_reg + bc->local_count > vm_stack_top, 0)) vm_stack_top = base_reg + bc->local_count;

    // Clear locals but preserve parameters and 'self' (which are the first local_count registers)
    if (!resumed_mid_function) {
        for (int i = bc->preserved_locals; i < bc->local_count; i++) {
            vm_stack[base_reg + i] = value_none();
        }
    }

#ifdef GLOW_COMPUTED_GOTO
    static void* dt[] = {
        &&l_OP_CONST_INT, &&l_OP_CONST_FLOAT, &&l_OP_CONST_STRING, &&l_OP_CONST_BOOL,
        &&l_OP_LOAD_VAR, &&l_OP_STORE_VAR,
        &&l_OP_ADD, &&l_OP_SUB, &&l_OP_MUL, &&l_OP_DIV, &&l_OP_MOD, &&l_OP_POW, &&l_OP_NEG,
        &&l_OP_LT, &&l_OP_GT, &&l_OP_LTE, &&l_OP_GTE, &&l_OP_EQ, &&l_OP_NEQ,
        &&l_OP_AND, &&l_OP_OR, &&l_OP_NOT,
        &&l_OP_JUMP, &&l_OP_JUMP_IF_FALSE, &&l_OP_JUMP_IF_TRUE,
        &&l_OP_LEN, &&l_OP_RANGE, &&l_OP_TYPE, &&l_OP_APPEND, &&l_OP_INPUT, &&l_OP_SHOW, &&l_OP_WRITE,
        &&l_OP_LIST_LITERAL, &&l_OP_DICT_LITERAL,
        &&l_OP_INDEX, &&l_OP_SLICE, &&l_OP_STORE_INDEX,
        &&l_OP_FUNC_DEF, &&l_OP_CALL, &&l_OP_CALL_SELF_FAST, &&l_OP_TAIL_CALL, &&l_OP_RETURN,
        &&l_OP_FOR_EACH, &&l_OP_FOR_EACH_PAIR,
        &&l_OP_STOP, &&l_OP_SKIP,
        &&l_OP_POP,
        &&l_OP_PUSH_SCOPE, &&l_OP_POP_SCOPE, &&l_OP_STORE_LET,
        &&l_OP_LOAD_LOCAL, &&l_OP_STORE_LOCAL,
        &&l_OP_DICT_KEYS, &&l_OP_DICT_VALUES, &&l_OP_DICT_HAS, &&l_OP_DICT_REMOVE, &&l_OP_DICT_MERGE,
        &&l_OP_MATH_ABS, &&l_OP_MATH_MIN, &&l_OP_MATH_MAX, &&l_OP_MATH_ROUND, &&l_OP_MATH_FLOOR, &&l_OP_MATH_CEIL, &&l_OP_MATH_SQRT, &&l_OP_MATH_CALL,
        &&l_OP_STR_UPPER, &&l_OP_STR_LOWER, &&l_OP_STR_TRIM, &&l_OP_STR_FIND, &&l_OP_STR_REPLACE, &&l_OP_STR_STARTSWITH, &&l_OP_STR_ENDSWITH, &&l_OP_STR_SPLIT,
        &&l_OP_LIST_PUSH, &&l_OP_LIST_POP, &&l_OP_LIST_INSERT, &&l_OP_LIST_REMOVE, &&l_OP_LIST_CONTAINS, &&l_OP_LIST_SORT, &&l_OP_LIST_REVERSE,
        &&l_OP_FILE_READ, &&l_OP_FILE_WRITE, &&l_OP_FILE_APPEND,
        &&l_OP_JOIN_TEXT,
        &&l_OP_LIST_COMP,
        &&l_OP_THROW,
        &&l_OP_TRY_START, &&l_OP_TRY_END,
        &&l_OP_LAMBDA,
        &&l_OP_CALL_VALUE,
        &&l_OP_CLASS_DEF,
        &&l_OP_METHOD_DEF,
        &&l_OP_TRAIT_DEF,
        &&l_OP_USE_TRAIT,
        &&l_OP_GET_PROPERTY,
        &&l_OP_SET_PROPERTY,
        &&l_OP_SPAWN,
        &&l_OP_MOVE,
        &&l_OP_NOP,
        &&l_OP_TRACE_ENTER,
        &&l_OP_PACKED_ADD,
        &&l_OP_PACKED_SUB,
        &&l_OP_PACKED_MUL,
        &&l_OP_PACKED_LOAD,
        &&l_OP_PACKED_STORE,
        &&l_OP_PACKED_FUSED_MUL_ADD,
        &&l_OP_MATRIX_MUL,
        &&l_OP_USE_FILE,
        &&l_OP_ITER_START,
        &&l_OP_ITER_NEXT,
        &&l_OP_IN,
        &&l_OP_ADD_INT, &&l_OP_SUB_INT, &&l_OP_MUL_INT,
        &&l_OP_LT_INT, &&l_OP_GT_INT, &&l_OP_LTE_INT, &&l_OP_GTE_INT, &&l_OP_EQ_INT,
        &&l_OP_CALL_METHOD,
        &&l_OP_ITER_NEXT2,
        &&l_OP_BITAND, &&l_OP_BITOR, &&l_OP_BITXOR, &&l_OP_SHL, &&l_OP_SHR, &&l_OP_FLOORDIV, &&l_OP_BITNOT, &&l_OP_CHECK_UNPACK,
        &&l_OP_YIELD,
        &&l_OP_CHECK_TYPE,
        &&l_OP_C_BODY,
        &&l_OP_TO_TEXT, &&l_OP_ITER_INDEX
    };
#endif

/* Maximum register index relative to base_reg that is considered valid.
 * The compiler/fuzzer sets local_count ≤ 256, but call opcodes can reference
 * argument windows past that.  We pick 4096 as a generous ceiling — any index
 * beyond that in random bytecode is surely garbage.  */
#define VM_REG_LIMIT 4096

/* Clamp loop-count + base so that base+count never exceeds vm_stack_size
 * relative to base_reg.  Used by OP_SHOW, OP_WRITE, OP_LIST_LITERAL, etc. */
#define CLAMP_REG_COUNT(base, count) do { \
    if ((count) < 0) (count) = 0; \
    int _max = vm_stack_size - base_reg - (base); \
    if (_max < 0) _max = 0; \
    if ((count) > _max) (count) = _max; \
} while(0)

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
/* Bounds-checked register access via GCC statement expression (lvalue-safe).
 * OOB indices are redirected to slot 0 which is always valid. */
#define R(idx) vm_stack[({ int _ri = base_reg + (idx); (_ri >= 0 && _ri < vm_stack_size) ? _ri : 0; })]
#else
#define R(idx) vm_stack[base_reg + (idx)]
#endif

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
#define CHECK_FUZZ_TIMEOUT() if (__builtin_expect(in_fuzz_timeout, 0)) { pending_exception = value_string_copy("Fuzzer Timeout"); has_exception = 1; goto l_OP_THROW; }
#else
#define CHECK_FUZZ_TIMEOUT()
#endif

#ifndef GLOW_COMPUTED_GOTO
#define DISPATCH_SWITCH() \
    switch(pc->op) { \
        case OP_CONST_INT: goto l_OP_CONST_INT; \
        case OP_CONST_FLOAT: goto l_OP_CONST_FLOAT; \
        case OP_CONST_STRING: goto l_OP_CONST_STRING; \
        case OP_CONST_BOOL: goto l_OP_CONST_BOOL; \
        case OP_LOAD_VAR: goto l_OP_LOAD_VAR; \
        case OP_STORE_VAR: goto l_OP_STORE_VAR; \
        case OP_ADD: goto l_OP_ADD; \
        case OP_SUB: goto l_OP_SUB; \
        case OP_MUL: goto l_OP_MUL; \
        case OP_DIV: goto l_OP_DIV; \
        case OP_MOD: goto l_OP_MOD; \
        case OP_POW: goto l_OP_POW; \
        case OP_NEG: goto l_OP_NEG; \
        case OP_LT: goto l_OP_LT; \
        case OP_GT: goto l_OP_GT; \
        case OP_LTE: goto l_OP_LTE; \
        case OP_GTE: goto l_OP_GTE; \
        case OP_EQ: goto l_OP_EQ; \
        case OP_NEQ: goto l_OP_NEQ; \
        case OP_AND: goto l_OP_AND; \
        case OP_OR: goto l_OP_OR; \
        case OP_NOT: goto l_OP_NOT; \
        case OP_JUMP: goto l_OP_JUMP; \
        case OP_JUMP_IF_FALSE: goto l_OP_JUMP_IF_FALSE; \
        case OP_JUMP_IF_TRUE: goto l_OP_JUMP_IF_TRUE; \
        case OP_LEN: goto l_OP_LEN; \
        case OP_RANGE: goto l_OP_RANGE; \
        case OP_TYPE: goto l_OP_TYPE; \
        case OP_APPEND: goto l_OP_APPEND; \
        case OP_INPUT: goto l_OP_INPUT; \
        case OP_SHOW: goto l_OP_SHOW; \
        case OP_WRITE: goto l_OP_WRITE; \
        case OP_LIST_LITERAL: goto l_OP_LIST_LITERAL; \
        case OP_DICT_LITERAL: goto l_OP_DICT_LITERAL; \
        case OP_INDEX: goto l_OP_INDEX; \
        case OP_SLICE: goto l_OP_SLICE; \
        case OP_STORE_INDEX: goto l_OP_STORE_INDEX; \
        case OP_FUNC_DEF: goto l_OP_FUNC_DEF; \
        case OP_CALL: goto l_OP_CALL; \
        case OP_CALL_SELF_FAST: goto l_OP_CALL_SELF_FAST; \
        case OP_TAIL_CALL: goto l_OP_TAIL_CALL; \
        case OP_RETURN: goto l_OP_RETURN; \
        case OP_FOR_EACH: goto l_OP_FOR_EACH; \
        case OP_FOR_EACH_PAIR: goto l_OP_FOR_EACH_PAIR; \
        case OP_STOP: goto l_OP_STOP; \
        case OP_SKIP: goto l_OP_SKIP; \
        case OP_POP: goto l_OP_POP; \
        case OP_PUSH_SCOPE: goto l_OP_PUSH_SCOPE; \
        case OP_POP_SCOPE: goto l_OP_POP_SCOPE; \
        case OP_STORE_LET: goto l_OP_STORE_LET; \
        case OP_LOAD_LOCAL: goto l_OP_LOAD_LOCAL; \
        case OP_STORE_LOCAL: goto l_OP_STORE_LOCAL; \
        case OP_DICT_KEYS: goto l_OP_DICT_KEYS; \
        case OP_DICT_VALUES: goto l_OP_DICT_VALUES; \
        case OP_DICT_HAS: goto l_OP_DICT_HAS; \
        case OP_DICT_REMOVE: goto l_OP_DICT_REMOVE; \
        case OP_DICT_MERGE: goto l_OP_DICT_MERGE; \
        case OP_MATH_ABS: goto l_OP_MATH_ABS; \
        case OP_MATH_MIN: goto l_OP_MATH_MIN; \
        case OP_MATH_MAX: goto l_OP_MATH_MAX; \
        case OP_MATH_ROUND: goto l_OP_MATH_ROUND; \
        case OP_MATH_FLOOR: goto l_OP_MATH_FLOOR; \
        case OP_MATH_CEIL: goto l_OP_MATH_CEIL; \
        case OP_MATH_SQRT: goto l_OP_MATH_SQRT; \
        case OP_MATH_CALL: goto l_OP_MATH_CALL; \
        case OP_STR_UPPER: goto l_OP_STR_UPPER; \
        case OP_STR_LOWER: goto l_OP_STR_LOWER; \
        case OP_STR_TRIM: goto l_OP_STR_TRIM; \
        case OP_STR_FIND: goto l_OP_STR_FIND; \
        case OP_STR_REPLACE: goto l_OP_STR_REPLACE; \
        case OP_STR_STARTSWITH: goto l_OP_STR_STARTSWITH; \
        case OP_STR_ENDSWITH: goto l_OP_STR_ENDSWITH; \
        case OP_STR_SPLIT: goto l_OP_STR_SPLIT; \
        case OP_LIST_PUSH: goto l_OP_LIST_PUSH; \
        case OP_LIST_POP: goto l_OP_LIST_POP; \
        case OP_LIST_INSERT: goto l_OP_LIST_INSERT; \
        case OP_LIST_REMOVE: goto l_OP_LIST_REMOVE; \
        case OP_LIST_CONTAINS: goto l_OP_LIST_CONTAINS; \
        case OP_LIST_SORT: goto l_OP_LIST_SORT; \
        case OP_LIST_REVERSE: goto l_OP_LIST_REVERSE; \
        case OP_FILE_READ: goto l_OP_FILE_READ; \
        case OP_FILE_WRITE: goto l_OP_FILE_WRITE; \
        case OP_FILE_APPEND: goto l_OP_FILE_APPEND; \
        case OP_JOIN_TEXT: goto l_OP_JOIN_TEXT; \
        case OP_LIST_COMP: goto l_OP_LIST_COMP; \
        case OP_THROW: goto l_OP_THROW; \
        case OP_TRY_START: goto l_OP_TRY_START; \
        case OP_TRY_END: goto l_OP_TRY_END; \
        case OP_LAMBDA: goto l_OP_LAMBDA; \
        case OP_CALL_VALUE: goto l_OP_CALL_VALUE; \
        case OP_CLASS_DEF: goto l_OP_CLASS_DEF; \
        case OP_METHOD_DEF: goto l_OP_METHOD_DEF; \
        case OP_TRAIT_DEF: goto l_OP_TRAIT_DEF; \
        case OP_USE_TRAIT: goto l_OP_USE_TRAIT; \
        case OP_GET_PROPERTY: goto l_OP_GET_PROPERTY; \
        case OP_SET_PROPERTY: goto l_OP_SET_PROPERTY; \
        case OP_SPAWN: goto l_OP_SPAWN; \
        case OP_MOVE: goto l_OP_MOVE; \
        case OP_NOP: goto l_OP_NOP; \
        case OP_TRACE_ENTER: goto l_OP_TRACE_ENTER; \
        case OP_PACKED_ADD: goto l_OP_PACKED_ADD; \
        case OP_PACKED_SUB: goto l_OP_PACKED_SUB; \
        case OP_PACKED_MUL: goto l_OP_PACKED_MUL; \
        case OP_PACKED_LOAD: goto l_OP_PACKED_LOAD; \
        case OP_PACKED_STORE: goto l_OP_PACKED_STORE; \
        case OP_PACKED_FUSED_MUL_ADD: goto l_OP_PACKED_FUSED_MUL_ADD; \
        case OP_MATRIX_MUL: goto l_OP_MATRIX_MUL; \
        case OP_USE_FILE: goto l_OP_USE_FILE; \
        case OP_ITER_START: goto l_OP_ITER_START; \
        case OP_ITER_NEXT: goto l_OP_ITER_NEXT; \
        case OP_IN: goto l_OP_IN; \
        case OP_ADD_INT: goto l_OP_ADD_INT; \
        case OP_SUB_INT: goto l_OP_SUB_INT; \
        case OP_MUL_INT: goto l_OP_MUL_INT; \
        case OP_LT_INT: goto l_OP_LT_INT; \
        case OP_GT_INT: goto l_OP_GT_INT; \
        case OP_LTE_INT: goto l_OP_LTE_INT; \
        case OP_GTE_INT: goto l_OP_GTE_INT; \
        case OP_EQ_INT: goto l_OP_EQ_INT; \
        case OP_CALL_METHOD: goto l_OP_CALL_METHOD; \
        case OP_ITER_NEXT2: goto l_OP_ITER_NEXT2; \
        case OP_BITAND: goto l_OP_BITAND; \
        case OP_BITOR: goto l_OP_BITOR; \
        case OP_BITXOR: goto l_OP_BITXOR; \
        case OP_SHL: goto l_OP_SHL; \
        case OP_SHR: goto l_OP_SHR; \
        case OP_FLOORDIV: goto l_OP_FLOORDIV; \
        case OP_BITNOT: goto l_OP_BITNOT; \
        case OP_CHECK_UNPACK: goto l_OP_CHECK_UNPACK; \
        case OP_YIELD: goto l_OP_YIELD; \
        case OP_CHECK_TYPE: goto l_OP_CHECK_TYPE; \
        case OP_C_BODY: goto l_OP_C_BODY; \
        case OP_ITER_INDEX: goto l_OP_ITER_INDEX; \
        case OP_TO_TEXT: goto l_OP_TO_TEXT; \
    }

#define DISPATCH() { \
    if (__builtin_expect(has_exception | profiling_active | trace_mode | debug_mode, 0)) { \
        g_dbg_bc = bc; g_dbg_pc = pc; \
        CHECK_FUZZ_TIMEOUT(); \
        if (profiling_active) pc->exec_count++; \
        if (trace_mode) { \
            printf("DEBUG %04d: %-15s r0:%d r1:%d r2:%d arg:%d\n", (int)(pc - bc->code), op_names[pc->op], pc->r0, pc->r1, pc->r2, pc->arg); \
            visualize_stack(base_reg, bc->local_count); \
        } \
        if (debug_mode) { \
            glow_debug_hook(bc, pc, base_reg); \
        } \
        if (has_exception) goto l_OP_THROW; \
    } \
    DISPATCH_SWITCH(); \
}
#else
#define DISPATCH() { \
    if (__builtin_expect(has_exception | profiling_active | trace_mode | debug_mode, 0)) { \
        g_dbg_bc = bc; g_dbg_pc = pc; \
        CHECK_FUZZ_TIMEOUT(); \
    if (profiling_active) pc->exec_count++; \
    if (trace_mode) { \
        printf("DEBUG %04d: %-15s r0:%d r1:%d r2:%d arg:%d\n", (int)(pc - bc->code), op_names[pc->op], pc->r0, pc->r1, pc->r2, pc->arg); \
        visualize_stack(base_reg, bc->local_count); \
    } \
    if (debug_mode) { \
        glow_debug_hook(bc, pc, base_reg); \
    } \
        if (has_exception) goto l_OP_THROW; \
    } \
    goto *dt[pc->op]; \
}
#endif
#ifndef GLOW_COMPUTED_GOTO
/* Re-run the current (just rewritten) instruction without counting it again. */
#define DISPATCH_CURRENT() { DISPATCH_SWITCH(); }
#else
#define DISPATCH_CURRENT() goto *dt[pc->op]
#endif

    l_DISPATCH: DISPATCH();

    l_OP_CONST_INT: R(pc->r0) = value_int(pc->arg); pc++; goto l_DISPATCH;
    l_OP_CONST_FLOAT: R(pc->r0) = *(Value*)pc->ptr; pc++; goto l_DISPATCH;
    l_OP_CONST_STRING: R(pc->r0) = vm_get_const_string((const char*)pc->ptr); pc++; goto l_DISPATCH;
    l_OP_CONST_BOOL: R(pc->r0) = value_bool(pc->arg); pc++; goto l_DISPATCH;
    l_OP_LOAD_VAR: {
        int slot = pc->arg;
        if (slot < 0 || slot >= vm->globals.count) { pending_exception = value_string_copy("LOAD_VAR slot out of bounds"); has_exception = 1; goto l_OP_THROW; }
        Value *at = current_closure ? captured_variable(current_closure, pc) : NULL;
        Value v = at ? *at : vm->globals.values[slot];
        if (!at && (current_closure || GET_TYPE(v) == VAL_NONE) && !load_global(slot, current_closure, &v)) {
            char msg[320];
            const char *var_name = vm->globals.names[slot];
            const char *suggestion = var_name ? glow_suggest_name(var_name) : NULL;
            if (suggestion) snprintf(msg, sizeof(msg), "name '%.120s' is not defined; did you mean '%.120s'?", var_name, suggestion);
            else snprintf(msg, sizeof(msg), "name '%.120s' is not defined", var_name ? var_name : "?");
            pending_exception = value_string_copy(msg);
            has_exception = 1;
            goto l_OP_THROW;
        }
        R(pc->r0) = v;
        pc++; goto l_DISPATCH;
    }
    l_OP_STORE_VAR: {
        int slot = pc->arg;
        if (slot < 0 || slot >= vm->globals.count) { pending_exception = value_string_copy("STORE_VAR slot out of bounds"); has_exception = 1; goto l_OP_THROW; }
        store_variable(current_closure, pc, R(pc->r0));
        pc++; goto l_DISPATCH;
    }
    l_OP_MOVE: R(pc->r0) = R(pc->r1); pc++; DISPATCH_CURRENT();
    l_OP_ADD: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_ADD_INT;
            int64_t ia = AS_INT(a), ib = AS_INT(b);
            int64_t sum = ia + ib;
            if (__builtin_expect(sum >= -140737488355328LL && sum <= 140737488355327LL, 1)) {
                R(pc->r0) = value_int(sum);
                pc++;
                goto l_DISPATCH;
            }
            R(pc->r0) = num_add(a, b);
            pc++;
            goto l_DISPATCH;
        } else if (GET_TYPE(a) == VAL_STRING || GET_TYPE(b) == VAL_STRING) {
            Value r = glow_string_concat(a, b);
            if (has_exception) goto l_OP_THROW;
            R(pc->r0) = r;
            pc++;
            goto l_DISPATCH;
        } else if (GET_TYPE(a) == VAL_LIST && GET_TYPE(b) == VAL_LIST) {
            pc->type = 5;
            R(pc->r0) = value_list(list_joined(AS_LIST(a), AS_LIST(b)));
            pc++;
            goto l_DISPATCH;
        } else {
            if (!is_numeric(a) || !is_numeric(b)) { arith_type_error("+", a, b); goto l_OP_THROW; }
            if (GET_TYPE(a) == VAL_FLOAT || GET_TYPE(b) == VAL_FLOAT) pc->type = 2;
            R(pc->r0) = num_add(a, b);
            pc++;
            goto l_DISPATCH;
        }
    }
    l_OP_SUB: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_SUB_INT;
            int64_t ia = AS_INT(a), ib = AS_INT(b);
            int64_t res = ia - ib;
            if (__builtin_expect(res >= -140737488355328LL && res <= 140737488355327LL, 1)) {
                R(pc->r0) = value_int(res);
                pc++;
                goto l_DISPATCH;
            }
        }
        if (is_set(a) && is_set(b)) { R(pc->r0) = glow_set_op(a, b, '-'); pc++; goto l_DISPATCH; }
        if (!is_numeric(a) || !is_numeric(b)) { arith_type_error("-", a, b); goto l_OP_THROW; }
        R(pc->r0) = num_sub(a, b);
        pc++;
        goto l_DISPATCH;
    }
    l_OP_MUL: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_MUL_INT;
            int64_t ia = AS_INT(a), ib = AS_INT(b);
            int64_t res;
            /* Not `res = ia * ib; res / ib == ia`: the overflow is undefined
               behaviour, and clang drops that check ((-2^47)^2 gave 0). */
            if (__builtin_expect(!__builtin_mul_overflow(ia, ib, &res) && res >= -140737488355328LL && res <= 140737488355327LL, 1)) {
                R(pc->r0) = value_int(res);
                pc++;
                goto l_DISPATCH;
            }
        }
        if (!is_numeric(a) || !is_numeric(b)) {
            Value rep_v;
            if (seq_repeat(a, b, &rep_v)) {
                if (has_exception) goto l_OP_THROW;
                R(pc->r0) = rep_v; pc++; goto l_DISPATCH;
            }
            arith_type_error("*", a, b); goto l_OP_THROW;
        }
        R(pc->r0) = num_mul(a, b);
        pc++;
        goto l_DISPATCH;
    }
    l_OP_DIV: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (!is_numeric(a) || !is_numeric(b)) { arith_type_error("/", a, b); goto l_OP_THROW; }
        if (val_to_double(b) == 0.0) {
            pending_exception = value_string_copy("Division by zero");
            has_exception = 1;
            goto l_OP_THROW;
        }
        if (GET_TYPE(a)==VAL_INT && GET_TYPE(b)==VAL_INT) pc->type = 1; else pc->type = 2;
        R(pc->r0) = num_div(a, b);
        pc++; goto l_DISPATCH;
    }
    l_OP_LT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_LT_INT;
            R(pc->r0) = value_bool(AS_INT(a) < AS_INT(b));
        } else {
            if (!values_comparable(a, b)) { compare_type_error("<", a, b); goto l_OP_THROW; }
            R(pc->r0) = value_bool(value_cmp(a, b) < 0);
        }
        pc++;
        goto l_DISPATCH;
    }
    l_OP_GT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_GT_INT;
            R(pc->r0) = value_bool(AS_INT(a) > AS_INT(b));
        } else {
            if (!values_comparable(a, b)) { compare_type_error(">", a, b); goto l_OP_THROW; }
            R(pc->r0) = value_bool(value_cmp(a, b) > 0);
        }
        pc++;
        goto l_DISPATCH;
    }
    l_OP_LTE: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_LTE_INT;
            R(pc->r0) = value_bool(AS_INT(a) <= AS_INT(b));
        } else {
            if (!values_comparable(a, b)) { compare_type_error("<=", a, b); goto l_OP_THROW; }
            R(pc->r0) = value_bool(!either_nan(a, b) && value_cmp(a, b) <= 0);
        }
        pc++;
        goto l_DISPATCH;
    }
    l_OP_GTE: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_GTE_INT;
            R(pc->r0) = value_bool(AS_INT(a) >= AS_INT(b));
        } else {
            if (!values_comparable(a, b)) { compare_type_error(">=", a, b); goto l_OP_THROW; }
            R(pc->r0) = value_bool(!either_nan(a, b) && value_cmp(a, b) >= 0);
        }
        pc++;
        goto l_DISPATCH;
    }
    l_OP_EQ: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (IS_INT(a) && IS_INT(b)) {
            pc->op = OP_EQ_INT;
            R(pc->r0) = value_bool(AS_INT(a) == AS_INT(b));
        } else {
            R(pc->r0) = value_bool(val_eq(a, b));
        }
        pc++;
        goto l_DISPATCH;
    }
    l_OP_NEQ: R(pc->r0) = value_bool(!val_eq(R(pc->r1), R(pc->r2))); pc++; goto l_DISPATCH;
    l_OP_AND: R(pc->r0) = value_bool(value_truthy(R(pc->r1)) && value_truthy(R(pc->r2))); pc++; goto l_DISPATCH;
    l_OP_OR: R(pc->r0) = value_bool(value_truthy(R(pc->r1)) || value_truthy(R(pc->r2))); pc++; goto l_DISPATCH;
    l_OP_NOT: R(pc->r0) = value_bool(!value_truthy(R(pc->r1))); pc++; goto l_DISPATCH;
    l_OP_JUMP: {
        if (pc->arg < 0 || pc->arg >= bc->count) { pending_exception = value_string_copy("JUMP out of bounds"); has_exception = 1; goto l_OP_THROW; }
        if (pc->arg <= (int)(pc - bc->code)) {
            if (__builtin_expect(bc->jit_tier != JIT_TIER_OPTIMIZING && !bc->jit_failed, 0)) {
                bc->exec_count++;
                if (bc->jit_tier == JIT_TIER_INTERP && !bc->baseline_jit_code && bc->exec_count > 10) {
                    jit_compile_baseline(bc);
                }
                if (bc->jit_tier == JIT_TIER_BASELINE && !bc->jit_code && bc->exec_count > 50) {
                    jit_compile(bc);
                }
            }
            int _target = pc->arg;
            BACKEDGE(_target);
        }
        pc = bc->code + pc->arg; DISPATCH();
    }
    l_OP_JUMP_IF_FALSE: {
        if(!value_truthy(R(pc->r0))) {
            if (pc->arg < 0 || pc->arg >= bc->count) { pending_exception = value_string_copy("JUMP out of bounds"); has_exception = 1; goto l_OP_THROW; }
            if (pc->arg <= (int)(pc - bc->code)) {
                if (__builtin_expect(bc->jit_tier != JIT_TIER_OPTIMIZING && !bc->jit_failed, 0)) {
                    bc->exec_count++;
                    if (bc->jit_tier == JIT_TIER_INTERP && !bc->baseline_jit_code && bc->exec_count > 10) {
                        jit_compile_baseline(bc);
                    }
                    if (bc->jit_tier == JIT_TIER_BASELINE && !bc->jit_code && bc->exec_count > 50) {
                        jit_compile(bc);
                    }
                }
                int _target = pc->arg;
                BACKEDGE(_target);
            }
            pc = bc->code + pc->arg;
        } else {
            pc++;
        }
        DISPATCH();
    }
    l_OP_JUMP_IF_TRUE: {
        if(value_truthy(R(pc->r0))) {
            if (pc->arg < 0 || pc->arg >= bc->count) { pending_exception = value_string_copy("JUMP out of bounds"); has_exception = 1; goto l_OP_THROW; }
            if (pc->arg <= (int)(pc - bc->code)) {
                if (__builtin_expect(bc->jit_tier != JIT_TIER_OPTIMIZING && !bc->jit_failed, 0)) {
                    bc->exec_count++;
                    if (bc->jit_tier == JIT_TIER_INTERP && !bc->baseline_jit_code && bc->exec_count > 10) {
                        jit_compile_baseline(bc);
                    }
                    if (bc->jit_tier == JIT_TIER_BASELINE && !bc->jit_code && bc->exec_count > 50) {
                        jit_compile(bc);
                    }
                }
                int _target = pc->arg;
                BACKEDGE(_target);
            }
            pc = bc->code + pc->arg;
        } else {
            pc++;
        }
        DISPATCH();
    }
    l_OP_FUNC_DEF: pc++; goto l_DISPATCH;
    l_OP_CALL: {
        int ac = pc->arg; const char *n = (const char*)pc->ptr;
        if (!n) {
            pending_exception = value_string_copy("Attempted to call a null function name");
            has_exception = 1; goto l_OP_THROW;
        }
        FuncEntry *fe = func_get(n);
        if (fe && fe->body) PACK_REST(fe, &vm_stack[base_reg + pc->r2], ac);
        if (fe && fe->body) CHECK_ARITY(fe->name, ac, fe->param_count);
        if (fe && fe->body) CLEAR_MISSING_ARGS(base_reg + pc->r2, ac, fe->body->preserved_locals);
        call_stack[my_frame_idx].pc = pc; // Update current frame PC
        /* A nested function calling itself or one beside it. */
        Closure *callee_env = fe && fe->body ? callee_closure(current_closure, fe) : NULL;
        if (callee_env) CALL_CLOSURE(callee_env);
        if (fe && fe->body) {
            TypeSignature sig = compute_signature(&vm_stack[base_reg + pc->r2], fe->param_count);

            void *jit = func_get_specialization(fe, sig);
            // 1. PIC Lookup
            if (pc->cache[0].key == (void*)sig && pc->cache[0].val) {
                bool cache_valid = false;
                for (int i = 0; i < fe->spec_count; i++) {
                    if (fe->specs[i].jit_code == (void*)pc->cache[0].val) {
                        cache_valid = true;
                        break;
                    }
                }
                if (!cache_valid) {
                    pc->cache[0].key = NULL;
                    pc->cache[0].val = 0;
                } else {
                    if (glow_jitdbg) { fprintf(stderr, "[JITRUN] owner=%s SPEC base=%d\n", (fe&&fe->name)?fe->name:"?", base_reg + pc->r2); fflush(stderr); }
                    CALL_VIA_JIT(jit, fe, NULL);
                    pc++; goto l_DISPATCH;
                }
            }

            if (jit && jit != (void*)1) {
                // Update Cache
                pc->cache[0].key = (void*)sig;
                pc->cache[0].val = (intptr_t)jit;

                CALL_VIA_JIT(jit, fe, NULL);
            } else {
                fe->used++;
                func_maybe_tier_up(fe);
                if (fe->body && fe->body->jit_code) {
                    CALL_VIA_JIT(fe->body->jit_code, fe, NULL);
                } else if (fe->body && fe->body->baseline_jit_code && !fe->body->jit_code) {
                    if (glow_jitdbg) { fprintf(stderr, "[JITRUN] owner=%s BASELINE base=%d\n", (fe&&fe->name)?fe->name:"?", base_reg + pc->r2); fflush(stderr); }
                    CALL_VIA_JIT(fe->body->baseline_jit_code, fe, NULL);
                } else {
                    if (fe->used > 10 && fe->spec_count < 8 && !fe->body->jit_failed) {
                        void *jit_check = func_get_specialization(fe, sig);
                        if (!jit_check) {
                            jit_compile_specialized(fe, sig);
                            if (!func_get_specialization(fe, sig)) {
                                func_add_specialization(fe, sig, (void*)1, 0);
                            }
                        }
                    }
                    DO_CALL(fe->body, NULL, base_reg + pc->r2, pc->r0);
                }
            }
        } else {
            Value v = var_get(n);
            if (GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD)) {
                ObjType ot = GET_OBJ_TYPE(v);
                if (ot == OBJ_CLASS) {
                    Value inst = value_instance(instance_new(AS_CLASS(v)));
                    R(pc->r0) = inst;
                    Value init_method = class_init_method(AS_CLASS(v));
                    if (GET_TYPE(init_method) == VAL_OBJECT && (init_method & MASK_PAYLOAD)) {
                        Value temp[256];
                        int count = (ac > 255) ? 255 : ac;
                        for (int i=0; i<count; i++) temp[i] = R(pc->r2 + i);

                        int callee_base = base_reg + pc->r2;
                        if (callee_base + AS_BOUND_METHOD(init_method)->method->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                            pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
                        }

                        FuncEntry *ife = AS_BOUND_METHOD(init_method)->method;
                        if (ife) { PACK_REST(ife, temp, count); CHECK_ARITY(ife->name, count, ife->param_count); }
                        vm_stack[callee_base] = inst; // self
                        for (int i=0; i<count && (!ife || i<ife->param_count); i++) vm_stack[callee_base + i + 1] = temp[i];
                        glow_wipe_values(temp, count);
                        if (ife) {
                            for (int i=count; i<ife->param_count; i++) vm_stack[callee_base + i + 1] = value_none();
                        }

                        /* init gets the object in its own register 0. (This used to set the
                           global `self` first, and the restore after the jump never ran, so
                           the global kept the last object made here alive for good.) */
                        if (ife && ife->body) {
                            DO_CALL(ife->body, NULL, callee_base, -1);
                        }
                    }
                }
                else if (ot == OBJ_BOUND_METHOD) {
                    BoundMethod *bm = AS_BOUND_METHOD(v);
                    if (bm->native_method) {
                        Value args[256];
                        args[0] = bm->instance;
                        int count = ac;
                        if (count > 254) count = 254;
                        int start_offset = pc->is_method ? 1 : 0;
                        for (int i = 0; i < count; i++) {
                            args[i + 1] = R(pc->r2 + start_offset + i);
                        }
                        R(pc->r0) = bm->native_method(count + 1, args);
                        glow_wipe_values(args, count + 1);
                    } else if (bm->method && bm->method->body) {
                        // Calling a bound method held as a value: the method body
                        // expects self at R0 and args at R1.., so lay out the callee
                        // frame the same way the direct obj.method() path does rather
                        // than starting args at R0 (which dropped the first argument).
                        int has_self = (GET_TYPE(bm->instance) != VAL_NONE);
                        int count = ac; if (count > 254) count = 254;
                        int start_offset = pc->is_method ? 1 : 0;
                        Value temp[256];
                        for (int i = 0; i < count; i++) temp[i] = R(pc->r2 + start_offset + i);
                        int callee_base = base_reg + pc->r2;
                        if (callee_base + bm->method->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                            pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
                        }
                        int slot = callee_base;
                        if (has_self) { vm_stack[slot] = bm->instance; slot++; }
                        PACK_REST(bm->method, temp, count);
                        CHECK_ARITY(bm->method->name, count, bm->method->param_count);
                        for (int i = 0; i < count; i++) vm_stack[slot + i] = temp[i];
                        glow_wipe_values(temp, count);
                        CLEAR_MISSING_ARGS(callee_base, slot - callee_base + count, bm->method->body->preserved_locals);
                        DO_CALL(bm->method->body, NULL, callee_base, pc->r0);
                    }
                }
                else if (ot == OBJ_CLOSURE) {
                    Closure *c = AS_CLOSURE(v);
                    if (c->body) {
                        PACK_REST(CLOSURE_FE(c), &vm_stack[base_reg + pc->r2], ac);
                        CHECK_ARITY(CLOSURE_NAME(c), ac, c->param_count);
                        CLEAR_MISSING_ARGS(base_reg + pc->r2, ac, c->body->preserved_locals);
                        DO_CALL(c->body, c, base_reg + pc->r2, pc->r0);
                    } else R(pc->r0) = value_none();
                }
                else if (ot == OBJ_NATIVE_FUNC) {
                    Value *args = &R(pc->r2);
                    int argc = ac;
                    if (pc->is_method) {
                        args++;
                    }
                    R(pc->r0) = glow_call_native(AS_NATIVE_FUNC(v), argc, args);
                }
                else R(pc->r0) = value_none();
            } else {
                char msg[256]; snprintf(msg, 256, "Function '%s' not found", n);
                pending_exception = value_string_copy(msg);
                has_exception = 1;
                goto l_OP_THROW;
            }
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_CALL_SELF_FAST: {
        FuncEntry *fe = bc->owner;
        int sac = pc->arg;
        if (fe && fe->body) PACK_REST(fe, &vm_stack[base_reg + pc->r2], sac);
        if (fe && fe->body) CHECK_ARITY(fe->name, sac, fe->param_count);
        if (fe && fe->body) CLEAR_MISSING_ARGS(base_reg + pc->r2, sac, fe->body->preserved_locals);
        if (fe && fe->body && current_closure && current_closure->body == fe->body) {
            call_stack[my_frame_idx].pc = pc;
            CALL_CLOSURE(current_closure);
        }
        if (fe && fe->body) {
            call_stack[my_frame_idx].pc = pc;
            TypeSignature sig = compute_signature(&vm_stack[base_reg + pc->r2], fe->param_count);

            void *jit = func_get_specialization(fe, sig);
            if (jit && jit != (void*)1) {
                pc->cache[0].key = (void*)sig;
                pc->cache[0].val = (intptr_t)jit;
                CALL_VIA_JIT(jit, fe, NULL);
            } else {
                fe->used++;
                func_maybe_tier_up(fe);
                if (fe->body && fe->body->jit_code) {
                    CALL_VIA_JIT(fe->body->jit_code, fe, NULL);
                } else if (fe->body && fe->body->baseline_jit_code && !fe->body->jit_code) {
                    if (glow_jitdbg) { fprintf(stderr, "[JITRUN] owner=%s BASELINE base=%d\n", (fe&&fe->name)?fe->name:"?", base_reg + pc->r2); fflush(stderr); }
                    CALL_VIA_JIT(fe->body->baseline_jit_code, fe, NULL);
                } else {
                    if (fe->used > 10 && fe->spec_count < 8 && !fe->body->jit_failed) {
                        void *jit_check = func_get_specialization(fe, sig);
                        if (!jit_check) {
                            jit_compile_specialized(fe, sig);
                            if (!func_get_specialization(fe, sig)) {
                                func_add_specialization(fe, sig, (void*)1, 0);
                            }
                        }
                    }
                    DO_CALL(fe->body, NULL, base_reg + pc->r2, pc->r0);
                }
            }
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_TAIL_CALL: {
        int ac = pc->arg; const char *n = (const char*)pc->ptr;
        FuncEntry *fe = NULL;
        Value callee = 0;
        bool is_bound_method = false;
        Value bound_instance = value_none();
        if (n) fe = func_get(n);
        else {
            callee = R(pc->r1);
            if (GET_TYPE(callee) == VAL_OBJECT && (callee & MASK_PAYLOAD)) {
                ObjType ot = GET_OBJ_TYPE(callee);
                if (ot == OBJ_BOUND_METHOD) {
                    BoundMethod *bm = AS_BOUND_METHOD(callee);
                    if (bm->native_method) {
                        Value args[256];
                        args[0] = bm->instance;
                        int count = ac;
                        if (count > 254) count = 254;
                        int start_offset = pc->is_method ? 1 : 0;
                        for (int i = 0; i < count; i++) {
                            args[i + 1] = R(pc->r2 + start_offset + i);
                        }
                        R(pc->r0) = bm->native_method(count + 1, args);
                        glow_wipe_values(args, count + 1);
                        goto l_OP_RETURN;
                    } else {
                        fe = bm->method;
                        is_bound_method = true;
                        bound_instance = bm->instance;
                    }
                }
                else if (ot == OBJ_NATIVE_FUNC) {
                    Value *args = &R(pc->r2);
                    int argc = ac;
                    if (pc->is_method) {
                        args++;
                    }
                    R(pc->r0) = glow_call_native(AS_NATIVE_FUNC(callee), argc, args);
                    goto l_OP_RETURN;
                }
                else if (ot == OBJ_CLASS) {
                    Value inst = value_instance(instance_new(AS_CLASS(callee)));
                    Value init_method = class_init_method(AS_CLASS(callee));
                    if (GET_TYPE(init_method) == VAL_OBJECT && (init_method & MASK_PAYLOAD)) {
                        Value temp[256];
                        int count = (ac > 255) ? 255 : ac;
                        for (int i=0; i<count; i++) temp[i] = R(pc->r2 + i);

                        int callee_base = base_reg + pc->r2;
                        if (callee_base + AS_BOUND_METHOD(init_method)->method->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                            pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
                        }
                        FuncEntry *ife = AS_BOUND_METHOD(init_method)->method;
                        if (ife) { PACK_REST(ife, temp, count); CHECK_ARITY(ife->name, count, ife->param_count); }
                        vm_stack[callee_base] = inst; // self at R0
                        for (int i=0; i<count && (!ife || i<ife->param_count); i++) vm_stack[callee_base + i + 1] = temp[i];
                        glow_wipe_values(temp, count);
                        if (ife) {
                            for (int i=count; i<ife->param_count; i++) vm_stack[callee_base + i + 1] = value_none();
                        }

                        /* init gets the object in its own register 0. (This used to set the
                           global `self` first, and the restore after the jump never ran, so
                           the global kept the last object made here alive for good.) */
                        if (ife && ife->body) {
                            DO_CALL(ife->body, NULL, callee_base, -1);
                        }
                    }
                    R(pc->r0) = inst;
                    goto l_OP_RETURN;
                }
            }
        }

        if (fe && fe->body) {
            PACK_REST(fe, &vm_stack[base_reg + pc->r2 + (pc->is_method ? 1 : 0)], ac);
            CHECK_ARITY(fe->name, ac, fe->param_count);
            int needed = fe->param_count;
            if (fe->body->local_count > needed) needed = fe->body->local_count;
            if (base_reg + needed + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
            }
            call_stack[my_frame_idx].fe = fe;
            call_stack[my_frame_idx].pc = fe->body->code;
            int arg_base = base_reg + pc->r2;
            if (arg_base + ac >= vm_stack_size) {
                 goto l_OP_CALL;
            }
            if (pc->is_method) {
                vm_stack[base_reg] = vm_stack[arg_base];
                for (int i=0; i<ac && i<fe->param_count; i++) vm_stack[base_reg + i + 1] = vm_stack[arg_base + i + 1];
                for (int i=ac; i<fe->param_count; i++) vm_stack[base_reg + i + 1] = value_none();
            } else if (is_bound_method && GET_TYPE(bound_instance) != VAL_NONE) {
                vm_stack[base_reg] = bound_instance;
                for (int i=0; i<ac && i<fe->param_count; i++) vm_stack[base_reg + i + 1] = vm_stack[arg_base + i];
                for (int i=ac; i<fe->param_count; i++) vm_stack[base_reg + i + 1] = value_none();
            } else {
                for (int i=0; i<ac && i<fe->param_count; i++) vm_stack[base_reg + i] = vm_stack[arg_base + i];
                for (int i=ac; i<fe->param_count; i++) vm_stack[base_reg + i] = value_none();
            }
            /* The frame's registers hold the last function's values: the new
               one's variables start as none, as in any call. */
            for (int i = fe->body->preserved_locals; i < fe->reg_floor; i++) vm_stack[base_reg + i] = value_none();
            current_closure = callee_closure(current_closure, fe);
            bc = fe->body; pc = bc->code;
            /* The callee reuses this frame but may have more locals than the
               function it replaces. Compiled code puts the frames of its own
               calls above vm_stack_top, so a top left at the smaller size let
               them overwrite the callee's upper registers. */
            if (__builtin_expect(base_reg + bc->local_count > vm_stack_top, 0)) vm_stack_top = base_reg + bc->local_count;

            if (stack_arena_used > old_arena_used) gc_free_stack_arena_range(old_arena_used, stack_arena_used);
            stack_arena_used = old_arena_used;
            if (bc->jit_code && !glow_nojitexec) {
                int deopt_pc = 0;
                Value res = jit_enter(bc->captures, current_closure, bc->jit_code, &vm_stack[base_reg], &deopt_pc);
                if (__builtin_expect(IS_DEOPT(res), 0)) { pc = &bc->code[deopt_pc]; goto l_DISPATCH; }
                vm_ret_val = res; goto l_DO_RETURN;
            }
            goto l_DISPATCH;
        }
        goto l_OP_CALL;
    }

    l_OP_RETURN: {
        vm_ret_val = R(pc->r0);
    l_DO_RETURN:;
        Value ret_val = vm_ret_val;
        if (internal_depth == 0) {
            R(0) = ret_val;
            goto l_FINISH;
        } else {
            call_stack_pop();
            if (stack_arena_used > old_arena_used) gc_free_stack_arena_range(old_arena_used, stack_arena_used);
            stack_arena_used = old_arena_used;
            /* Clear the returning frame's registers. It sits in the caller's
               argument slots and free temporaries, which the collector scans
               as part of the caller's frame: values left there kept whatever
               they pointed to alive until the slots were reused (in
               binary_trees, half of a 29 MB tree for the whole run). The
               return value is already in ret_val. */
            {
                Value *frame = &vm_stack[base_reg];
                int n = bc->local_count;
                for (int i = 0; i < n; i++) frame[i] = value_none();
            }
            vm_stack_top = old_top;

            internal_depth--;
            frame_pool_used = frame_base + internal_depth;
            bc = frames[internal_depth].bc;
            pc = frames[internal_depth].pc;
            current_closure = frames[internal_depth].closure;
            base_reg = frames[internal_depth].base_reg;
            int ret_reg = frames[internal_depth].ret_reg;
            old_arena_used = frames[internal_depth].old_arena_used;
            my_frame_idx = frames[internal_depth].my_frame_idx;
            old_top = frames[internal_depth].old_top;

            if (ret_reg >= 0) vm_stack[base_reg + ret_reg] = ret_val;
            pc++; goto l_DISPATCH;
        }
    }

    l_OP_POP: pc++; goto l_DISPATCH;
    l_OP_SHOW: { int n = pc->arg; int base = pc->r0; CLAMP_REG_COUNT(base, n); for (int i=0; i<n; i++) { print_value(R(base+i)); if(i<n-1) printf(" "); } printf("\n"); fflush(stdout); pc++; goto l_DISPATCH; }
    l_OP_STORE_LET: {
        int slot = pc->arg;
        if (slot < 0 || slot >= vm->globals.count) { pending_exception = value_string_copy("STORE_LET slot out of bounds"); has_exception = 1; goto l_OP_THROW; }
        vm->globals.values[slot] = R(pc->r0);
        if (!global_slot_declared(slot)) global_mark_declared(slot);
        pc++; goto l_DISPATCH;
    }
    l_OP_TRY_START: pc++; goto l_DISPATCH;
    l_OP_TRY_END: pc++; goto l_DISPATCH;

    l_OP_THROW: {
        Value exc = (has_exception) ? pending_exception : R(pc->r0);
        pending_exception = exc; has_exception = 1;
        call_stack[my_frame_idx].pc = pc; // Record error location

        if (!exception_stack_trace) {
            exception_stack_trace = stack_trace_take();
            error_file = pc->file;
            error_line = pc->line;
        }

        int current_pc_idx = (int)(pc - bc->code);
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
        int is_fuzz_timeout = __builtin_expect(in_fuzz_timeout, 0);
#else
        int is_fuzz_timeout = 0;
#endif
        if (!is_fuzz_timeout) {
            for (int i = 0; i < bc->exception_count; i++) {
                if (current_pc_idx >= bc->exception_table[i].start_pc &&
                    current_pc_idx < bc->exception_table[i].end_pc) {
                    R(bc->exception_table[i].exc_reg) = exc;
                    has_exception = 0;
                    pending_exception = 0;
                    free(caught_stack_trace);
                    caught_stack_trace = exception_stack_trace;
                    caught_error_file = error_file;
                    caught_error_line = error_line;
                    exception_stack_trace = NULL;
                    pc = bc->code + bc->exception_table[i].handler_pc;
                    DISPATCH();
                }
            }
        }

        // If we reach here, no exception handler was found in the current frame.
        if (internal_depth > 0) {
            call_stack_pop();
            if (stack_arena_used > old_arena_used) gc_free_stack_arena_range(old_arena_used, stack_arena_used);
            stack_arena_used = old_arena_used;
            vm_stack_top = old_top;

            internal_depth--;
            frame_pool_used = frame_base + internal_depth;
            bc = frames[internal_depth].bc;
            pc = frames[internal_depth].pc;
            current_closure = frames[internal_depth].closure;
            base_reg = frames[internal_depth].base_reg;
            old_arena_used = frames[internal_depth].old_arena_used;
            my_frame_idx = frames[internal_depth].my_frame_idx;
            old_top = frames[internal_depth].old_top;
            goto l_OP_THROW; // Re-evaluate in caller
        }

        goto l_FINISH;
    }

    l_OP_CLASS_DEF: {
        const char *n = (const char*)pc->ptr; Class *p = NULL;
        if (pc->arg == 1) {
            Value pv = R(pc->r1);
            if (!(GET_TYPE(pv) == VAL_OBJECT && (pv & MASK_PAYLOAD) && GET_OBJ_TYPE(pv) == OBJ_CLASS)) {
                char msg[256];
                snprintf(msg, sizeof msg, "class %s can only extend a class (got %s)", n, glow_type_name(pv));
                pending_exception = value_string_copy(msg); has_exception = 1; goto l_OP_THROW;
            }
            p = AS_CLASS(pv);
        }
        Value c = value_class(class_new(n, p)); var_set(n, c); vm->last_class = AS_CLASS(c); pc++; goto l_DISPATCH;
    }
    l_OP_METHOD_DEF: {
        FuncEntry *fe = func_get((const char*)pc->ptr);
        if (fe) {
            const char *mname = fe->name;
            const char *colon = strstr(mname, "::");
            if (colon) mname = colon + 2;
            if(vm->last_class) dict_set(vm->last_class->methods, mname, bound_method_new(value_none(), fe));
            else if(vm->last_trait) dict_set(vm->last_trait->methods, mname, bound_method_new(value_none(), fe));
            vm->method_epoch++;
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_GET_PROPERTY: {
        const char *n = (const char*)pc->ptr; Value o = R(pc->r1);
        int missing = 0;
        Value v = glow_get_property(o, n, pc, &missing);
        if (missing) {
            pending_exception = glow_property_error(o, n);
            has_exception = 1;
            goto l_OP_THROW;
        }
        R(pc->r0) = v;
        pc++; goto l_DISPATCH;
    }
    l_OP_SET_PROPERTY: {
        const char *n = (const char*)pc->ptr; Value o = R(pc->r0); Value v = R(pc->r1);
        if(GET_TYPE(o)==VAL_OBJECT && (o & MASK_PAYLOAD) && GET_OBJ_TYPE(o)==OBJ_INSTANCE) {
            instance_set_cached(AS_INSTANCE(o), n, v, pc);
        }
        else if(GET_TYPE(o)==VAL_DICT) {
            dict_set_named(AS_DICT(o), n, v, pc);
            if (has_exception) goto l_OP_THROW;
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_CALL_VALUE: {
        int ac = pc->arg; Value callee = R(pc->r1);
        call_stack[my_frame_idx].pc = pc; // Update current frame PC
        if(GET_TYPE(callee)==VAL_OBJECT && (callee & MASK_PAYLOAD)) {
            ObjType ot = GET_OBJ_TYPE(callee);
            if(ot==OBJ_CLASS) {
                Value inst = value_instance(instance_new(AS_CLASS(callee)));
                R(pc->r0) = inst;
                Value init_method = class_init_method(AS_CLASS(callee));
                if (GET_TYPE(init_method) == VAL_OBJECT && (init_method & MASK_PAYLOAD)) {
                    Value temp[256];
                    int count = (ac > 255) ? 255 : ac;
                    for (int i=0; i<count; i++) temp[i] = R(pc->r2 + i);

                    int callee_base = base_reg + pc->r2;
                    if (callee_base + AS_BOUND_METHOD(init_method)->method->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                        pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
                    }
                    FuncEntry *ife = AS_BOUND_METHOD(init_method)->method;
                        if (ife) { PACK_REST(ife, temp, count); CHECK_ARITY(ife->name, count, ife->param_count); }
                    vm_stack[callee_base] = inst; // self at R0
                    for (int i=0; i<count && (!ife || i<ife->param_count); i++) vm_stack[callee_base + i + 1] = temp[i];
                        glow_wipe_values(temp, count);
                    if (ife) {
                        for (int i=count; i<ife->param_count; i++) vm_stack[callee_base + i + 1] = value_none();
                    }

                    /* init gets the object in its own register 0. (This used to set the
                       global `self` first, and the restore after the jump never ran, so
                       the global kept the last object made here alive for good.) */
                    if (ife && ife->body) {
                        DO_CALL(ife->body, NULL, callee_base, -1);
                    }
                }
            }
            else if(ot==OBJ_BOUND_METHOD) {
                BoundMethod *bm = AS_BOUND_METHOD(callee);
                if (bm->native_method) {
                    Value args[256];
                    args[0] = bm->instance;
                    int count = ac;
                    if (count > 254) count = 254;
                    int start_offset = pc->is_method ? 1 : 0;
                    for (int i = 0; i < count; i++) {
                        args[i + 1] = R(pc->r2 + start_offset + i);
                    }
                    R(pc->r0) = bm->native_method(count + 1, args);
                        glow_wipe_values(args, count + 1);
                } else if(bm->method && bm->method->body) {
                    // Copy incoming args before we overwrite the stack: when the
                    // bound method carries a self, it goes in R0 and the args must
                    // shift up one slot (R1, R2, ...). Skipping this shift makes
                    // `let f = obj.method; f(a, b)` drop the first arg.
                    int has_self = (GET_TYPE(bm->instance) != VAL_NONE);
                    int count = ac; if (count > 254) count = 254;
                    int start_offset = pc->is_method ? 1 : 0;
                    Value temp[256];
                    for (int i = 0; i < count; i++) temp[i] = R(pc->r2 + start_offset + i);

                    int callee_base = base_reg + pc->r2;
                    if (callee_base + bm->method->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                        pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
                    }
                    int slot = callee_base;
                    if (has_self) { vm_stack[slot] = bm->instance; slot++; } // self at R0
                    PACK_REST(bm->method, temp, count);
                        CHECK_ARITY(bm->method->name, count, bm->method->param_count);
                    for (int i = 0; i < count; i++) vm_stack[slot + i] = temp[i];
                        glow_wipe_values(temp, count);
                    CLEAR_MISSING_ARGS(callee_base, slot - callee_base + count, bm->method->body->preserved_locals);
                    DO_CALL(bm->method->body, NULL, callee_base, pc->r0);
                } else R(pc->r0) = value_none();
            } else if(ot==OBJ_CLOSURE) {
                Closure *c = AS_CLOSURE(callee);
                if(c->body) {
                    {
                        int _k = ac + (pc->is_method ? 1 : 0);
                        PACK_REST(CLOSURE_FE(c), &vm_stack[base_reg + pc->r2], _k);
                        ac = _k - (pc->is_method ? 1 : 0);
                    }
                    CHECK_ARITY(CLOSURE_NAME(c), ac, c->param_count);
                    CLEAR_MISSING_ARGS(base_reg + pc->r2, ac + (pc->is_method ? 1 : 0), c->body->preserved_locals);
                    CALL_CLOSURE(c);
                } else R(pc->r0) = value_none();
            } else if (ot == OBJ_NATIVE_FUNC) {
                Value *args = &R(pc->r2);
                int argc = ac;
                if (pc->is_method) {
                    args++;
                }
                R(pc->r0) = glow_call_native_at(pc, AS_NATIVE_FUNC(callee), argc, args);
            } else {
                pending_exception = value_string_copy("Object is not callable");
                has_exception = 1;
                goto l_OP_THROW;
            }
        } else {
            // The callee is not a callable value at all (e.g. none from an
            // undefined name, or a number/string). This previously fell through
            // silently, so `undefined_func()` was a no-op; throw to match the
            // OP_CALL "not found" and object-not-callable paths.
            pending_exception = value_string_copy("Attempted to call a non-callable value");
            has_exception = 1;
            goto l_OP_THROW;
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_CALL_METHOD: {
        int ac = pc->arg;
        Value obj = R(pc->r1);

        FuncEntry *fe = NULL;
        NativeFuncPtr native_fe = NULL;
        int is_native_dict_str_method = 0;
        Value fallback_callee = value_none();

        const char *mname = (const char*)pc->ptr;
        if (mname && strcmp(mname, "type") == 0) {
            native_fe = native_val_type;
            is_native_dict_str_method = 1;
        } else if ((native_fe = glow_method_lookup(obj, mname, pc, &fallback_callee)) != NULL) {
            is_native_dict_str_method = 1;
        } else if(GET_TYPE(obj)==VAL_OBJECT && (obj & MASK_PAYLOAD)) {
            ObjType ot = GET_OBJ_TYPE(obj);
            if(ot==OBJ_INSTANCE) {
                Instance *inst = AS_INSTANCE(obj);
                if (pc->cache[0].key == CLASS_CACHE_KEY(inst->klass)) {
                    fe = (FuncEntry*)pc->cache[0].val;
                } else {
                    Value m = class_get_method(inst->klass, mname);
                    if (GET_TYPE(m) == VAL_OBJECT && GET_OBJ_TYPE(m) == OBJ_BOUND_METHOD) {
                        fe = AS_BOUND_METHOD(m)->method;
                        pc->cache[0].key = CLASS_CACHE_KEY(inst->klass);
                        pc->cache[0].val = (intptr_t)fe;
                    }
                }
                if (!fe) {
                    // No method by this name: fall back to a callable instance field
                    // (e.g. a handler stored on the object and invoked as obj.handler(...)).
                    int e = instance_field(inst, mname);
                    if (e >= 0 && GET_TYPE(inst->properties->values[e]) != VAL_NONE) fallback_callee = inst->properties->values[e];
                }
            }
        }

        if (fe && fe->body) {
            int callee_base = base_reg + pc->r2;
            if (callee_base + fe->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
            }
            PACK_REST(fe, &vm_stack[callee_base + 1], ac);
            CHECK_ARITY(fe->name, ac, fe->param_count);
            vm_stack[callee_base] = obj; // SET SELF
            CLEAR_MISSING_ARGS(callee_base, 1 + ac, fe->body->preserved_locals);
            if (!glow_closure_stack_low()) {
                if (!fe->body->jit_code) func_maybe_tier_up(fe);
                void *code = fe->body->jit_code ? fe->body->jit_code : fe->body->baseline_jit_code;
                if (code) {
                    call_stack[my_frame_idx].pc = pc;
                    CALL_VIA_JIT(code, fe, NULL);
                    pc++; goto l_DISPATCH;
                }
            }
            DO_CALL(fe->body, NULL, callee_base, pc->r0);
        } else if (native_fe && is_native_dict_str_method) {
            Value args[257];
            args[0] = obj;
            int count = ac;
            if (count > 254) count = 254;
            int start_offset = pc->is_method ? 1 : 0;
            for (int i = 0; i < count; i++) {
                args[i + 1] = R(pc->r2 + start_offset + i);
            }
            R(pc->r0) = native_fe(count + 1, args);
            glow_wipe_values(args, count + 1);
        } else if (GET_TYPE(fallback_callee) != VAL_NONE) {
            // Fallback: it's not a devirtualized method, just call it normally as a value
            if (GET_TYPE(fallback_callee) == VAL_OBJECT && (fallback_callee & MASK_PAYLOAD)) {
                ObjType ot = GET_OBJ_TYPE(fallback_callee);
                if (ot == OBJ_NATIVE_FUNC) {
                    NativeFunc *nf = (NativeFunc*)(fallback_callee & MASK_PAYLOAD);
                    Value *args = &R(pc->r2);
                    if (pc->is_method) args++;
                    R(pc->r0) = glow_call_native(nf, ac, args);
                } else if (ot == OBJ_CLOSURE) {
                    Closure *c = AS_CLOSURE(fallback_callee);
                    if (c->body) {
                        PACK_REST(CLOSURE_FE(c), &vm_stack[base_reg + pc->r2 + (pc->is_method ? 1 : 0)], ac);
                        CHECK_ARITY(CLOSURE_NAME(c), ac, c->param_count);
                        CLEAR_MISSING_ARGS(base_reg + pc->r2 + (pc->is_method ? 1 : 0), ac, c->body->preserved_locals);
                        // A callable field/value is a plain function, so its arguments
                        // begin after the receiver slot on a method-style call.
                        DO_CALL(c->body, c, base_reg + pc->r2 + (pc->is_method ? 1 : 0), pc->r0);
                    } else R(pc->r0) = value_none();
                } else if (ot == OBJ_BOUND_METHOD) {
                    BoundMethod *bm = AS_BOUND_METHOD(fallback_callee);
                    if (bm->native_method) {
                        Value args[257];
                        args[0] = bm->instance;
                        int count = ac;
                        if (count > 254) count = 254;
                        int start_offset = pc->is_method ? 1 : 0;
                        for (int i = 0; i < count; i++) args[i + 1] = R(pc->r2 + start_offset + i);
                        R(pc->r0) = bm->native_method(count + 1, args);
                        glow_wipe_values(args, count + 1);
                    } else if (bm->method && bm->method->body) {
                        // A real bound method reuses the receiver slot for self; a bare
                        // function reference (no bound instance) is a plain function, so
                        // skip that slot and start its args after self on a method call.
                        int has_self = (GET_TYPE(bm->instance) != VAL_NONE);
                        int callee_base = base_reg + pc->r2 + (has_self ? 0 : (pc->is_method ? 1 : 0));
                        if (callee_base + bm->method->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                            pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
                        }
                        PACK_REST(bm->method, &vm_stack[base_reg + pc->r2 + (pc->is_method ? 1 : 0)], ac);
                        CHECK_ARITY(bm->method->name, ac, bm->method->param_count);
                        if (has_self) vm_stack[callee_base] = bm->instance;
                        /* Missing arguments are none (they used to keep values left in
                           those registers, so a default parameter saw garbage). */
                        CLEAR_MISSING_ARGS(callee_base, (has_self ? 1 : 0) + ac, bm->method->body->preserved_locals);
                        DO_CALL(bm->method->body, NULL, callee_base, pc->r0);
                    } else R(pc->r0) = value_none();
                } else if (ot == OBJ_CLASS) {
                    Value inst = value_instance(instance_new(AS_CLASS(fallback_callee)));
                    R(pc->r0) = inst;
                    Value init_method = class_init_method(AS_CLASS(fallback_callee));
                    if (GET_TYPE(init_method) == VAL_OBJECT && (init_method & MASK_PAYLOAD)) {
                        Value temp[256];
                        int count = (ac > 255) ? 255 : ac;
                        int start_offset = pc->is_method ? 1 : 0;
                        for (int i = 0; i < count; i++) temp[i] = R(pc->r2 + start_offset + i);

                        int callee_base = base_reg + pc->r2 + start_offset;
                        if (callee_base + AS_BOUND_METHOD(init_method)->method->body->local_count + 16 + 512 >= vm_stack_size) { /* VM stack is fixed-size; never realloc it */
                            pending_exception = value_string_copy("Maximum recursion depth exceeded"); has_exception = 1; goto l_OP_THROW;
                        }
                        FuncEntry *ife = AS_BOUND_METHOD(init_method)->method;
                        if (ife) { PACK_REST(ife, temp, count); CHECK_ARITY(ife->name, count, ife->param_count); }
                        vm_stack[callee_base] = inst; // self at R0
                        for (int i=0; i<count && (!ife || i<ife->param_count); i++) vm_stack[callee_base + i + 1] = temp[i];
                        glow_wipe_values(temp, count);
                        if (ife) {
                            for (int i=count; i<ife->param_count; i++) vm_stack[callee_base + i + 1] = value_none();
                        }

                        /* init gets the object in its own register 0. (This used to set the
                           global `self` first, and the restore after the jump never ran, so
                           the global kept the last object made here alive for good.) */
                        if (ife && ife->body) {
                            DO_CALL(ife->body, NULL, callee_base, -1);
                        }
                    }
                } else {
                    pending_exception = value_string_copy("Object is not callable");
                    has_exception = 1;
                    goto l_OP_THROW;
                }
            } else {
                pending_exception = value_string_copy("Attempted to call a non-object value");
                has_exception = 1;
                goto l_OP_THROW;
            }
        } else {
            char msg[360];
            const char *suggestion = GET_TYPE(obj) == VAL_NONE ? NULL : glow_suggest_method(obj, mname);
            if (GET_TYPE(obj) == VAL_NONE) snprintf(msg, sizeof msg, "cannot call method '%.100s' of none", mname ? mname : "?");
            else if (suggestion) snprintf(msg, sizeof msg, "%s has no method '%.100s'; did you mean '%.100s'?", glow_type_name(obj), mname, suggestion);
            else snprintf(msg, sizeof msg, "%s has no method '%.100s'", glow_type_name(obj), mname ? mname : "?");
            pending_exception = value_string_copy(msg);
            has_exception = 1;
            goto l_OP_THROW;
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_LIST_LITERAL: {
        int n = pc->arg; CLAMP_REG_COUNT(pc->r1, n);
        List *l = list_alloc(n, pc->is_stack_alloc);
        for (int i=0; i<n; i++) list_push(l, R(pc->r1 + i));
        R(pc->r0) = value_list(l); pc++; goto l_DISPATCH;
    }
    l_OP_INDEX: {
        Value coll = R(pc->r1), idx_arg = R(pc->r2);
        if (GET_TYPE(coll) == VAL_LIST) {
            int64_t i;
            if (!index_value(idx_arg, &i)) { index_error("List index must be a whole number", 0, 0); goto l_OP_THROW; }
            int64_t size = AS_LIST(coll)->size;
            if (i < 0) i += size;
            if (i < 0 || i >= size) { index_error("List index out of range", i < 0 ? i - size : i, size); goto l_OP_THROW; }
            R(pc->r0) = AS_LIST(coll)->items[i];
        } else if (GET_TYPE(coll) == VAL_OBJECT) {
            if ((coll & MASK_PAYLOAD) && GET_OBJ_TYPE(coll) == OBJ_PACKED_ARRAY) {
                PackedArray *pa = AS_PACKED_ARRAY(coll);
                int i = (int)AS_INT(idx_arg); if (i < 0) i += pa->size;
                if ((size_t)i < (size_t)pa->size) R(pc->r0) = packed_array_get(pa, i);
                else R(pc->r0) = value_none();
            } else if (is_buffer(coll)) {
                int64_t i;
                if (!glow_buffer_pos(AS_BUFFER(coll), idx_arg, &i)) { glow_buffer_index_error(AS_BUFFER(coll), idx_arg); goto l_OP_THROW; }
                R(pc->r0) = glow_buffer_at(AS_BUFFER(coll), i);
                pc->type = (unsigned char)(1 + AS_BUFFER(coll)->dtype);   /* the JIT tries this type first */
            } else R(pc->r0) = value_none();
        } else if (GET_TYPE(coll) == VAL_DICT) {
            int e = dict_get_idx_v(AS_DICT(coll), idx_arg);
            if (e < 0 && has_exception) goto l_OP_THROW;
            Value v = e >= 0 ? AS_DICT(coll)->values[e] : value_none();
            if (GET_TYPE(v) == VAL_NONE) v = glow_dict_missing(coll, idx_arg);
            R(pc->r0) = v;
        } else if (GET_TYPE(coll) == VAL_STRING) {
            Value v = value_none();
            if (GET_TYPE(idx_arg) == VAL_STRING) {
                const char *mname = AS_STRING(idx_arg);
                if (strcmp(mname, "contains") == 0) {
                    v = bound_native_method_new(coll, native_str_contains);
                } else if (strcmp(mname, "find") == 0) {
                    v = bound_native_method_new(coll, native_str_find);
                } else if (strcmp(mname, "slice") == 0) {
                    v = bound_native_method_new(coll, native_str_slice);
                } else if (strcmp(mname, "split") == 0) {
                    v = bound_native_method_new(coll, native_str_split);
                }
            } else {
                int64_t i;
                if (!index_value(idx_arg, &i)) { index_error("String index must be a whole number", 0, 0); goto l_OP_THROW; }
                int64_t len = glow_str_len(coll);
                if (i < 0) i += len;
                if (i < 0 || i >= len) { index_error("String index out of range", i < 0 ? i - len : i, len); goto l_OP_THROW; }
                v = glow_str_char_at(coll, i);
            }
            R(pc->r0) = v;
        } else R(pc->r0) = value_none();
        pc++; goto l_DISPATCH;
    }
    l_OP_STORE_INDEX: {
        Value coll = R(pc->r0), idx = R(pc->r1), val = R(pc->r2);
        if (GET_TYPE(coll) == VAL_LIST) {
            int64_t i;
            if (!index_value(idx, &i)) { index_error("List index must be a whole number", 0, 0); goto l_OP_THROW; }
            int64_t size = AS_LIST(coll)->size;
            if (i < 0) i += size;
            if (i < 0 || i >= size) { index_error("List index out of range", i < 0 ? i - size : i, size); goto l_OP_THROW; }
            gc_write_barrier_list(AS_LIST(coll), (int)i);
            AS_LIST(coll)->items[i] = val;
        } else if (GET_TYPE(coll) == VAL_OBJECT) {
            if ((coll & MASK_PAYLOAD) && GET_OBJ_TYPE(coll) == OBJ_PACKED_ARRAY) {
                PackedArray *pa = AS_PACKED_ARRAY(coll);
                int i = (int)AS_INT(idx); if (i < 0) i += pa->size;
                if ((size_t)i < (size_t)pa->size) {
                    packed_array_set(pa, i, val);
                }
            } else if (is_buffer(coll)) {
                int64_t i;
                if (!glow_buffer_pos(AS_BUFFER(coll), idx, &i)) { glow_buffer_index_error(AS_BUFFER(coll), idx); goto l_OP_THROW; }
                if (!glow_buffer_put(AS_BUFFER(coll), i, val)) { glow_buffer_value_error(AS_BUFFER(coll), val); goto l_OP_THROW; }
                pc->type = (unsigned char)(1 + AS_BUFFER(coll)->dtype);
            }
        } else if (GET_TYPE(coll) == VAL_DICT) {
            if (!glow_dict_store(AS_DICT(coll), idx, val)) goto l_OP_THROW;
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_SPAWN: {
        int ac = pc->arg; Value callee = R(pc->r0);
        if (ac < 0 || ac > 1024) {
            pending_exception = value_string_copy("Runtime Error: Invalid number of arguments for OP_SPAWN");
            has_exception = 1;
            goto l_OP_THROW;
        }
        if (vm->threads.pending_count >= MAX_PENDING_SPAWNS) {
            pending_exception = value_string_copy("Runtime Error: too many threads");
            has_exception = 1;
            goto l_OP_THROW;
        }
        {   /* too many arguments: raise here, where the spawn is written */
            int sp_params; const char *sp_name;
            Bytecode *sp_body = spawn_target(callee, (const char*)pc->ptr, &sp_params, &sp_name);
            if (sp_body && sp_params >= 0) {
                PACK_REST(sp_body->owner, &R(pc->r1), ac);
                CHECK_ARITY(sp_name, ac, sp_params);
            }
        }
        ThreadData *td = malloc(sizeof(ThreadData)); td->callee = callee; td->argc = ac; td->name = (const char*)pc->ptr;
        td->daemon = pc->r2 == 1;
        CLAMP_REG_COUNT(pc->r1, ac);
        td->args = malloc(sizeof(Value)*(ac > 0 ? ac : 1)); for(int i=0; i<ac; i++) td->args[i] = R(pc->r1 + i);
        td->vm = vm; td->heap = glow_heap;
        td->perms = NULL; td->perms_count = 0;
        if (glow_perms_active) td->perms = glow_perms_on_stack(&td->perms_count);
        if (td->perms_count < 0) { free(td->args); free(td); goto l_OP_THROW; }
        vm->threads.pending[vm->threads.pending_count++] = td;
        int counted = !td->daemon;
        pthread_mutex_lock(&vm->threads.done_mutex);
        vm->threads.alive += counted;
        pthread_mutex_unlock(&vm->threads.done_mutex);
        if (spawn_reuse(td)) { pc++; goto l_DISPATCH; }
        pthread_t t;
        int full = vm->threads.count >= GLOW_MAX_THREADS;
        if (full || pthread_create(&t, NULL, thread_wrapper, td) != 0) {
            pending_spawn_remove(td);
            free(td->perms); free(td->args); free(td);
            pthread_mutex_lock(&vm->threads.done_mutex);
            vm->threads.alive -= counted;
            pthread_mutex_unlock(&vm->threads.done_mutex);
            pending_exception = value_string_copy(full ? "Runtime Error: too many threads" : "Runtime Error: could not start thread");
            has_exception = 1;
            goto l_OP_THROW;
        }
        pthread_detach(t); pc++; goto l_DISPATCH;
    }
    l_OP_LEN: { Value v = R(pc->r1); if(GET_TYPE(v)==VAL_STRING) R(pc->r0) = value_int(glow_str_len(v)); else if(GET_TYPE(v)==VAL_LIST) R(pc->r0) = value_int(AS_LIST(v)->size); else if (is_set(v)) R(pc->r0) = value_int(glow_set_size(v)); else R(pc->r0) = value_int(0); pc++; goto l_DISPATCH; }
    l_OP_RANGE: { int n = (int)AS_INT(R(pc->r1)); if (n < 0 || n > 10000000) n = 0; List *l = list_new(n); for(int i=0; i<n; i++) list_push(l, value_int(i)); if (!l->items) goto l_OP_THROW; R(pc->r0) = value_list(l); pc++; goto l_DISPATCH; }
    l_OP_APPEND: { Value v = R(pc->r1), l = R(pc->r0); if(GET_TYPE(l)==VAL_LIST) { list_push(AS_LIST(l), v); if (has_exception) goto l_OP_THROW; } pc++; goto l_DISPATCH; }
    l_OP_TYPE: {
        Value v = R(pc->r1);
        R(pc->r0) = native_type(1, &v);
        pc++; goto l_DISPATCH;
    }
    l_OP_MOD: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (!is_numeric(a) || !is_numeric(b)) { arith_type_error("%", a, b); goto l_OP_THROW; }
        if (val_to_double(b) == 0.0) { pending_exception = value_string_copy("Modulo by zero"); has_exception = 1; goto l_OP_THROW; }
        R(pc->r0) = num_mod(a, b); pc++; goto l_DISPATCH;
    }
    /* Bitwise operators: two small ints inline, everything else (big ints,
       errors) through glow_bitop / glow_shift. */
    l_OP_BITAND: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) R(pc->r0) = value_int(AS_INT(a) & AS_INT(b));
        else { Value r = glow_bitop(a, b, '&'); if (has_exception) goto l_OP_THROW; R(pc->r0) = r; }
        pc++; goto l_DISPATCH;
    }
    l_OP_BITOR: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) R(pc->r0) = value_int(AS_INT(a) | AS_INT(b));
        else { Value r = glow_bitop(a, b, '|'); if (has_exception) goto l_OP_THROW; R(pc->r0) = r; }
        pc++; goto l_DISPATCH;
    }
    l_OP_BITXOR: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) R(pc->r0) = value_int(AS_INT(a) ^ AS_INT(b));
        else { Value r = glow_bitop(a, b, '^'); if (has_exception) goto l_OP_THROW; R(pc->r0) = r; }
        pc++; goto l_DISPATCH;
    }
    l_OP_SHL: {
        Value r = glow_shl_value(R(pc->r1), R(pc->r2));
        if (has_exception) goto l_OP_THROW;
        R(pc->r0) = r; pc++; goto l_DISPATCH;
    }
    l_OP_SHR: {
        Value r = glow_shr_value(R(pc->r1), R(pc->r2));
        if (has_exception) goto l_OP_THROW;
        R(pc->r0) = r; pc++; goto l_DISPATCH;
    }
    l_OP_CHECK_TYPE: {
        Value v = glow_type_check(R(pc->r1), (GlowType)pc->arg);
        if (IS_DEOPT(v)) {
            char msg[384];
            snprintf(msg, sizeof msg, "%s must be %s, not %s", (const char *)pc->ptr,
                     glow_type_label((GlowType)pc->arg),
                     is_buffer_type(pc->arg) && is_buffer(R(pc->r1))
                         ? glow_type_label(GT_BUFFER + AS_BUFFER(R(pc->r1))->dtype)
                         : glow_type_name(R(pc->r1)));
            pending_exception = value_string_copy(msg); has_exception = 1;
            goto l_OP_THROW;
        }
        R(pc->r0) = v; pc++; goto l_DISPATCH;
    }
    l_OP_C_BODY: {
        /* The C body runs when every argument has its declared type and it
           takes the call; otherwise the GlowLang body after this runs. */
        GlowCValue args[15], res;
        GlowCBuffer views[15];
        int ok = 1;
        for (int i = 0; ok && i < pc->r1; i++) {
            Value v = R(i);
            switch ((pc->arg >> (2 * i)) & 3) {
                case 0: {
                    /* The GIL stays held and the source registers root the views
                       and their owners until the synchronous call returns. */
                    ok = is_buffer(v);
                    if (ok) {
                        GlowBuffer *b = AS_BUFFER(v);
                        GlowBuffer *root = b->owner ? b->owner : b;
                        views[i] = (GlowCBuffer){ b->data, b->count, b->dtype, root->memory ? NULL : root };
                        args[i].buffer = &views[i];
                    }
                    break;
                }
                case GT_INT: ok = IS_INT(v); if (ok) args[i].i = AS_INT(v); break;
                case GT_FLOAT:
                    if (IS_FLOAT_BITS(v)) args[i].f = AS_FLOAT(v);
                    else if (IS_INT(v)) args[i].f = (double)AS_INT(v);
                    else ok = 0;
                    break;
                default: ok = GET_TYPE(v) == VAL_BOOL; if (ok) args[i].b = AS_BOOL(v); break;
            }
        }
        if (ok && ((GlowCBody)pc->ptr)(args, &res) == 0) {
            vm_ret_val = pc->r2 == GT_INT ? (fits_int48(res.i) ? value_int(res.i) : value_bigint(bigint_from_int64(res.i)))
                       : pc->r2 == GT_FLOAT ? value_float(res.f) : value_bool(res.b);
            goto l_DO_RETURN;
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_YIELD: {
        if (__builtin_expect(gen_throw_now, 0)) {
            gen_throw_now = 0;
            pending_exception = gen_exit_value();
            has_exception = 1;
            goto l_OP_THROW;
        }
        /* Only the generator's own frame (the base of this activation, which
           glow_gen_resume started) can pause: its registers and the place to
           go on from are saved, and the activation returns the value. */
        if (internal_depth != 0 || !gen_save(bc, &R(0), pc + 1)) {
            pending_exception = value_string_copy("yield can only be used inside a function");
            has_exception = 1;
            goto l_OP_THROW;
        }
        vm_ret_val = R(pc->r0);
        goto l_DO_RETURN;
    }
    l_OP_FLOORDIV: {
        Value r = glow_floordiv(R(pc->r1), R(pc->r2));
        if (has_exception) goto l_OP_THROW;
        R(pc->r0) = r; pc++; goto l_DISPATCH;
    }
    l_OP_BITNOT: {
        Value v = R(pc->r1);
        if (__builtin_expect(IS_INT(v), 1)) R(pc->r0) = value_int(~AS_INT(v));
        else { Value r = glow_bitnot(v); if (has_exception) goto l_OP_THROW; R(pc->r0) = r; }
        pc++; goto l_DISPATCH;
    }
    l_OP_CHECK_UNPACK: {
        Value v = R(pc->r0);
        if (GET_TYPE(v) != VAL_LIST || AS_LIST(v)->size != pc->arg) { unpack_error(v, pc->arg); goto l_OP_THROW; }
        pc++; goto l_DISPATCH;
    }
    l_OP_POW: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (!is_numeric(a) || !is_numeric(b)) { arith_type_error("**", a, b); goto l_OP_THROW; }
        if (pow_divides_by_zero(a, b)) { pending_exception = value_string_copy("Division by zero: 0 to a negative power"); has_exception = 1; goto l_OP_THROW; }
        R(pc->r0) = num_pow(a, b); pc++; goto l_DISPATCH;
    }
    l_OP_NEG: { Value v = R(pc->r1);
        if (!is_numeric(v)) {
            Value t = native_type(1, &v); char msg[96];
            snprintf(msg, sizeof(msg), "Cannot negate %s", AS_STRING(t));
            pending_exception = value_string_copy(msg); has_exception = 1; goto l_OP_THROW;
        }
        if (GET_TYPE(v) == VAL_INT) { int64_t x = AS_INT(v); if (x == INT48_MIN) R(pc->r0) = value_float(-(double)x); else R(pc->r0) = value_int(-x); } else if (is_bigint(v)) R(pc->r0) = value_bigint(bigint_negate(AS_BIGINT(v)));  /* exact, not through a double */ else R(pc->r0) = num_from_double(-val_to_double(v)); pc++; goto l_DISPATCH; }
    l_OP_STOP: {
        if (pc->arg >= 0) {
            if (pc->arg >= bc->count) { pending_exception = value_string_copy("STOP out of bounds"); has_exception = 1; goto l_OP_THROW; }
            pc = bc->code + pc->arg;
        } else {
            goto l_FINISH;
        }
        DISPATCH();
    }
    l_OP_SKIP: {
        if (pc->arg >= 0) {
            if (pc->arg >= bc->count) { pending_exception = value_string_copy("SKIP out of bounds"); has_exception = 1; goto l_OP_THROW; }
            pc = bc->code + pc->arg;
        } else {
            pc++;
        }
        DISPATCH();
    }
    l_OP_TRAIT_DEF: { const char *n = (const char*)pc->ptr; Value t = value_trait(trait_new(n)); var_set(n, t); vm->last_trait = AS_TRAIT(t);
        /* The trait's methods are its own: OP_METHOD_DEF took the last class
           defined before it, so a trait after a class gave that class its
           methods and left the trait empty. */
        vm->last_class = NULL;
        pc++; goto l_DISPATCH; }
    l_OP_USE_TRAIT: {
        Value tv = var_get((const char*)pc->ptr);
        if (GET_TYPE(tv) == VAL_OBJECT && (tv & MASK_PAYLOAD) && GET_OBJ_TYPE(tv) == OBJ_TRAIT && vm->last_class) {
            Trait *t = AS_TRAIT(tv);
            for (int i = 0; i < t->methods->capacity; i++) {
                if (t->methods->keys[i] != 0 && GET_TYPE(t->methods->keys[i]) != VAL_NONE) {
                    dict_set_v(vm->last_class->methods, t->methods->keys[i], t->methods->values[i]);
                    vm->method_epoch++;
                }
            }
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_INPUT: pc++; goto l_DISPATCH;
    l_OP_WRITE: { int n = pc->arg; int base = pc->r0; CLAMP_REG_COUNT(base, n); for (int i=0; i<n; i++) { print_value(R(base+i)); if(i<n-1) printf(" "); } pc++; goto l_DISPATCH; }
    l_OP_DICT_LITERAL: {
        int n = pc->arg; if (n < 0) n = 0;
        /* Each dict entry reads 2 registers: key at r1+i*2, value at r1+i*2+1 */
        int dict_reg_span = n * 2; CLAMP_REG_COUNT(pc->r1, dict_reg_span); n = dict_reg_span / 2;
        Dict *d = dict_alloc(n, pc->is_stack_alloc);
        for (int i=0; i<n; i++) {
            Value k = R(pc->r1 + i * 2);
            Value v = R(pc->r1 + i * 2 + 1);
            if (!glow_dict_store(d, k, v)) goto l_OP_THROW;
        }
        R(pc->r0) = value_dict(d); pc++; goto l_DISPATCH;
    }
    l_OP_SLICE: {
        Value part = glow_slice(R(pc->r1), R(pc->r2), R(pc->r2 + 1));
        if (part == VAL_DEOPT_SENTINEL) {
            Value obj = R(pc->r1);
            char msg[160];
            if (is_buffer(obj)) snprintf(msg, sizeof(msg), "a buffer has no [start:stop]; use slice(offset, count)");
            else snprintf(msg, sizeof(msg), "cannot slice a %s (only lists and strings)", glow_type_name(obj));
            pending_exception = value_string_copy(msg); has_exception = 1; goto l_OP_THROW;
        }
        R(pc->r0) = part;
        pc++; goto l_DISPATCH;
    }
    l_OP_FOR_EACH: pc++; goto l_DISPATCH;
    l_OP_FOR_EACH_PAIR: pc++; goto l_DISPATCH;
    l_OP_PUSH_SCOPE: pc++; goto l_DISPATCH;
    l_OP_POP_SCOPE: pc++; goto l_DISPATCH;
    l_OP_LOAD_LOCAL: pc++; DISPATCH_CURRENT();
    l_OP_STORE_LOCAL: pc++; DISPATCH_CURRENT();
    l_OP_DICT_KEYS: pc++; goto l_DISPATCH;
    l_OP_DICT_VALUES: pc++; goto l_DISPATCH;
    l_OP_DICT_HAS: pc++; goto l_DISPATCH;
    l_OP_DICT_REMOVE: pc++; goto l_DISPATCH;
    l_OP_DICT_MERGE: pc++; goto l_DISPATCH;
    l_OP_MATH_ABS: pc++; goto l_DISPATCH;
    l_OP_MATH_MIN: pc++; goto l_DISPATCH;
    l_OP_MATH_MAX: pc++; goto l_DISPATCH;
    l_OP_MATH_ROUND: pc++; goto l_DISPATCH;
    l_OP_MATH_FLOOR: pc++; goto l_DISPATCH;
    l_OP_MATH_CEIL: pc++; goto l_DISPATCH;
    l_OP_MATH_SQRT: pc++; goto l_DISPATCH;
    l_OP_MATH_CALL: pc++; goto l_DISPATCH;
    l_OP_STR_UPPER: pc++; goto l_DISPATCH;
    l_OP_STR_LOWER: pc++; goto l_DISPATCH;
    l_OP_STR_TRIM: pc++; goto l_DISPATCH;
    l_OP_STR_FIND: pc++; goto l_DISPATCH;
    l_OP_STR_REPLACE: pc++; goto l_DISPATCH;
    l_OP_STR_STARTSWITH: pc++; goto l_DISPATCH;
    l_OP_STR_ENDSWITH: pc++; goto l_DISPATCH;
    l_OP_STR_SPLIT: pc++; goto l_DISPATCH;
    l_OP_LIST_PUSH: { Value v = R(pc->r1), l = R(pc->r0); if(GET_TYPE(l)==VAL_LIST) { list_push(AS_LIST(l), v); if (has_exception) goto l_OP_THROW; } pc++; goto l_DISPATCH; }
    l_OP_LIST_POP: { Value l = R(pc->r1); if(GET_TYPE(l)==VAL_LIST) R(pc->r0) = list_pop(AS_LIST(l)); else R(pc->r0) = value_none(); pc++; goto l_DISPATCH; }
    l_OP_LIST_INSERT: pc++; goto l_DISPATCH;
    l_OP_LIST_REMOVE: pc++; goto l_DISPATCH;
    l_OP_LIST_CONTAINS: pc++; goto l_DISPATCH;
    l_OP_LIST_SORT: pc++; goto l_DISPATCH;
    l_OP_LIST_REVERSE: pc++; goto l_DISPATCH;
    l_OP_FILE_READ: pc++; goto l_DISPATCH;
    l_OP_FILE_WRITE: pc++; goto l_DISPATCH;
    l_OP_FILE_APPEND: pc++; goto l_DISPATCH;
    l_OP_TO_TEXT: {
        Value v = R(pc->r1);
        if (!IS_INT(v)) { v = value_to_string_value(v); if (has_exception) goto l_OP_THROW; }
        R(pc->r0) = v; pc++; goto l_DISPATCH;
    }
    l_OP_JOIN_TEXT: {
        Value v = glow_join_text(&R(pc->r1), pc->arg);
        if (has_exception) goto l_OP_THROW;
        R(pc->r0) = v; pc++; goto l_DISPATCH;
    }
    l_OP_LIST_COMP: pc++; goto l_DISPATCH;
    l_OP_LAMBDA:
        make_closure(pc, &vm_stack[base_reg], current_closure, pc->is_stack_alloc);
        if (has_exception) goto l_OP_THROW;
        pc++; goto l_DISPATCH;

    l_OP_TRACE_ENTER: {
        Trace *t = (Trace*)pc->trace;
        if (glow_nojitexec || !t || !t->jit_code) {
            pc->op = pc->original_op;
            DISPATCH_CURRENT();
        }
        typedef Value (*TraceFunc)(Value *R, int *pc_off);
        int off = 0;
        Value res = ((TraceFunc)t->jit_code)(&vm_stack[base_reg], &off);
        if (IS_TRACE_EXIT(res)) { pc = bc->code + off; DISPATCH_CURRENT(); }
        pc->op = pc->original_op; DISPATCH_CURRENT();
    }
    l_OP_USE_FILE: {
        /* Count nested imports, not call depth: a `use` inside a deeply
           recursive function is not a circular import. */
        static THREAD_LOCAL int import_depth = 0;
        if (import_depth >= 50) {
            pending_exception = value_string_copy("Maximum import depth exceeded (circular import?)");
            has_exception = 1; goto l_OP_THROW;
        }
        const char *path = pc->ptr ? (const char*)pc->ptr : "";
        const char *file;
        char err[512];
        char *text = module_text(path, pc->file, &file, err, sizeof err);
        if (!text) { pending_exception = value_string_copy(err); has_exception = 1; goto l_OP_THROW; }

        /* The module's code gets the importer's limits, narrowed by the
           `with` list when there is one. */
        const GlowPerms *module_perms = bc->perms;
        if (pc->arg == 1) {
            module_perms = glow_perms_from_list(R(pc->r1), path, bc->perms);
            if (!module_perms) { free(text); goto l_OP_THROW; }
        }
        Bytecode *use_bc = compile_module(text, file, module_perms);
        free(text);
        if (!use_bc) {
            snprintf(err, sizeof(err), "Failed to load module: %s (syntax error)", path);
            pending_exception = value_string_copy(err); has_exception = 1; goto l_OP_THROW;
        }
        import_depth++;
        run_bytecode(use_bc, NULL, NULL, vm_stack_top);
        import_depth--;
        bc_free(use_bc);
        if (__builtin_expect(has_exception, 0)) goto l_OP_THROW;
        pc++; goto l_DISPATCH;
    }
    l_OP_PACKED_ADD: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (GET_TYPE(a) == VAL_OBJECT && (a & MASK_PAYLOAD) && GET_OBJ_TYPE(a) == OBJ_PACKED_ARRAY &&
            GET_TYPE(b) == VAL_OBJECT && (b & MASK_PAYLOAD) && GET_OBJ_TYPE(b) == OBJ_PACKED_ARRAY) {
            PackedArray *pa = AS_PACKED_ARRAY(a), *pb = AS_PACKED_ARRAY(b);
            if (pa->type == pb->type && pa->size == pb->size) {
                PackedArray *res = packed_array_new(pa->type, pa->size);
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    for (int i=0; i<pa->size; i++) dr[i] = da[i] + db[i];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    for (int i=0; i<pa->size; i++) ir[i] = ia[i] + ib[i];
                }
                R(pc->r0) = value_packed(res);
            } else R(pc->r0) = value_none();
        } else R(pc->r0) = value_none();
        pc++; goto l_DISPATCH;
    }
    l_OP_PACKED_SUB: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (GET_TYPE(a) == VAL_OBJECT && (a & MASK_PAYLOAD) && GET_OBJ_TYPE(a) == OBJ_PACKED_ARRAY &&
            GET_TYPE(b) == VAL_OBJECT && (b & MASK_PAYLOAD) && GET_OBJ_TYPE(b) == OBJ_PACKED_ARRAY) {
            PackedArray *pa = AS_PACKED_ARRAY(a), *pb = AS_PACKED_ARRAY(b);
            if (pa->type == pb->type && pa->size == pb->size) {
                PackedArray *res = packed_array_new(pa->type, pa->size);
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    for (int i=0; i<pa->size; i++) dr[i] = da[i] - db[i];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    for (int i=0; i<pa->size; i++) ir[i] = ia[i] - ib[i];
                }
                R(pc->r0) = value_packed(res);
            } else R(pc->r0) = value_none();
        } else R(pc->r0) = value_none();
        pc++; goto l_DISPATCH;
    }
    l_OP_PACKED_MUL:
    l_OP_PACKED_LOAD:
    l_OP_PACKED_STORE:
    l_OP_PACKED_FUSED_MUL_ADD:
    l_OP_MATRIX_MUL:
        pc++; goto l_DISPATCH;
    l_OP_ITER_START: {
        Value coll = R(pc->r1);
        if (GET_TYPE(coll) == VAL_OBJECT && (coll & MASK_PAYLOAD) && (GET_OBJ_TYPE(coll) == OBJ_COUNTER || GET_OBJ_TYPE(coll) == OBJ_SQLITE_ITER)) {
            R(pc->r0) = coll;
        } else {
            Iterator *it = gc_alloc(sizeof(Iterator), OBJ_ITERATOR);
            it->iterable = coll;
            it->index = 0;
            R(pc->r0) = make_value(VAL_OBJECT, (uintptr_t)it);
        }
        pc++; goto l_DISPATCH;
    }
    l_OP_ITER_NEXT: {
        Value next = jit_iter_next(R(pc->r1), pc);
        if (next == VAL_DEOPT_SENTINEL) goto l_OP_THROW;
        if (next != JIT_ITER_DONE) { R(pc->r0) = next; pc++; goto l_DISPATCH; }
        if (pc->arg < 0 || pc->arg >= bc->count) { pending_exception = value_string_copy("ITER_NEXT jump out of bounds"); has_exception = 1; goto l_OP_THROW; }
        pc = bc->code + pc->arg; DISPATCH();
    }
    l_OP_ITER_INDEX: R(pc->r0) = jit_iter_index(R(pc->r1)); pc++; goto l_DISPATCH;
    l_OP_ITER_NEXT2: {
        Value second = jit_iter_next(R(pc->r1), pc);
        if (second == VAL_DEOPT_SENTINEL) goto l_OP_THROW;
        if (second != JIT_ITER_DONE) {
            R(pc->r0) = jit_iter_index(R(pc->r1));
            R(pc->r2) = second;
            pc++; goto l_DISPATCH;
        }
        if (pc->arg < 0 || pc->arg >= bc->count) { pending_exception = value_string_copy("ITER_NEXT jump out of bounds"); has_exception = 1; goto l_OP_THROW; }
        pc = bc->code + pc->arg; DISPATCH();
    }
    l_OP_IN: R(pc->r0) = glow_in(R(pc->r1), R(pc->r2)); pc++; goto l_DISPATCH;

    l_OP_ADD_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            int64_t ia = AS_INT(a), ib = AS_INT(b);
            int64_t res = ia + ib;
            if (__builtin_expect(res >= -140737488355328LL && res <= 140737488355327LL, 1)) {
                R(pc->r0) = value_int(res);
                pc++;
                goto l_DISPATCH;
            }
        }
        pc->op = OP_ADD;
        goto l_OP_ADD;
    }
    l_OP_SUB_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            int64_t ia = AS_INT(a), ib = AS_INT(b);
            int64_t res = ia - ib;
            if (__builtin_expect(res >= -140737488355328LL && res <= 140737488355327LL, 1)) {
                R(pc->r0) = value_int(res);
                pc++;
                goto l_DISPATCH;
            }
        }
        pc->op = OP_SUB;
        goto l_OP_SUB;
    }
    l_OP_MUL_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            int64_t ia = AS_INT(a), ib = AS_INT(b);
            int64_t res;
            /* Not `res = ia * ib; res / ib == ia`: the overflow is undefined
               behaviour, and clang drops that check ((-2^47)^2 gave 0). */
            if (__builtin_expect(!__builtin_mul_overflow(ia, ib, &res) && res >= -140737488355328LL && res <= 140737488355327LL, 1)) {
                R(pc->r0) = value_int(res);
                pc++;
                goto l_DISPATCH;
            }
        }
        pc->op = OP_MUL;
        goto l_OP_MUL;
    }
    l_OP_LT_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            R(pc->r0) = value_bool(AS_INT(a) < AS_INT(b));
            pc++;
            goto l_DISPATCH;
        }
        pc->op = OP_LT;
        goto l_OP_LT;
    }
    l_OP_GT_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            R(pc->r0) = value_bool(AS_INT(a) > AS_INT(b));
            pc++;
            goto l_DISPATCH;
        }
        pc->op = OP_GT;
        goto l_OP_GT;
    }
    l_OP_LTE_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            R(pc->r0) = value_bool(AS_INT(a) <= AS_INT(b));
            pc++;
            goto l_DISPATCH;
        }
        pc->op = OP_LTE;
        goto l_OP_LTE;
    }
    l_OP_GTE_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            R(pc->r0) = value_bool(AS_INT(a) >= AS_INT(b));
            pc++;
            goto l_DISPATCH;
        }
        pc->op = OP_GTE;
        goto l_OP_GTE;
    }
    l_OP_EQ_INT: {
        Value a = R(pc->r1), b = R(pc->r2);
        if (__builtin_expect(IS_INT(a) && IS_INT(b), 1)) {
            R(pc->r0) = value_bool(AS_INT(a) == AS_INT(b));
            pc++;
            goto l_DISPATCH;
        }
        pc->op = OP_EQ;
        goto l_OP_EQ;
    }
    l_OP_NOP: pc++; goto l_DISPATCH;

l_FINISH:
    frame_pool_used = frame_base;
    call_stack_pop();
    vm_stack_top = old_top;
    gc_free_stack_arena_range(old_arena_used, stack_arena_used);
    stack_arena_used = old_arena_used;
    return (has_exception) ? value_none() : R(0);
}
