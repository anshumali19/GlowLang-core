#include "glowlang.h"
#include "pow5_tables.h"
#include "gzip_codec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <time.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#include <process.h>
#include <direct.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stddef.h>
#ifndef _WIN32
#include <sanitizer/asan_interface.h>
#endif
#define sleep(x) Sleep((x)*1000)
#define usleep(x) Sleep((x)/1000)
typedef int socklen_t;
#if defined(_WIN32) && !defined(_SSIZE_T_DEFINED) && !defined(__MINGW32__) && !defined(__MINGW64__)
typedef int ssize_t;
#endif
#define close(s) closesocket(s)
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif

static inline int posix_memalign(void **memptr, size_t alignment, size_t size) {
    *memptr = _aligned_malloc(size, alignment);
    return (*memptr == NULL) ? 1 : 0;
}

#ifndef _TIMEZONE_DEFINED
#define _TIMEZONE_DEFINED
struct timezone {
    int  tz_minuteswest;
    int  tz_dsttime;
};
#endif

static inline int gettimeofday(struct timeval *tv, struct timezone *tz) {
    if (tv) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);   /* the plain one moves in steps of up to 16 ms */
        unsigned long long t = ft.dwHighDateTime;
        t <<= 32;
        t |= ft.dwLowDateTime;
        t /= 10;
        t -= 11644473600000000ULL;
        tv->tv_sec = (long)(t / 1000000UL);
        tv->tv_usec = (long)(t % 1000000UL);
    }
    return 0;
}

#pragma comment(lib, "ws2_32.lib")

#else
#include <sys/time.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/stat.h>
#include <dirent.h>
#ifdef _WIN32
#include "win_pthread.h"
#else
#include <pthread.h>
#endif
#ifdef _WIN32
#include <io.h>
#define access _access
#else
#include <unistd.h>
#endif
#endif
#include <errno.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <sqlite3.h>
#include <ctype.h>

/* ---- Runtime-dispatched SIMD kernels -----------------------------------
   The binary is built for baseline x86-64. The AVX2/FMA kernels below are
   compiled for those extensions individually and only called after CPUID
   confirms the CPU (and OS) support them; otherwise the scalar loops run.
   Each kernel processes whole 4-lane groups and returns how many elements
   it handled, leaving the tail to the calling scalar loop. */
#if defined(__x86_64__) || defined(_M_X64)
#define GLOW_X86_SIMD 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#if defined(__GNUC__) || defined(__clang__)
#define GLOW_TARGET_AVX2 __attribute__((target("avx2,fma")))
#else
#define GLOW_TARGET_AVX2
#endif

static void glow_cpuid(int leaf, int sub, unsigned int out[4]) {
#if defined(_MSC_VER)
    int r[4]; __cpuidex(r, leaf, sub);
    out[0] = (unsigned)r[0]; out[1] = (unsigned)r[1]; out[2] = (unsigned)r[2]; out[3] = (unsigned)r[3];
#else
    unsigned int a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(sub));
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
#endif
}

static unsigned long long glow_xgetbv0(void) {
#if defined(__GNUC__) || defined(__clang__)
    unsigned int lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((unsigned long long)hi << 32) | lo;
#else
    return _xgetbv(0);
#endif
}

int glow_cpu_has_avx2_fma(void) {
    static int cached = -1;
    if (cached >= 0) return cached;
    int ok = 0;
    if (!getenv("GLOW_NO_SIMD")) {
        unsigned int r[4];
        glow_cpuid(0, 0, r);
        if (r[0] >= 7) {
            glow_cpuid(1, 0, r);
            int osxsave = (r[2] >> 27) & 1, avx = (r[2] >> 28) & 1, fma = (r[2] >> 12) & 1;
            if (osxsave && avx && fma && (glow_xgetbv0() & 6) == 6) {
                glow_cpuid(7, 0, r);
                ok = (r[1] >> 5) & 1;
            }
        }
    }
    cached = ok;
    return ok;
}

GLOW_TARGET_AVX2 static int simd_add_f64(double *r, const double *a, const double *b, int n) {
    int i = 0;
    for (; i + 4 <= n; i += 4) _mm256_storeu_pd(&r[i], _mm256_add_pd(_mm256_loadu_pd(&a[i]), _mm256_loadu_pd(&b[i])));
    return i;
}
GLOW_TARGET_AVX2 static int simd_sub_f64(double *r, const double *a, const double *b, int n) {
    int i = 0;
    for (; i + 4 <= n; i += 4) _mm256_storeu_pd(&r[i], _mm256_sub_pd(_mm256_loadu_pd(&a[i]), _mm256_loadu_pd(&b[i])));
    return i;
}
GLOW_TARGET_AVX2 static int simd_mul_f64(double *r, const double *a, const double *b, int n) {
    int i = 0;
    for (; i + 4 <= n; i += 4) _mm256_storeu_pd(&r[i], _mm256_mul_pd(_mm256_loadu_pd(&a[i]), _mm256_loadu_pd(&b[i])));
    return i;
}
GLOW_TARGET_AVX2 static int simd_add_i64(int64_t *r, const int64_t *a, const int64_t *b, int n) {
    int i = 0;
    for (; i + 4 <= n; i += 4) _mm256_storeu_si256((__m256i*)&r[i], _mm256_add_epi64(_mm256_loadu_si256((const __m256i*)&a[i]), _mm256_loadu_si256((const __m256i*)&b[i])));
    return i;
}
GLOW_TARGET_AVX2 static int simd_sub_i64(int64_t *r, const int64_t *a, const int64_t *b, int n) {
    int i = 0;
    for (; i + 4 <= n; i += 4) _mm256_storeu_si256((__m256i*)&r[i], _mm256_sub_epi64(_mm256_loadu_si256((const __m256i*)&a[i]), _mm256_loadu_si256((const __m256i*)&b[i])));
    return i;
}
/* Fused multiply-add dot product over the 4-lane prefix; *sum gets the
   partial result. */
GLOW_TARGET_AVX2 static int simd_dot_f64(const double *a, const double *b, int n, double *sum) {
    __m256d acc = _mm256_setzero_pd();
    int i = 0;
    for (; i + 4 <= n; i += 4) acc = _mm256_fmadd_pd(_mm256_loadu_pd(&a[i]), _mm256_loadu_pd(&b[i]), acc);
    double t[4];
    _mm256_storeu_pd(t, acc);
    *sum = t[0] + t[1] + t[2] + t[3];
    return i;
}
/* One output cell of a row-major matmul: dot(row of A, column j of B). */
GLOW_TARGET_AVX2 static int simd_matmul_cell(const double *row_a, const double *db, int cA, int cB, int j, double *sum) {
    __m256d acc = _mm256_setzero_pd();
    int k = 0;
    for (; k + 4 <= cA; k += 4) {
        __m256d va = _mm256_loadu_pd(&row_a[k]);
        __m256d vb = _mm256_set_pd(db[(k+3) * cB + j], db[(k+2) * cB + j], db[(k+1) * cB + j], db[k * cB + j]);
        acc = _mm256_fmadd_pd(va, vb, acc);
    }
    double t[4];
    _mm256_storeu_pd(t, acc);
    *sum = t[0] + t[1] + t[2] + t[3];
    return k;
}
#else
int glow_cpu_has_avx2_fma(void) { return 0; }
static int simd_add_f64(double *r, const double *a, const double *b, int n) { (void)r; (void)a; (void)b; (void)n; return 0; }
static int simd_sub_f64(double *r, const double *a, const double *b, int n) { (void)r; (void)a; (void)b; (void)n; return 0; }
static int simd_mul_f64(double *r, const double *a, const double *b, int n) { (void)r; (void)a; (void)b; (void)n; return 0; }
static int simd_add_i64(int64_t *r, const int64_t *a, const int64_t *b, int n) { (void)r; (void)a; (void)b; (void)n; return 0; }
static int simd_sub_i64(int64_t *r, const int64_t *a, const int64_t *b, int n) { (void)r; (void)a; (void)b; (void)n; return 0; }
static int simd_dot_f64(const double *a, const double *b, int n, double *sum) { (void)a; (void)b; (void)n; *sum = 0; return 0; }
static int simd_matmul_cell(const double *row_a, const double *db, int cA, int cB, int j, double *sum) { (void)row_a; (void)db; (void)cA; (void)cB; (void)j; *sum = 0; return 0; }
#endif

#define GLOW_VM_INIT { \
    .method_epoch = 1, \
    .gil = { .mutex = PTHREAD_MUTEX_INITIALIZER, .freed = PTHREAD_COND_INITIALIZER, .taken = PTHREAD_COND_INITIALIZER, .ran = PTHREAD_COND_INITIALIZER }, \
    .threads = { .mutex = PTHREAD_MUTEX_INITIALIZER, .done_mutex = PTHREAD_MUTEX_INITIALIZER, .done = PTHREAD_COND_INITIALIZER }, \
    .pool = { .mutex = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER }, \
}
static GlowVM glow_main_vm = GLOW_VM_INIT;
THREAD_LOCAL GlowVM *glow_vm = &glow_main_vm;

GlowVM *glow_vm_new(void) {
    static const GlowVM fresh = GLOW_VM_INIT;
    GlowVM *vm = malloc(sizeof *vm);
    if (vm) *vm = fresh;
    return vm;
}

void glow_vm_free(GlowVM *vm) {
#ifndef _WIN32   /* SRW locks and condition variables own nothing */
    pthread_mutex_destroy(&vm->gil.mutex);
    pthread_cond_destroy(&vm->gil.freed);
    pthread_cond_destroy(&vm->gil.taken);
    pthread_cond_destroy(&vm->gil.ran);
    pthread_mutex_destroy(&vm->threads.mutex);
    pthread_mutex_destroy(&vm->threads.done_mutex);
    pthread_cond_destroy(&vm->threads.done);
    pthread_mutex_destroy(&vm->pool.mutex);
    pthread_cond_destroy(&vm->pool.ready);
#endif
    free(vm);
}

const char *compiling_file = NULL;

GLOW_PLAIN_LOOPS Value jit_call_helper(FuncEntry *fe, int argc, Value *args, Instruction *pc);
/* Compiled code calling a function with a ...rest parameter: pack a copy of
   the arguments here (the buffer lives only on this path, so ordinary calls
   keep their small stack frames) and make the call. */
static GLOW_NOINLINE Value jit_call_rest(FuncEntry *fe, int argc, Value *args, Instruction *pc) {
    Value packed[256];
    int n = argc > 256 ? 256 : argc;
    for (int i = 0; i < n; i++) packed[i] = args[i];
    n = glow_pack_rest(fe, packed, n);
    (void)pc;
    return jit_call_helper(fe, n, packed, NULL);
}
static Value call_nested_function(FuncEntry *fe, Closure *c, int argc, Value *args, Instruction *pc);
/* Call fe with closure c, or NULL when it captured nothing. captures: that of
   its body when c is given; a constant, so that ordinary calls test it once. */
GLOW_PLAIN_LOOPS GLOW_INLINE Value call_function(FuncEntry *fe, int captures, Closure *c, int argc, Value *args, Instruction *pc) {
      if (pc && call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
      if (glow_stack_low()) {
          pending_exception = value_string_copy("Maximum recursion depth exceeded");
          has_exception = 1;
          return value_none();
      }
      /* A function with a ...rest parameter: compiled code (pc set) leaves
         the call to the interpreter, which packs the extra arguments;
         native callers pack them before calling (glow_call_value). */
      if (fe && fe->rest_param && pc) return jit_call_rest(fe, argc, args, pc);
      if (fe && fe->body && argc > fe->param_count) { glow_arity_error(fe->name, argc, fe->param_count); return value_none(); }
      if (fe && fe->body) {
          if (!captures && __builtin_expect(fe->body->captures, 0)) return call_nested_function(fe, c, argc, args, pc);
          /* Allocate a fresh register frame for the callee instead of reusing the
           * caller's window via an offset (R + r2*8). The offset model lets nested
           * JIT calls accumulate past the allocated frame and clobber neighbouring
           * vm_stack slots / heap on mutual or deep recursion (heap corruption
           * surfacing as a later calloc crash). This mirrors the interpreter's
           * DO_CALL frame chaining, so each level's register window resets. */
 int new_base = vm_stack_top;
           int needed = new_base + fe->body->local_count + (captures ? 4 : 16);
           if (needed + 512 >= vm_stack_size) {
               pending_exception = value_string_copy("Maximum recursion depth exceeded");
               has_exception = 1;
               return value_none();
           }
          /* Every argument goes into the new frame. They may overlap it,
             so copy from the far end when the frame is above them. (A
             16-slot copy used to drop every argument after the 16th, so
             spread and name = value calls, and callbacks from map / sorted,
             lost them.) */
          int copy_count = fe->param_count < argc ? fe->param_count : argc;
          Value *dst = &vm_stack[new_base];
          if (dst > args) { for (int _i = copy_count - 1; _i >= 0; _i--) dst[_i] = args[_i]; }
          else if (dst != args) { for (int _i = 0; _i < copy_count; _i++) dst[_i] = args[_i]; }
          /* Parameters the call gave no argument for are none (the callee
             fills in its defaults), like every other local. */
          for (int _i = copy_count; _i < fe->body->local_count; _i++)
              vm_stack[new_base + _i] = value_none();
         int saved_top = vm_stack_top;
         vm_stack_top = needed;

         if (glow_nojitexec || (captures && glow_closure_stack_low())) {
             Value res = run_bytecode(fe->body, fe->body->code, c, new_base);
             vm_stack_top = saved_top;
             return res;
         }

         /* Only functions with type specializations need the argument types;
         the rest run their one compiled body, so skip the signature (and the
         interpreter's call cache, which only ever holds specializations). */
         int has_sig = fe->spec_count > 0;
         TypeSignature sig = has_sig ? compute_signature(&vm_stack[new_base], fe->param_count) : 0;
         void *jit = has_sig ? func_get_specialization(fe, sig) : NULL;
         Value res;
         if (jit && jit != (void*)1) {
             if (pc) { pc->cache[0].key = (void*)sig; pc->cache[0].val = (intptr_t)jit; }
             int deopt_pc = 0;
              call_stack_push(fe, NULL);
              res = jit_enter(captures, c, jit, &vm_stack[new_base], &deopt_pc);
              call_stack_pop();
              if (IS_DEOPT(res)) res = run_bytecode(fe->body, &fe->body->code[deopt_pc], c, new_base);
         } else if (fe->body->jit_code) {
             if (pc && has_sig) { pc->cache[0].key = (void*)sig; pc->cache[0].val = (intptr_t)fe->body->jit_code; }
             int deopt_pc = 0;
             call_stack_push(fe, NULL);
             res = jit_enter(captures, c, fe->body->jit_code, &vm_stack[new_base], &deopt_pc);
             call_stack_pop();
             if (IS_DEOPT(res)) res = run_bytecode(fe->body, &fe->body->code[deopt_pc], c, new_base);
         } else if (fe->body->baseline_jit_code) {
             if (pc && has_sig) { pc->cache[0].key = (void*)sig; pc->cache[0].val = (intptr_t)fe->body->baseline_jit_code; }
             int deopt_pc = 0;
             call_stack_push(fe, NULL);
             res = jit_enter(captures, c, fe->body->baseline_jit_code, &vm_stack[new_base], &deopt_pc);
             call_stack_pop();
             if (IS_DEOPT(res)) res = run_bytecode(fe->body, &fe->body->code[deopt_pc], c, new_base);
          } else {
              res = run_bytecode(fe->body, NULL, c, new_base);
          }
           vm_stack_top = saved_top;
           return res;
      }
return value_none();
}
GLOW_PLAIN_LOOPS static GLOW_NOINLINE Value call_nested_function(FuncEntry *fe, Closure *c, int argc, Value *args, Instruction *pc) {
    return call_function(fe, 1, c, argc, args, pc);
}
GLOW_PLAIN_LOOPS Value jit_call_helper(FuncEntry *fe, int argc, Value *args, Instruction *pc) {
    return call_function(fe, 0, NULL, argc, args, pc);
}

/* Self-recursion from compiled code (OP_CALL_SELF_FAST). The compiled caller
   stores the result straight into its register, so this always finishes the
   call: a deopt inside the callee is completed by the interpreter, and running
   out of machine or VM stack raises the usual recursion error. It returns the
   deopt sentinel only when an exception is pending; the caller then leaves
   compiled code at the call and the interpreter unwinds it. */
static GLOW_NOINLINE void *self_call_specialization(FuncEntry *fe, Value *args) {
    void *spec = func_get_specialization(fe, compute_signature(args, fe->param_count));
    return spec != (void*)1 ? spec : NULL;
}

Value jit_self_call_direct(FuncEntry *fe, Value *args, int argc) {
    Bytecode *body = fe->body;
    Closure *c = body->captures ? glow_thread_ctx.closure : NULL;
    int new_base = vm_stack_top;
    int needed = new_base + body->local_count + 4;
    if (glow_stack_low() || needed + 512 >= vm_stack_size) {
        pending_exception = value_string_copy("Maximum recursion depth exceeded");
        has_exception = 1;
        return VAL_DEOPT_SENTINEL;
    }
    for (int i = 0; i < fe->param_count; i++) vm_stack[new_base + i] = i < argc ? args[i] : value_none();
    vm_stack_top = needed;

    void *code = body->jit_code ? body->jit_code : body->baseline_jit_code;
    if (!code && fe->spec_count > 0) code = self_call_specialization(fe, &vm_stack[new_base]);
    Value res;
    if (body->captures && glow_closure_stack_low()) {
        res = run_bytecode(body, body->code, c, new_base);
    } else if (code && !glow_nojitexec) {
        int deopt_pc = 0;
        call_stack_push(fe, body->code);
        res = jit_enter(body->captures, c, code, &vm_stack[new_base], &deopt_pc);
        call_stack_pop();
        if (IS_DEOPT(res)) res = run_bytecode(body, &body->code[deopt_pc], c, new_base);
    } else {
        res = run_bytecode(body, NULL, c, new_base);
    }
    vm_stack_top = new_base;
    return has_exception ? VAL_DEOPT_SENTINEL : res;
}

/* Direct calls (emit_self_call_direct in jit.c). Compiled code asks for this
   once on entry and passes it down to the functions it calls directly. */
static THREAD_LOCAL JitThreadState jit_ts;
JitThreadState *jit_thread_state(void) {
    jit_ts.stack = vm_stack;
    jit_ts.top = &vm_stack_top;
    jit_ts.size = vm_stack_size;
    jit_ts.frames_len = &call_stack_ptr;
    jit_ts.frames = call_stack;
    jit_ts.has_exception = &has_exception;
    jit_ts.machine_limit = (char*)glow_thread_ctx.stack_limit;
    jit_ts.half = vm_stack_size / 2;
    jit_ts.machine_early = jit_ts.machine_limit + GLOW_CLOSURE_STACK;
    jit_ts.closure = &glow_thread_ctx.closure;
    return &jit_ts;
}

/* A directly called function left compiled code part-way (the instruction to
   resume at is *pc_idx): finish it in the interpreter and drop its frame, as
   jit_self_call_direct does. callee is the address of its FuncEntry or, when a
   value was called, that value: a closure or a function. */
Value jit_direct_finish(Value callee, Value *frame, int *pc_idx, int old_top) {
    Closure *c = NULL;
    FuncEntry *fe = NULL;
    if (GET_TYPE(callee) != VAL_OBJECT) fe = (FuncEntry*)(uintptr_t)callee;
    else if (GET_OBJ_TYPE(callee) == OBJ_CLOSURE) c = AS_CLOSURE(callee);
    else fe = AS_BOUND_METHOD(callee)->method;
    Bytecode *body = c ? c->body : fe->body;
    Value res = run_bytecode(body, &body->code[*pc_idx], body->captures ? c : NULL, (int)(frame - vm_stack));
    vm_stack_top = old_top;
    return res;
}

 Value jit_call_helper_name(const char *name, int argc, Value *args, Instruction *pc) {
    if (pc && call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
    FuncEntry *fe = func_get(name);
    if (fe) return jit_call_helper(fe, argc, args, pc);
    Value v = var_get(name);
    return jit_call_helper_val(v, argc, args, pc);
 }

/* Klass(args...) from compiled code, as the interpreter's OP_CALL does it:
   a new instance, then `init` (if the class has one) with self in register 0
   and the arguments after it, missing ones none and extra ones dropped. The
   result is the instance. An init that is not a compiled-language method
   (a native or a value stored as init) is left to the interpreter: this
   returns the deopt sentinel before doing anything. An exception raised by
   init stays pending, and the compiled caller leaves at the call. */
extern void func_maybe_tier_up(FuncEntry *fe);
static Value jit_construct(Class *k, int argc, Value *args, Instruction *pc) {
    typedef Value (*JITFunc)(Value *R, int *pc_idx);
    Value init = class_init_method(k);
    FuncEntry *ife = NULL;
    if (GET_TYPE(init) == VAL_OBJECT && (init & MASK_PAYLOAD)) {
        if (GET_OBJ_TYPE(init) != OBJ_BOUND_METHOD) return VAL_DEOPT_SENTINEL;
        ife = AS_BOUND_METHOD(init)->method;
        if (!ife || !ife->body || AS_BOUND_METHOD(init)->native_method) return VAL_DEOPT_SENTINEL;
    }
    if (!ife) return value_instance(instance_new(k));
    if (ife->rest_param && pc) return VAL_DEOPT_SENTINEL;
    if (argc > ife->param_count) { glow_arity_error(ife->name, argc, ife->param_count); return value_none(); }

    Bytecode *body = ife->body;
    int new_base = vm_stack_top;
    int frame = body->local_count > ife->param_count + 1 ? body->local_count : ife->param_count + 1;
    int needed = new_base + frame + 16;
    if (glow_stack_low() || needed + 512 >= vm_stack_size) {
        pending_exception = value_string_copy("Maximum recursion depth exceeded");
        has_exception = 1;
        return value_none();
    }
    /* The arguments live in the caller's frame, below new_base. The new
       instance goes straight into the callee frame, where the GC sees it,
       before anything else can allocate. */
    Value inst = value_instance(instance_new(k));
    vm_stack[new_base] = inst;
    for (int i = 0; i < ife->param_count; i++) vm_stack[new_base + 1 + i] = i < argc ? args[i] : value_none();
    for (int i = ife->param_count + 1; i < frame; i++) vm_stack[new_base + i] = value_none();
    int saved_top = vm_stack_top;
    vm_stack_top = needed;

    func_maybe_tier_up(ife);
    void *code = body->jit_code ? body->jit_code : body->baseline_jit_code;
    if (pc && call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
    if (code && !glow_nojitexec) {
        int deopt_pc = 0;
        call_stack_push(ife, NULL);
        Value res = ((JITFunc)code)(&vm_stack[new_base], &deopt_pc);
        call_stack_pop();
        if (IS_DEOPT(res)) run_bytecode(body, &body->code[deopt_pc], NULL, new_base);
    } else {
        run_bytecode(body, NULL, NULL, new_base);
    }
    vm_stack_top = saved_top;
    return inst;
}

/* Kept out of jit_call_helper_val, whose argument buffer would be on the
   machine stack for each level of a recursion. Like that function, leaves a
   call with extra arguments for a ...rest parameter to the interpreter. The
   caller has put pc in its frame. */
GLOW_PLAIN_LOOPS GLOW_NOINLINE Value jit_call_closure(Closure *c, int argc, Value *args, Instruction *pc) {
    if (!c->body) return value_none();
    if (c->body->owner && c->body->owner->rest_param && pc) return VAL_DEOPT_SENTINEL;
    if (argc > c->param_count) { glow_arity_error(c->body->owner ? c->body->owner->name : "function", argc, c->param_count); return value_none(); }
    if (c->body->owner && c->body->owner->body == c->body) return c->body->captures ? call_nested_function(c->body->owner, c, argc, args, pc) : jit_call_helper(c->body->owner, argc, args, pc);
    /* An earlier definition's body, still in use. */
    int new_base = vm_stack_top;
    int needed = new_base + c->body->local_count + 16;
    if (needed + 512 >= vm_stack_size) {
        pending_exception = value_string_copy("Maximum recursion depth exceeded");
        has_exception = 1;
        return value_none();
    }
    int nparams = c->param_count;
    for (int i = 0; i < nparams; i++) vm_stack[new_base + i] = (i < argc) ? args[i] : value_none();
    int saved_top = vm_stack_top;
    vm_stack_top = needed;
    Value res = run_bytecode(c->body, NULL, c, new_base);
    vm_stack_top = saved_top;
    return res;
}

GLOW_PLAIN_LOOPS Value jit_call_helper_val(Value callee, int argc, Value *args, Instruction *pc) {
    if (pc && call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
    /* Anything this helper cannot complete exactly like the interpreter
       (calling a non-callable raises; see also jit_construct) returns the
       deopt sentinel before doing any work, and the compiled
       code then lets the interpreter execute the call instruction. */
    if (!(GET_TYPE(callee) == VAL_OBJECT && (callee & MASK_PAYLOAD))) return VAL_DEOPT_SENTINEL;
    if (GET_TYPE(callee) == VAL_OBJECT && (callee & MASK_PAYLOAD)) {
        ObjType ot = GET_OBJ_TYPE(callee);
        if (ot == OBJ_CLASS) return jit_construct(AS_CLASS(callee), argc, args, pc);
        if (ot == OBJ_BOUND_METHOD) {
             BoundMethod *bm = AS_BOUND_METHOD(callee);
             if (glow_calldbg) { fprintf(stderr, "[CALLVAL] bm=%p bm->method=%p bm->native=%p argc=%d args=%p callee=%lx ot=%d\n", (void*)bm, (void*)bm->method, (void*)bm->native_method, argc, (void*)args, (unsigned long)callee, (int)ot); fflush(stderr); }
            if (bm->native_method) {
                Value temp_args[256];
                temp_args[0] = bm->instance;
                int count = argc;
                if (count > 254) count = 254;
                int start_offset = (pc && pc->is_method) ? 1 : 0;
                for (int i = 0; i < count; i++) {
                    temp_args[i + 1] = args[i + start_offset];
                }
                return bm->native_method(count + 1, temp_args);
            }
            /* A method bound to an object runs with that object as self.
               (jit_call_helper alone took the first argument as self, so
               [1, 2].map(obj.method) and a stored obj.method failed.) */
            if (GET_TYPE(bm->instance) != VAL_NONE && bm->method) {
                if (pc && bm->method->rest_param) return VAL_DEOPT_SENTINEL;
                return glow_call_method_fe(bm->method, bm->instance, argc, args + ((pc && pc->is_method) ? 1 : 0));
            }
            return jit_call_helper(bm->method, argc, args, pc);
        }
        if (ot == OBJ_CLOSURE) {
            return jit_call_closure(AS_CLOSURE(callee), argc, args, pc);
        }
        if (ot == OBJ_NATIVE_FUNC) {
            NativeFunc *nf = AS_NATIVE_FUNC(callee);
            if (pc && pc->is_method) {
                args++;
            }
            return glow_call_native_at(pc, nf, argc, args);
        }
    }
    return VAL_DEOPT_SENTINEL;
}

/* o.n from JIT code: glow_get_property, shared with the interpreter. A
   missing property returns the deopt sentinel, so the interpreter re-runs
   the instruction and raises the error. */
Value jit_get_property_helper(Value o, const char *n, Instruction *pc) {
    int missing = 0;
    Value v = glow_get_property(o, n, pc, &missing);
    return missing ? VAL_DEOPT_SENTINEL : v;
}

/* shortcut: compiled code does not look for an error here, as that would cost
   every field store; a dict with no memory to grow raises it at the next look. */
Value jit_set_property_helper(Value o, const char *n, Value v, Instruction *pc) {
    if(GET_TYPE(o)==VAL_OBJECT && (o & MASK_PAYLOAD) && GET_OBJ_TYPE(o)==OBJ_INSTANCE) {
        instance_set_cached(AS_INSTANCE(o), n, v, pc);
    } else if(GET_TYPE(o)==VAL_DICT) dict_set_named(AS_DICT(o), n, v, pc);
    return v;
}

/* A method called from compiled code runs in its caller's argument window.
   Nonzero, with the recursion error raised, when the machine stack or the
   VM stack has no room for it. */
static int method_stack_full(FuncEntry *fe, Value *args) {
    if (!glow_stack_low() && (args - vm_stack) + fe->body->local_count + 512 < vm_stack_size) return 0;
    pending_exception = value_string_copy("Maximum recursion depth exceeded");
    has_exception = 1;
    return 1;
}

/* Not inlined: the copy of the arguments would make the machine stack frame of
   every compiled method call 2 KB larger. */
static GLOW_NOINLINE GLOW_PLAIN_LOOPS Value call_native_method(NativeFuncPtr fn, Value obj, int argc, const Value *args) {
    Value copy[257];
    copy[0] = obj;
    if (argc > 254) argc = 254;
    for (int i = 0; i < argc; i++) copy[i + 1] = args[i];
    return fn(argc + 1, copy);
}

/* The native function that this call found in a module the last time
   (see glow_method_lookup), if it is still there. */
static inline NativeFunc *module_function(Value obj, const char *n, const Instruction *pc) {
    if (!pc || GET_TYPE(obj) != VAL_DICT || pc->cache[3].key != (void*)AS_DICT(obj)) return NULL;
    const Dict *d = AS_DICT(obj);
    intptr_t e = pc->cache[3].val - 1;
    if (e < 0 || e >= d->used || GET_TYPE(d->keys[e]) != VAL_STRING) return NULL;
    Value f = d->values[e];
    if (GET_TYPE(f) != VAL_OBJECT || !(f & MASK_PAYLOAD) || GET_OBJ_TYPE(f) != OBJ_NATIVE_FUNC) return NULL;
    const GCString *k = (const GCString*)(uintptr_t)(d->keys[e] & MASK_PAYLOAD);
    for (int i = 0; i < k->size; i++) if (k->chars[i] != n[i] || !n[i]) return NULL;
    return n[k->size] ? NULL : AS_NATIVE_FUNC(f);
}

GLOW_PLAIN_LOOPS Value jit_call_method_helper(Value obj, const char *n, int argc, Value *args, Instruction *pc) {
    extern THREAD_LOCAL Bytecode *g_dbg_bc;
    extern THREAD_LOCAL Instruction *g_dbg_pc;
    extern THREAD_LOCAL int vm_stack_top;
    FuncEntry *fe = NULL;
    NativeFuncPtr native_fe = NULL;
    int is_native_dict_str_method = 0;
    Value fallback_callee = value_none();

    NativeFunc *known = module_function(obj, n, pc);
    if (known) {
        if (call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
        g_dbg_pc = pc;
        int old_top = vm_stack_top, top = (int)(args - vm_stack) + 256;
        if (top > old_top) vm_stack_top = top;
        Value res = glow_call_native(known, argc, args + pc->is_method);
        vm_stack_top = old_top;
        return res;
    }

    /* Resolve the target exactly as the interpreter's OP_CALL_METHOD does.
       If there is nothing this helper can run, return the deopt sentinel
       before touching any state so the interpreter executes the instruction
       (and raises the proper error). */
    if (n && strcmp(n, "type") == 0) {
        native_fe = native_val_type; is_native_dict_str_method = 1;
    } else if ((native_fe = glow_method_lookup(obj, n, pc, &fallback_callee)) != NULL) {
        is_native_dict_str_method = 1;
    } else if(GET_TYPE(obj)==VAL_OBJECT && (obj & MASK_PAYLOAD)) {
        ObjType ot = GET_OBJ_TYPE(obj);
        if(ot==OBJ_INSTANCE) {
            Instance *inst = AS_INSTANCE(obj);
            if (pc && pc->cache[0].key == CLASS_CACHE_KEY(inst->klass)) {
                fe = (FuncEntry*)pc->cache[0].val;
            } else {
                Value m = class_get_method(inst->klass, n);
                if (GET_TYPE(m) == VAL_OBJECT && (m & MASK_PAYLOAD) && GET_OBJ_TYPE(m) == OBJ_BOUND_METHOD) {
                    fe = AS_BOUND_METHOD(m)->method;
                    if (pc) {
                        pc->cache[0].key = CLASS_CACHE_KEY(inst->klass);
                        pc->cache[0].val = (intptr_t)fe;
                    }
                }
            }
            if (!fe) {
                /* A callable stored on the object, invoked as obj.handler(...). */
                int e = instance_field(inst, n);
                if (e >= 0 && GET_TYPE(inst->properties->values[e]) != VAL_NONE) fallback_callee = inst->properties->values[e];
            }
        }
    }

    if (!(fe && fe->body) && !(native_fe && is_native_dict_str_method)) {
        /* Only plain native functions are completed here; closures, bound
           methods and classes stored as fields go back to the interpreter. */
        if (!(GET_TYPE(fallback_callee) == VAL_OBJECT && (fallback_callee & MASK_PAYLOAD) &&
              GET_OBJ_TYPE(fallback_callee) == OBJ_NATIVE_FUNC)) return VAL_DEOPT_SENTINEL;
    }

    if (pc && call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
    if (fe && fe->body) {
        if (fe->rest_param) return VAL_DEOPT_SENTINEL;
        if (argc > fe->param_count) { glow_arity_error(fe->name, argc, fe->param_count); return value_none(); }
        if (method_stack_full(fe, args)) return value_none();
    }
    g_dbg_pc = pc;
    int old_top = vm_stack_top;
    int curr_offset = (int)(args - vm_stack);
    if (curr_offset + 256 > vm_stack_top) vm_stack_top = curr_offset + 256;

    Value final_res = value_none();
    if (fe && fe->body) {
        g_dbg_bc = fe->body;
        /* Parameters the caller left out are none, as in the interpreter. */
        for (int k = 1 + argc; k < fe->body->preserved_locals; k++) args[k] = value_none();
        /* The method's own compiled code, asked for on every call: a call site
           that remembers code of its own can run another class's method. */
        if (!fe->body->jit_code) func_maybe_tier_up(fe);
        void *jit = fe->body->jit_code ? fe->body->jit_code : fe->body->baseline_jit_code;
        /* Before the machine stack is low the interpreter takes over: it needs
           none for the calls below. It is given a start because without one
           run_bytecode goes back to the compiled code. */
        if (jit && !glow_nojitexec && !glow_closure_stack_low()) {
            typedef Value (*JITFunc)(Value *R, int *pc_idx);
            int deopt_pc = 0;
            call_stack_push(fe, NULL);
            final_res = ((JITFunc)jit)(args, &deopt_pc);
            call_stack_pop();
            /* Compiled code can bail out mid-method; finish in the interpreter. */
            if (IS_DEOPT(final_res)) final_res = run_bytecode(fe->body, &fe->body->code[deopt_pc], NULL, (int)(args - vm_stack));
        } else {
            final_res = run_bytecode(fe->body, fe->body->code, NULL, (int)(args - vm_stack));
        }
    } else if (native_fe && is_native_dict_str_method) {
        /* With a register for self before the arguments, they are in place. */
        if (pc && pc->is_method && argc <= 254) { args[0] = obj; final_res = native_fe(argc + 1, args); }
        else final_res = call_native_method(native_fe, obj, argc, args + (pc && pc->is_method));
    } else {
        NativeFunc *nf = AS_NATIVE_FUNC(fallback_callee);
        Value *fargs = args;
        if (pc && pc->is_method) fargs++;
        final_res = glow_call_native(nf, argc, fargs);
    }

    vm_stack_top = old_top;
    return final_res;
}

/* 0 when d may hold something callable under a key with hash h: that comes
   before a built-in method of the same name. */
static inline int dict_uses_builtin(const Dict *d, uint32_t h) {
    if (d->capacity == 0) return 1;
    uint32_t mask = (uint32_t)(d->index_cap - 1);
    for (uint32_t s = h & mask;; s = (s + 1) & mask) {
        int32_t e = d->index[s];
        if (e == DICT_EMPTY) return 1;
        if (e >= 0 && GET_TYPE(d->values[e]) == VAL_OBJECT && DICT_KEY_HASH(d, e) == h) return 0;
    }
}

/* A method call from compiled code that has not met an object: a built-in of
   a string, list or dict that it found last time (see glow_method_lookup)
   runs from here. */
Value jit_call_builtin_method(Value obj, const char *n, int argc, Value *args, Instruction *pc) {
    extern THREAD_LOCAL Instruction *g_dbg_pc;
    extern THREAD_LOCAL int vm_stack_top;
    if (pc->cache[2].key != METHOD_KIND(obj) || !(obj & MASK_PAYLOAD) || !pc->is_method || argc > 254 ||
        (GET_TYPE(obj) == VAL_DICT && !(pc->cache[1].key == n && dict_uses_builtin(AS_DICT(obj), (uint32_t)pc->cache[1].val))))
        return jit_call_method_helper(obj, n, argc, args, pc);
    if (call_stack_ptr > 0) call_stack[call_stack_ptr - 1].pc = pc;
    g_dbg_pc = pc;
    int old_top = vm_stack_top, top = (int)(args - vm_stack) + 256;
    if (top > old_top) vm_stack_top = top;
    args[0] = obj;
    Value res = ((NativeFuncPtr)pc->cache[2].val)(argc + 1, args);
    vm_stack_top = old_top;
    return res;
}

Value packed_array_get_jit(Value v_pa, Value v_idx) {
    if (GET_TYPE(v_pa) != VAL_OBJECT || GET_OBJ_TYPE(v_pa) != OBJ_PACKED_ARRAY) return value_none();
    PackedArray *pa = AS_PACKED_ARRAY(v_pa);
    int idx = (int)val_to_double(v_idx);
    if (idx < 0 || idx >= pa->size) return value_none();
    if (pa->type == PACKED_INT64) return value_int(((int64_t*)pa->data)[idx]);
    return value_float(((double*)pa->data)[idx]);
}

void packed_array_set_jit(Value v_pa, Value v_idx, Value v_val) {
    if (GET_TYPE(v_pa) != VAL_OBJECT || GET_OBJ_TYPE(v_pa) != OBJ_PACKED_ARRAY) return;
    PackedArray *pa = AS_PACKED_ARRAY(v_pa);
    int idx = (int)val_to_double(v_idx);
    if (idx < 0 || idx >= pa->size) return;
    if (pa->type == PACKED_INT64) ((int64_t*)pa->data)[idx] = (int64_t)val_to_double(v_val);
    else ((double*)pa->data)[idx] = val_to_double(v_val);
}

/* Indexing from compiled code. Out-of-range or non-integer list/string
   indexes return the deopt sentinel so the interpreter raises the error. */
Value glow_index_jit(Value coll, Value v_idx) {
    if (GET_TYPE(coll) == VAL_LIST) {
        if (GET_TYPE(v_idx) != VAL_INT) return VAL_DEOPT_SENTINEL;
        int64_t i = AS_INT(v_idx);
        List *l = AS_LIST(coll);
        if (i < 0) i += l->size;
        if (i >= 0 && i < l->size) return l->items[i];
        return VAL_DEOPT_SENTINEL;
    } else if (GET_TYPE(coll) == VAL_OBJECT) {
        if ((coll & MASK_PAYLOAD) && GET_OBJ_TYPE(coll) == OBJ_PACKED_ARRAY) {
            return packed_array_get_jit(coll, v_idx);
        }
        if (is_buffer(coll)) {
            int64_t i;
            return glow_buffer_pos(AS_BUFFER(coll), v_idx, &i) ? glow_buffer_at(AS_BUFFER(coll), i) : VAL_DEOPT_SENTINEL;
        }
        return value_none();
    } else if (GET_TYPE(coll) == VAL_DICT) {
        if (!glow_is_dict_key(v_idx)) return VAL_DEOPT_SENTINEL;
        Dict *d = AS_DICT(coll);
        int e = dict_get_idx_v(d, v_idx);
        Value v = e >= 0 ? d->values[e] : value_none();
        return GET_TYPE(v) == VAL_NONE ? glow_dict_missing(coll, v_idx) : v;
    } else if (GET_TYPE(coll) == VAL_STRING) {
        if (GET_TYPE(v_idx) != VAL_INT) return VAL_DEOPT_SENTINEL;
        int64_t len = glow_str_len(coll);
        int64_t i = AS_INT(v_idx);
        if (i < 0) i += len;
        if (i < 0 || i >= len) return VAL_DEOPT_SENTINEL;
        return glow_str_char_at(coll, i);
    }
    return value_none();
}

/* A dict had no memory to grow and is unchanged: the interpreter runs the
   statement again and raises the error there. */
static GLOW_NOINLINE Value store_again(void) {
    has_exception = 0;
    return VAL_DEOPT_SENTINEL;
}

/* `coll[idx] = val` from compiled code. Returns the deopt sentinel, before
   changing anything, for cases the interpreter must handle (errors). */
Value glow_store_index_jit(Value coll, Value v_idx, Value v_val) {
    if (GET_TYPE(coll) == VAL_LIST) {
        if (GET_TYPE(v_idx) != VAL_INT) return VAL_DEOPT_SENTINEL;
        int64_t i = AS_INT(v_idx);
        List *l = AS_LIST(coll);
        if (i < 0) i += l->size;
        if (i < 0 || i >= l->size) return VAL_DEOPT_SENTINEL;
        l->items[i] = v_val;
        gc_write_barrier_list(l, (int)i);
    } else if (GET_TYPE(coll) == VAL_OBJECT && (coll & MASK_PAYLOAD) && GET_OBJ_TYPE(coll) == OBJ_PACKED_ARRAY) {
        packed_array_set_jit(coll, v_idx, v_val);
    } else if (is_buffer(coll)) {
        int64_t i;
        if (!glow_buffer_pos(AS_BUFFER(coll), v_idx, &i) || !glow_buffer_put(AS_BUFFER(coll), i, v_val)) return VAL_DEOPT_SENTINEL;
    } else if (GET_TYPE(coll) == VAL_DICT && glow_is_dict_key(v_idx)) {
        if (!glow_dict_store(AS_DICT(coll), v_idx, v_val)) return store_again();
    } else {
        return VAL_DEOPT_SENTINEL;
    }
    return value_none();
}

 double val_to_double(Value v) {
     if (IS_FLOAT_BITS(v)) return AS_FLOAT(v);
     uint64_t type = ((v) & MASK_TYPE) >> 48;
     if (type == VAL_INT) return (double)AS_INT(v);
     if (type == VAL_BOOL) return (double)AS_BOOL(v);
     if (is_bigint(v)) return bigint_to_double(AS_BIGINT(v));
     return 0.0;
 }

/* A number result from C: a whole number that fits an inline (48-bit) int
   becomes one, anything else stays a double. It used to box any whole
   double as an inline int, so math.floor(1e15) wrapped to -125899906842624,
   and converted NaN to an int64 (undefined behaviour). */
Value value_from_double(double d) {
    if (d >= (double)INT48_MIN && d <= (double)INT48_MAX && d == (double)(int64_t)d) return value_int((int64_t)d);
    return value_float(d);
}


/* A text's size is an int. Without this check a longer one kept only the low
   32 bits of its length. */
static GLOW_NOINLINE void text_too_long(void) {
    pending_exception = value_string_copy("The text would be too long: a text holds at most 2 GB");
    has_exception = 1;
}

/* Raises "out of memory". A large request that fails ends here, and its
   caller gives back something empty or unchanged; the program goes on and can
   catch the error. Small requests stop the program (glow_must): without
   memory for them, nothing could run the error's handler either. */
GLOW_NOINLINE void glow_no_memory(void) {
    /* A value being copied to a worker is made in a heap of its own, where no error can be raised. */
    if (glow_heap->transfer) glow_must(NULL);
    if (has_exception) return;
    pending_exception = value_string_copy("out of memory");
    has_exception = 1;
}

Value value_string_copy(const char *s) {
    return value_string_copy_len(s, s ? strlen(s) : 0);
}

/* Build a GCString directly from a length-delimited span (which need not be
   NUL-terminated), allocating the string once. Lets callers that already know
   the length (slice, split, JSON keys) avoid a temp malloc + second copy.
   Raises an error and gives an empty text when len is over INT_MAX or there
   is no memory for it. */
Value value_string_copy_len(const char *s, size_t len) {
    if (!s) { s = ""; len = 0; }
    if (__builtin_expect(len > 65536, 0)) {   /* only a large object (see gc_alloc_or_null) can fail */
        char *chars;
        Value big = value_string_alloc(len, &chars);
        if (chars) { memcpy(chars, s, len); return big; }
        len = 0;
    }
    GCString *gs = gc_alloc(sizeof(GCString) + len + 1, OBJ_STRING);
    gs->size = (int)len;
    /* memcpy is already vectorised by the C runtime for whatever the CPU
       supports; hand-written AVX2 here made every build require AVX2. */
    memcpy(gs->chars, s, len);
    gs->chars[len] = '\0';
    return make_value(VAL_STRING, (uint64_t)(uintptr_t)gs);
}

/* A new string of len bytes (plus the terminator) for the caller to fill:
   *chars points at its buffer. When len is over INT_MAX or there is no memory
   for it, *chars is NULL, an error is raised and the result is none. */
Value value_string_alloc(size_t len, char **chars) {
    *chars = NULL;
    if (len > INT_MAX) { text_too_long(); return value_none(); }
    GCString *gs = gc_alloc_or_null(sizeof(GCString) + len + 1, OBJ_STRING);
    if (!gs) { glow_no_memory(); return value_none(); }
    gs->size = (int)len;
    gs->chars[len] = '\0';
    *chars = gs->chars;
    return make_value(VAL_STRING, (uint64_t)(uintptr_t)gs);
}

/* ---- UTF-8: character positions ---- */

/* The byte index just past the character starting at s[i] (i < n). A lead
   byte followed by the right number of continuation bytes is one character;
   any other byte stands alone. */
size_t glow_utf8_step(const char *s, size_t i, size_t n) {
    unsigned char b = (unsigned char)s[i];
    size_t len = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
    if (len == 1) return i + 1;
    if (i + len > n) return i + 1;
    for (size_t k = 1; k < len; k++)
        if (((unsigned char)s[i + k] & 0xC0) != 0x80) return i + 1;
    return i + len;
}

/* Where the character before position i (a start of one, or the end) starts.
   A byte that starts a sequence always starts a character, so going back to
   one and stepping forward gives what a walk from the beginning gives. */
static size_t utf8_step_back(const char *s, size_t i, size_t n) {
    for (size_t p = i - 1, k = 0; k < 4; k++, p--) {
        if (((unsigned char)s[p] & 0xC0) != 0x80) return glow_utf8_step(s, p, n) == i ? p : i - 1;
        if (p == 0) break;
    }
    return i - 1;
}

/* The number of characters in s. *stray is set to 1 when a byte that is not
   ASCII stands alone, and is otherwise left as it is. */
size_t glow_utf8_count(const char *s, size_t n, int *stray) {
    size_t count = 0, i = 0;
    while (i < n) {
        /* Runs of ASCII are the common case: eight bytes at a time. */
        if (i + 8 <= n) {
            uint64_t w;
            memcpy(&w, s + i, 8);
            if (!(w & 0x8080808080808080ULL)) { i += 8; count += 8; continue; }
        }
        if ((unsigned char)s[i] < 0x80) { i++; count++; continue; }
        size_t next = glow_utf8_step(s, i, n);
        if (next == i + 1) *stray = 1;
        i = next;
        count++;
    }
    return count;
}

static void str_count(GCString *g) {
    int stray = 0, n = (int)glow_utf8_count(g->chars, (size_t)g->size, &stray) + 1;
    g->nchars1 = stray ? -n : n;
}

/* The flat GCString holding v's bytes (ropes are flattened once). */
static GCString *str_flat_object(Value v) {
    GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    if (o->type == OBJ_STRING) return (GCString*)o;
    rope_flatten(v);
    return (GCString*)(uintptr_t)(((RopeNode*)o)->leaf.flat_string & MASK_PAYLOAD);
}

/* The byte offset of the first sub in s at or after byte from, or -1. strstr is the fastest
   search, but it stops at a zero byte: when it may have missed something,
   search again by length. */
int64_t glow_text_find(Value s, Value sub, size_t from) {
    GCString *a = str_flat_object(s), *b = str_flat_object(sub);
    size_t n = (size_t)a->size - from, m = (size_t)b->size;
    const char *p = a->chars + from, *end = p + n;
    /* In a longer text, skip to the first byte of sub: often it has none. */
    if (n > 64 && m && !(p = memchr(p, b->chars[0], n))) return -1;
    const char *hit = strstr(p, b->chars);
    if (hit ? memchr(b->chars, 0, m) != NULL : p + strlen(p) != end)
        hit = glow_find_bytes(p, end, b->chars, m);
    return hit ? hit - a->chars : -1;
}

/* The number of characters in v, counted once and cached. */
int64_t glow_str_len(Value v) {
    if (GET_TYPE(v) != VAL_STRING || !(v & MASK_PAYLOAD)) return 0;
    GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    if (o->type == OBJ_ROPE && ((RopeNode*)o)->nchars1) return llabs(((RopeNode*)o)->nchars1) - 1;
    GCString *g = str_flat_object(v);
    if (!g->nchars1) str_count(g);
    if (o->type == OBJ_ROPE) ((RopeNode*)o)->nchars1 = g->nchars1;   /* so what is joined to it is counted too */
    return abs(g->nchars1) - 1;
}

/* The dict-key hash of string s, kept in the string, so a string used as a
   key again is not hashed again. */
static inline uint32_t flat_key_hash(GCString *g) {
    if (!g->key_hash) g->key_hash = glow_key_hash(g->chars, (size_t)g->size);
    return g->key_hash;
}
uint32_t glow_string_key_hash(Value s) {
    return (s & MASK_PAYLOAD) ? flat_key_hash(str_flat_object(s)) : glow_key_hash("", 0);
}

/* Has the text v, which is counted, bytes that are not valid UTF-8? */
int glow_str_has_stray(Value v) {
    if (!(v & MASK_PAYLOAD)) return 0;
    GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    return (o->type == OBJ_ROPE ? ((RopeNode*)o)->nchars1 : ((GCString*)o)->nchars1) < 0;
}

/* The text v in one piece and with its characters counted, or 0 when it is not
   ASCII. Compiled loops ask this before they read its characters. */
Value glow_str_flat_ascii(Value v) {
    if (!(v & MASK_PAYLOAD)) return 0;
    GCString *g = str_flat_object(v);
    if (!g->nchars1) str_count(g);
    return g->nchars1 == g->size + 1 ? make_value(VAL_STRING, (uint64_t)(uintptr_t)g) : 0;
}

/* The same for a loop that only reads the length: a joined text stays joined
   when its characters are counted. The loop reads GCString.size, which is the
   length of a RopeNode too. */
_Static_assert(offsetof(GCString, size) == offsetof(RopeNode, length), "compiled loops read either");
Value glow_str_counted_ascii(Value v) {
    if (!glow_str_len(v)) return glow_str_flat_ascii(v);
    RopeNode *rn = (RopeNode*)(uintptr_t)(v & MASK_PAYLOAD);
    if (rn->obj.type != OBJ_ROPE) return glow_str_flat_ascii(v);
    return (size_t)rn->nchars1 == rn->length + 1 ? v : 0;
}

/* Record that a new flat string is pure ASCII, sparing the count. */
void glow_str_mark_ascii(Value v) {
    GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    if (o->type == OBJ_STRING) ((GCString*)o)->nchars1 = ((GCString*)o)->size + 1;
}

#define STR_MARK 64

/* The position remembered for g, or a new one at its start. */
static struct StrCursor *str_cursor_of(GCString *g, size_t n) {
    struct StrCursor *c = glow_heap->str_cursor;
    if (n > 256) {
        if (c[1 + glow_heap->str_recent].g != g) glow_heap->str_recent ^= 1;
        c += 1 + glow_heap->str_recent;
    }
    if (c->g != g) { c->g = g; c->ch = 0; c->byte = c->walked = 0; c->marked = 0; }
    return c;
}

/* Without the memory for it, lookups go on walking. */
static void str_mark(struct StrCursor *c, size_t n, int64_t chars) {
    size_t need = (size_t)chars / STR_MARK + 1;
    c->walked = 0;
    if (need > c->marks_cap) {
        uint32_t *m = realloc(c->marks, need * sizeof *m);
        if (!m) return;
        c->marks = m;
        c->marks_cap = need;
    }
    size_t i = 0;
    for (int64_t k = 0; k < chars; k++) {
        if (k % STR_MARK == 0) c->marks[k / STR_MARK] = (uint32_t)i;
        i = glow_utf8_step(c->g->chars, i, n);
    }
    c->marked = 1;
}

/* The byte offset where character char_index starts (the byte length for
   an index at or past the end). */
size_t glow_str_byte_offset(Value v, int64_t char_index) {
    if (GET_TYPE(v) != VAL_STRING || !(v & MASK_PAYLOAD) || char_index <= 0) return 0;
    GCString *g = str_flat_object(v);
    size_t n = (size_t)g->size;
    int64_t chars = glow_str_len(v);
    if (char_index >= chars) return n;
    if (chars == (int64_t)n) return (size_t)char_index;
    /* Continue from the last position looked up in this string when that is
       nearer than the start, forward or back, so walking a string with s[i]
       is not quadratic. */
    int64_t k = 0;
    size_t i = 0;
    struct StrCursor *last = str_cursor_of(g, n);
    if (last->ch / 2 <= char_index) { k = last->ch; i = last->byte; }
    if (llabs(char_index - k) > STR_MARK) {
        if (!last->marked && last->walked > n) str_mark(last, n, chars);
        if (last->marked) { k = char_index / STR_MARK * STR_MARK; i = last->marks[k / STR_MARK]; }
        else last->walked += (size_t)llabs(char_index - k);
    }
    for (; k > char_index; k--) i = utf8_step_back(g->chars, i, n);
    for (; k < char_index && i < n; k++) i = glow_utf8_step(g->chars, i, n);
    last->ch = k; last->byte = i;
    return i;
}

/* The character index of byte offset byte_offset. */
int64_t glow_str_char_index(Value v, size_t byte_offset) {
    if (GET_TYPE(v) != VAL_STRING || !(v & MASK_PAYLOAD)) return 0;
    GCString *g = str_flat_object(v);
    size_t n = (size_t)g->size;
    if (byte_offset > n) byte_offset = n;
    if (glow_str_len(v) == (int64_t)n) return (int64_t)byte_offset;
    /* Count from the last position looked up when it is not past this one, so
       a walk with find(x, start) is not quadratic. The position stays where it
       is: a slice up to here often follows. */
    int64_t k = 0;
    size_t i = 0;
    for (int c = 0; c < 3; c++) {
        const struct StrCursor *last = &glow_heap->str_cursor[c];
        if (last->g == g && last->byte <= byte_offset) { k = last->ch; i = last->byte; }
    }
    int stray;
    return k + (int64_t)glow_utf8_count(g->chars + i, byte_offset - i, &stray);
}

/* Character char_index of v (0 <= char_index < length) as a string. */
Value glow_str_char_at(Value v, int64_t char_index) {
    GCString *g = str_flat_object(v);
    size_t n = (size_t)g->size;
    /* In ASCII text the character number is the byte offset. */
    size_t a = g->nchars1 == g->size + 1 && char_index >= 0 ? (size_t)char_index : glow_str_byte_offset(v, char_index);
    if (a >= n) return value_string_copy("");
    return value_char(g->chars + a, glow_utf8_step(g->chars, a, n) - a);
}

/* v's nchars1, or 0 when it is neither known nor cheap to get (a short string). */
static int64_t str_chars_if_cheap(Value v) {
    if (!(v & MASK_PAYLOAD)) return 1;
    GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    if (o->type == OBJ_ROPE) return ((RopeNode*)o)->nchars1;
    GCString *g = (GCString*)o;
    if (!g->nchars1 && g->size <= 256) str_count(g);
    return g->nchars1;
}

/* Can the first byte of v belong to a character that starts before v? */
static int str_may_continue(Value v) {
    GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    return o->type != OBJ_STRING || ((unsigned char)((GCString*)o)->chars[0] & 0xC0) == 0x80;
}

Value rope_new(Value left, Value right) {
    /* A rope costs nothing however long it claims to be, but a string holds
       at most INT_MAX bytes, so reading one past that could not work. */
    size_t length = rope_length(left) + rope_length(right);
    if (length > INT_MAX) {
        pending_exception = value_string_copy("Joined string is too long"); has_exception = 1;
        return value_none();
    }
    int64_t cl = str_chars_if_cheap(left), cr = str_chars_if_cheap(right);
    RopeNode *rn = gc_alloc(sizeof(RopeNode), OBJ_ROPE);
    /* Counted now so len() of a long concatenation needs no flattening. Stray
       bytes on both sides can be the two halves of one character. */
    if (cl > 0 && cr > 0) rn->nchars1 = cl + cr - 1;
    else if (cl && cr && (cl > 0 || cr > 0 || !str_may_continue(right))) rn->nchars1 = 1 - llabs(cl) - llabs(cr);
    rn->length = length;
    rn->is_leaf = false;
    rn->internal.left = (RopeNode*)(uintptr_t)(left & MASK_PAYLOAD);
    rn->internal.right = (RopeNode*)(uintptr_t)(right & MASK_PAYLOAD);
    return make_value(VAL_STRING, (uint64_t)(uintptr_t)rn);
}

/* Copies the bytes of root into dest. A loop with its own stack, not
   recursion: a string grown by appends in a loop is a rope as deep as the
   number of appends, which would overflow the C stack. */
static void rope_copy_bytes(RopeNode *root, char *dest) {
    size_t cap = 0, n = 0, off = 0;
    RopeNode **stack = NULL;
    RopeNode *rn = root;
    for (;;) {
        if (rn->obj.type == OBJ_ROPE && !rn->is_leaf) {
            /* Copy the left side now and the right side after it. */
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                RopeNode **grown = realloc(stack, cap * sizeof *stack);
                if (!grown) { fputs("Fatal: out of memory\n", stderr); abort(); }
                stack = grown;
            }
            stack[n++] = rn->internal.right;
            rn = rn->internal.left;
            continue;
        }
        if (rn->obj.type == OBJ_STRING) {
            GCString *gs = (GCString*)rn;
            memcpy(dest + off, gs->chars, (size_t)gs->size);
            off += (size_t)gs->size;
        } else {
            /* A view: exactly rn->length bytes, which can end before the
               source string does. */
            GCString *gs = (GCString*)(uintptr_t)(rn->leaf.flat_string & MASK_PAYLOAD);
            memcpy(dest + off, gs->chars + rn->leaf.offset, rn->length);
            off += rn->length;
        }
        if (!n) break;
        rn = stack[--n];
    }
    free(stack);
}

const char* rope_flatten(Value v) {
    GCObject *obj = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
    if (obj->type == OBJ_STRING) return ((GCString*)obj)->chars;
    if (obj->type == OBJ_ROPE) {
        RopeNode *rn = (RopeNode*)obj;
        if (rn->is_leaf && rn->leaf.offset == 0) {
            GCString *gs = (GCString*)(uintptr_t)(rn->leaf.flat_string & MASK_PAYLOAD);
            if ((size_t)gs->size == rn->length) return gs->chars;
        }
        /* Flatten straight into the final string and keep it on the node, so
           the rope is copied once however often it is read. */
        GCString *gs = gc_alloc(sizeof(GCString) + rn->length + 1, OBJ_STRING);
        gs->size = (int)rn->length;
        rope_copy_bytes(rn, gs->chars);
        gs->chars[rn->length] = '\0';
        rn->is_leaf = true;
        rn->leaf.flat_string = make_value(VAL_STRING, (uint64_t)(uintptr_t)gs);
        gc_write_barrier(&rn->obj, rn->leaf.flat_string);
        rn->leaf.offset = 0;
        return gs->chars;
    }
    return "";
}

Value value_string_copy_of(Value s) {
    GCObject *obj = (GCObject*)(uintptr_t)(s & MASK_PAYLOAD);
    if (obj->type != OBJ_ROPE) return value_string_copy_len(((GCString*)obj)->chars, (size_t)((GCString*)obj)->size);
    RopeNode *rn = (RopeNode*)obj;
    GCString *gs = gc_alloc(sizeof(GCString) + rn->length + 1, OBJ_STRING);
    gs->size = (int)rn->length;
    rope_copy_bytes(rn, gs->chars);
    gs->chars[rn->length] = '\0';
    return make_value(VAL_STRING, (uint64_t)(uintptr_t)gs);
}

/* The bytes of a string value without copying, or of a small int formatted
   into buf. Returns 0 for anything else (including unflattened ropes). */
static int concat_piece(Value v, char *buf, const char **p, size_t *len) {
    if (GET_TYPE(v) == VAL_STRING && (v & MASK_PAYLOAD)) {
        GCObject *o = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
        if (o->type == OBJ_STRING) { GCString *gs = (GCString*)o; *p = gs->chars; *len = (size_t)gs->size; return 1; }
        RopeNode *rn = (RopeNode*)o;
        if (o->type == OBJ_ROPE && rn->is_leaf) {
            GCString *gs = (GCString*)(uintptr_t)(rn->leaf.flat_string & MASK_PAYLOAD);
            *p = gs->chars + rn->leaf.offset; *len = rn->length;
            return 1;
        }
        return 0;
    }
    if (buf && GET_TYPE(v) == VAL_INT) {
        int64_t x = AS_INT(v);
        uint64_t u = x < 0 ? (uint64_t)0 - (uint64_t)x : (uint64_t)x;
        char tmp[24]; int n = 0;
        do { tmp[n++] = (char)('0' + u % 10); u /= 10; } while (u);
        int k = 0;
        if (x < 0) buf[k++] = '-';
        while (n) buf[k++] = tmp[--n];
        *p = buf; *len = (size_t)k;
        return 1;
    }
    return 0;
}

/* Copies n bytes, most often a few: the compiler makes two loads and two
   stores of each of these, where a call of memcpy costs more than the copy. */
static inline void copy_short(char *to, const char *from, size_t n) {
    if (n == 1) { *to = *from; return; }
    if (n >= 8 && n <= 16) { uint64_t x, y; memcpy(&x, from, 8); memcpy(&y, from + n - 8, 8); memcpy(to, &x, 8); memcpy(to + n - 8, &y, 8); return; }
    if (n >= 4 && n < 8) { uint32_t x, y; memcpy(&x, from, 4); memcpy(&y, from + n - 4, 4); memcpy(to, &x, 4); memcpy(to + n - 4, &y, 4); return; }
    memcpy(to, from, n);
}

/* `a + b` where either side is a string. Short results are built as one flat
   string: one allocation and nothing to flatten later. Longer results become
   a rope node, so a string grown by repeated appends is copied once, not on
   every append. */
#define CONCAT_FLAT_MAX 256
Value glow_string_concat(Value a, Value b) {
    if (GET_TYPE(a) == VAL_STRING && GET_TYPE(b) == VAL_STRING && (a & MASK_PAYLOAD) && (b & MASK_PAYLOAD)) {
        GCString *x = (GCString*)(uintptr_t)(a & MASK_PAYLOAD), *y = (GCString*)(uintptr_t)(b & MASK_PAYLOAD);
        if (x->obj.type == OBJ_ROPE && !((RopeNode*)x)->is_leaf) return rope_new(a, b);   /* a text that grows in a loop */
        if (x->obj.type == OBJ_STRING && y->obj.type == OBJ_STRING) {
            size_t la = (size_t)x->size, lb = (size_t)y->size;
            if (la + lb > CONCAT_FLAT_MAX) return rope_new(a, b);
            GCString *gs = gc_alloc(sizeof(GCString) + la + lb + 1, OBJ_STRING);
            gs->size = (int)(la + lb);
            copy_short(gs->chars, x->chars, la);
            copy_short(gs->chars + la, y->chars, lb);   /* gc_alloc has cleared the byte after them */
            return make_value(VAL_STRING, (uint64_t)(uintptr_t)gs);
        }
    }
    char abuf[24], bbuf[24];
    const char *pa, *pb;
    size_t la, lb;
    if (!concat_piece(a, abuf, &pa, &la)) {
        if (GET_TYPE(a) == VAL_STRING) goto rope;
        a = value_to_string_value(a);
        if (!concat_piece(a, NULL, &pa, &la)) goto rope;
    }
    if (!concat_piece(b, bbuf, &pb, &lb)) {
        if (GET_TYPE(b) == VAL_STRING) goto rope;
        b = value_to_string_value(b);
        if (!concat_piece(b, NULL, &pb, &lb)) goto rope;
        /* Converting b may have allocated; a's bytes did not move (the
           collector never moves objects) and a is still referenced here. */
    }
    if (la + lb <= CONCAT_FLAT_MAX) {
        GCString *gs = gc_alloc(sizeof(GCString) + la + lb + 1, OBJ_STRING);
        gs->size = (int)(la + lb);
        copy_short(gs->chars, pa, la);
        copy_short(gs->chars + la, pb, lb);
        gs->chars[la + lb] = '\0';
        return make_value(VAL_STRING, (uint64_t)(uintptr_t)gs);
    }
rope:
    a = value_to_string_value(a);
    b = value_to_string_value(b);
    return rope_new(a, b);
}

/* The pieces joined as glow_string_concat would from left to right, but a
   short result is built at once, without the texts in between. */
Value glow_join_text(const Value *v, int n) {
    char num[JOIN_TEXT_MAX][24];
    const char *p[JOIN_TEXT_MAX];
    size_t len[JOIN_TEXT_MAX], total = 0;
    int flat = 0;
    while (flat < n && concat_piece(v[flat], num[flat], &p[flat], &len[flat])) total += len[flat++];
    if (flat < n || total > CONCAT_FLAT_MAX) {
        Value r = v[0];
        for (int i = 1; i < n && !has_exception; i++) r = glow_string_concat(r, v[i]);
        return r;
    }
    GCString *gs = gc_alloc(sizeof(GCString) + total + 1, OBJ_STRING);
    gs->size = (int)total;
    char *to = gs->chars;
    for (int i = 0; i < n; i++) { memcpy(to, p[i], len[i]); to += len[i]; }
    *to = '\0';
    return make_value(VAL_STRING, (uint64_t)(uintptr_t)gs);
}

static uint32_t hash_string(const char *s);

/* Insert an existing slot into the open-addressed name->slot index.
   index_cap must be a power of two with a free bucket available. */
static void global_index_insert_slot(int slot) {
    GlobalTable *g = &glow_vm->globals;
    uint32_t mask = (uint32_t)(g->index_cap - 1);
    uint32_t h = hash_string(g->names[slot]) & mask;
    while (g->index[h] != -1) h = (h + 1) & mask;
    g->index[h] = slot;
}

/* (Re)allocate the index to new_cap buckets and reinsert every live slot. */
static void global_index_rebuild(int new_cap) {
    GlobalTable *g = &glow_vm->globals;
    g->index = glow_must(realloc(g->index, sizeof(int) * new_cap));
    g->index_cap = new_cap;
    for (int i = 0; i < new_cap; i++) g->index[i] = -1;
    for (int s = 0; s < g->count; s++) {
        if (g->names[s]) global_index_insert_slot(s);
    }
}

/* Which global slots have actually been declared (assigned at module level,
   defined as a function, or registered as a builtin), as opposed to merely
   referenced. The compiler uses this to decide whether an assignment inside a
   function targets a global or creates a new local. */
void global_mark_declared(int slot) {
    GlowVM *vm = glow_vm;
    if (slot < 0) return;
    if (slot >= vm->declared_cap) {
        int ncap = vm->declared_cap ? vm->declared_cap : 1024;
        while (ncap <= slot) ncap *= 2;
        vm->declared = glow_must(realloc(vm->declared, (size_t)ncap));
        memset(vm->declared + vm->declared_cap, 0, (size_t)(ncap - vm->declared_cap));
        vm->declared_type = glow_must(realloc(vm->declared_type, (size_t)ncap));
        memset(vm->declared_type + vm->declared_cap, 0, (size_t)(ncap - vm->declared_cap));
        vm->declared_cap = ncap;
    }
    vm->declared[slot] = 1;
}

/* Look a global up without creating its slot. */
int global_find_slot(const char *name) {
    GlobalTable *g = &glow_vm->globals;
    if (!name || g->index_cap == 0) return -1;
    uint32_t mask = (uint32_t)(g->index_cap - 1);
    uint32_t h = hash_string(name) & mask;
    while (g->index[h] != -1) {
        int s = g->index[h];
        if (g->names[s] && strcmp(g->names[s], name) == 0) return s;
        h = (h + 1) & mask;
    }
    return -1;
}

int global_slot_declared(int slot) {
    return slot >= 0 && slot < glow_vm->declared_cap && glow_vm->declared[slot];
}

/* `let x: int = 0` at module level: every later store to x is checked
   against the type (see emit_store_name in compiler.c). A `let` without a
   type clears it. */
void global_declare_type(int slot, GlowType t) {
    if (slot < 0) return;
    global_mark_declared(slot);
    glow_vm->declared_type[slot] = (unsigned char)t;
}

GlowType global_declared_type(int slot) {
    return global_slot_declared(slot) ? (GlowType)glow_vm->declared_type[slot] : 0;
}

int global_is_declared(const char *name) {
    int slot = global_find_slot(name);
    return slot >= 0 && slot < glow_vm->declared_cap && glow_vm->declared[slot];
}

int global_get_slot(const char *name) {
    GlobalTable *g = &glow_vm->globals;
    if (!name) return -1;

    // Keep the index at <0.75 load factor. Slot indices are stable, so growing
    // the parallel names/values arrays never requires a rehash; only growth in
    // the number of entries does.
    if (g->index_cap == 0 ||
        (g->count + 1) * 4 >= g->index_cap * 3) {
        global_index_rebuild(g->index_cap ? g->index_cap * 2 : 2048);
    }

    uint32_t mask = (uint32_t)(g->index_cap - 1);
    uint32_t h = hash_string(name) & mask;
    while (g->index[h] != -1) {
        int s = g->index[h];
        // strcmp-confirm preserves the original content-equality semantics.
        if (g->names[s] && strcmp(g->names[s], name) == 0) return s;
        h = (h + 1) & mask;
    }
    // Not found — `h` is the empty bucket where the new slot belongs.

    if (g->count >= g->capacity) {
        int old_cap = g->capacity;
        g->capacity = g->capacity == 0 ? 1024 : g->capacity * 2;
        g->names = glow_must(realloc(g->names, sizeof(char*) * g->capacity));
        g->values = glow_must(realloc(g->values, sizeof(Value) * g->capacity));
        for (int i = old_cap; i < g->capacity; i++) {
            g->names[i] = NULL;
            g->values[i] = value_none();
        }
    }
    int slot = g->count++;
    /* Interned (permanently): callers may pass a dict key or other string
       that does not outlive this table. */
    g->names[slot] = intern_string(name);
    g->index[h] = slot;

    // Check if this is a builtin or already defined function
    FuncEntry *fe = func_get(name);
    if (fe) g->values[slot] = bound_method_new(value_none(), fe);
    else g->values[slot] = value_none();

    return slot;
}

void var_set(const char *name, Value value) {
    int slot = global_get_slot(name);
    if (slot >= 0) { glow_vm->globals.values[slot] = value; global_mark_declared(slot); }
}

Value var_get(const char *name) {
    int slot = global_get_slot(name);
    if (slot >= 0) return glow_vm->globals.values[slot];
    return value_none();
}

void var_table_init(void) {
    // No longer needed
}

static unsigned int hash_str(const char *s) {
    /* FNV-1a: portable (the previous CRC32 version required SSE4.2). */
    unsigned int h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

 void func_table_init(void) {
     glow_vm->func_cap = FUNC_TABLE_INITIAL;
     glow_vm->func_count = 0;
     glow_vm->funcs = calloc(FUNC_TABLE_INITIAL, sizeof(FuncEntry *));
     glow_vm->main_fe.name = "<main>";
     glow_vm->main_fe.param_count = 0;
     glow_vm->main_fe.body = NULL;
 }
/* The slot holding name, or the empty slot where it would go. */
static unsigned int func_slot(FuncEntry **table, int cap, const char *name) {
    unsigned int idx = hash_str(name) & (unsigned)(cap - 1);
    while (table[idx] && strcmp(table[idx]->name, name) != 0) idx = (idx + 1) & (unsigned)(cap - 1);
    return idx;
}

FuncEntry* func_table_add(const char *name) {
    GlowVM *vm = glow_vm;
    if ((vm->func_count + 1) * 2 > vm->func_cap) {
        int cap = vm->func_cap * 2;
        FuncEntry **table = calloc((size_t)cap, sizeof(FuncEntry *));
        if (!table) { fprintf(stderr, "out of memory for the function table\n"); exit(1); }
        for (int i = 0; i < vm->func_cap; i++)
            if (vm->funcs[i]) table[func_slot(table, cap, vm->funcs[i]->name)] = vm->funcs[i];
        free(vm->funcs);
        vm->funcs = table;
        vm->func_cap = cap;
    }
    unsigned int idx = func_slot(vm->funcs, vm->func_cap, name);
    FuncEntry *fe = vm->funcs[idx];
    if (!fe) {
        fe = calloc(1, sizeof(FuncEntry));
        if (!fe) { fprintf(stderr, "out of memory for a function\n"); exit(1); }
        fe->used = 1;
        vm->funcs[idx] = fe;
        vm->func_count++;
    }
    fe->name = name;
    /* Use the O(1) hashed global index instead of linear scan. */
    int gslot = global_get_slot(name);
    if (gslot >= 0) {
        vm->globals.values[gslot] = bound_method_new(value_none(), fe);
        global_mark_declared(gslot);
    }
    return fe;
}
FuncEntry* func_get(const char *name) {
    if (!name || !glow_vm->funcs) return NULL;
    return glow_vm->funcs[func_slot(glow_vm->funcs, glow_vm->func_cap, name)];
}

TypeSignature compute_signature(Value *regs, int count) {
    TypeSignature sig = 0;
    /* Runs on every compiled call. Vectorised (as clang would), it makes each
       caller save and restore the SSE registers, which costs more than the
       loop over a few arguments. */
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#endif
    for (int i = 0; i < count && i < 16; i++) {
        uint64_t t = GET_TYPE(regs[i]);
        uint64_t jt = 0;
        if (t == VAL_INT) jt = 1;
        else if (t == VAL_FLOAT) jt = 2;
        else jt = 0;
        sig |= (jt & 0xFULL) << (i * 4);
    }
    return sig;
}

void* func_get_specialization(FuncEntry *fe, TypeSignature sig) {
    for (int i = 0; i < fe->spec_count; i++) {
        if (fe->specs[i].signature == sig) return fe->specs[i].jit_code;
    }
    return NULL;
}

void func_add_specialization(FuncEntry *fe, TypeSignature sig, void *code, size_t size) {
    if (fe->spec_count >= fe->spec_capacity) {
        fe->spec_capacity = fe->spec_capacity == 0 ? 4 : fe->spec_capacity * 2;
        fe->specs = glow_must(realloc(fe->specs, sizeof(Specialization) * fe->spec_capacity));
    }
    fe->specs[fe->spec_count].signature = sig;
    fe->specs[fe->spec_count].jit_code = code;
    fe->specs[fe->spec_count].jit_size = size;
    fe->spec_count++;
}

/* Concurrency */

/* Helpers */
static uint32_t hash_string(const char *s) {
    uint32_t hash = 2166136261u;
    for (int i=0; s[i]; i++) { hash ^= (uint8_t)s[i]; hash *= 16777619u; }
    return hash;
}

/* The dict-key hash: SipHash-1-3 with a random key, so nobody outside the
   process can choose keys that collide and make inserts quadratic (JSON
   bodies and headers become dict keys). One key for the whole process:
   workers hand hashed keys to other interpreters. The key comes from the
   operating system: asking OpenSSL would start that whole library, and on
   Windows load the DLLs it needs, each time any program starts. */
#include <openssl/rand.h>
#ifdef _WIN32
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#else
#include <sys/random.h>
#endif
static uint64_t key_hash_k0, key_hash_k1;
static int key_hash_ready;
static pthread_mutex_t key_hash_lock = PTHREAD_MUTEX_INITIALIZER;

/* Called as each interpreter starts, before it hashes a key. */
void glow_key_hash_init(void) {
    pthread_mutex_lock(&key_hash_lock);
    if (!key_hash_ready) {
        unsigned char k[16];
#ifdef _WIN32
        int ok = BCryptGenRandom(NULL, k, sizeof k, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
        int ok = getentropy(k, sizeof k) == 0;
#endif
        if (!ok) {
            fprintf(stderr, "Fatal: no secure random source for the dict hash key\n");
            abort();
        }
        memcpy(&key_hash_k0, k, 8);
        memcpy(&key_hash_k1, k + 8, 8);
        key_hash_ready = 1;
    }
    pthread_mutex_unlock(&key_hash_lock);
}

#define SIP_ROTL(x, b) (uint64_t)(((x) << (b)) | ((x) >> (64 - (b))))
#define SIP_ROUND do { \
    v0 += v1; v1 = SIP_ROTL(v1, 13); v1 ^= v0; v0 = SIP_ROTL(v0, 32); \
    v2 += v3; v3 = SIP_ROTL(v3, 16); v3 ^= v2; \
    v0 += v3; v3 = SIP_ROTL(v3, 21); v3 ^= v0; \
    v2 += v1; v1 = SIP_ROTL(v1, 17); v1 ^= v2; v2 = SIP_ROTL(v2, 32); } while (0)

uint32_t glow_key_hash(const char *s, size_t len) {
    const unsigned char *in = (const unsigned char *)s;
    uint64_t v0 = 0x736f6d6570736575ULL ^ key_hash_k0, v1 = 0x646f72616e646f6dULL ^ key_hash_k1;
    uint64_t v2 = 0x6c7967656e657261ULL ^ key_hash_k0, v3 = 0x7465646279746573ULL ^ key_hash_k1;
    uint64_t b = (uint64_t)len << 56;
    const unsigned char *end = in + (len & ~(size_t)7);
    for (; in != end; in += 8) {
        uint64_t m;
        memcpy(&m, in, 8);
        v3 ^= m; SIP_ROUND; v0 ^= m;
    }
    size_t rest = len & 7;
    if (rest >= 4) {   /* two loads that overlap, instead of a loop over the bytes */
        uint32_t lo, hi;
        memcpy(&lo, in, 4);
        memcpy(&hi, in + rest - 4, 4);
        b |= lo | (uint64_t)hi << (8 * (rest - 4));
    } else if (rest) {
        b |= in[0] | (uint64_t)in[rest / 2] << (8 * (rest / 2)) | (uint64_t)in[rest - 1] << (8 * (rest - 1));
    }
    v3 ^= b; SIP_ROUND; v0 ^= b;
    v2 ^= 0xff; SIP_ROUND; SIP_ROUND; SIP_ROUND;
    uint64_t h = v0 ^ v1 ^ v2 ^ v3;
    return (uint32_t)(h ^ (h >> 32));
}

/* A dict's keys, values and index live in one block: cap keys, cap values,
   then 2*cap int32 index slots. Small dicts keep that block inside the Dict
   object itself (DICT_INLINE_CAP entries), so `{}` or a two-field instance
   costs one GC allocation and no malloc. */
#define DICT_INLINE_CAP 4
#define DICT_BLOCK_SIZE(cap) ((size_t)(cap) * 2 * sizeof(Value) + (size_t)(cap) * 2 * sizeof(int32_t))

static inline void dict_set_block(Dict *d, void *block, int cap) {
    if (block != (void*)(d + 1)) {
        gc_note_external_storage(&d->obj);
        gc_count_outside((int64_t)DICT_BLOCK_SIZE(cap));
        glow_advise_huge_pages(block, DICT_BLOCK_SIZE(cap));
    }
    d->keys = (Value*)block;
    d->values = d->keys + cap;
    d->index = (int32_t*)(d->values + cap);
    d->capacity = cap;
    d->index_cap = cap * 2;
    for (int i=0; i<cap; i++) d->keys[i] = value_none();
    memset(d->values, 0, sizeof(Value) * (size_t)cap);
    memset(d->index, 0xff, sizeof(int32_t) * (size_t)d->index_cap); /* DICT_EMPTY */
}

static int dict_is_inline(Dict *d) { return (void*)d->keys == (void*)(d + 1); }

/* Free a dict's storage block unless it lives inside the Dict. */
void dict_free_storage(Dict *d) {
    if (d->keys && !dict_is_inline(d)) {
        free(d->keys);
        gc_count_outside(-(int64_t)DICT_BLOCK_SIZE(d->capacity));
    }
    d->keys = NULL; d->values = NULL; d->index = NULL;
}

/* Fill a freshly allocated Dict with room for about sz entries; for a few,
   with an error raised, when there is no memory for them. */
void dict_init(Dict *d, int sz) {
    int cap = 8; while (cap < sz) cap *= 2;
    d->size = 0; d->used = 0;
    void *block = malloc(DICT_BLOCK_SIZE(cap));
    if (!block && gc_make_room()) block = malloc(DICT_BLOCK_SIZE(cap));
    if (!block) {
        glow_no_memory();
        cap = 8;
        block = glow_must(malloc(DICT_BLOCK_SIZE(cap)));
    }
    dict_set_block(d, block, cap);
}

/* A new dict for about sz entries; small ones carry their storage inline. */
Dict* dict_alloc(int sz, int stack) {
    if (sz <= DICT_INLINE_CAP) {
        size_t bytes = sizeof(Dict) + DICT_BLOCK_SIZE(DICT_INLINE_CAP);
        Dict *d = stack ? gc_alloc_stack(bytes, OBJ_DICT) : gc_alloc(bytes, OBJ_DICT);
        d->size = 0; d->used = 0;
        dict_set_block(d, d + 1, DICT_INLINE_CAP);
        return d;
    }
    Dict *d = stack ? gc_alloc_stack(sizeof(Dict), OBJ_DICT) : gc_alloc(sizeof(Dict), OBJ_DICT);
    dict_init(d, sz);
    return d;
}

Dict* dict_new(int sz) { return dict_alloc(sz, 0); }

/* The index slot holding the key with the len bytes at k (hash h), or -1. The
   same text can be two string objects, so a pointer match is only a quick
   way out before comparing text. */
static int dict_find_text(Dict *d, const char *k, size_t len, uint32_t h) {
    uint32_t mask = (uint32_t)(d->index_cap - 1);
    uint32_t s = h & mask;
    for (;;) {
        int32_t e = d->index[s];
        if (e == DICT_EMPTY) return -1;
        if (e >= 0) {
            GCString *g = (GCString*)(uintptr_t)(d->keys[e] & MASK_PAYLOAD);
            if (g->chars == k || (g->key_hash == h && (size_t)g->size == len && memcmp(g->chars, k, len) == 0)) return (int)s;
        }
        s = (s + 1) & mask;
    }
}

/* Put entry e (key hash h) into the index. */
static void dict_index_insert(Dict *d, int e, uint32_t h) {
    uint32_t mask = (uint32_t)(d->index_cap - 1);
    uint32_t s = h & mask;
    while (d->index[s] >= 0) s = (s + 1) & mask;
    d->index[s] = e;
}

/* Make room for one more entry: drop removed entries (keeping order),
   grow if the dict is more than half full, and rebuild the index. Without
   memory for that it raises an error, leaves d as it is and returns 0 (see
   list_grow). */
static int dict_grow(Dict *d) {
    if (has_exception) return 0;
    int cap = d->capacity;
    if ((d->size + 1) * 2 > cap) cap *= 2;
    Value *old_keys = d->keys, *old_values = d->values;
    int old_used = d->used, old_cap = d->capacity, was_inline = dict_is_inline(d);
    void *block;
    Value saved[2 * DICT_INLINE_CAP];
    if (cap == d->capacity && was_inline) {
        /* Compacting in place: copy the live entries out first. */
        memcpy(saved, old_keys, sizeof(Value) * (size_t)old_used);
        memcpy(saved + DICT_INLINE_CAP, old_values, sizeof(Value) * (size_t)old_used);
        old_keys = saved; old_values = saved + DICT_INLINE_CAP;
        block = d + 1;
    } else {
        block = malloc(DICT_BLOCK_SIZE(cap));
        if (!block && gc_make_room()) block = malloc(DICT_BLOCK_SIZE(cap));
        if (!block) { glow_no_memory(); return 0; }
    }
    dict_set_block(d, block, cap);
    int n = 0;
    for (int i=0; i<old_used; i++) {
        if (GET_TYPE(old_keys[i]) == VAL_NONE) continue;
        d->keys[n] = old_keys[i]; d->values[n] = old_values[i]; n++;
    }
    if (!was_inline) {
        free(old_keys);
        gc_count_outside(-(int64_t)DICT_BLOCK_SIZE(old_cap));
    }
    d->used = n; d->size = n;
    for (int e=0; e<n; e++) dict_index_insert(d, e, DICT_KEY_HASH(d, e));
    return 1;
}

/* A new dict with the entries of src, in order. */
Dict* dict_copied(const Dict *src) {
    int cap = src->capacity, whole = src->used == src->size && cap >= DICT_INLINE_CAP && cap <= 4 * (src->size + DICT_INLINE_CAP);
    Dict *d = dict_new(whole ? cap : 2 * src->size);   /* new, so young: no write barrier */
    if (d->capacity < src->size) return d;   /* no memory: the error is raised */
    if (whole) {
        /* Nothing was removed and it is not mostly empty: the same slots and index. */
        memcpy(d->keys, src->keys, DICT_BLOCK_SIZE(cap));
        d->used = d->size = src->size;
        return d;
    }
    for (int i = 0; i < src->used; i++) {
        if (GET_TYPE(src->keys[i]) == VAL_NONE) continue;
        int e = d->used++;
        d->keys[e] = src->keys[i]; d->values[e] = src->values[i];
        dict_index_insert(d, e, DICT_KEY_HASH(d, e));
    }
    d->size = d->used;
    return d;
}

/* Add key, a flat string with its key_hash set, which d does not have. */
static void dict_append(Dict *d, Value key, Value val) {
    gc_write_barrier((GCObject*)d, key);
    if (d->used >= d->capacity && !dict_grow(d)) return;
    int e = d->used++;
    d->keys[e] = key;
    d->values[e] = val;
    d->size++;
    dict_index_insert(d, e, DICT_KEY_HASH(d, e));
}

void dict_set(Dict *d, const char *key, Value val) {
    if (!key) return;
    size_t len = strlen(key);
    dict_set_h(d, key, len, glow_key_hash(key, len), val);
}

/* A new key given as text gets the interpreter's shared string when the
   text is an interned name, else a string of its own. */
void dict_set_h(Dict *d, const char *key, size_t len, uint32_t h, Value val) {
    gc_write_barrier((GCObject*)d, val);
    int s = dict_find_text(d, key, len, h);
    if (s >= 0) { d->values[d->index[s]] = val; return; }
    const char *name = intern_find(key, len, h);
    Value k = name ? jit_const_string(name) : value_string_copy_len(key, len);
    ((GCString*)(uintptr_t)(k & MASK_PAYLOAD))->key_hash = h;
    dict_append(d, k, val);
}

/* d[key] = val for a string value: a new key is that string itself. */
void dict_set_v(Dict *d, Value key, Value val) {
    if (!(key & MASK_PAYLOAD)) { dict_set(d, "", val); return; }
    GCString *g = str_flat_object(key);
    uint32_t h = flat_key_hash(g);
    gc_write_barrier((GCObject*)d, val);
    int s = dict_find_text(d, g->chars, (size_t)g->size, h);
    if (s >= 0) { d->values[d->index[s]] = val; return; }
    dict_append(d, make_value(VAL_STRING, (uintptr_t)g), val);
}

/* d[key] = val for a shared string with its hash in it. It mostly is the key
   that d has, in the first place looked at. 0 when there was no memory. */
static inline int dict_set_shared(Dict *d, Value key, Value val) {
    if (d->capacity) {
        int e = d->index[((GCString*)(uintptr_t)(key & MASK_PAYLOAD))->key_hash & (uint32_t)(d->index_cap - 1)];
        if (e >= 0 && d->keys[e] == key) {
            gc_write_barrier((GCObject*)d, val);
            d->values[e] = val;
            return 1;
        }
    }
    dict_set_v(d, key, val);
    return !has_exception;
}

/* The shared string of the name n that OP_SET_PROPERTY pc sets, made once and
   kept in pc->cache[1], so setting it hashes nothing. */
static Value property_name(const char *n, Instruction *pc) {
    if (!pc->cache[1].key || pc->cache[1].val != (intptr_t)n) {
        Value name = jit_const_string(intern_string(n));
        glow_string_key_hash(name);
        pc->cache[1].key = (void*)(uintptr_t)(name & MASK_PAYLOAD);
        pc->cache[1].val = (intptr_t)n;
    }
    return make_value(VAL_STRING, (uintptr_t)pc->cache[1].key);
}
/* The same for a dict: d.n = v. */
void dict_set_named(Dict *d, const char *n, Value v, Instruction *pc) { dict_set_shared(d, property_name(n, pc), v); }

/* Gives an object that used its class's layout keys and an index of its own; 0
   and an error without memory for them. */
static int instance_own_keys(Instance *inst) {
    Dict *d = inst->properties;
    Value *keys = d->keys, *values = d->values;
    int n = d->used, cap = 2 * DICT_INLINE_CAP;
    while (cap <= n) cap *= 2;
    void *block = malloc(DICT_BLOCK_SIZE(cap));
    if (!block && gc_make_room()) block = malloc(DICT_BLOCK_SIZE(cap));
    if (!block) { glow_no_memory(); return 0; }
    dict_set_block(d, block, cap);
    inst->slots = 0;
    for (int e = 0; e < n; e++) {
        d->keys[e] = keys[e]; d->values[e] = values[e];
        dict_index_insert(d, e, DICT_KEY_HASH(d, e));
    }
    return 1;
}

/* inst.k = v for a shared string k with its hash in it. The entry number the
   field has, or -1 with an error raised. */
static int instance_put(Instance *inst, Value k, Value v) {
    Dict *d = inst->properties;
    Class *c = inst->klass;
    GCString *g = (GCString*)(uintptr_t)(k & MASK_PAYLOAD);
    int s = d->capacity ? dict_find_text(d, g->chars, (size_t)g->size, g->key_hash) : -1;
    int e = s >= 0 ? d->index[s] : d->used;
    if (e >= d->used) {   /* a new field of this object */
        e = d->used;
        FieldLayout *l = c->layout;
        if (e < inst->slots && e == l->used && e < LAYOUT_FIELDS) {   /* and of its class */
            l->keys[e] = k;
            dict_index_insert(d, e, g->key_hash);
            l->used++;
        }
        if (e < inst->slots && e < LAYOUT_FIELDS && l->keys[e] == k) {
            d->used = d->size = d->capacity = e + 1;
        } else {
            /* Out of room is for the first objects only (field_hint), but another
               order or too many fields will come again. */
            if (inst->slots && (e < inst->slots || e >= LAYOUT_FIELDS)) c->own_keys = 1;
            if (inst->slots && !instance_own_keys(inst)) return -1;
            dict_append(d, k, v);
            if (has_exception) return -1;
            e = d->used - 1;
        }
        if (d->used > c->field_hint) c->field_hint = d->used;
    }
    d->values[e] = v;
    gc_write_barrier((GCObject*)inst, v);
    return e;
}

/* The entry number of inst's field of that name, or -1. */
int instance_field(Instance *inst, const char *name) {
    int e = dict_get_idx(inst->properties, name);
    return e < inst->properties->used ? e : -1;   /* the layout may know more fields than inst has */
}

/* inst.n = v for OP_SET_PROPERTY, shared by the interpreter and compiled
   code. pc->cache[0] remembers the entry number the field had last time
   (fields of one class usually sit at the same entry in every instance)
   and its key string. */
static GLOW_NOINLINE void instance_set_cached_miss(Instance *inst, const char *n, Value v, Instruction *pc);
void instance_set_cached(Instance *inst, const char *n, Value v, Instruction *pc) {
    Dict *d = inst->properties;
    intptr_t idx = pc ? pc->cache[0].val - 1 : -1;
    /* It has the field, or that is the next one of its class's layout. */
    if (idx >= 0 && (idx < d->capacity || (idx == d->used && idx < inst->slots)) &&
        d->keys[idx] == make_value(VAL_STRING, (uintptr_t)pc->cache[0].key)) {
        d->values[idx] = v;
        if (idx == d->used) d->used = d->size = d->capacity = (int)idx + 1;
        gc_write_barrier((GCObject*)inst, v);
        return;
    }
    instance_set_cached_miss(inst, n, v, pc);
}
static GLOW_NOINLINE void instance_set_cached_miss(Instance *inst, const char *n, Value v, Instruction *pc) {
    if (!pc || !n) { instance_set(inst, n, v); return; }
    Dict *d = inst->properties;
    Value k = property_name(n, pc);
    GCString *g = (GCString*)pc->cache[1].key;
    int e;
    /* A new object with its own keys usually lacks the field, and its place in
       the index is free: that one look shows both. */
    int32_t *slot = !inst->slots && d->used < d->capacity ? &d->index[g->key_hash & (uint32_t)(d->index_cap - 1)] : NULL;
    if (slot && *slot == DICT_EMPTY) {
        e = d->used++;
        *slot = e;
        d->keys[e] = k;
        d->values[e] = v;
        d->size++;
        if (d->size > inst->klass->field_hint) inst->klass->field_hint = d->size;
        gc_write_barrier((GCObject*)d, k);
        gc_write_barrier((GCObject*)inst, v);
    } else if ((e = instance_put(inst, k, v)) < 0) return;
    pc->cache[0].val = e + 1;
    pc->cache[0].key = g;
}

/* coll["name"] and coll["name"] = v from compiled code, where the key is a
   string literal, so v_idx is its shared string and its hash is kept in it.
   Anything that is not a dict goes the general way. */
Value glow_index_key_jit(Value coll, Value v_idx) {
    if (GET_TYPE(coll) != VAL_DICT) return glow_index_jit(coll, v_idx);
    Dict *d = AS_DICT(coll);
    if (d->capacity) {
        int e = dict_get_idx_shared(d, v_idx);   /* so that compiled code finds it next time (emit_index_key) */
        if (e >= 0) {
            Value v = d->values[e];
            if (GET_TYPE(v) != VAL_NONE) return v;
        }
    }
    return glow_dict_missing(coll, v_idx);
}

Value glow_store_index_key_jit(Value coll, Value v_idx, Value v_val) {
    if (GET_TYPE(coll) != VAL_DICT) return glow_store_index_jit(coll, v_idx, v_val);
    return dict_set_shared(AS_DICT(coll), v_idx, v_val) ? value_none() : store_again();
}

Value dict_get(Dict *d, const char *key) {
    int e = dict_get_idx(d, key);
    return e >= 0 ? d->values[e] : value_none();
}

/* The entry number of key (stable until the dict next grows), or -1. */
int dict_get_idx(Dict *d, const char *key) {
    if (!key) return -1;
    size_t len = strlen(key);
    return dict_get_idx_h(d, key, len, glow_key_hash(key, len));
}

int dict_get_idx_h(Dict *d, const char *key, size_t len, uint32_t h) {
    if (!d || d->capacity == 0) return -1;
    int s = dict_find_text(d, key, len, h);
    return s >= 0 ? d->index[s] : -1;
}

/* For any value: -1 also when it cannot be a key, with the error raised. A
   string keeps its hash. */
int dict_get_idx_v(Dict *d, Value key) {
    if (GET_TYPE(key) != VAL_STRING) key = glow_number_key(key);
    if (GET_TYPE(key) == VAL_STRING && (key & MASK_PAYLOAD)) {
        if (d->capacity == 0) return -1;
        GCString *g = str_flat_object(key);
        int s = dict_find_text(d, g->chars, (size_t)g->size, flat_key_hash(g));
        return s >= 0 ? d->index[s] : -1;
    }
    if (GET_TYPE(key) == VAL_INT) {
        char text[GLOW_INT_TEXT];
        size_t len = (size_t)glow_int_to_text(AS_INT(key), text);
        return dict_get_idx_h(d, text, len, glow_key_hash(text, len));
    }
    DictKey k;
    if (!glow_dict_key(key, &k)) return -1;
    int e = dict_get_idx_h(d, k.text, k.len, k.hash);
    free(k.owned);
    return e;
}

/* The entry number of name, a shared string, or -1. The dict then has that very
   string as its key, so a later look can compare addresses: a shared string is
   never freed, while the address of another may be used again. */
int dict_get_idx_shared(Dict *d, Value name) {
    int e = dict_get_idx_v(d, name);
    if (e >= 0 && d->keys[e] != name) { d->keys[e] = name; gc_write_barrier((GCObject*)d, name); }
    return e;
}

/* The entry of key for a loop copy (lc_dict), -1 when there is none, or -2 when
   the ordinary code has to look. Makes no object and raises no error. */
static int dict_entry_in_loop(Value dict, Value key) {
    if (IS_INT(key)) {
        int64_t n = AS_INT(key);
        if (n >= 0 && n < GLOW_NUMBER_KEYS && !(key = glow_vm->number_keys[n])) return -2;
    } else if (GET_TYPE(key) != VAL_STRING || !(key & MASK_PAYLOAD) || GET_OBJ_TYPE(key) != OBJ_STRING) return -2;
    Dict *d = AS_DICT(dict);
    if (GET_TYPE(key) == VAL_STRING && d->capacity) {   /* by address first, as emit_index_key does */
        uint32_t mask = (uint32_t)(d->index_cap - 1), s = ((GCString*)(uintptr_t)(key & MASK_PAYLOAD))->key_hash & mask;
        for (int32_t e; (e = d->index[s]) >= 0; s = (s + 1) & mask) if (d->keys[e] == key) return e;
    }
    return dict_get_idx_v(d, key);
}
/* These three give VAL_DEOPT_SENTINEL where the ordinary code has to do it.
   dict[key]: for a method, which is a new object. */
Value glow_dict_read_in_loop(Value dict, Value key) {
    int e = dict_entry_in_loop(dict, key);
    Value v = e >= 0 ? AS_DICT(dict)->values[e] : value_none();
    return e == -2 || (GET_TYPE(v) == VAL_NONE && glow_dict_method(key)) ? VAL_DEOPT_SENTINEL : v;
}
/* key in dict. */
Value glow_dict_has_in_loop(Value dict, Value key) {
    int e = dict_entry_in_loop(dict, key);
    return e == -2 ? VAL_DEOPT_SENTINEL : value_bool(e >= 0);
}
/* dict[key] = v, and true: for a key that is there. */
Value glow_dict_write_in_loop(Value dict, Value key, Value v) {
    int e = dict_entry_in_loop(dict, key);
    if (e < 0) return VAL_DEOPT_SENTINEL;
    AS_DICT(dict)->values[e] = v;
    gc_write_barrier((GCObject*)AS_DICT(dict), v);
    return value_bool(1);
}

/* a + b for two texts, in the copy of a loop too. One that would be too long is
   left to the ordinary code, which raises the error. */
Value glow_join_in_loop(Value a, Value b) {
    return rope_length(a) + rope_length(b) > INT_MAX ? VAL_DEOPT_SENTINEL : glow_string_concat(a, b);
}

/* Remove key; returns 1 and its value in *out if it was there. */
int dict_remove_h(Dict *d, const char *key, size_t len, uint32_t h, Value *out) {
    if (!d || d->capacity == 0) return 0;
    int s = dict_find_text(d, key, len, h);
    if (s < 0) return 0;
    int e = d->index[s];
    if (out) *out = d->values[e];
    d->index[s] = DICT_REMOVED;
    d->keys[e] = value_none();
    d->values[e] = value_none();
    d->size--;
    return 1;
}
/* A list made for up to LIST_INLINE_MAX items keeps them inside the List
   object, with room for at least LIST_INLINE_CAP, so it costs one GC
   allocation and no malloc; the first push past that room moves them to a
   malloc'd array. */
#define LIST_INLINE_CAP 4
#define LIST_INLINE_MAX 16
static int list_is_inline(List *l) { return (void*)l->items == (void*)(l + 1); }

/* Without memory for sz items it raises an error, and the list has no items
   array: it stays empty whatever is pushed. Code that writes to ->items
   itself has to look first. */
List* list_alloc(int sz, int stack) {
    if (sz < 0) sz = 0;
    List *l;
    if (sz <= LIST_INLINE_CAP) {
        sz = LIST_INLINE_CAP;
        size_t bytes = sizeof(List) + sizeof(Value) * LIST_INLINE_CAP;
        l = stack ? gc_alloc_stack(bytes, OBJ_LIST) : gc_alloc(bytes, OBJ_LIST);
        l->items = (Value*)(l + 1);
    } else if (sz <= LIST_INLINE_MAX) {
        size_t bytes = sizeof(List) + sizeof(Value) * (size_t)sz;
        l = stack ? gc_alloc_stack(bytes, OBJ_LIST) : gc_alloc(bytes, OBJ_LIST);
        l->items = (Value*)(l + 1);
        /* As with malloc'd items, a bigger list's items do not bring the next
           collection forward: counted, they made programs that keep and grow
           many such lists up to a third slower. */
        glow_heap->threshold += sizeof(Value) * (size_t)sz;
    } else {
        l = stack ? gc_alloc_stack(sizeof(List), OBJ_LIST) : gc_alloc(sizeof(List), OBJ_LIST);
        l->items = calloc((size_t)sz, sizeof(Value));
        if (!l->items && gc_make_room()) l->items = calloc((size_t)sz, sizeof(Value));
        if (!l->items) {
            glow_no_memory();
            l->capacity = l->size = 0;
            return l;
        }
        glow_advise_huge_pages(l->items, (size_t)sz * sizeof(Value));
        gc_note_external_storage(&l->obj);
        gc_count_outside((int64_t)sz * (int64_t)sizeof(Value));
    }
    l->capacity = sz;
    l->size = 0;
    return l;
}

List* list_new(int sz) { return list_alloc(sz, 0); }

/* Free a list's item array unless it lives inside the List. */
void list_free_storage(List *l) {
    if (l->items && !list_is_inline(l)) {
        free(l->items);
        gc_count_outside(-(int64_t)l->capacity * (int64_t)sizeof(Value));
    }
    l->items = NULL;
}
/* Gives l room for cap items, more than it has; 0, with an error raised and l
   as it was, without memory for them. With an error raised already it does not
   try: a loop that still has millions of items to push ends soon. */
static int list_grow(List *l, size_t cap) {
    if (!l->items || has_exception) return 0;   /* no items: list_alloc had no memory for them */
    int was_inline = list_is_inline(l);
    Value *old = was_inline ? NULL : l->items, *items = NULL;
    if (cap <= INT_MAX) {
        items = realloc(old, sizeof(Value) * cap);
        if (!items && gc_make_room()) items = realloc(old, sizeof(Value) * cap);
    }
    if (!items) { glow_no_memory(); return 0; }
    if (was_inline) {
        memcpy(items, l->items, sizeof(Value) * (size_t)l->size);
        gc_note_external_storage(&l->obj);
        gc_count_outside((int64_t)cap * (int64_t)sizeof(Value));
    } else {
        gc_count_outside(((int64_t)cap - l->capacity) * (int64_t)sizeof(Value));
    }
    glow_advise_huge_pages(items, sizeof(Value) * cap);
    l->items = items; l->capacity = (int)cap;
    return 1;
}
/* Makes room for need items at once; 0 as list_grow. */
int list_reserve(List *l, size_t need) {
    size_t twice = (size_t)l->capacity * 2;
    return need <= (size_t)l->capacity || list_grow(l, need > twice ? need : twice);
}
/* A function of its own: written into list_push it would slow every push. */
static GLOW_NOINLINE void list_grow_push(List *l, Value v) {
    if (list_grow(l, l->capacity < 4 ? 8 : (size_t)l->capacity * 2)) l->items[l->size++] = v;
}
void list_push(List *l, Value v) {
    gc_write_barrier_list(l, l->size);
    if (l->size >= l->capacity) { list_grow_push(l, v); return; }
    l->items[l->size++] = v;
}

/* A new list with the items of a and then those of b. */
List *list_joined(List *a, List *b) {
    int64_t n = (int64_t)a->size + b->size;
    if (n > INT_MAX) { glow_no_memory(); return list_new(0); }
    List *l = list_new((int)n);
    if (!l->items) return l;
    memcpy(l->items, a->items, sizeof(Value) * (size_t)a->size);   /* new, so young: no write barrier */
    memcpy(l->items + a->size, b->items, sizeof(Value) * (size_t)b->size);
    l->size = (int)n;
    return l;
}

Value list_pop(List *l) {
    if (!l || l->size <= 0) return value_none();
    return l->items[--l->size];
}

Value native_list_append(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_LIST) return value_none();
    list_push(AS_LIST(args[0]), args[1]);
    return args[0];
}

Value native_list_pop(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return value_none();
    return list_pop(AS_LIST(args[0]));
}

Value native_list_len(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return value_int(0);
    return value_int(AS_LIST(args[0])->size);
}

Value native_val_type(int argc, Value *args) {
    if (argc < 1) return value_string_copy("none");
    Value arg = args[0];
    return native_type(1, &arg);
}

#define TENSOR_POOL_MAX_BINS 32
typedef struct FreeBlock {
    struct FreeBlock *next;
} FreeBlock;

static FreeBlock *tensor_pool[TENSOR_POOL_MAX_BINS];
static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;

static int get_bin(size_t size) {
    int bin = 0;
    size_t s = 32;
    while (s < size && bin < TENSOR_POOL_MAX_BINS - 1) {
        s *= 2;
        bin++;
    }
    return bin;
}

void* tensor_malloc(size_t size) {
    if (size == 0) return NULL;
    int bin = get_bin(size);
    pthread_mutex_lock(&pool_mutex);
    if (tensor_pool[bin]) {
        void *ptr = tensor_pool[bin];
        tensor_pool[bin] = tensor_pool[bin]->next;
        pthread_mutex_unlock(&pool_mutex);
        return ptr;
    }
    pthread_mutex_unlock(&pool_mutex);
    size_t alloc_size = 32;
    for (int i = 0; i < bin; i++) alloc_size *= 2;
    void *ptr = NULL;
    if (posix_memalign(&ptr, 32, alloc_size) != 0) return NULL;
    return ptr;
}

#ifdef GLOW_USE_CUDA
extern void* cuda_tensor_malloc(size_t size);
extern void cuda_tensor_free(void* ptr);
extern void cuda_tensor_to_device(void* dst, const void* src, size_t size);
extern void cuda_tensor_to_host(void* dst, const void* src, size_t size);
extern void cuda_tensor_matmul(const double* A, int rA, int cA, const double* B, int cB, double* C);
#endif

void tensor_free(void *ptr, size_t size, const char *device) {
    if (!ptr || size == 0) return;
#ifdef GLOW_USE_CUDA
    if (strcmp(device, "cuda") == 0) {
        cuda_tensor_free(ptr);
        return;
    }
#endif
    int bin = get_bin(size);
    pthread_mutex_lock(&pool_mutex);
    FreeBlock *block = (FreeBlock*)ptr;
    block->next = tensor_pool[bin];
    tensor_pool[bin] = block;
    pthread_mutex_unlock(&pool_mutex);
}

/* Internal constructor. When zero_init is 0 the element buffer is left
   UNINITIALIZED (it comes from the tensor pool and may hold stale bytes), so
   callers MUST fully overwrite every element before any read. Use the uninit
   path only for result buffers proven to write all `capacity` elements. */
static PackedArray* packed_array_new_ex(PackedType type, int capacity, int zero_init) {
    PackedArray *pa = gc_alloc(sizeof(PackedArray), OBJ_PACKED_ARRAY);
    pa->type = type;
    size_t elem_sz = (type == PACKED_INT64) ? sizeof(int64_t) : sizeof(double);
    if (capacity > 0) {
        pa->data = tensor_malloc(capacity * elem_sz);
        if (pa->data) {
            pa->size = capacity;
            pa->capacity = capacity;
            if (zero_init) memset(pa->data, 0, capacity * elem_sz);
        } else {
            pa->size = 0;
            pa->capacity = 0;
        }
    } else {
        pa->data = NULL;
        pa->size = 0;
        pa->capacity = 0;
    }
    pa->ndims = 1;
    pa->shape[0] = capacity;
    pa->strides[0] = 1;
    pa->offset = 0;
    pa->is_view = false;
    pa->base = NULL;
    strcpy(pa->device, "cpu");
    return pa;
}

PackedArray* packed_array_new(PackedType type, int capacity) {
    return packed_array_new_ex(type, capacity, 1);
}

/* Result buffer that will be fully overwritten by the caller — skips the
   O(n) zeroing pass. Only for sites proven to write every element. */
static PackedArray* packed_array_new_uninit(PackedType type, int capacity) {
    return packed_array_new_ex(type, capacity, 0);
}

#if 0
static void packed_array_push(PackedArray *pa, Value v) {
    if (pa->size >= pa->capacity) {
        pa->capacity = (pa->capacity == 0) ? 4 : pa->capacity * 2;
        size_t elem_sz = (pa->type == PACKED_INT64) ? sizeof(int64_t) : sizeof(double);
        pa->data = glow_must(realloc(pa->data, pa->capacity * elem_sz));
    }
    if (pa->type == PACKED_INT64) {
        ((int64_t*)pa->data)[pa->size++] = AS_INT(v);
    } else {
        ((double*)pa->data)[pa->size++] = AS_FLOAT(v);
    }
}
#endif

Value packed_array_get(PackedArray *pa, int idx) {
    if (idx < 0 || idx >= pa->size) return value_none();
    if (pa->type == PACKED_INT64) return value_int(((int64_t*)pa->data)[idx]);
    return value_from_double(((double*)pa->data)[idx]);
}

void packed_array_set(PackedArray *pa, int idx, Value v) {
    if (idx < 0 || idx >= pa->size) return;
    if (pa->type == PACKED_INT64) ((int64_t*)pa->data)[idx] = (int64_t)val_to_double(v);
    else ((double*)pa->data)[idx] = val_to_double(v);
}

/* Worker threads make classes at the same time, so the count is atomic. */
static uint64_t class_count;

Class* class_new(const char *name, Class *parent) {
    Class *c = gc_alloc(sizeof(Class), OBJ_CLASS);
#if defined(_MSC_VER) && !defined(__clang__)
    c->id = (uint64_t)InterlockedIncrement64((volatile LONG64 *)&class_count);
#else
    c->id = __atomic_add_fetch(&class_count, 1, __ATOMIC_RELAXED);
#endif
    c->name = strdup(name);
    c->parent = parent;
    c->methods = NULL;

    vm_stack[vm_stack_top++] = value_class(c);
    c->methods = dict_new(8);
    gc_write_barrier(&c->obj, value_dict(c->methods));   /* c may be old by now */
    vm_stack_top--;
    return c;
}
Instance* instance_new(Class *k) {
    int cap = DICT_INLINE_CAP;
    if (!k->own_keys) {
        FieldLayout *l = k->layout;
        if (!l) {
            k->layout = l = glow_must(malloc(sizeof *l));
            l->used = 0;
            for (int i = 0; i < LAYOUT_FIELDS; i++) l->keys[i] = value_none();
            memset(l->index, 0xff, sizeof l->index);   /* DICT_EMPTY */
        }
        if (cap < k->field_hint) cap = k->field_hint;
    } else while (cap < k->field_hint) cap *= 2;
    Instance *i = gc_alloc(sizeof(Instance) + (k->own_keys ? DICT_BLOCK_SIZE(cap) : (size_t)cap * sizeof(Value)), OBJ_INSTANCE);
    Dict *d = &i->fields;
    i->klass = k;
    i->properties = d;
    d->obj.type = OBJ_DICT;
    d->obj.embedded = 1;
    d->obj.block_ptr = i;
    d->size = 0; d->used = 0;
    if (k->own_keys) {
        i->slots = 0;
        dict_set_block(d, d + 1, cap);
        return i;
    }
    i->slots = cap;
    d->keys = k->layout->keys;
    d->values = (Value*)(d + 1);   /* read only up to `used` */
    d->index = k->layout->index;
    d->index_cap = 2 * LAYOUT_FIELDS;
    d->capacity = 0;
    return i;
}

Value class_get_method(Class *k, const char *n) {
    while(k) {
        Value m = dict_get(k->methods, n);
        if(GET_TYPE(m) != VAL_NONE) return m;
        k=k->parent;
    }
    return value_none();
}

/* The class's init method (or none), looked up once per class instead of on
   every construction. Methods are only added while classes and traits are
   defined, and each addition bumps glow_vm->method_epoch. The cached value is
   also stored in the class's methods dict, so the GC keeps it alive. */
Value class_init_method(Class *k) {
    if (k->init_epoch != glow_vm->method_epoch) {
        k->init_method = class_get_method(k, "init");
        k->init_epoch = glow_vm->method_epoch;
    }
    return k->init_method;
}

Value instance_get(Instance *inst, const char *name) {
    if (trace_mode) printf("DEBUG: instance_get(%s) on Inst %p, Props %p\n", name, (void*)inst, (void*)inst->properties);
    int e = instance_field(inst, name);
    if (e >= 0 && GET_TYPE(inst->properties->values[e]) != VAL_NONE) return inst->properties->values[e];
    return class_get_method(inst->klass, name);
}

void instance_set(Instance *inst, const char *name, Value val) {
    if (trace_mode) printf("DEBUG: instance_set(%s) on Inst %p, Props %p, val 0x%lx\n", name, (void*)inst, (void*)inst->properties, (unsigned long)val);
    /* Fields are keyed by the name's shared string, which lives for good,
       so the field caches (compared by key pointer) never match a freed
       key's reused address. */
    Value k = jit_const_string(intern_string(name));
    glow_string_key_hash(k);
    instance_put(inst, k, val);
}

Trait* trait_new(const char *name) {
    Trait *t = gc_alloc(sizeof(Trait), OBJ_TRAIT);
    t->name = strdup(name);
    t->methods = NULL;
    vm_stack[vm_stack_top++] = value_trait(t);
    t->methods = dict_new(8);
    gc_write_barrier(&t->obj, value_dict(t->methods));   /* t may be old by now */
    vm_stack_top--;
    return t;
}
Value bound_method_new(Value inst, FuncEntry *m) { BoundMethod *bm = gc_alloc(sizeof(BoundMethod), OBJ_BOUND_METHOD); bm->instance = inst; bm->method = m; bm->native_method = NULL; return value_bound_method(bm); }
Value bound_native_method_new(Value inst, NativeFuncPtr native_m) { BoundMethod *bm = gc_alloc(sizeof(BoundMethod), OBJ_BOUND_METHOD); bm->instance = inst; bm->method = NULL; bm->native_method = native_m; return value_bound_method(bm); }
THREAD_LOCAL NativeFunc *glow_current_native = NULL;
Value native_func_new(const char *name, NativeFuncPtr ptr) { return native_func_new_data(name, ptr, NULL, NULL); }
Value native_func_new_data(const char *name, NativeFuncPtr ptr, void *data, void (*finalize)(void *data)) {
    NativeFunc *nf = gc_alloc(sizeof(NativeFunc), OBJ_NATIVE_FUNC);
    nf->name = name; nf->func = ptr; nf->data = data; nf->finalize = finalize; nf->perm = NULL;
    return value_native_func(nf);
}


/* Shortest decimal digits of a finite, nonzero double: d = digits * 10^e,
   with the fewest digits that read back as d, and of those the closest to
   d. This is Ryu (Ulf Adams, PLDI 2018): it multiplies the binary mantissa
   and its two halfway neighbours by one power of 5 from pow5_tables.h and
   drops decimal digits while the neighbours still differ. */
/* High 64 bits of a * b; the low 64 bits go to *lo. Built from 32-bit
   pieces because MSVC has no 128-bit integer type. */
static uint64_t mul_hi64(uint64_t a, uint64_t b, uint64_t *lo) {
    uint64_t al = a & 0xffffffffu, ah = a >> 32, bl = b & 0xffffffffu, bh = b >> 32;
    uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint64_t mid = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);
    *lo = (mid << 32) | (ll & 0xffffffffu);
    return hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}

/* (m * (mul[1] * 2^64 + mul[0])) >> j, for 64 <= j < 128. */
static uint64_t mul_shift64(uint64_t m, const uint64_t *mul, int j) {
    uint64_t lo0, lo1;
    uint64_t hi0 = mul_hi64(m, mul[0], &lo0);
    uint64_t hi1 = mul_hi64(m, mul[1], &lo1);
    uint64_t sum_lo = hi0 + lo1, sum_hi = hi1 + (sum_lo < hi0);
    int s = j - 64;
    return s == 0 ? sum_lo : (sum_hi << (64 - s)) | (sum_lo >> s);
}

static int pow5_factor(uint64_t v) {
    int count = 0;
    while (v % 5 == 0) { v /= 5; count++; }
    return count;
}

static int pow5bits(int e) { return (int)(((uint32_t)e * 1217359) >> 19) + 1; }

static int shortest_digits(double d, uint64_t *digits_out) {
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    uint64_t mant = bits & ((1ull << 52) - 1);
    int bexp = (int)((bits >> 52) & 0x7ff), e2;
    uint64_t m2;
    if (bexp == 0) { e2 = 1 - 1023 - 52 - 2; m2 = mant; }
    else { e2 = bexp - 1023 - 52 - 2; m2 = (1ull << 52) | mant; }
    int even = (m2 & 1) == 0, mm_shift = mant != 0 || bexp <= 1;
    uint64_t mv = 4 * m2, vr, vp, vm;
    int e10, vm_zeros = 0, vr_zeros = 0;
    if (e2 >= 0) {
        int q = (int)(((uint32_t)e2 * 78913) >> 18) - (e2 > 3);
        int i = -e2 + q + 125 + pow5bits(q) - 1;
        e10 = q;
        vr = mul_shift64(4 * m2, POW5_INV_SPLIT[q], i);
        vp = mul_shift64(4 * m2 + 2, POW5_INV_SPLIT[q], i);
        vm = mul_shift64(4 * m2 - 1 - mm_shift, POW5_INV_SPLIT[q], i);
        if (q <= 21) {
            if (mv % 5 == 0) vr_zeros = pow5_factor(mv) >= q;
            else if (even) vm_zeros = pow5_factor(mv - 1 - mm_shift) >= q;
            else vp -= pow5_factor(mv + 2) >= q;
        }
    } else {
        int q = (int)(((uint32_t)-e2 * 732923) >> 20) - (-e2 > 1);
        int i = -e2 - q, j = q - (pow5bits(i) - 125);
        e10 = q + e2;
        vr = mul_shift64(4 * m2, POW5_SPLIT[i], j);
        vp = mul_shift64(4 * m2 + 2, POW5_SPLIT[i], j);
        vm = mul_shift64(4 * m2 - 1 - mm_shift, POW5_SPLIT[i], j);
        if (q <= 1) {
            vr_zeros = 1;
            if (even) vm_zeros = mm_shift == 1;
            else vp--;
        } else if (q < 63) {
            vr_zeros = (mv & ((1ull << q) - 1)) == 0;
        }
    }
    int removed = 0, last = 0;
    if (vm_zeros || vr_zeros) {
        while (vp / 10 > vm / 10) {
            vm_zeros &= vm % 10 == 0;
            vr_zeros &= last == 0;
            last = (int)(vr % 10);
            vr /= 10; vp /= 10; vm /= 10; removed++;
        }
        if (vm_zeros) {
            while (vm % 10 == 0) {
                vr_zeros &= last == 0;
                last = (int)(vr % 10);
                vr /= 10; vp /= 10; vm /= 10; removed++;
            }
        }
        if (vr_zeros && last == 5 && vr % 2 == 0) last = 4;   /* ties go to even */
        *digits_out = vr + ((vr == vm && (!even || !vm_zeros)) || last >= 5);
    } else {
        while (vp / 10 > vm / 10) {
            last = (int)(vr % 10);
            vr /= 10; vp /= 10; vm /= 10; removed++;
        }
        *digits_out = vr + (vr == vm || last >= 5);
    }
    return e10 + removed;
}

/* Render an integer-valued double without exponent/decimal so integers that
   were promoted out of the 48-bit inline range still print like integers.
   buf holds at least 32 bytes. */
void format_double(char *buf, size_t n, double d) {
    if (isnan(d)) { snprintf(buf, n, "nan"); return; }
    if (isinf(d)) { snprintf(buf, n, d < 0 ? "-inf" : "inf"); return; }
    if (d == floor(d) && fabs(d) < 1e16) {
        if (d == 0 && signbit(d)) *buf++ = '-';
        glow_int_to_text((int64_t)d, buf);
        return;
    }
    /* Shortest text that reads back as the same double (what Python and
       JavaScript print), laid out as %.15g would lay it out: plain notation
       unless the exponent is under -4 or at least 15 (or the digit count,
       when that is more). Subnormals use the digit count alone. */
    double a = fabs(d);
    if (a >= 1e-4 && a < 1e15) {
        /* Few decimals (0.5, 19.99, 3.25): m / 10^j is d for the fewest
           decimals j. The gap between doubles here is under 10^-j, so that
           decimal is the only one with j decimals that reads back as d, and
           %g would print it in plain notation: write it from integers. */
        static const double p10[] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8};
        for (int j = 1; j <= 8 && a * p10[j] < 1e15; j++) {
            double m = floor(a * p10[j] + 0.5);
            if (m / p10[j] == a) {
                unsigned long long mi = (unsigned long long)m, p = (unsigned long long)p10[j];
                if (d < 0) *buf++ = '-';
                char *point = buf + glow_int_to_text((int64_t)(mi / p), buf);
                glow_int_to_text((int64_t)(p + mi % p), point);   /* the 1 in front of the decimals becomes the point */
                *point = '.';
                return;
            }
        }
    }
    uint64_t digits;
    int e10 = shortest_digits(d, &digits);
    char ds[20], out[40], *o = out;
    int nd = snprintf(ds, sizeof(ds), "%llu", (unsigned long long)digits);
    int x = nd - 1 + e10, p = a < DBL_MIN || nd > 15 ? nd : 15;
    if (d < 0) *o++ = '-';
    if (x < -4 || x >= p) {
        *o++ = ds[0];
        if (nd > 1) { *o++ = '.'; memcpy(o, ds + 1, nd - 1); o += nd - 1; }
        snprintf(o, sizeof(out) - (o - out), "e%c%02d", x < 0 ? '-' : '+', x < 0 ? -x : x);
    } else if (x < 0) {
        snprintf(o, sizeof(out) - (o - out), "0.%.*s%s", -x - 1, "0000", ds);
    } else {
        /* x < p <= 17 here, so the zeros added after the digits are few. */
        int ip = x + 1;
        if (ip >= nd) snprintf(o, sizeof(out) - (o - out), "%s%.*s", ds, ip - nd, "0000000000000000");
        else snprintf(o, sizeof(out) - (o - out), "%.*s.%s", ip, ds, ds + ip);
    }
    snprintf(buf, n, "%s", out);
}

/* Runs a method's FuncEntry on self with nargs arguments, in a fresh
   frame: register 0 is self, then the parameters (missing ones none,
   extra ones ignored, as in an ordinary call), then the other locals. */
/* Run method fe on self. The arguments must already be packed for a
   ...rest parameter (glow_call_value and super do that). */
Value glow_call_method_fe(FuncEntry *fe, Value self, int nargs, Value *args) {
    if (!fe || !fe->body) return value_none();
    if (nargs > fe->param_count) { glow_arity_error(fe->name, nargs, fe->param_count); return value_none(); }
    int new_base = vm_stack_top;
    int needed = new_base + fe->body->local_count + 16;
    if (needed + 512 >= vm_stack_size || glow_stack_low()) {
        pending_exception = value_string_copy("Maximum recursion depth exceeded");
        has_exception = 1;
        return value_none();
    }
    vm_stack[new_base] = self;
    for (int i = 0; i < fe->param_count; i++) vm_stack[new_base + 1 + i] = i < nargs ? args[i] : value_none();
    for (int i = 1 + fe->param_count; i < fe->body->local_count; i++) vm_stack[new_base + i] = value_none();
    int saved_top = vm_stack_top;
    vm_stack_top = needed;
    Value r = run_bytecode(fe->body, NULL, NULL, new_base);
    vm_stack_top = saved_top;
    return r;
}

/* The method name on class k or a class it extends, or NULL. */
FuncEntry *glow_class_method(Class *k, const char *name) {
    for (; k; k = k->parent) {
        Value m = dict_get(k->methods, name);
        if (GET_TYPE(m) == VAL_OBJECT && (m & MASK_PAYLOAD) && GET_OBJ_TYPE(m) == OBJ_BOUND_METHOD && AS_BOUND_METHOD(m)->method)
            return AS_BOUND_METHOD(m)->method;
    }
    return NULL;
}

static THREAD_LOCAL int to_string_depth = 0;

/* Growable output buffer used to render values as text. */
typedef struct { char *p; size_t n; size_t cap; } DStr;

static void ds_putn(DStr *d, const char *s, size_t len) {
    if (d->n + len + 1 > d->cap) {
        size_t ncap = d->cap ? d->cap : 64;
        while (d->n + len + 1 > ncap) ncap *= 2;
        d->p = glow_must(realloc(d->p, ncap));
        d->cap = ncap;
    }
    memcpy(d->p + d->n, s, len);
    d->n += len;
    d->p[d->n] = '\0';
}
static void ds_puts(DStr *d, const char *s) { ds_putn(d, s, strlen(s)); }

/* A string inside a list or dict is shown quoted, with escapes, so every
   value prints differently: ["a, b"] and ["a", "b"] no longer look alike,
   and a dict's values are quoted like its keys. */
static void ds_quoted(DStr *d, const char *s, size_t n) {
    ds_putn(d, "\"", 1);
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        const char *esc = NULL;
        char hex[8];
        if (c == '"') esc = "\\\"";
        else if (c == '\\') esc = "\\\\";
        else if (c == '\n') esc = "\\n";
        else if (c == '\t') esc = "\\t";
        else if (c == '\r') esc = "\\r";
        else if (c < 0x20 || c == 0x7f) { snprintf(hex, sizeof hex, "\\x%02x", c); esc = hex; }
        if (esc) {
            ds_putn(d, s + i - run, run);
            run = 0;
            ds_puts(d, esc);
        } else run++;
    }
    ds_putn(d, s + n - run, run);
    ds_putn(d, "\"", 1);
}

static void ds_value(DStr *d, Value v, int depth) {
    char nb[64];
    if (depth > 64) { ds_puts(d, "..."); return; }
    /* All-zero bits are the float +0.0 (none has its own tag); printing them
       as "none" made `show 0.0` and tensor.dot of zeros print none. */
    if (IS_FLOAT_BITS(v)) { format_double(nb, sizeof(nb), AS_FLOAT(v)); ds_puts(d, nb); return; }
    uint64_t type = (v & MASK_TYPE) >> 48;
    if (type == VAL_INT) { ds_putn(d, nb, (size_t)glow_int_to_text(AS_INT(v), nb)); }
    else if (type == VAL_BOOL) ds_puts(d, AS_BOOL(v) ? "true" : "false");
    else if (type == VAL_STRING) {
        if (depth == 0) { if (v & MASK_PAYLOAD) ds_puts(d, AS_STRING(v)); }
        else if (v & MASK_PAYLOAD) ds_quoted(d, AS_STRING(v), rope_length(v));
        else ds_puts(d, "\"\"");
    }
    else if (type == VAL_LIST) {
        List *l = AS_LIST(v);
        ds_puts(d, "[");
        for (int i = 0; i < l->size; i++) { ds_value(d, l->items[i], depth + 1); if (i < l->size - 1) ds_puts(d, ", "); }
        ds_puts(d, "]");
    }
    else if (type == VAL_DICT) {
        Dict *dict = AS_DICT(v);
        ds_puts(d, "{");
        int printed = 0;
        for (int i = 0; i < dict->capacity; i++) {
            if (GET_TYPE(dict->keys[i]) != VAL_NONE) {
                if (printed > 0) ds_puts(d, ", ");
                ds_quoted(d, DICT_KEY_TEXT(dict->keys[i]), rope_length(dict->keys[i]));
                ds_puts(d, ": ");
                ds_value(d, dict->values[i], depth + 1);
                printed++;
            }
        }
        ds_puts(d, "}");
    }
    else if (type == VAL_OBJECT) {
        if (!(v & MASK_PAYLOAD)) { ds_puts(d, "none"); return; }
        ObjType ot = GET_OBJ_TYPE(v);
        if (ot == OBJ_CLASS) { ds_puts(d, "<class "); ds_puts(d, AS_CLASS(v)->name); ds_puts(d, ">"); }
        else if (ot == OBJ_INSTANCE) {
            /* An object with a to_string() method shows as what it returns
               (str(obj), show obj, f-strings, inside lists ...). */
            FuncEntry *ts = glow_class_method(AS_INSTANCE(v)->klass, "to_string");
            if (ts && !has_exception && to_string_depth < 16) {
                to_string_depth++;
                Value r = glow_call_method_fe(ts, v, 0, NULL);
                to_string_depth--;
                if (!has_exception && GET_TYPE(r) == VAL_STRING) { if (r & MASK_PAYLOAD) ds_puts(d, AS_STRING(r)); return; }
                if (!has_exception) {
                    char msg[200];
                    snprintf(msg, sizeof msg, "%.80s.to_string() must return text (it returned %s)", AS_INSTANCE(v)->klass->name, glow_type_name(r));
                    pending_exception = value_string_copy(msg);
                    has_exception = 1;
                }
                ds_puts(d, "<instance of "); ds_puts(d, AS_INSTANCE(v)->klass->name); ds_puts(d, ">");
                return;
            }
            ds_puts(d, "<instance of "); ds_puts(d, AS_INSTANCE(v)->klass->name); ds_puts(d, ">");
        }
        else if (ot == OBJ_PACKED_ARRAY) {
            PackedArray *pa = AS_PACKED_ARRAY(v);
            ds_puts(d, "[");
            for (int i = 0; i < pa->size; i++) {
                if (pa->type == PACKED_INT64) glow_int_to_text(((int64_t*)pa->data)[i], nb);
                else format_double(nb, sizeof(nb), ((double*)pa->data)[i]);
                ds_puts(d, nb);
                if (i < pa->size - 1) ds_puts(d, ", ");
            }
            ds_puts(d, "]");
        }
        else if (ot == OBJ_BIGINT) { char *bb = bigint_to_new_string(AS_BIGINT(v)); ds_puts(d, bb); free(bb); }
        else if (ot == OBJ_SET) {
            GlowSet *s = AS_SET(v);
            if (s->size == 0) { ds_puts(d, "set()"); return; }
            ds_puts(d, "{");
            int printed = 0;
            for (int i = 0; (i = glow_set_next(s, i)) >= 0; i++) {
                if (printed++) ds_puts(d, ", ");
                ds_value(d, s->entries[i].item, depth + 1);
            }
            ds_puts(d, "}");
        }
        else if (ot == OBJ_BUFFER) {
            GlowBuffer *b = AS_BUFFER(v);
            ds_puts(d, "[");
            for (int64_t i = 0; i < b->count; i++) {
                if (i) ds_puts(d, ", ");
                ds_value(d, glow_buffer_at(b, i), depth + 1);
            }
            ds_puts(d, "]");
        }
        else if (ot == OBJ_LOCK) ds_puts(d, "<lock>");
        else if (ot == OBJ_TCP) {
            GlowTcp *t = (GlowTcp*)(uintptr_t)(v & MASK_PAYLOAD);
            ds_puts(d, "<tcp ");
            ds_puts(d, t->sock < 0 ? "closed" : t->where);
            ds_puts(d, ">");
        }
        else if (ot == OBJ_GENERATOR) {
            Generator *g = (Generator*)(uintptr_t)(v & MASK_PAYLOAD);
            ds_puts(d, "<generator ");
            ds_puts(d, g->name ? g->name : "");
            ds_puts(d, ">");
        }
        else ds_puts(d, "<object>");
    } else ds_puts(d, "none");
}

/* Render any value as a newly malloc'd C string (caller frees). */
char *value_to_new_cstring(Value v) {
    DStr d = {0};
    ds_putn(&d, "", 0);
    ds_value(&d, v, 0);
    return d.p;
}

/* Render any value as a GlowLang string value. */
Value value_to_string_value(Value v) {
    if (GET_TYPE(v) == VAL_STRING && (v & MASK_PAYLOAD)) return v;
    if (GET_TYPE(v) == VAL_INT) {
        /* str(i) is common enough (keys, labels, f-strings) to skip the
           general formatter and its two allocations. */
        char buf[GLOW_INT_TEXT];
        return value_string_copy_len(buf, (size_t)glow_int_to_text(AS_INT(v), buf));
    }
    if (IS_FLOAT_BITS(v)) {
        char buf[64];
        format_double(buf, sizeof buf, AS_FLOAT(v));
        return value_string_copy(buf);
    }
    char *s = value_to_new_cstring(v);
    Value r = value_string_copy(s);
    free(s);
    return r;
}

static void push_pair(List *out, Value a, Value b) {
    List *p = list_new(2);   /* new, so young: no write barrier */
    p->items[0] = a; p->items[1] = b; p->size = 2;
    list_push(out, value_list(p));
}

/* pairs(coll): [index, item] for each element of a list or character of a
   string, [key, value] for each entry of a dict. Backs `for each a, b in x`. */
static Value native_pairs(int argc, Value *args) {
    if (argc < 1) return value_list(list_new(0));
    Value coll = args[0];
    List *out = list_new(GET_TYPE(coll) == VAL_LIST ? AS_LIST(coll)->size : GET_TYPE(coll) == VAL_DICT ? AS_DICT(coll)->size : 8);
    Value out_v = value_list(out);
    if (has_exception) return out_v;   /* no memory for it */
    if (GET_TYPE(coll) == VAL_LIST) {
        List *l = AS_LIST(coll);
        for (int i = 0; i < l->size; i++) push_pair(out, value_int(i), l->items[i]);
    } else if (GET_TYPE(coll) == VAL_DICT) {
        Dict *d = AS_DICT(coll);
        for (int i = 0; i < d->capacity; i++) {
            if (GET_TYPE(d->keys[i]) == VAL_NONE) continue;
            push_pair(out, d->keys[i], d->values[i]);
        }
    } else if (GET_TYPE(coll) == VAL_STRING) {
        const char *s = AS_STRING(coll);
        size_t n = rope_length(coll);
        int64_t ci = 0;
        for (size_t i = 0; i < n; ci++) {
            size_t next = glow_utf8_step(s, i, n);
            push_pair(out, value_int(ci), value_char(s + i, next - i));
            i = next;
            s = AS_STRING(coll);
        }
    } else {
        pending_exception = value_string_copy("pairs() needs a list, dict or string");
        has_exception = 1;
        return value_none();
    }
    return out_v;
}

/* __glow_gen_closing(e): is e the signal close() raises in a generator? */
static Value native_glow_gen_closing(int argc, Value *args) {
    extern int glow_gen_is_exit(Value v);
    return value_bool(argc > 0 && glow_gen_is_exit(args[0]));
}

/* What `for each a, b in coll` walks: the same pairs as pairs(coll), laid
   out flat in one list, [a0, b0, a1, b1, ...], so a pass of the loop builds
   no list of its own. Like pairs(), it is a snapshot of coll. */
static Value native_pairs_flat(int argc, Value *args) {
    if (argc < 1) return value_list(list_new(0));
    Value coll = args[0];
    /* A generator is stepped by the loop itself (OP_ITER_NEXT2), which
       numbers its values as they come: it may never end. */
    if (glow_is_generator(coll) ||
        (GET_TYPE(coll) == VAL_OBJECT && (coll & MASK_PAYLOAD) && GET_OBJ_TYPE(coll) == OBJ_COUNTER)) return coll;
    if (GET_TYPE(coll) == VAL_LIST) {
        List *l = AS_LIST(coll);
        List *out = list_new(l->size * 2 + 2);
        if (!out->items) return value_none();
        for (int i = 0; i < l->size; i++) { out->items[2 * i] = value_int(i); out->items[2 * i + 1] = l->items[i]; }   /* new, so young: no write barrier */
        out->size = l->size * 2;
        return value_list(out);
    }
    if (GET_TYPE(coll) == VAL_DICT) {
        Dict *d = AS_DICT(coll);
        List *out = list_new(d->size * 2 + 2);
        Value out_v = value_list(out);
        for (int i = 0; i < d->capacity; i++) {
            if (GET_TYPE(d->keys[i]) == VAL_NONE) continue;
            Value k = d->keys[i];
            list_push(out, k);
            list_push(out, d->values[i]);
        }
        return out_v;
    }
    if (GET_TYPE(coll) == VAL_STRING) {
        List *out = list_new(8);
        Value out_v = value_list(out);
        const char *s = AS_STRING(coll);
        size_t n = rope_length(coll);
        int64_t ci = 0;
        for (size_t i = 0; i < n; ci++) {
            size_t next = glow_utf8_step(s, i, n);
            Value ch = value_char(s + i, next - i);
            list_push(out, value_int(ci));
            list_push(out, ch);
            i = next;
            s = AS_STRING(coll);
        }
        return out_v;
    }
    pending_exception = value_string_copy("pairs() needs a list, dict or string");
    has_exception = 1;
    return value_none();
}

/* input(prompt) / ask(prompt): print the prompt, read one line from stdin
   (without its line ending). Returns none at end of input. */
static Value native_input(int argc, Value *args) {
    if (argc >= 1 && GET_TYPE(args[0]) != VAL_NONE) { print_value(args[0]); fflush(stdout); }
    size_t cap = 256, len = 0;
    char *buf = glow_must(malloc(cap));
    int c, got = 0, newline = 0;
    glow_gil_release();
    while ((c = fgetc(stdin)) != EOF) {
        got = 1;
        if (c == '\n') { newline = 1; break; }
        if (len + 1 >= cap) { cap *= 2; buf = glow_must(realloc(buf, cap)); }
        buf[len++] = (char)c;
    }
    glow_gil_acquire();
    if (!got) { free(buf); return value_none(); }
    /* Drop a UTF-8 byte-order mark some tools put at the start of the stream. */
    static int first_line = 1;
    if (first_line && len >= 3 && (unsigned char)buf[0] == 0xEF && (unsigned char)buf[1] == 0xBB && (unsigned char)buf[2] == 0xBF) {
        memmove(buf, buf + 3, len - 3); len -= 3;
    }
    first_line = 0;
    /* Only a byte-order mark before the end of input: no line was read. */
    if (len == 0 && !newline) { free(buf); return value_none(); }
    if (len > 0 && buf[len - 1] == '\r') len--;
    Value v = value_string_copy_len(buf, len);
    free(buf);
    return v;
}

Value native_str(int argc, Value *args) {
    if (argc < 1) return value_string_copy("");
    return value_to_string_value(args[0]);
}

void print_value(Value v) {
    if (GET_TYPE(v) == VAL_STRING && (v & MASK_PAYLOAD)) { fwrite(AS_STRING(v), 1, rope_length(v), stdout); return; }
    char *s = value_to_new_cstring(v);
    fputs(s, stdout);
    free(s);
}

GlowError *glow_errors = NULL; int glow_error_count = 0; static int glow_error_capacity = 0;
void glow_clear_errors(void) { for (int i = 0; i < glow_error_count; i++) if(glow_errors[i].message) free(glow_errors[i].message); glow_error_count = 0; }
void glow_add_error(int line, const char *msg) {
    if (glow_error_count >= glow_error_capacity) { glow_error_capacity = (glow_error_capacity == 0) ? 8 : glow_error_capacity * 2; glow_errors = glow_must(realloc(glow_errors, sizeof(GlowError) * glow_error_capacity)); }
    glow_errors[glow_error_count].line = line; glow_errors[glow_error_count].message = strdup(msg); glow_error_count++;
}

Value native_len(int argc, Value *args) {
    if (argc < 1) return value_int(0);
    Value v = args[0];
    if (GET_TYPE(v) == VAL_STRING) return value_int(glow_str_len(v));
    if (GET_TYPE(v) == VAL_LIST) return value_int(AS_LIST(v)->size);
    if (GET_TYPE(v) == VAL_DICT) return value_int(AS_DICT(v)->size);
    if (is_set(v)) return value_int(glow_set_size(v));
    if (is_buffer(v)) return value_int(AS_BUFFER(v)->count);
    if (GET_TYPE(v) == VAL_OBJECT) {
        if ((v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_PACKED_ARRAY) return value_int(AS_PACKED_ARRAY(v)->size);
    }
    return value_int(0);
}
/* range(stop), range(start, stop) or range(start, stop, step): whole
   numbers from start up to (not including) stop. A negative step counts
   down; a step of 0 is an error. */
static Value int_value_from_int64(int64_t i);
#define RANGE_MOST ((int64_t)1 << 61)   /* so that range_count's sums fit in 64 bits */
/* 1, 0 for something that is not a whole number, -1 for one that is too large. */
static int range_arg(Value v, int64_t *out) {
    if (GET_TYPE(v) == VAL_INT) { *out = AS_INT(v); return 1; }
    if (GET_TYPE(v) == VAL_FLOAT && AS_FLOAT(v) == floor(AS_FLOAT(v)) && fabs(AS_FLOAT(v)) < 9e15) { *out = (int64_t)AS_FLOAT(v); return 1; }
    if (is_bigint(v)) return bigint_fits_int64(AS_BIGINT(v), out) && *out > -RANGE_MOST && *out < RANGE_MOST ? 1 : -1;
    return 0;
}
static Value range_fail(const char *msg) { pending_exception = value_string_copy(msg); has_exception = 1; return value_none(); }

/* x[start:stop:step] for lists and strings (by characters), with Python's
   rules: step must not be 0; a negative step walks backwards; missing
   start/stop (none) mean the far ends for that direction; negative indexes
   count from the end; out-of-range ones are clamped. */
static int slice_index_arg(Value v, int64_t *out, int *given) {
    *given = 0;
    if (GET_TYPE(v) == VAL_NONE) return 1;
    if (GET_TYPE(v) == VAL_INT) { *out = AS_INT(v); *given = 1; return 1; }
    if (GET_TYPE(v) == VAL_FLOAT && AS_FLOAT(v) == floor(AS_FLOAT(v)) && fabs(AS_FLOAT(v)) < 9e15) { *out = (int64_t)AS_FLOAT(v); *given = 1; return 1; }
    return 0;
}
static int64_t slice_clamp(int64_t i, int given, int64_t len, int64_t step, int is_start) {
    if (!given) return step > 0 ? (is_start ? 0 : len) : (is_start ? len - 1 : -1);
    if (i < 0) { i += len; if (i < 0) i = step < 0 ? -1 : 0; }
    else if (i >= len) i = step < 0 ? len - 1 : len;
    return i;
}
/* __glow_params(f): how many parameters f takes (self not counted for a
   method), or none for a built-in function or anything else. Libraries use
   it to call a callback with only the arguments it accepts. */
static Value native_glow_params(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_OBJECT || !(args[0] & MASK_PAYLOAD)) return value_none();
    ObjType ot = GET_OBJ_TYPE(args[0]);
    if (ot == OBJ_BOUND_METHOD) {
        BoundMethod *bm = AS_BOUND_METHOD(args[0]);
        return bm->method ? value_int(bm->method->param_count) : value_none();
    }
    if (ot == OBJ_CLOSURE) return value_int(AS_CLOSURE(args[0])->param_count);
    return value_none();
}
/* How many places i, i + step, ... there are before stop. */
static int64_t slice_count(int64_t i, int64_t stop, int64_t step) {
    if (step > 0) return i < stop ? (stop - i - 1) / step + 1 : 0;
    return i > stop ? (i - stop - 1) / -step + 1 : 0;
}
static Value slice_fail(const char *msg) { pending_exception = value_string_copy(msg); has_exception = 1; return value_none(); }
static Value native_glow_slice(int argc, Value *args) {
    if (argc < 4) return slice_fail("slice: bad call");
    int64_t a = 0, b = 0, step = 0; int ga, gb, gs;
    if (!slice_index_arg(args[1], &a, &ga) || !slice_index_arg(args[2], &b, &gb)) return slice_fail("slice positions must be whole numbers or none");
    if (!slice_index_arg(args[3], &step, &gs)) return slice_fail("slice step must be a whole number");
    if (!gs) step = 1;
    if (step == 0) return slice_fail("slice step cannot be 0");
    Value obj = args[0];
    if (GET_TYPE(obj) == VAL_LIST) {
        List *l = AS_LIST(obj);
        int64_t len = l->size;
        int64_t i = slice_clamp(a, ga, len, step, 1), stop = slice_clamp(b, gb, len, step, 0);
        int64_t n = slice_count(i, stop, step);
        List *out = list_new((int)n);
        Value result = value_list(out);
        if (!out->items) return result;
        for (int64_t k = 0; k < n; k++, i += step) out->items[k] = l->items[i];   /* new, so young: no write barrier */
        out->size = (int)n;
        return result;
    }
    if (GET_TYPE(obj) == VAL_STRING) {
        Value ascii = glow_str_flat_ascii(obj);
        if (ascii) {
            const char *from = AS_STRING(ascii);
            int64_t size = (int64_t)rope_length(ascii);
            int64_t i = slice_clamp(a, ga, size, step, 1), left = slice_count(i, slice_clamp(b, gb, size, step, 0), step);
            char *to;
            Value r = value_string_alloc((size_t)left, &to);
            if (!to) return r;
            for (; left > 0; left--, i += step) *to++ = from[i];
            glow_str_mark_ascii(r);
            return r;
        }
        const char *p = (obj & MASK_PAYLOAD) ? AS_STRING(obj) : "";
        size_t n = (obj & MASK_PAYLOAD) ? rope_length(obj) : 0;
        /* Byte offset of each character, so walking is by characters. */
        size_t *starts = malloc(sizeof(size_t) * (n + 1));
        if (!starts) { glow_no_memory(); return value_none(); }
        int64_t len = 0;
        for (size_t k = 0; k < n; ) { starts[len++] = k; k = glow_utf8_step(p, k, n); }
        starts[len] = n;
        int64_t i = slice_clamp(a, ga, len, step, 1), stop = slice_clamp(b, gb, len, step, 0);
        size_t cap = 16, used = 0;
        char *buf = glow_must(malloc(cap));
        for (; step > 0 ? i < stop : i > stop; i += step) {
            size_t cl = starts[i + 1] - starts[i];
            if (used + cl + 1 > cap) {
                while (used + cl + 1 > cap) cap *= 2;
                char *more = realloc(buf, cap);
                if (!more) { glow_no_memory(); break; }
                buf = more;
            }
            memcpy(buf + used, p + starts[i], cl);
            used += cl;
        }
        Value r = value_string_copy_len(buf, used);
        free(buf); free(starts);
        return r;
    }
    char msg[120];
    snprintf(msg, sizeof msg, "cannot slice a %s (only lists and strings)", glow_type_name(obj));
    return slice_fail(msg);
}

/* x[start:stop] = items and x[start:stop:step] = items, with Python's
   rules: a plain slice is replaced by the items (the list can grow or
   shrink, and an empty slice inserts them); a slice with any other step
   needs exactly one item per place it covers. Only lists can change. */
static Value native_glow_slice_set(int argc, Value *args) {
    if (argc < 5) return slice_fail("slice: bad call");
    int64_t a = 0, b = 0, step = 0; int ga, gb, gs;
    if (!slice_index_arg(args[1], &a, &ga) || !slice_index_arg(args[2], &b, &gb)) return slice_fail("slice positions must be whole numbers or none");
    if (!slice_index_arg(args[3], &step, &gs)) return slice_fail("slice step must be a whole number");
    if (!gs) step = 1;
    if (step == 0) return slice_fail("slice step cannot be 0");
    Value obj = args[0], val = args[4];
    char msg[160];
    if (GET_TYPE(obj) == VAL_STRING) return slice_fail("cannot assign to a slice of a string: text cannot be changed in place");
    if (GET_TYPE(obj) != VAL_LIST) {
        snprintf(msg, sizeof msg, "cannot assign to a slice of a %s (only lists)", glow_type_name(obj));
        return slice_fail(msg);
    }
    if (GET_TYPE(val) != VAL_LIST) {
        snprintf(msg, sizeof msg, "a slice can only be given a list, not a %s", glow_type_name(val));
        return slice_fail(msg);
    }
    List *l = AS_LIST(obj), *src = AS_LIST(val);
    int64_t len = l->size, m = src->size;
    int64_t i = slice_clamp(a, ga, len, step, 1), stop = slice_clamp(b, gb, len, step, 0);
    /* Copy the new items first: they may come from the list being changed
       (xs[1:] = xs). */
    Value *items = malloc(sizeof(Value) * (size_t)(m > 0 ? m : 1));
    if (!items) { glow_no_memory(); return value_none(); }
    if (m > 0) memcpy(items, src->items, sizeof(Value) * (size_t)m);
    if (step == 1) {
        if (stop < i) stop = i;
        int64_t tail = len - stop, keep = i;
        /* All the room first: an error halfway would lose the items after the slice. */
        Value *rest = malloc(sizeof(Value) * (size_t)(tail > 0 ? tail : 1));
        if (!rest || !list_reserve(l, (size_t)(keep + m + tail))) {
            glow_no_memory();
            free(rest); free(items);
            return value_none();
        }
        if (tail > 0) memcpy(rest, l->items + stop, sizeof(Value) * (size_t)tail);
        l->size = (int)keep;
        for (int64_t k = 0; k < m; k++) list_push(l, items[k]);
        for (int64_t k = 0; k < tail; k++) list_push(l, rest[k]);
        free(rest);
    } else {
        int64_t count = slice_count(i, stop, step);
        if (count != m) {
            free(items);
            snprintf(msg, sizeof msg, "cannot assign %lld item%s to a slice of %lld place%s", (long long)m, m == 1 ? "" : "s", (long long)count, count == 1 ? "" : "s");
            return slice_fail(msg);
        }
        int64_t k = i;
        for (int64_t j = 0; j < m; j++, k += step) {
            gc_write_barrier_list(l, (int)k);
            l->items[k] = items[j];
        }
    }
    free(items);
    return value_none();
}

/* How many numbers range(args) has, from *first by *by; -1 after raising an error. */
static int64_t range_count(int argc, Value *args, int64_t *first, int64_t *by) {
    int64_t start = 0, stop = 0, step = 1;
    if (argc < 1 || argc > 3) { range_fail("range() takes 1 to 3 whole numbers: range(stop), range(start, stop) or range(start, stop, step)"); return -1; }
    for (int i = 0; i < argc; i++) {
        int64_t x;
        int ok = range_arg(args[i], &x);
        if (ok <= 0) { range_fail(ok ? "range() needs numbers between -2 ** 61 and 2 ** 61" : "range() needs whole numbers"); return -1; }
        if (argc == 1) stop = x;
        else if (i == 0) start = x; else if (i == 1) stop = x; else step = x;
    }
    if (step == 0) { range_fail("range() step must not be 0"); return -1; }
    *first = start; *by = step;
    if (step > 0 && stop > start) return (stop - start + step - 1) / step;
    if (step < 0 && stop < start) return (start - stop + (-step) - 1) / (-step);
    return 0;
}
static Value native_range(int argc, Value *args) {
    int64_t start, step, count = range_count(argc, args, &start, &step);
    if (count < 0) return value_none();
    if (count > 100000000) return range_fail("range() would make more than 100 million numbers");
    List *l = list_new((int)(count > 0 ? count : 1));
    Value result = value_list(l);
    if (!l->items) return result;
    int64_t x = start;
    for (int64_t i = 0; i < count; i++, x += step) list_push(l, int_value_from_int64(x));
    return result;
}
static Value native_os_gc_info(int argc, Value *args) {
    (void)argc; (void)args;
    Dict *d = dict_new(4);
    dict_set(d, "allocated", value_int(glow_heap->allocated));
    dict_set(d, "threshold", value_int(glow_heap->threshold));
    dict_set(d, "shared", value_int(glow_heap->external));
    dict_set(d, "outside", value_int(glow_heap->outside));
    dict_set(d, "system_blocks", value_int((int64_t)gc_system_blocks()));
    return value_dict(d);
}

static Value os_exit(int argc, Value *args) { exit(argc > 0 ? AS_INT(args[0]) : 0); return value_none(); }
static Value os_system(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_int(-1);
    if (!glow_check_os_text(args[0], "os.system")) return value_none();
    const char *cmd = AS_STRING(args[0]);
    /* Keep our buffered output ahead of the child's, and let other GlowLang
       threads run while the command executes. */
    fflush(stdout); fflush(stderr);
    glow_gil_release();
    int status = system(cmd);
    glow_gil_acquire();
#ifndef _WIN32
    /* POSIX system() returns a wait status; report the exit code. */
    if (status != -1 && WIFEXITED(status)) status = WEXITSTATUS(status);
#endif
    return value_int(status);
}
#include <math.h>
#include <openssl/sha.h>
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>

Value math_sin(int argc, Value *args) { return argc > 0 ? value_from_double(sin(val_to_double(args[0]))) : value_none(); }
Value math_cos(int argc, Value *args) { return argc > 0 ? value_from_double(cos(val_to_double(args[0]))) : value_none(); }
Value math_sqrt(int argc, Value *args) { return argc > 0 ? value_from_double(sqrt(val_to_double(args[0]))) : value_none(); }
static Value math_pow(int argc, Value *args) { return argc > 1 ? value_from_double(pow(val_to_double(args[0]), val_to_double(args[1]))) : value_none(); }
/* floor/ceil/round go through value_from_double: casting a large result to
   int64 (math.floor(1e20)) was undefined behaviour. */
/* A big int is whole already; a double would drop its last digits. */
Value math_floor(int argc, Value *args) { if (argc > 0 && is_bigint(args[0])) return args[0]; return argc > 0 ? value_from_double(floor(val_to_double(args[0]))) : value_none(); }
Value math_ceil(int argc, Value *args)  { if (argc > 0 && is_bigint(args[0])) return args[0]; return argc > 0 ? value_from_double(ceil(val_to_double(args[0])))  : value_none(); }
/* round(x) -> the nearest whole number (halves away from zero);
   round(x, digits) -> x rounded to that many decimal places (negative
   digits round to tens, hundreds ...). */
static Value round_bigint(Value v, int64_t digits) {
    if (digits >= 0) return v;
    BigInt *b = AS_BIGINT(v);
    if (-digits > (int64_t)b->nlimbs * 10) return value_int(0);   /* a limb has under 10 digits */
    size_t n = (size_t)-digits;
    char *text = malloc(n + 2);
    if (!text) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    text[0] = '1'; memset(text + 1, '0', n); text[n + 1] = '\0';
    Value unit = value_bigint(bigint_from_string(text));
    free(text);
    Value half = jit_floordiv_helper(unit, value_int(2));
    Value up = jit_int_mul(jit_floordiv_helper(jit_int_add(b->neg ? jit_neg_helper(v) : v, half), unit), unit);
    return b->neg ? jit_int_sub(value_int(0), up) : up;
}
Value math_round(int argc, Value *args) {
    if (argc < 1) return value_none();
    if (is_bigint(args[0]) && (argc < 2 || GET_TYPE(args[1]) == VAL_NONE || GET_TYPE(args[1]) == VAL_INT))
        return round_bigint(args[0], argc < 2 || GET_TYPE(args[1]) == VAL_NONE ? 0 : AS_INT(args[1]));
    double x = val_to_double(args[0]);
    if (argc < 2 || GET_TYPE(args[1]) == VAL_NONE) return value_from_double(round(x));
    if (GET_TYPE(args[1]) != VAL_INT) { pending_exception = value_string_copy("round(x, digits): digits must be a whole number"); has_exception = 1; return value_none(); }
    int64_t d = AS_INT(args[1]);
    if (isnan(x) || isinf(x)) return value_from_double(x);
    if (d > 15) return args[0];
    if (d >= 0) {
        /* Through decimal text, so a value rounds the way it prints. */
        char buf[400];
        snprintf(buf, sizeof buf, "%.*f", (int)d, x);
        return value_from_double(strtod(buf, NULL));
    }
    if (d < -308) return value_from_double(0.0);
    double scale = pow(10.0, (double)(-d));
    return value_from_double(round(x / scale) * scale);
}
/* ---- format(value, spec) and f"{value:spec}" ----
 * spec: [[fill]align][sign][0][width][, or _][.precision][type]
 *   align  < left, > right, ^ centre, = pad after the sign
 *   sign   + always, - only when negative (default), space: a space if positive
 *   type   d whole number, f fixed point, e exponent, g general, % percent,
 *          x X hex, o octal, b binary, s text
 * The same mini-language as Python's format(). */
static Value fmt_fail(const char *spec, const char *why) {
    char msg[240];
    snprintf(msg, sizeof msg, "format: bad spec '%.40s': %s", spec, why);
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

Value glow_format_value(Value v, const char *spec) {
    char fill = ' ', align = 0, sign = '-', type = 0, group = 0;
    int width = 0, prec = -1, zero = 0;
    const char *p = spec;
    if (p[0] && p[1] && strchr("<>^=", p[1])) { fill = p[0]; align = p[1]; p += 2; }
    else if (p[0] && strchr("<>^=", p[0])) { align = p[0]; p++; }
    if (*p == '+' || *p == '-' || *p == ' ') sign = *p++;
    if (*p == '0') { zero = 1; p++; }
    while (isdigit((unsigned char)*p)) { width = width * 10 + (*p++ - '0'); if (width > 10000) return fmt_fail(spec, "width too large"); }
    if (*p == ',' || *p == '_') group = *p++;
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) return fmt_fail(spec, "a digit must follow '.'");
        prec = 0;
        while (isdigit((unsigned char)*p)) { prec = prec * 10 + (*p++ - '0'); if (prec > 100) return fmt_fail(spec, "precision too large"); }
    }
    if (*p && strchr("dfFeEgG%xXobs", *p)) type = *p++;
    if (*p) return fmt_fail(spec, "unknown part");

    int t = GET_TYPE(v);
    int is_big = t == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_BIGINT;
    int is_num = t == VAL_INT || t == VAL_FLOAT || is_big;
    int is_whole = t == VAL_INT || is_big || (t == VAL_FLOAT && AS_FLOAT(v) == floor(AS_FLOAT(v)) && fabs(AS_FLOAT(v)) < 9e15);
    char *body;   /* the value's text, before sign and padding; as long as it needs */
    int neg = 0;
    if (type == 's' || (!is_num && type == 0)) {
        if (zero || group || sign != '-') return fmt_fail(spec, "sign, 0 and grouping are for numbers");
        body = value_to_new_cstring(v);
        if (!body) body = strdup("");
        size_t n = strlen(body);
        if (prec >= 0) {   /* the first prec characters */
            size_t chars = 0, i = 0;
            while (i < n && chars < (size_t)prec) { i = glow_utf8_step(body, i, n); chars++; }
            body[i] = 0;
        }
        if (!align) align = '<';
    } else {
        if (!is_num) return fmt_fail(spec, "this format needs a number");
        if (type && strchr("dxXob", type) && !is_whole) return fmt_fail(spec, "d, x, o and b need a whole number");
        if (type == 0 && prec < 0) {
            body = value_to_new_cstring(v);
        } else if (type == 'd') {
            body = value_to_new_cstring((is_big || t == VAL_INT) ? v : int_value_from_int64((int64_t)AS_FLOAT(v)));
        } else if (type == 'x' || type == 'X' || type == 'o' || type == 'b') {
            if (is_big) return fmt_fail(spec, "number too large for x, o or b");
            int64_t n = t == VAL_INT ? AS_INT(v) : (int64_t)AS_FLOAT(v);
            uint64_t u = n < 0 ? (uint64_t)(-(n + 1)) + 1 : (uint64_t)n;
            if (n < 0) neg = 1;
            body = malloc(70);   /* 64 binary digits at most */
            if (type == 'b') {
                char tmp[70]; int k = 0;
                do { tmp[k++] = (char)('0' + (u & 1)); u >>= 1; } while (u);
                for (int i = 0; i < k; i++) body[i] = tmp[k - 1 - i];
                body[k] = 0;
            } else snprintf(body, 70, type == 'x' ? "%llx" : type == 'X' ? "%llX" : "%llo", (unsigned long long)u);
        } else {
            double x = val_to_double(v);
            char conv = type == 0 ? 'g' : type == '%' ? 'f' : type;
            if (type == '%') x *= 100;
            int pr = prec >= 0 ? prec : 6;
            char f[8];
            snprintf(f, sizeof f, "%%.*%c", conv);
            /* 'f' of a large number writes all its digits: ask for the size first. */
            int need = isnan(x) || isinf(x) ? 4 : snprintf(NULL, 0, f, pr, x);
            body = glow_must(malloc((size_t)need + 2));   /* and a '%' */
            if (isnan(x)) strcpy(body, "nan");
            else if (isinf(x)) strcpy(body, x < 0 ? "-inf" : "inf");
            else snprintf(body, (size_t)need + 1, f, pr, x);
            if (type == '%') strcat(body, "%");
        }
        if (!body) body = strdup("");
        if (body[0] == '-') { neg = 1; memmove(body, body + 1, strlen(body)); }
        if (group) {   /* separators in the whole-number part */
            char *end = body;
            while (*end && isdigit((unsigned char)*end)) end++;
            size_t digits = (size_t)(end - body);
            if (digits > 3) {
                char *grouped = glow_must(malloc(strlen(body) + digits / 3 + 1));
                size_t o = 0;
                for (size_t i = 0; i < digits; i++) { if (i && (digits - i) % 3 == 0) grouped[o++] = group; grouped[o++] = body[i]; }
                strcpy(grouped + o, end);
                free(body);
                body = grouped;
            }
        }
        if (zero) { fill = '0'; if (!align) align = '='; }
        if (!align) align = '>';
    }
    const char *signs = neg ? "-" : (is_num && type != 's' && sign == '+') ? "+" : (is_num && type != 's' && sign == ' ') ? " " : "";
    int stray;
    size_t len = glow_utf8_count(body, strlen(body), &stray) + strlen(signs);
    size_t pad = (size_t)width > len ? (size_t)width - len : 0;
    char *out = glow_must(malloc(strlen(body) + strlen(signs) + pad + 1));
    size_t o = 0;
    size_t left = align == '<' ? 0 : align == '^' ? pad / 2 : pad;
    size_t right = pad - left;
    if (align == '=') {
        o += (size_t)sprintf(out + o, "%s", signs);
        for (size_t i = 0; i < pad; i++) out[o++] = fill;
    } else {
        for (size_t i = 0; i < left; i++) out[o++] = fill;
        o += (size_t)sprintf(out + o, "%s", signs);
    }
    o += (size_t)sprintf(out + o, "%s", body);
    if (align != '=') for (size_t i = 0; i < right; i++) out[o++] = fill;
    out[o] = 0;
    free(body);
    Value r = value_string_copy(out);
    free(out);
    return r;
}

static Value native_format(int argc, Value *args) {
    if (argc < 1) { pending_exception = value_string_copy("format(value, spec) needs a value"); has_exception = 1; return value_none(); }
    if (argc < 2 || GET_TYPE(args[1]) == VAL_NONE) return glow_format_value(args[0], "");
    if (GET_TYPE(args[1]) != VAL_STRING) { pending_exception = value_string_copy("format(value, spec): spec must be text such as \".2f\""); has_exception = 1; return value_none(); }
    return glow_format_value(args[0], (args[1] & MASK_PAYLOAD) ? AS_STRING(args[1]) : "");
}

static Value native_fstring_error(int argc, Value *args) {
    char msg[300];
    snprintf(msg, sizeof msg, "f-string: cannot read the expression {%.200s}", argc > 0 && GET_TYPE(args[0]) == VAL_STRING ? AS_STRING(args[0]) : "?");
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

/* items.numbered(start), enumerate(items, start) -> [[start, first], [start + 1, second], ...] */
Value native_enumerate(int argc, Value *args) {
    if (argc < 1 || (GET_TYPE(args[0]) != VAL_LIST && GET_TYPE(args[0]) != VAL_STRING)) {
        pending_exception = value_string_copy("enumerate() needs a list or a string"); has_exception = 1; return value_none();
    }
    int64_t start = argc > 1 && GET_TYPE(args[1]) == VAL_INT ? AS_INT(args[1]) : 0;
    List *out = list_new(4);
    Value result = value_list(out);
    if (GET_TYPE(args[0]) == VAL_LIST) {
        List *l = AS_LIST(args[0]);
        for (int i = 0; i < l->size; i++) {
            List *pair = list_new(2); Value pv = value_list(pair);
            list_push(pair, int_value_from_int64(start + i)); list_push(pair, l->items[i]);
            list_push(out, pv);
        }
    } else {
        int64_t n = glow_str_len(args[0]);
        for (int64_t i = 0; i < n; i++) {
            List *pair = list_new(2); Value pv = value_list(pair);
            list_push(pair, int_value_from_int64(start + i)); list_push(pair, glow_str_char_at(args[0], i));
            list_push(out, pv);
        }
    }
    return result;
}

/* a.pair_up(b, ...), zip(a, b, ...) -> [[a0, b0, ...], [a1, b1, ...], ...], as long as the shortest list. */
Value native_zip(int argc, Value *args) {
    int n = -1;
    for (int k = 0; k < argc; k++) {
        if (GET_TYPE(args[k]) != VAL_LIST) { pending_exception = value_string_copy("pair_up() and zip() need lists"); has_exception = 1; return value_none(); }
        if (n < 0 || AS_LIST(args[k])->size < n) n = AS_LIST(args[k])->size;
    }
    if (n < 0) n = 0;
    List *out = list_new(n > 0 ? n : 1);
    Value result = value_list(out);
    for (int i = 0; i < n; i++) {
        List *row = list_new(argc > 0 ? argc : 1); Value rv = value_list(row);
        for (int k = 0; k < argc; k++) list_push(row, AS_LIST(args[k])->items[i]);
        list_push(out, rv);
    }
    return result;
}


/* More of math (corelib.c adds exp, log, the trigonometry and pi, e, inf). */
#define MATH_FN1(name, expr) static Value math_##name(int argc, Value *args) { \
    if (argc < 1) return value_none(); double x = val_to_double(args[0]); return value_from_double(expr); }
MATH_FN1(log2, log2(x))
MATH_FN1(sinh, sinh(x))
MATH_FN1(cosh, cosh(x))
MATH_FN1(tanh, tanh(x))
#undef MATH_FN1
static Value math_trunc(int argc, Value *args) { if (argc > 0 && is_bigint(args[0])) return args[0]; return argc > 0 ? value_from_double(trunc(val_to_double(args[0]))) : value_none(); }
static Value math_isnan(int argc, Value *args) { return value_bool(argc > 0 && GET_TYPE(args[0]) == VAL_FLOAT && isnan(AS_FLOAT(args[0]))); }
static Value math_isinf(int argc, Value *args) { return value_bool(argc > 0 && GET_TYPE(args[0]) == VAL_FLOAT && isinf(AS_FLOAT(args[0]))); }
/* An integer value for i: inline up to 48 bits, an exact double up to 53,
   a big integer beyond. */
static Value int_value_from_int64(int64_t i) {
    if (fits_int48(i)) return value_int(i);
    if (i >= -INT53_MAX && i <= INT53_MAX) return value_float((double)i);
    return value_bigint(bigint_from_int64(i));
}

static Value int_error(const char *s, int base, int too_large) {
    char m[200];
    if (too_large) snprintf(m, sizeof(m), "Cannot convert \"%.100s\" to an int: too large for base %d", s, base);
    else if (base != 10) snprintf(m, sizeof(m), "Cannot convert \"%.100s\" to an int in base %d", s, base);
    else snprintf(m, sizeof(m), "Cannot convert \"%.100s\" to an int", s);
    pending_exception = value_string_copy(m); has_exception = 1;
    return value_none();
}

/* int(x) and int(text, base). Strings are parsed (they used to all give 0):
   optional spaces and sign, then digits in the base (10 unless given; base
   16 also takes a 0x prefix). Floats are truncated toward zero. */
Value native_int(int argc, Value *args) {
    if (argc < 1) return value_int(0);
    Value v = args[0];
    if (GET_TYPE(v) == VAL_INT || (GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && is_bigint(v))) return v;
    if (GET_TYPE(v) == VAL_BOOL) return value_int(AS_BOOL(v) ? 1 : 0);
    if (GET_TYPE(v) == VAL_FLOAT) {
        double d = AS_FLOAT(v);
        if (isnan(d) || isinf(d)) { pending_exception = value_string_copy("int() of nan or infinity"); has_exception = 1; return value_none(); }
        d = trunc(d);
        if (d >= -9.2e18 && d <= 9.2e18) return int_value_from_int64((int64_t)d);
        char buf[400];
        snprintf(buf, sizeof(buf), "%.0f", d);
        return value_bigint(bigint_from_string(buf));
    }
    if (GET_TYPE(v) != VAL_STRING) {
        pending_exception = value_string_copy("int() needs a number or a string"); has_exception = 1;
        return value_none();
    }
    const char *s = AS_STRING(v);
    int base = 10;
    if (argc > 1) {
        if (GET_TYPE(args[1]) != VAL_INT || AS_INT(args[1]) < 2 || AS_INT(args[1]) > 36) {
            pending_exception = value_string_copy("int(): the base must be from 2 to 36"); has_exception = 1;
            return value_none();
        }
        base = (int)AS_INT(args[1]);
    }
    const char *p = s;
    while (isspace((unsigned char)*p)) p++;
    int neg = 0;
    if (*p == '+' || *p == '-') { neg = *p == '-'; p++; }
    if (base == 16 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    const char *digits = p;
    while (*p) {
        int c = tolower((unsigned char)*p), dv;
        if (c >= '0' && c <= '9') dv = c - '0';
        else if (c >= 'a' && c <= 'z') dv = c - 'a' + 10;
        else break;
        if (dv >= base) break;
        p++;
    }
    const char *after = p;
    while (isspace((unsigned char)*p)) p++;
    if (after == digits || *p) return int_error(s, base, 0);
    while (digits < after - 1 && *digits == '0') digits++;
    size_t n = (size_t)(after - digits);
    if (n <= 18 || base != 10) {
        char buf[80];
        if (n >= sizeof(buf)) return int_error(s, base, 1);
        memcpy(buf, digits, n); buf[n] = '\0';
        errno = 0;
        unsigned long long u = strtoull(buf, NULL, base);
        if (errno == ERANGE || u > (unsigned long long)INT64_MAX + (neg ? 1ULL : 0ULL)) return int_error(s, base, 1);
        int64_t i = neg ? (int64_t)(0ULL - u) : (int64_t)u;
        return int_value_from_int64(i);
    }
    char *buf = glow_must(malloc(n + 2));
    buf[0] = '-';
    memcpy(buf + 1, digits, n); buf[n + 1] = '\0';
    Value out = value_bigint(bigint_from_string(neg ? buf : buf + 1));
    free(buf);
    return out;
}

static void hex_encode(const unsigned char *in, size_t n, char *out) {
    static const char hex_chars[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2]     = hex_chars[in[i] >> 4];
        out[i * 2 + 1] = hex_chars[in[i] & 0x0F];
    }
    out[n * 2] = '\0';
}

/* crypto.sha256(data): the hash as 64 hex digits. The whole string is hashed,
   including any zero bytes (strlen used to stop at the first one). */
static Value crypto_sha256(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_none();
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char*)AS_STRING(args[0]), rope_length(args[0]), hash);
    char out[SHA256_DIGEST_LENGTH * 2 + 1];
    hex_encode(hash, SHA256_DIGEST_LENGTH, out);
    return value_string_copy(out);
}

static char *b64_encode(const unsigned char *in, size_t n, int url);

static Value crypto_hmac_fail(const char *msg) {
    char buf[256];
    snprintf(buf, sizeof(buf), "crypto.hmac: %s", msg);
    pending_exception = value_string_copy(buf);
    has_exception = 1;
    return value_none();
}

/* Algorithm names and stored password records are text fields, unlike
   the binary inputs to hashes and signatures. */
static int crypto_has_nul(Value v) {
    return GET_TYPE(v) == VAL_STRING && (v & MASK_PAYLOAD) && memchr(AS_STRING(v), 0, rope_length(v));
}

static const unsigned char *text_or_uint8_bytes(Value v, size_t *length) {
    if (GET_TYPE(v) == VAL_STRING) {
        *length = rope_length(v);
        return (const unsigned char*)AS_STRING(v);
    }
    if (!is_buffer(v) || AS_BUFFER(v)->dtype != BUF_UINT8) return NULL;
    GlowBuffer *b = AS_BUFFER(v);
    *length = (size_t)b->count;
    return b->count ? b->data : (const unsigned char*)"";
}

static Value gzip_call(int argc, Value *args, int pack) {
    size_t length = 0, used = 0;
    const unsigned char *data = argc ? text_or_uint8_bytes(args[0], &length) : NULL;
    int64_t option = pack ? 6 : 64 * 1024 * 1024;
    if (argc == 2) option = GET_TYPE(args[1]) == VAL_INT ? AS_INT(args[1]) : -1;
    const char *error = NULL;
    unsigned char *out = NULL;
    if (!data || argc > 2) error = "expected text or a uint8 buffer and one optional integer";
    else if (option < 0 || option > (pack ? 9 : INT_MAX))
        error = pack ? "level must be an integer from 0 to 9" : "limit must be an integer from 0 to 2147483647";
    else {
        /* A buffer can change during a GIL handoff, even through another view. */
        unsigned char *copy = malloc(length ? length : 1);
        if (!copy) error = "out of memory";
        else {
            if (length) memcpy(copy, data, length);
            glow_gil_release();
            error = gzip_codec(copy, length, pack ? (int)option : -1,
                               pack ? INT_MAX : (size_t)option, &out, &used);
            free(copy);
            glow_gil_acquire();
        }
    }
    Value result = value_none();
    if (error) {
        char message[160];
        snprintf(message, sizeof message, "gzip.%s: %s", pack ? "pack" : "unpack", error);
        pending_exception = value_string_copy(message);
        has_exception = 1;
    } else {
        result = pack ? glow_buffer_copy(BUF_UINT8, (int64_t)used, out)
                      : value_string_copy_len((const char *)out, used);
    }
    free(out);
    return result;
}

static Value gzip_pack(int argc, Value *args) { return gzip_call(argc, args, 1); }
static Value gzip_unpack(int argc, Value *args) { return gzip_call(argc, args, 0); }

/* crypto.hmac(key, data, hash = "sha256", encoding = "hex") reads the
   exact bytes of each argument, including zeros and non-UTF-8 data. */
static Value crypto_hmac_sha256(int argc, Value *args) {
    size_t key_len, data_len;
    const unsigned char *key = argc > 0 ? text_or_uint8_bytes(args[0], &key_len) : NULL;
    const unsigned char *data = argc > 1 ? text_or_uint8_bytes(args[1], &data_len) : NULL;
    if (!key || !data) return crypto_hmac_fail("key and data must be text or uint8 buffers");
    if (key_len > INT_MAX) return crypto_hmac_fail("the key is too long");
    const EVP_MD *md_type = EVP_sha256();
    if (argc > 2 && GET_TYPE(args[2]) != VAL_NONE) {
        if (crypto_has_nul(args[2])) return crypto_hmac_fail("the hash name contains a NUL character");
        const char *h = GET_TYPE(args[2]) == VAL_STRING ? AS_STRING(args[2]) : "";
        if (strcasecmp(h, "sha1") == 0) md_type = EVP_sha1();
        else if (strcasecmp(h, "sha256") == 0) md_type = EVP_sha256();
        else if (strcasecmp(h, "sha384") == 0) md_type = EVP_sha384();
        else if (strcasecmp(h, "sha512") == 0) md_type = EVP_sha512();
        else return crypto_hmac_fail("the hash must be \"sha1\", \"sha256\", \"sha384\" or \"sha512\"");
    }
    int enc = 0;   /* 0 hex, 1 base64, 2 raw */
    if (argc > 3 && GET_TYPE(args[3]) != VAL_NONE) {
        if (crypto_has_nul(args[3])) return crypto_hmac_fail("the encoding contains a NUL character");
        const char *e = GET_TYPE(args[3]) == VAL_STRING ? AS_STRING(args[3]) : "";
        if (strcasecmp(e, "hex") == 0) enc = 0;
        else if (strcasecmp(e, "base64") == 0) enc = 1;
        else if (strcasecmp(e, "raw") == 0) enc = 2;
        else return crypto_hmac_fail("the encoding must be \"hex\", \"base64\" or \"raw\"");
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    if (!HMAC(md_type, key, (int)key_len, data, data_len, md, &md_len)) {
        return crypto_hmac_fail("the HMAC could not be computed");
    }
    if (enc == 2) return value_string_copy_len((const char*)md, md_len);
    if (enc == 1) {
        char *b = b64_encode(md, md_len, 0);
        Value v = value_string_copy(b ? b : "");
        free(b);
        return v;
    }
    char out[EVP_MAX_MD_SIZE * 2 + 1];
    hex_encode(md, md_len, out);
    return value_string_copy(out);
}

static int random_count_arg(int argc, Value *args, const char *fn, int64_t *n) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT || AS_INT(args[0]) < 1 || AS_INT(args[0]) > 1048576) {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s: expected a number of bytes from 1 to 1048576", fn);
        pending_exception = value_string_copy(msg);
        has_exception = 1;
        return 0;
    }
    *n = AS_INT(args[0]);
    return 1;
}

/* crypto.random_bytes(n): n bytes from the operating system's secure random
   source (through OpenSSL), as a string of raw bytes. */
static Value crypto_random_bytes(int argc, Value *args) {
    int64_t n;
    if (!random_count_arg(argc, args, "crypto.random_bytes", &n)) return value_none();
    unsigned char *buf = malloc((size_t)n);
    if (!buf || RAND_bytes(buf, (int)n) != 1) {
        free(buf);
        pending_exception = value_string_copy("crypto.random_bytes: the secure random source failed");
        has_exception = 1;
        return value_none();
    }
    Value v = value_string_copy_len((const char*)buf, (size_t)n);
    OPENSSL_cleanse(buf, (size_t)n);
    free(buf);
    return v;
}

/* crypto.random_hex(n): n secure random bytes as 2n hex digits (keys, tokens). */
static Value crypto_random_hex(int argc, Value *args) {
    int64_t n;
    if (!random_count_arg(argc, args, "crypto.random_hex", &n)) return value_none();
    unsigned char *buf = malloc((size_t)n);
    char *out = malloc((size_t)n * 2 + 1);
    if (!buf || !out || RAND_bytes(buf, (int)n) != 1) {
        free(buf); free(out);
        pending_exception = value_string_copy("crypto.random_hex: the secure random source failed");
        has_exception = 1;
        return value_none();
    }
    hex_encode(buf, (size_t)n, out);
    Value v = value_string_copy(out);
    OPENSSL_cleanse(buf, (size_t)n);
    OPENSSL_cleanse(out, (size_t)n * 2);
    free(buf); free(out);
    return v;
}

/* crypto.equal(a, b): whether two strings are equal, taking the same time
   wherever they differ, so comparing a secret (a signature, a token) does not
   leak how much of it matched. */
static Value crypto_equal(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_STRING) return value_bool(0);
    size_t la = rope_length(args[0]), lb = rope_length(args[1]);
    const char *a = AS_STRING(args[0]), *b = AS_STRING(args[1]);
    if (la != lb) {
        /* Still do the work of a comparison, against a itself. */
        CRYPTO_memcmp(a, a, la);
        return value_bool(0);
    }
    return value_bool(la == 0 || CRYPTO_memcmp(a, b, la) == 0);
}

/* crypto.password_hash(password): a slow, salted hash for storing a
   password, as "pbkdf2_sha256$<iterations>$<salt>$<hash>" (the format Django
   uses). crypto.password_check(password, stored) says whether a password
   matches one. PBKDF2-HMAC-SHA256 with 600000 iterations (OWASP's 2023
   figure) takes a few hundred milliseconds, so other threads run meanwhile. */
#define PW_ITERATIONS 600000
static int pw_derive(const char *pw, size_t pwlen, const char *salt, size_t saltlen,
                     long iter, unsigned char out[32]) {
    /* Both callers keep salt on their own stack while the GIL is released. */
    char *p = malloc(pwlen + 1);
    if (!p) return 0;
    memcpy(p, pw, pwlen); p[pwlen] = 0;
    glow_gil_release();
    int ok = PKCS5_PBKDF2_HMAC(p, (int)pwlen, (const unsigned char*)salt, (int)saltlen, (int)iter, EVP_sha256(), 32, out) == 1;
    glow_gil_acquire();
    OPENSSL_cleanse(p, pwlen);
    free(p);
    return ok;
}

static Value crypto_password_hash(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) {
        pending_exception = value_string_copy("crypto.password_hash: the password must be a string");
        has_exception = 1;
        return value_none();
    }
    unsigned char raw[12], dk[32];
    char salt[17];
    if (RAND_bytes(raw, sizeof(raw)) != 1) {
        pending_exception = value_string_copy("crypto.password_hash: the secure random source failed");
        has_exception = 1;
        return value_none();
    }
    int saltlen = EVP_EncodeBlock((unsigned char*)salt, raw, sizeof(raw));
    if (saltlen <= 0 || !pw_derive(AS_STRING(args[0]), rope_length(args[0]), salt, (size_t)saltlen, PW_ITERATIONS, dk)) {
        pending_exception = value_string_copy("crypto.password_hash: hashing failed");
        has_exception = 1;
        return value_none();
    }
    char h64[48], out[128];
    EVP_EncodeBlock((unsigned char*)h64, dk, 32);
    snprintf(out, sizeof(out), "pbkdf2_sha256$%d$%s$%s", PW_ITERATIONS, salt, h64);
    OPENSSL_cleanse(dk, sizeof(dk));
    return value_string_copy(out);
}

static Value crypto_password_check(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_STRING) return value_bool(0);
    const char *stored = AS_STRING(args[1]);
    char salt[128], h64[128];
    long iter = 0;
    /* Anything not in the expected form simply does not match. */
    if (rope_length(args[1]) > 300 || crypto_has_nul(args[1]) ||
        strncmp(stored, "pbkdf2_sha256$", 14) != 0) return value_bool(0);
    if (sscanf(stored + 14, "%ld$%127[^$]$%127s", &iter, salt, h64) != 3 || iter < 1 || iter > 10000000) return value_bool(0);
    unsigned char dk[32];
    if (!pw_derive(AS_STRING(args[0]), rope_length(args[0]), salt, strlen(salt), iter, dk)) return value_bool(0);
    char mine[48];
    EVP_EncodeBlock((unsigned char*)mine, dk, 32);
    OPENSSL_cleanse(dk, sizeof(dk));
    return value_bool(strlen(h64) == strlen(mine) && CRYPTO_memcmp(h64, mine, strlen(mine)) == 0);
}

/* crypto.uuid4(): a random (version 4) UUID. */
static Value crypto_uuid4(int argc, Value *args) {
    (void)argc; (void)args;
    unsigned char b[16];
    if (RAND_bytes(b, 16) != 1) {
        pending_exception = value_string_copy("crypto.uuid4: the secure random source failed");
        has_exception = 1;
        return value_none();
    }
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);
    char out[37];
    snprintf(out, sizeof(out), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return value_string_copy(out);
}

/* crypto.blake3(text): the 256-bit BLAKE3 hash as 64 hex digits. (This used
   to be a 64-bit FNV-style hash under the BLAKE3 name.) */
extern void glow_blake3(const void *input, size_t len, uint8_t *out, size_t out_len);
static Value native_crypto_blake_fast(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_none();
    uint8_t digest[32];
    glow_blake3(AS_STRING(args[0]), rope_length(args[0]), digest, sizeof(digest));
    char out[65];
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", digest[i]);
    return value_string_copy(out);
}

static Value native_tensor_dequant_int4(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_OBJECT || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    PackedArray *src = AS_PACKED_ARRAY(args[0]);
    int sz = src->size * 2;
    PackedArray *pa = packed_array_new(PACKED_FLOAT64, sz);
    if (pa->data && sz > 0 && src->data) {
        double *out = (double*)pa->data;
        /* Each element holds one byte (0-255) packing two 4-bit weights; the
           tensor stores doubles or int64s, not raw bytes. */
        for (int i = 0; i < src->size; i++) {
            uint8_t b = src->type == PACKED_FLOAT64 ? (uint8_t)(int64_t)((double*)src->data)[i]
                                                     : (uint8_t)((int64_t*)src->data)[i];
            out[i * 2] = (double)(b & 0x0F) - 8.0;
            out[i * 2 + 1] = (double)((b >> 4) & 0x0F) - 8.0;
        }
    }
    return value_packed(pa);
}

static Value native_fast_json_scan(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_none();
    const char *json = AS_STRING(args[0]);
    const char *k_start = strchr(json, '"');
    if (!k_start) return value_none();
    const char *k_end = strchr(k_start + 1, '"');
    if (!k_end) return value_none();
    int k_len = k_end - (k_start + 1);
    char key[128];
    if (k_len >= 128) k_len = 127;
    memcpy(key, k_start + 1, k_len);
    key[k_len] = '\0';
    const char *colon = strchr(k_end, ':');
    if (!colon) return value_none();
    const char *v_start = colon + 1;
    while (*v_start == ' ' || *v_start == '\t' || *v_start == '\n' || *v_start == '\r') v_start++;
    /* Only the first value: a quoted string without its quotes, otherwise
       the text up to the next ',' or '}'. */
    int v_len;
    if (*v_start == '"') {
        const char *e = v_start + 1;
        while (*e && *e != '"') { if (*e == '\\' && e[1]) e++; e++; }
        v_start++;
        v_len = (int)(e - v_start);
    } else {
        const char *e = v_start;
        while (*e && *e != ',' && *e != '}') e++;
        while (e > v_start && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) e--;
        v_len = (int)(e - v_start);
    }
    char val[128];
    if (v_len >= 128) v_len = 127;
    memcpy(val, v_start, v_len);
    val[v_len] = '\0';
    Dict *d = dict_new(2);
    dict_set(d, "key", value_string_copy(key));
    dict_set(d, "val", value_string_copy(val));
    return value_dict(d);
}

/* Waits up to ms for socket s to be readable, or writable when for_write.
   1: ready (or failed: the caller reads the error), 0: timed out, -1: failed.
   POSIX select() takes a bit mask that ends at FD_SETSIZE (1024), so FD_SET
   on a higher descriptor writes past it: a busy server has those. Windows'
   fd_set is a list of sockets without that limit, and its WSAPoll misses a
   failed connect before Windows 10 2004, so Windows keeps select(). */
#ifdef _WIN32
static int sock_wait(SOCKET s, int for_write, double ms) {
    fd_set ready, failed;
    FD_ZERO(&ready); FD_SET(s, &ready);
    FD_ZERO(&failed); FD_SET(s, &failed);
    struct timeval tv;
    tv.tv_sec = (long)(ms / 1000);
    tv.tv_usec = (long)((ms - (double)tv.tv_sec * 1000) * 1000);
    int r = select(0, for_write ? NULL : &ready, for_write ? &ready : NULL, &failed, &tv);
    if (r <= 0) return r;
    return FD_ISSET(s, &ready) ? 1 : -1;
}
#else
static int sock_wait(int s, int for_write, double ms) {
    struct pollfd p = { s, (short)(for_write ? POLLOUT : POLLIN), 0 };
    int r;
    double end = glow_monotonic_s() + ms / 1000;
    for (;;) {
        double left = (end - glow_monotonic_s()) * 1000;
        r = poll(&p, 1, left <= 0 ? 0 : left >= INT_MAX ? INT_MAX : (int)ceil(left));
        if (r >= 0 || errno != EINTR) break;
    }
    if (r <= 0) return r;
    return (p.revents & POLLNVAL) ? -1 : 1;
}
#endif

/* net_fast.poll_fast(socket, timeout_ms): true when the socket has data (or
   a connection) waiting, waiting up to timeout_ms (default 0). It used to
   return true without looking at anything. */
static Value native_net_poll_fast(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT || AS_INT(args[0]) < 0) return value_bool(0);
    double ms = argc >= 2 ? val_to_double(args[1]) : 0;
    if (!(ms > 0)) ms = 0;
    glow_gil_release();
    int r = sock_wait(AS_INT(args[0]), 0, ms);
    glow_gil_acquire();
    return value_bool(r > 0);
}

static Value native_media_png_dims(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_OBJECT || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    PackedArray *pa = AS_PACKED_ARRAY(args[0]);
    if (pa->size < 24 || !pa->data) return value_none();
    uint8_t b[24];
    if (pa->type == PACKED_FLOAT64) {
        double *db = (double*)pa->data;
        for (int i=0; i<24; i++) b[i] = (uint8_t)db[i];
    } else {
        memcpy(b, pa->data, 24);
    }
    if (b[0] != 0x89 || b[1] != 0x50 || b[2] != 0x4E || b[3] != 0x47) return value_none();
    uint32_t w = ((uint32_t)b[16] << 24) | ((uint32_t)b[17] << 16) | ((uint32_t)b[18] << 8) | b[19];
    uint32_t h = ((uint32_t)b[20] << 24) | ((uint32_t)b[21] << 16) | ((uint32_t)b[22] << 8) | b[23];
    Dict *d = dict_new(2);
    dict_set(d, "width", value_float(w));
    dict_set(d, "height", value_float(h));
    return value_dict(d);
}



/* ---- JSON (RFC 8259) ----
   stringify escapes strings and writes non-finite numbers and values JSON
   has no form for (functions, instances) as null. parse is strict: invalid
   input raises an error naming the line and column. Integers stay exact
   (big ones become big-ints); nesting deeper than JSON_MAX_DEPTH is refused,
   which also stops stringify on a list that contains itself. */
#define JSON_MAX_DEPTH 1000

typedef struct { char *p; size_t n, cap; int failed; } JsonBuf;

static void jb_add(JsonBuf *b, const char *s, size_t n) {
    if (b->failed) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n + 1) cap *= 2;
        char *more = realloc(b->p, cap);
        if (!more) { glow_no_memory(); b->failed = 1; return; }
        b->p = more;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}
static void jb_str(JsonBuf *b, const char *s) { jb_add(b, s, strlen(s)); }

static void json_write_string(JsonBuf *b, const char *s, size_t n) {
    jb_add(b, "\"", 1);
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        const char *esc = NULL;
        char u[8];
        switch (c) {
            case '"': esc = "\\\""; break;
            case '\\': esc = "\\\\"; break;
            case '\n': esc = "\\n"; break;
            case '\r': esc = "\\r"; break;
            case '\t': esc = "\\t"; break;
            case '\b': esc = "\\b"; break;
            case '\f': esc = "\\f"; break;
            default:
                if (c < 0x20) { snprintf(u, sizeof(u), "\\u%04x", c); esc = u; }
        }
        if (esc) {
            if (run) jb_add(b, s + i - run, run);
            run = 0;
            jb_str(b, esc);
        } else run++;
    }
    if (run) jb_add(b, s + n - run, run);
    jb_add(b, "\"", 1);
}

static void json_write(Value v, JsonBuf *b, int depth) {
    if (depth > JSON_MAX_DEPTH) { b->failed = 1; return; }
    if (is_buffer(v)) v = glow_buffer_to_list(1, &v);
    if (IS_FLOAT_BITS(v)) {
        double d = AS_FLOAT(v);
        if (isnan(d) || isinf(d)) { jb_str(b, "null"); return; }
        char tmp[64]; format_double(tmp, sizeof(tmp), d); jb_str(b, tmp); return;
    }
    if (is_bigint(v)) { char *s = bigint_to_new_string(AS_BIGINT(v)); jb_str(b, s); free(s); return; }
    uint64_t type = (v & MASK_TYPE) >> 48;
    if (type == VAL_INT) {
        char tmp[GLOW_INT_TEXT]; jb_add(b, tmp, (size_t)glow_int_to_text(AS_INT(v), tmp));
    } else if (type == VAL_BOOL) {
        jb_str(b, AS_BOOL(v) ? "true" : "false");
    } else if (type == VAL_STRING && (v & MASK_PAYLOAD)) {
        json_write_string(b, AS_STRING(v), rope_length(v));
    } else if (type == VAL_LIST) {
        List *l = AS_LIST(v);
        jb_add(b, "[", 1);
        for (int i = 0; i < l->size && !b->failed; i++) {
            if (i) jb_add(b, ", ", 2);
            json_write(l->items[i], b, depth + 1);
        }
        jb_add(b, "]", 1);
    } else if (type == VAL_DICT) {
        Dict *d = AS_DICT(v);
        int printed = 0;
        jb_add(b, "{", 1);
        for (int i = 0; i < d->capacity && !b->failed; i++) {
            if (GET_TYPE(d->keys[i]) == VAL_NONE) continue;
            if (printed++) jb_add(b, ", ", 2);
            json_write_string(b, DICT_KEY_TEXT(d->keys[i]), rope_length(d->keys[i]));
            jb_add(b, ": ", 2);
            json_write(d->values[i], b, depth + 1);
        }
        jb_add(b, "}", 1);
    } else {
        jb_str(b, "null");
    }
}

/* keys: the key strings this document used so far (open addressing by
   key_hash), so rows with the same field names share them. They need no
   rooting: each is in a dict of the document being built. */
typedef struct { const char *start, *p, *end; const char *err; int depth; Value *keys; uint32_t keys_cap, keys_len; } JsonIn;

/* The key string with the len bytes at s, from this document's keys. */
static Value json_key(JsonIn *in, const char *s, size_t len) {
    uint32_t h = glow_key_hash(s, len);
    if ((in->keys_len + 1) * 2 > in->keys_cap) {
        uint32_t ncap = in->keys_cap ? in->keys_cap * 2 : 64;
        Value *nk = calloc(ncap, sizeof(Value));
        if (!nk) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
        for (uint32_t i = 0; i < in->keys_cap; i++) {
            if (!in->keys[i]) continue;
            uint32_t j = ((GCString*)(uintptr_t)(in->keys[i] & MASK_PAYLOAD))->key_hash & (ncap - 1);
            while (nk[j]) j = (j + 1) & (ncap - 1);
            nk[j] = in->keys[i];
        }
        free(in->keys);
        in->keys = nk; in->keys_cap = ncap;
    }
    uint32_t j = h & (in->keys_cap - 1);
    while (in->keys[j]) {
        GCString *g = (GCString*)(uintptr_t)(in->keys[j] & MASK_PAYLOAD);
        if (g->key_hash == h && (size_t)g->size == len && memcmp(g->chars, s, len) == 0) return in->keys[j];
        j = (j + 1) & (in->keys_cap - 1);
    }
    const char *name = intern_find(s, len, h);
    Value k = name ? jit_const_string(name) : value_string_copy_len(s, len);
    ((GCString*)(uintptr_t)(k & MASK_PAYLOAD))->key_hash = h;
    in->keys[j] = k;
    in->keys_len++;
    return k;
}

static void json_ws(JsonIn *in) {
    while (in->p < in->end && (*in->p == ' ' || *in->p == '\t' || *in->p == '\n' || *in->p == '\r')) in->p++;
}

static int json_hex4(const char *p, const char *end, unsigned *out) {
    if (end - p < 4) return 0;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

static void json_utf8(JsonBuf *b, unsigned cp) {
    char u[4];
    if (cp < 0x80) { u[0] = (char)cp; jb_add(b, u, 1); }
    else if (cp < 0x800) { u[0] = (char)(0xC0 | (cp >> 6)); u[1] = (char)(0x80 | (cp & 0x3F)); jb_add(b, u, 2); }
    else if (cp < 0x10000) { u[0] = (char)(0xE0 | (cp >> 12)); u[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); u[2] = (char)(0x80 | (cp & 0x3F)); jb_add(b, u, 3); }
    else { u[0] = (char)(0xF0 | (cp >> 18)); u[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); u[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); u[3] = (char)(0x80 | (cp & 0x3F)); jb_add(b, u, 4); }
}

/* Read a string (in->p at the opening quote) into b. */
static int json_read_string(JsonIn *in, JsonBuf *b) {
    in->p++;
    b->n = 0;
    jb_add(b, "", 0);
    for (;;) {
        const char *s = in->p;
        while (in->p < in->end && *in->p != '"' && *in->p != '\\') in->p++;
        jb_add(b, s, (size_t)(in->p - s));
        if (in->p >= in->end) { in->err = "unterminated string"; return 0; }
        if (*in->p == '"') { in->p++; return 1; }
        in->p++;
        if (in->p >= in->end) { in->err = "unterminated string"; return 0; }
        char c = *in->p++;
        switch (c) {
            case '"': jb_add(b, "\"", 1); break;
            case '\\': jb_add(b, "\\", 1); break;
            case '/': jb_add(b, "/", 1); break;
            case 'b': jb_add(b, "\b", 1); break;
            case 'f': jb_add(b, "\f", 1); break;
            case 'n': jb_add(b, "\n", 1); break;
            case 'r': jb_add(b, "\r", 1); break;
            case 't': jb_add(b, "\t", 1); break;
            case 'u': {
                unsigned cp;
                if (!json_hex4(in->p, in->end, &cp)) { in->p--; in->err = "bad \\u escape"; return 0; }
                in->p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    unsigned lo;
                    if (in->end - in->p >= 6 && in->p[0] == '\\' && in->p[1] == 'u' && json_hex4(in->p + 2, in->end, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        in->p += 6;
                    } else cp = 0xFFFD;
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
                json_utf8(b, cp);
                break;
            }
            default: in->p -= 2; in->err = "bad escape in string"; return 0;
        }
    }
}

static Value json_read_value(JsonIn *in, JsonBuf *tmp);

static Value json_read_number(JsonIn *in) {
    const char *s = in->p;
    int is_int = 1;
    /* The integer part is added up as it is scanned, so a plain int needs
       no copy and no second pass through strtoll. */
    int neg = in->p < in->end && *in->p == '-';
    if (neg) in->p++;
    if (in->p >= in->end || !isdigit((unsigned char)*in->p)) { in->err = "bad number"; return value_none(); }
    uint64_t mag = 0;
    const char *digits = in->p;
    if (*in->p == '0') in->p++;
    else while (in->p < in->end && isdigit((unsigned char)*in->p)) mag = mag * 10 + (uint64_t)(*in->p++ - '0');
    if (in->p < in->end && *in->p == '.') {
        is_int = 0; in->p++;
        if (in->p >= in->end || !isdigit((unsigned char)*in->p)) { in->err = "bad number"; return value_none(); }
        while (in->p < in->end && isdigit((unsigned char)*in->p)) in->p++;
    }
    if (in->p < in->end && (*in->p == 'e' || *in->p == 'E')) {
        is_int = 0; in->p++;
        if (in->p < in->end && (*in->p == '+' || *in->p == '-')) in->p++;
        if (in->p >= in->end || !isdigit((unsigned char)*in->p)) { in->err = "bad number"; return value_none(); }
        while (in->p < in->end && isdigit((unsigned char)*in->p)) in->p++;
    }
    /* Up to 18 digits fit in an int64_t; longer ints become big ints below. */
    if (is_int && in->p - digits <= 18) {
        int64_t i = neg ? -(int64_t)mag : (int64_t)mag;
        if (fits_int48(i)) return value_int(i);
        if (i >= -INT53_MAX && i <= INT53_MAX) return value_float((double)i);
        return value_bigint(bigint_from_int64(i));
    }
    size_t n = (size_t)(in->p - s);
    char buf[64], *num = n < sizeof(buf) ? buf : malloc(n + 1);
    memcpy(num, s, n);
    num[n] = '\0';
    Value v;
    if (is_int) {
        v = value_bigint(bigint_from_string(num));
    } else {
        v = value_from_double(strtod(num, NULL));
    }
    if (num != buf) free(num);
    return v;
}

static Value json_read_value(JsonIn *in, JsonBuf *tmp) {
    json_ws(in);
    if (in->p >= in->end) { in->err = "unexpected end of input"; return value_none(); }
    if (has_exception) { in->err = "out of memory"; return value_none(); }   /* from the value before */
    char c = *in->p;
    if (c == '{' || c == '[') {
        if (++in->depth > JSON_MAX_DEPTH) { in->err = "nested too deeply"; return value_none(); }
        in->p++;
        json_ws(in);
        Value out;
        if (c == '{') {
            Dict *d = dict_new(8);
            out = value_dict(d);
            if (in->p < in->end && *in->p == '}') { in->p++; in->depth--; return out; }
            for (;;) {
                json_ws(in);
                if (in->p >= in->end || *in->p != '"') { in->err = "expected a string key"; return value_none(); }
                if (!json_read_string(in, tmp)) return value_none();
                /* The key goes in at once, so the dict keeps it alive (the
                   key memo does not), and tmp is free for the value. */
                Value key = json_key(in, tmp->p, tmp->n);
                dict_set_v(d, key, value_none());
                json_ws(in);
                if (in->p >= in->end || *in->p != ':') { in->err = "expected ':'"; return value_none(); }
                in->p++;
                Value item = json_read_value(in, tmp);
                if (in->err) return value_none();
                dict_set_v(d, key, item);
                json_ws(in);
                if (in->p < in->end && *in->p == ',') { in->p++; continue; }
                if (in->p < in->end && *in->p == '}') { in->p++; break; }
                in->err = "expected ',' or '}'";
                return value_none();
            }
        } else {
            List *l = list_new(8);
            out = value_list(l);
            if (in->p < in->end && *in->p == ']') { in->p++; in->depth--; return out; }
            for (;;) {
                Value item = json_read_value(in, tmp);
                if (in->err) return value_none();
                list_push(l, item);
                json_ws(in);
                if (in->p < in->end && *in->p == ',') { in->p++; continue; }
                if (in->p < in->end && *in->p == ']') { in->p++; break; }
                in->err = "expected ',' or ']'";
                return value_none();
            }
        }
        in->depth--;
        return out;
    }
    if (c == '"') {
        if (!json_read_string(in, tmp)) return value_none();
        return value_string_copy_len(tmp->p, tmp->n);
    }
    if (c == '-' || isdigit((unsigned char)c)) return json_read_number(in);
    if (in->end - in->p >= 4 && !memcmp(in->p, "true", 4)) { in->p += 4; return value_bool(1); }
    if (in->end - in->p >= 5 && !memcmp(in->p, "false", 5)) { in->p += 5; return value_bool(0); }
    if (in->end - in->p >= 4 && !memcmp(in->p, "null", 4)) { in->p += 4; return value_none(); }
    in->err = "unexpected character";
    return value_none();
}

static Value json_error(const char *msg) {
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

static Value native_json_parse(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT) { argc--; args++; }
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING || !(args[0] & MASK_PAYLOAD)) return json_error("json.parse: expected a string");
    JsonIn in;
    in.start = in.p = AS_STRING(args[0]);
    in.end = in.start + rope_length(args[0]);
    in.err = NULL;
    in.depth = 0;
    in.keys = NULL; in.keys_cap = in.keys_len = 0;
    /* Skip a UTF-8 byte-order mark. */
    if (in.end - in.p >= 3 && (unsigned char)in.p[0] == 0xEF && (unsigned char)in.p[1] == 0xBB && (unsigned char)in.p[2] == 0xBF) in.p += 3;
    JsonBuf tmp = { 0 };
    Value v = json_read_value(&in, &tmp);
    if (!in.err) { json_ws(&in); if (in.p < in.end) in.err = "unexpected text after the JSON value"; }
    free(tmp.p);
    free(in.keys);
    if (has_exception) return value_none();   /* no memory */
    if (in.err) {
        int line = 1, col = 1;
        for (const char *q = in.start; q < in.p; q++) { if (*q == '\n') { line++; col = 1; } else col++; }
        char msg[160];
        snprintf(msg, sizeof(msg), "json.parse: %s at line %d column %d", in.err, line, col);
        return json_error(msg);
    }
    return v;
}

static Value native_json_stringify(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT) { argc--; args++; }
    if (argc < 1) return json_error("json.stringify: expected a value");
    JsonBuf b = { 0 };
    jb_add(&b, "", 0);
    json_write(args[0], &b, 0);
    if (has_exception) { free(b.p); return value_none(); }   /* no memory */
    if (b.failed) { free(b.p); return json_error("json.stringify: nested too deeply (does a list or dict contain itself?)"); }
    Value res = value_string_copy_len(b.p, b.n);
    free(b.p);
    return res;
}

Value native_dict_has(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_DICT) return value_bool(0);
    /* A key whose value is none (JSON null) is still in the dict. */
    return glow_in(args[1], args[0]);
}

Value native_dict_keys(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_DICT) {
        return value_none();
    }
    Dict *d = AS_DICT(args[0]);
    List *l = list_new(d->size);
    for (int i = 0; i < d->capacity; i++) {
        if (GET_TYPE(d->keys[i]) != VAL_NONE) {
            list_push(l, d->keys[i]);
        }
    }
    return value_list(l);
}

Value native_dict_values(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_DICT) {
        return value_none();
    }
    Dict *d = AS_DICT(args[0]);
    List *l = list_new(d->size);
    for (int i = 0; i < d->capacity; i++) {
        if (GET_TYPE(d->keys[i]) != VAL_NONE) {
            list_push(l, d->values[i]);
        }
    }
    return value_list(l);
}

Value native_dict_remove(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_DICT) return value_none();
    DictKey key;
    if (!glow_dict_key(args[1], &key)) return value_none();
    Value val = value_none();
    dict_remove_h(AS_DICT(args[0]), key.text, key.len, key.hash, &val);
    free(key.owned);
    return val;
}

Value native_dict_merge(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_DICT || GET_TYPE(args[1]) != VAL_DICT) {
        return value_none();
    }
    Dict *d1 = AS_DICT(args[0]);
    Dict *d2 = AS_DICT(args[1]);
    for (int i = 0; i < d2->capacity; i++) {
        if (GET_TYPE(d2->keys[i]) != VAL_NONE) {
            dict_set_v(d1, d2->keys[i], d2->values[i]);
        }
    }
    return value_dict(d1);
}

Value native_str_contains(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_STRING) {
        return value_bool(0);
    }
    return value_bool(glow_text_find(args[0], args[1], 0) >= 0);
}

/* text.find(x, start): the position of the first x at or after start (0, or
   from the end when negative), or -1. */
Value native_str_find(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_STRING) {
        return value_int(-1);
    }
    size_t from = 0;
    if (argc > 2 && GET_TYPE(args[2]) != VAL_NONE) {
        int64_t start, len = glow_str_len(args[0]);
        if (!index_value(args[2], &start)) { index_error("find() start must be a whole number", 0, 0); return value_none(); }
        if (start > len) return value_int(-1);
        if (start < 0) start += len;
        from = glow_str_byte_offset(args[0], start);
    }
    int64_t at = glow_text_find(args[0], args[1], from);
    return value_int(at < 0 ? -1 : glow_str_char_index(args[0], (size_t)at));
}

/* text.slice(start, end): characters start..end-1; negative indexes count
   from the end, and both are clamped to the string. */
Value native_str_slice(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING) {
        return value_none();
    }
    int64_t len = glow_str_len(args[0]);

    int64_t start = 0;
    if (GET_TYPE(args[1]) == VAL_INT) {
        start = AS_INT(args[1]);
    } else if (GET_TYPE(args[1]) == VAL_FLOAT) {
        start = (int64_t)AS_FLOAT(args[1]);
    }
    if (start < 0) {
        start = len + start;
        if (start < 0) start = 0;
    }
    if (start > len) start = len;

    int64_t end = len;
    if (argc >= 3 && GET_TYPE(args[2]) != VAL_NONE) {
        if (GET_TYPE(args[2]) == VAL_INT) {
            end = AS_INT(args[2]);
        } else if (GET_TYPE(args[2]) == VAL_FLOAT) {
            end = (int64_t)AS_FLOAT(args[2]);
        }
        if (end < 0) {
            end = len + end;
            if (end < 0) end = 0;
        }
        if (end > len) end = len;
    }

    if (start >= end) {
        return value_string_copy("");
    }
    size_t a = glow_str_byte_offset(args[0], start);
    size_t b = glow_str_byte_offset(args[0], end);
    return value_string_copy_len(AS_STRING(args[0]) + a, b - a);
}

/* The parts split() has found. The first LIST_INLINE_MAX wait here, on the C
   stack where the collector sees them, so that a short text's list is made
   once, as one object, instead of growing into a malloc'd array. */
typedef struct { Value first[LIST_INLINE_MAX]; int n; List *l; } Parts;

static inline List *parts_list(Parts *p, int want) {
    /* The room that growing would have given, so that a push after split()
       still fits. The compiler builds list_new(0) in place, which keeps small
       results fast. */
    List *l = want <= LIST_INLINE_CAP ? list_new(0) : list_new(want <= 8 ? 8 : want <= 16 ? 16 : 32);
    for (int i = 0; i < p->n; i++) l->items[i] = p->first[i];   /* new, so young: no write barrier */
    l->size = p->n;
    return l;
}

static inline void parts_add(Parts *p, Value v) {
    if (p->n < LIST_INLINE_MAX) { p->first[p->n++] = v; return; }
    if (!p->l) p->l = parts_list(p, p->n + 1);
    list_push(p->l, v);
}

Value native_str_split(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) {
        return value_none();
    }
    const char *s = AS_STRING(args[0]);
    const char *delim;
    Parts parts;
    parts.n = 0; parts.l = NULL;
    if (argc >= 2 && GET_TYPE(args[1]) == VAL_STRING) {
        delim = AS_STRING(args[1]);
    } else if (argc >= 2 && GET_TYPE(args[1]) != VAL_NONE) {
        pending_exception = value_string_copy("split(separator): the separator must be text");
        has_exception = 1;
        return value_none();
    } else {
        /* No separator: the words, split at any run of spaces, tabs and
           new lines, with none empty ("  a  b " -> [a, b]). */
        size_t n = rope_length(args[0]), i = 0;
        while (i < n) {
            while (i < n && isspace((unsigned char)s[i])) i++;
            size_t start = i;
            while (i < n && !isspace((unsigned char)s[i])) i++;
            if (i > start) parts_add(&parts, value_string_copy_len(s + start, i - start));
        }
        return value_list(parts.l ? parts.l : parts_list(&parts, parts.n));
    }

    size_t delim_len = rope_length(args[1]), len = rope_length(args[0]);
    if (delim_len == 0) {
        List *l = list_new(0);
        for (size_t i = 0; i < len; ) {
            size_t next = glow_utf8_step(s, i, len);
            list_push(l, value_char(s + i, next - i));
            i = next;
        }
        return value_list(l);
    }

    /* Pieces of an ASCII string are ASCII: count them now, for free. */
    int ascii = glow_str_flat_ascii(args[0]) != 0;   /* counted once, then cached */
    const char *current = s, *end = s + len;
    int plain = strlen(delim) == delim_len;
    for (;;) {
        const char *next;
        if (delim_len == 1) next = memchr(current, delim[0], (size_t)(end - current));
        else {
            /* strstr is faster, but stops at a zero byte: with no more found,
               look whether it saw the rest. */
            next = plain ? strstr(current, delim) : NULL;
            if (!next && !(plain && current + strlen(current) == end)) next = glow_find_bytes(current, end, delim, delim_len);
        }
        if (!next) break;
        size_t part_len = next - current;
        Value piece = value_string_copy_len(current, part_len);
        if (ascii) glow_str_mark_ascii(piece);
        parts_add(&parts, piece);
        current = next + delim_len;
    }
    Value last = value_string_copy_len(current, (size_t)(end - current));
    if (ascii) glow_str_mark_ascii(last);
    parts_add(&parts, last);
    return value_list(parts.l ? parts.l : parts_list(&parts, parts.n));
}

/* ---- HTTP client: http.request(method, url, options) ----
 *
 * options: headers (dict), body (string), timeout (seconds, default 30),
 * follow_redirects (default true), max_redirects (default 10) and verify
 * (default true: check the server's TLS certificate and host name).
 * Returns {status, body, headers, url}; a network, TLS or protocol
 * failure raises an error saying what went wrong.
 *
 * HTTPS uses OpenSSL with SNI and certificate verification. Trusted roots
 * come from the Windows certificate store on Windows and from the system
 * CA bundle elsewhere. Bodies sent with chunked transfer encoding are
 * decoded; redirects (301, 302, 303, 307, 308) are followed.
 */
#ifdef _WIN32
#include <wincrypt.h>
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
typedef SOCKET http_sock_t;
#define HTTP_BAD_SOCK INVALID_SOCKET
#define http_closesock closesocket
#else
#include <fcntl.h>
#include <errno.h>
typedef int http_sock_t;
#define HTTP_BAD_SOCK (-1)
#define http_closesock close
#endif

typedef struct { char *p; size_t n, cap; } HttpBuf;
static void hb_add(HttpBuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = glow_must(realloc(b->p, b->cap)); }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

typedef struct {
    int ssl;
    char host[256];
    int port;
    char *path;          /* includes the query; malloc'd */
} HttpUrl;

/* Splits http(s)://host[:port][/path?query]; returns an error or NULL. */
static const char *http_parse_url(const char *url, HttpUrl *u) {
    memset(u, 0, sizeof(*u));
    for (const unsigned char *c = (const unsigned char *)url; *c; c++)
        if (*c < 0x20 || *c == 0x7f) return "the URL contains a control character";   /* a line break would start a header */
    const char *p;
    if (strncmp(url, "https://", 8) == 0) { u->ssl = 1; p = url + 8; u->port = 443; }
    else if (strncmp(url, "http://", 7) == 0) { p = url + 7; u->port = 80; }
    else return "the URL must start with http:// or https://";
    const char *host_end;
    if (*p == '[') {   /* [IPv6] */
        const char *close_br = strchr(p, ']');
        if (!close_br) return "bad IPv6 address in the URL";
        size_t n = (size_t)(close_br - p - 1);
        if (n >= sizeof(u->host)) return "host name too long";
        memcpy(u->host, p + 1, n); u->host[n] = '\0';
        host_end = close_br + 1;
    } else {
        host_end = p;
        while (*host_end && *host_end != ':' && *host_end != '/' && *host_end != '?' && *host_end != '#') host_end++;
        size_t n = (size_t)(host_end - p);
        if (n == 0) return "the URL has no host";
        if (n >= sizeof(u->host)) return "host name too long";
        memcpy(u->host, p, n); u->host[n] = '\0';
    }
    p = host_end;
    if (*p == ':') {
        p++;
        long port = strtol(p, (char**)&p, 10);
        if (port <= 0 || port > 65535) return "bad port in the URL";
        u->port = (int)port;
    }
    if (*p && !strchr("/?#", *p)) return "the URL has something other than a path after the host";
    const char *path_end = strchr(p, '#');
    size_t plen = path_end ? (size_t)(path_end - p) : strlen(p);
    int need_slash = plen == 0 || p[0] != '/';
    char *to = u->path = glow_must(malloc(plen * 3 + 2));
    if (need_slash) *to++ = '/';
    for (size_t i = 0; i < plen; i++) {   /* a space would end the path in the request line */
        if (p[i] == ' ') { memcpy(to, "%20", 3); to += 3; }
        else *to++ = p[i];
    }
    *to = '\0';
    return NULL;
}

/* Takes the headers that prove who the caller is out of h: they are for the
   server the caller named, not for another one it redirects to. */
static void http_drop_credentials(HttpBuf *h) {
    static const char *const names[] = {"Authorization:", "Cookie:", "Proxy-Authorization:"};
    size_t kept = 0;
    for (size_t at = 0; at < h->n; ) {
        size_t len = (size_t)(strstr(h->p + at, "\r\n") + 2 - (h->p + at));
        int secret = 0;
        for (int i = 0; i < 3; i++) secret |= strncasecmp(h->p + at, names[i], strlen(names[i])) == 0;
        if (!secret) { memmove(h->p + kept, h->p + at, len); kept += len; }
        at += len;
    }
    h->n = kept;
    h->p[kept] = '\0';
}

/* The URL a Location header points to, made absolute against base. */
static char *http_resolve_location(const HttpUrl *base, const char *loc) {
    if (strncmp(loc, "http://", 7) == 0 || strncmp(loc, "https://", 8) == 0) return strdup(loc);
    size_t n = strlen(base->host) + strlen(loc) + strlen(base->path) + 32;
    char *out = glow_must(malloc(n));
    const char *scheme = base->ssl ? "https" : "http";
    int default_port = base->port == (base->ssl ? 443 : 80);
    char hostport[300];
    if (strchr(base->host, ':')) snprintf(hostport, sizeof(hostport), "[%s]", base->host);
    else snprintf(hostport, sizeof(hostport), "%s", base->host);
    if (!default_port) { size_t l = strlen(hostport); snprintf(hostport + l, sizeof(hostport) - l, ":%d", base->port); }
    if (strncmp(loc, "//", 2) == 0) snprintf(out, n, "%s:%s", scheme, loc);
    else if (loc[0] == '/') snprintf(out, n, "%s://%s%s", scheme, hostport, loc);
    else {
        /* Relative to the directory of the current path. */
        const char *q = strchr(base->path, '?');
        size_t dir = q ? (size_t)(q - base->path) : strlen(base->path);
        while (dir > 0 && base->path[dir - 1] != '/') dir--;
        snprintf(out, n, "%s://%s%.*s%s", scheme, hostport, (int)dir, base->path, loc);
    }
    return out;
}


static void http_set_timeouts(http_sock_t s, double seconds) {
#ifdef _WIN32
    DWORD ms = (DWORD)(seconds * 1000);   /* Windows takes milliseconds, not a timeval */
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&ms, sizeof(ms));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&ms, sizeof(ms));
#else
    struct timeval tv;
    tv.tv_sec = (long)seconds;
    tv.tv_usec = (long)((seconds - (double)tv.tv_sec) * 1e6);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

/* The name the server's certificate must carry: an IP address when host is
   one, else a DNS name. */
int glow_tls_expect_host(SSL *ssl, const char *host) {
    X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
    if (X509_VERIFY_PARAM_set1_ip_asc(param, host)) return 1;
    return X509_VERIFY_PARAM_set1_host(param, host, 0);
}

/* Connects to host:port within `seconds`, trying each address. */
static http_sock_t http_connect(const char *host, int port, double seconds, char *err, size_t errsz) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    int rc = getaddrinfo(host, portstr, &hints, &res);
    if (rc != 0 || !res) { snprintf(err, errsz, "cannot resolve host %s", host); return HTTP_BAD_SOCK; }
    http_sock_t s = HTTP_BAD_SOCK;
    int timed_out = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == HTTP_BAD_SOCK) continue;
        /* Non-blocking connect, so the timeout applies to connecting too. */
#ifdef _WIN32
        u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
#else
        int fl = fcntl(s, F_GETFL, 0); fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
        int c = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
        int ok = c == 0;
        /* Only a connect still under way is worth waiting for. One that
           failed at once (refused by a firewall or Landlock, no route)
           stores no SO_ERROR, so waiting would report it as connected. */
#ifdef _WIN32
        int pending = !ok && WSAGetLastError() == WSAEWOULDBLOCK;
#else
        int pending = !ok && errno == EINPROGRESS;
#endif
        if (pending) {
            int sel = sock_wait(s, 1, seconds * 1000);
            if (sel == 0) timed_out = 1;
            if (sel > 0) {
                int soerr = 0;
                socklen_t len = sizeof(soerr);
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soerr, &len);
                ok = soerr == 0;
            }
        }
        if (ok) {
#ifdef _WIN32
            u_long b = 0; ioctlsocket(s, FIONBIO, &b);
#else
            fcntl(s, F_SETFL, fl);
#endif
            http_set_timeouts(s, seconds);
            break;
        }
        http_closesock(s);
        s = HTTP_BAD_SOCK;
    }
    freeaddrinfo(res);
    if (s == HTTP_BAD_SOCK) snprintf(err, errsz, timed_out ? "connecting to %s:%d timed out" : "cannot connect to %s:%d", host, port);
    return s;
}

/* ---- tcp: plain and verified TLS connections ----
   tcp.connect(host, port, seconds) opens a connection, a value of type tcp
   (methods listed in corelib.c). It sends and receives text as it is, with
   no protocol on top: for a protocol GlowLang has no client for, or a test
   that talks to a server byte by byte. A connection is for one thread at a
   time. Sockets that are never closed are closed by the GC. */
#define AS_TCP(v) ((GlowTcp*)(uintptr_t)((v) & MASK_PAYLOAD))
#define TCP_RECV_CHUNK ((int64_t)1 << 20)

static Value tcp_fail(const char *msg) {
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

/* The seconds at args[i]: -1 when left out or none, -2 when it is not a
   number of 0 or more. */
static double tcp_seconds(int argc, Value *args, int i) {
    if (argc <= i || GET_TYPE(args[i]) == VAL_NONE) return -1;
    if (!IS_INT(args[i]) && GET_TYPE(args[i]) != VAL_FLOAT) return -2;
    double s = val_to_double(args[i]);
    return s >= 0 ? s : -2;
}

static SSL_CTX *http_get_ssl_ctx(void);

/* Check permissions before dialing and again for an upgrade in a module
   that may have fewer permissions than the one that opened the socket. */
static const char *tcp_tls_options(const char *host, double secs, Value file, const char **ca) {
    if (!*host) return "tcp: TLS needs a host name";
    if (!isfinite(secs) || secs <= 0 || secs > INT_MAX / 1000)
        return "tcp: invalid TLS timeout in seconds";
    if (!glow_perm_reaches(PERM_NET, host)) return "tcp: permission denied for this host";
    *ca = NULL;
    if (GET_TYPE(file) != VAL_NONE) {
        if (GET_TYPE(file) != VAL_STRING) return "tcp: ca_file must be a file name";
        *ca = AS_STRING(file);
        if (glow_text_has_nul(file)) return "tcp: CA file name contains a NUL character";
        if (!**ca) return "tcp: invalid CA file name";
        if (!glow_perm_reaches(PERM_READ, *ca)) return "tcp: permission denied for the CA file";
    }
    return NULL;
}

/* Run without the GIL. The caller closes the socket on every failure. */
static const char *tcp_handshake(http_sock_t s, const char *host, const char *ca,
                                 double secs, SSL **session) {
    double deadline = glow_monotonic_s() + secs;
#ifdef _WIN32
    u_long mode = 1;
    if (ioctlsocket(s, FIONBIO, &mode)) return "tcp: cannot set TLS socket mode";
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0)
        return "tcp: cannot set TLS socket mode";
#endif
    /* tcp.recv has no read-ahead buffer. Refuse queued plaintext in the
       kernel. Later plaintext fails TLS record validation in SSL_connect. */
    char byte;
    int peek = recv(s, &byte, 1, MSG_PEEK);
    if (peek > 0) return "tcp: pending plaintext before TLS";
#ifdef _WIN32
    if (!peek || WSAGetLastError() != WSAEWOULDBLOCK)
#else
    if (!peek || (errno != EAGAIN && errno != EWOULDBLOCK))
#endif
        return "tcp: cannot check the connection before TLS";

    SSL_CTX *ctx = http_get_ssl_ctx();
    SSL *ssl = ctx ? SSL_new(ctx) : NULL;
    if (!ssl) return "tcp: cannot start TLS";
    *session = ssl;
    SSL_set_verify(ssl, SSL_VERIFY_PEER, NULL);
    if (!SSL_set_fd(ssl, (int)s) || !glow_tls_expect_host(ssl, host))
        return "tcp: cannot set TLS peer";
    unsigned char addr[16];
    if (inet_pton(AF_INET, host, addr) != 1 && inet_pton(AF_INET6, host, addr) != 1 &&
        !SSL_set_tlsext_host_name(ssl, host)) return "tcp: cannot set TLS server name";
    if (ca) {
        /* Only this connection trusts the supplied roots. */
        X509_STORE *store = X509_STORE_new();
        int ok = store && X509_STORE_load_locations(store, ca, NULL) &&
                 SSL_set1_verify_cert_store(ssl, store);
        X509_STORE_free(store);
        if (!ok) return "tcp: cannot load the CA file";
    }
    for (;;) {
        ERR_clear_error();
        if (glow_monotonic_s() >= deadline) return "tcp: TLS handshake timed out";
        int rc = SSL_connect(ssl);
        if (rc == 1) break;
        int why = SSL_get_error(ssl, rc);
        if (why != SSL_ERROR_WANT_READ && why != SSL_ERROR_WANT_WRITE)
            return SSL_get_verify_result(ssl) != X509_V_OK ?
                   "tcp: TLS certificate verification failed" : "tcp: TLS handshake failed";
        double left = deadline - glow_monotonic_s();
        if (left <= 0) return "tcp: TLS handshake timed out";
        int ready = sock_wait(s, why == SSL_ERROR_WANT_WRITE, left * 1000);
        if (!ready) return "tcp: TLS handshake timed out";
        if (ready < 0) return "tcp: TLS handshake failed";
    }
#ifdef _WIN32
    mode = 0;
    if (ioctlsocket(s, FIONBIO, &mode)) return "tcp: cannot restore TLS socket mode";
#else
    if (fcntl(s, F_SETFL, flags) < 0) return "tcp: cannot restore TLS socket mode";
#endif
    return NULL;
}

enum TcpMode { TCP_PLAIN, TCP_REDIS, TCP_TLS };

/* Opens a connection for who(host, port, seconds = 10): an error when the
   host cannot be found or does not answer within seconds. With
   keep_timeout, seconds also limits how long the server may go quiet
   while it replies, and each write; without it they wait as long as they
   take. */
static Value tcp_open(const char *who, int argc, Value *args, enum TcpMode mode) {
    int keep_timeout = mode == TCP_REDIS;
    char msg[360];
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || !IS_INT(args[1])) {
        snprintf(msg, sizeof msg, "%s(host, port, seconds) needs a host and a port", who);
        return tcp_fail(msg);
    }
    int64_t port = AS_INT(args[1]);
    if (port < 1 || port > 65535) { snprintf(msg, sizeof msg, "%s: the port must be from 1 to 65535", who); return tcp_fail(msg); }
    double secs = tcp_seconds(argc, args, 2);
    if (secs == -2 || secs == 0) { snprintf(msg, sizeof msg, "%s: seconds must be a number above 0", who); return tcp_fail(msg); }
    if (secs < 0) secs = 10;
    char host[256];
    size_t host_len = rope_length(args[0]);
    if (host_len >= sizeof host) { snprintf(msg, sizeof msg, "%s: the host name is too long", who); return tcp_fail(msg); }
    if (snprintf(host, sizeof host, "%s", AS_STRING(args[0])) != (int)host_len) return tcp_fail("tcp: invalid host name");
    const char *ca = NULL, *failure = NULL;
    SSL *ssl = NULL;
    if (mode == TCP_TLS) {
        failure = tcp_tls_options(host, secs, argc > 3 ? args[3] : value_none(), &ca);
        if (failure) return tcp_fail(failure);
    }
    char err[320];
    glow_gil_release();
    http_sock_t s = http_connect(host, (int)port, secs, err, sizeof err);
    if (s != HTTP_BAD_SOCK) {
        http_set_timeouts(s, keep_timeout ? secs : 0);
        if (mode == TCP_TLS) failure = tcp_handshake(s, host, ca, secs, &ssl);
        if (failure) { SSL_free(ssl); http_closesock(s); }
    }
    glow_gil_acquire();
    if (failure) return tcp_fail(failure);
    if (s == HTTP_BAD_SOCK) {
        snprintf(msg, sizeof msg, "%s: %s", who, err);
        return tcp_fail(msg);
    }
    GlowTcp *t = gc_alloc(sizeof(GlowTcp), OBJ_TCP);
    t->sock = (intptr_t)s;
    t->wait = keep_timeout ? secs : 0;
    t->busy = t->plain_io = 0;
    t->ssl = ssl;
    snprintf(t->where, sizeof t->where, "%s:%d", host, (int)port);
    return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)t);
}

/* tcp.connect(host, port, seconds = 10): an open connection. seconds
   limits connecting only: recv() takes its own wait. */
static Value native_tcp_connect(int argc, Value *args) {
    return tcp_open("tcp.connect", argc, args, TCP_PLAIN);
}

static Value native_tcp_tls(int argc, Value *args) {
    return tcp_open("tcp.tls", argc, args, TCP_TLS);
}

Value glow_tcp_start_tls(int argc, Value *args) {
    GlowTcp *t = AS_TCP(args[0]);
    if (t->sock < 0) return tcp_fail("tcp.start_tls: the connection is closed");
    if (t->busy || t->plain_io) return tcp_fail("tcp.start_tls: the connection is busy");
    if (t->ssl) return tcp_fail("tcp.start_tls: already using TLS");
    if (t->wait) return tcp_fail("tcp.start_tls: expected a plain TCP connection");

    /* where includes the port. Only the last colon separates it from the host. */
    char host[256];
    size_t len = (size_t)(strrchr(t->where, ':') - t->where);
    memcpy(host, t->where, len);
    host[len] = 0;
    double secs = tcp_seconds(argc, args, 1);
    if (secs == -1) secs = 10;
    const char *ca;
    const char *err = tcp_tls_options(host, secs, argc > 2 ? args[2] : value_none(), &ca);
    if (!err) {
        t->busy = 1;
        SSL *ssl = NULL;
        glow_gil_release();
        err = tcp_handshake((http_sock_t)t->sock, host, ca, secs, &ssl);
        glow_gil_acquire();
        t->ssl = ssl;
        t->busy = 0;
    }
    if (err) {
        glow_tcp_destroy(t);
        return tcp_fail(err);
    }
    return args[0];
}

/* Sends all of p[0..total) on s, waiting while the other side is slow to
   take it; returns how much went out. Call it without the GIL. */
static size_t tcp_send_all(http_sock_t s, const char *p, size_t total) {
    size_t sent = 0;
    while (sent < total) {
        size_t left = total - sent;
        int chunk = left > (size_t)INT_MAX ? INT_MAX : (int)left;
#ifdef MSG_NOSIGNAL
        int r = (int)send(s, p + sent, chunk, MSG_NOSIGNAL);
#else
        int r = (int)send(s, p + sent, chunk, 0);   /* SIGPIPE is ignored (glow_process_init) */
#endif
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        sent += (size_t)r;
    }
    return sent;
}

/* A TLS session is for one thread at a time: OpenSSL's state would break
   when a second one used it, or closed it, during a wait without the GIL. */
static int tcp_tls_busy(GlowTcp *t) {
    if (!t->busy) return 0;
    tcp_fail("tcp: another thread is using this TLS connection");
    return 1;
}

/* conn.send(text): sends all of text, waiting while the other side is slow
   to take it; an error when the connection fails first. */
Value glow_tcp_send(int argc, Value *args) {
    GlowTcp *t = AS_TCP(args[0]);
    if (t->sock < 0) return tcp_fail("tcp.send: the connection is closed");
    size_t total = 0, sent = 0;
    const char *p = argc > 1 ? (const char*)text_or_uint8_bytes(args[1], &total) : NULL;
    if (!p) return tcp_fail("tcp.send(data) needs text or a uint8 buffer");
    if (tcp_tls_busy(t)) return value_none();
    char *copy = NULL;
    if (GET_TYPE(args[1]) != VAL_STRING) {   /* other threads can change a buffer while this one waits */
        copy = malloc(total + 1);
        if (!copy) return tcp_fail("tcp.send: out of memory");
        p = memcpy(copy, p, total);
    }
    if (t->ssl) t->busy = 1; else t->plain_io++;
    glow_gil_release();
    if (t->ssl) {
        size_t n;
        ERR_clear_error();
        while (sent < total && SSL_write_ex(t->ssl, p + sent, total - sent, &n) == 1) sent += n;
    } else sent = tcp_send_all((http_sock_t)t->sock, p, total);
    glow_gil_acquire();
    if (t->ssl) t->busy = 0; else t->plain_io--;
    free(copy);
    if (sent < total) return tcp_fail("tcp.send: the connection failed before all of the data was sent");
    return value_none();
}

/* conn.recv(max_bytes = 65536, seconds = none): what has arrived, up to
   max_bytes (and 1 MB), as text; "" once the other side has closed the
   connection; none when seconds pass with nothing. Without seconds it
   waits as long as it takes. */
Value glow_tcp_recv(int argc, Value *args) {
    GlowTcp *t = AS_TCP(args[0]);
    if (t->sock < 0) return tcp_fail("tcp.recv: the connection is closed");
    int64_t want = 65536;
    if (argc > 1 && GET_TYPE(args[1]) != VAL_NONE) {
        if (!IS_INT(args[1]) || AS_INT(args[1]) < 1) return tcp_fail("tcp.recv: max_bytes must be 1 or more");
        want = AS_INT(args[1]);
    }
    if (want > TCP_RECV_CHUNK) want = TCP_RECV_CHUNK;
    double secs = tcp_seconds(argc, args, 2);
    if (secs == -2) return tcp_fail("tcp.recv: seconds must be a number of 0 or more");
    if (tcp_tls_busy(t)) return value_none();
    char *buf = malloc((size_t)want);
    if (!buf) return tcp_fail("tcp.recv: out of memory");
    http_sock_t s = (http_sock_t)t->sock;
    int got = -1, ready;
    if (t->ssl) t->busy = 1; else t->plain_io++;
    glow_gil_release();
    ready = secs < 0 || (t->ssl && SSL_pending(t->ssl) > 0) ? 1 : sock_wait(s, 0, secs * 1000);
    if (ready != 0 && t->ssl) {
        /* Part of a TLS record is not data yet: seconds also limits the wait for the rest. */
        http_set_timeouts(s, secs > 0 ? secs : secs == 0 ? 0.001 : 0);
        ERR_clear_error();
        got = SSL_read(t->ssl, buf, (int)want);
        if (got <= 0) {
            int why = SSL_get_error(t->ssl, got);
            got = why == SSL_ERROR_ZERO_RETURN ? 0 : -1;
            if (why == SSL_ERROR_WANT_READ) ready = 0;
        }
        http_set_timeouts(s, 0);
    } else if (ready != 0) {
        do got = (int)recv(s, buf, (int)want, 0);
        while (got < 0 && errno == EINTR);
    }
    glow_gil_acquire();
    if (t->ssl) t->busy = 0; else t->plain_io--;
    Value r = value_none();   /* the time ran out */
    if (ready != 0) r = got < 0 ? tcp_fail("tcp.recv: the connection failed") : value_string_copy_len(buf, (size_t)got);
    free(buf);
    return r;
}

/* conn.close(): closes the connection; closing it again does nothing. */
Value glow_tcp_close(int argc, Value *args) {
    (void)argc;
    GlowTcp *t = AS_TCP(args[0]);
    if (tcp_tls_busy(t)) return value_none();
    if (t->ssl) {   /* tell the client that nothing was cut off */
        t->busy = 1;
        glow_gil_release();
        http_set_timeouts((http_sock_t)t->sock, 1);
        ERR_clear_error();
        SSL_shutdown(t->ssl);
        glow_gil_acquire();
        t->busy = 0;
    }
    glow_tcp_destroy(t);
    return value_none();
}

void glow_tcp_destroy(GlowTcp *t) {
    if (t->sock < 0) return;
    SSL_free(t->ssl);
    t->ssl = NULL;
    http_closesock((http_sock_t)t->sock);
    t->sock = -1;
}

/* One client TLS context for the whole program, trusting the system's
   root certificates. */
static SSL_CTX *http_ssl_ctx = NULL;
static pthread_mutex_t tls_ctx_mutex = PTHREAD_MUTEX_INITIALIZER;   /* workers may ask at the same time */
static SSL_CTX *http_make_ssl_ctx(void);
static SSL_CTX *http_get_ssl_ctx(void) {
    pthread_mutex_lock(&tls_ctx_mutex);
    if (!http_ssl_ctx) http_ssl_ctx = http_make_ssl_ctx();
    SSL_CTX *ctx = http_ssl_ctx;
    pthread_mutex_unlock(&tls_ctx_mutex);
    return ctx;
}
static SSL_CTX *http_make_ssl_ctx(void) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
#ifdef _WIN32
    X509_STORE *store = SSL_CTX_get_cert_store(ctx);
    const wchar_t *stores[] = { L"ROOT", L"CA" };
    for (int k = 0; k < 2; k++) {
        HCERTSTORE hs = CertOpenSystemStoreW(0, stores[k]);
        if (!hs) continue;
        PCCERT_CONTEXT cc = NULL;
        while ((cc = CertEnumCertificatesInStore(hs, cc)) != NULL) {
            const unsigned char *der = cc->pbCertEncoded;
            X509 *x = d2i_X509(NULL, &der, (long)cc->cbCertEncoded);
            if (x) { X509_STORE_add_cert(store, x); X509_free(x); }
        }
        CertCloseStore(hs, 0);
    }
#else
    SSL_CTX_set_default_verify_paths(ctx);
    /* A statically linked OpenSSL may look in its build machine's folder;
       add the usual system bundles as well. */
    const char *bundles[] = { "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                              "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem", "/usr/local/etc/openssl@3/cert.pem",
                              "/opt/homebrew/etc/openssl@3/cert.pem", NULL };
    for (int k = 0; bundles[k]; k++) {
        FILE *f = fopen(bundles[k], "r");
        if (f) { fclose(f); SSL_CTX_load_verify_locations(ctx, bundles[k], NULL); }
    }
#endif
    return ctx;
}

/* For websocket.c: connect with a timeout (a socket, or -1 with err set) and
   the client TLS context. Call glow_tls_client_ctx with the GIL held: it
   creates the context the first time. */
intptr_t glow_net_connect(const char *host, int port, double seconds, char *err, size_t errsz) {
    http_sock_t s = http_connect(host, port, seconds, err, errsz);
    return s == HTTP_BAD_SOCK ? -1 : (intptr_t)s;
}
void *glow_tls_client_ctx(void) { return http_get_ssl_ctx(); }

typedef struct { int status; HttpBuf headers_raw; HttpBuf body; } HttpResult;

/* Decodes a chunked body in place; returns 0 if it is malformed. Each chunk
   starts with its size in hex digits, then anything (extensions) up to CRLF.
   The size is read digit by digit, not with strtoul, which also takes a sign
   ("-1" is the largest number) and a 0x prefix; and it is compared with the
   bytes left, so a size near 2^64 cannot wrap the check around. */
static int http_dechunk(HttpBuf *b) {
    size_t in = 0, out = 0;
    for (;;) {
        size_t size = 0, digits = 0;
        for (; in < b->n && isxdigit((unsigned char)b->p[in]); in++, digits++) {
            if (size > SIZE_MAX / 16) return 0;
            int c = b->p[in];
            size = size * 16 + (size_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
        }
        if (digits == 0) return 0;
        while (in + 1 < b->n && !(b->p[in] == '\r' && b->p[in + 1] == '\n')) in++;
        if (in + 1 >= b->n) return 0;
        in += 2;
        if (size == 0) break;
        if (size > b->n - in) return 0;
        memmove(b->p + out, b->p + in, size);
        out += size;
        in += size;
        if (in + 2 <= b->n && b->p[in] == '\r' && b->p[in + 1] == '\n') in += 2;
    }
    b->n = out;
    b->p[out] = '\0';
    return 1;
}

/* A header's value (case-insensitive name) from the raw header block. */
static int http_header(const char *raw, const char *name, char *out, size_t outsz) {
    size_t nl = strlen(name);
    for (const char *line = raw; line && *line; ) {
        const char *eol = strstr(line, "\r\n");
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        if (len > nl && line[nl] == ':' && strncasecmp(line, name, nl) == 0) {
            const char *v = line + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = len - (size_t)(v - line);
            if (vl >= outsz) vl = outsz - 1;
            memcpy(out, v, vl); out[vl] = '\0';
            return 1;
        }
        line = eol ? eol + 2 : NULL;
    }
    return 0;
}

/* One request/response exchange (no redirects). Runs without the GIL. */
static int http_exchange(const HttpUrl *u, const char *method, const char *extra_headers,
                         const char *body, size_t body_len, double timeout, int verify,
                         HttpResult *r, char *err, size_t errsz) {
    http_sock_t s = http_connect(u->host, u->port, timeout, err, errsz);
    if (s == HTTP_BAD_SOCK) return 0;
    SSL *ssl = NULL;
    if (u->ssl) {
        SSL_CTX *ctx = http_get_ssl_ctx();
        if (!ctx || !(ssl = SSL_new(ctx))) { http_closesock(s); snprintf(err, errsz, "cannot start TLS"); return 0; }
        SSL_set_fd(ssl, (int)s);
        SSL_set_tlsext_host_name(ssl, u->host);
        if (verify) {
            SSL_set_verify(ssl, SSL_VERIFY_PEER, NULL);
            glow_tls_expect_host(ssl, u->host);
        }
        if (SSL_connect(ssl) <= 0) {
            long vr = SSL_get_verify_result(ssl);
            if (verify && vr != X509_V_OK) snprintf(err, errsz, "TLS certificate of %s not trusted: %s", u->host, X509_verify_cert_error_string(vr));
            else snprintf(err, errsz, "TLS handshake with %s failed", u->host);
            SSL_free(ssl); http_closesock(s);
            return 0;
        }
    }
    HttpBuf req = { NULL, 0, 0 };
    char line[400];   /* the host has at most 255 bytes */
    int default_port = u->port == (u->ssl ? 443 : 80);
    int v6 = strchr(u->host, ':') != NULL;
    hb_add(&req, method, strlen(method));
    hb_add(&req, " ", 1);
    hb_add(&req, u->path, strlen(u->path));
    if (default_port) snprintf(line, sizeof(line), " HTTP/1.1\r\nHost: %s%s%s\r\n", v6 ? "[" : "", u->host, v6 ? "]" : "");
    else snprintf(line, sizeof(line), " HTTP/1.1\r\nHost: %s%s%s:%d\r\n", v6 ? "[" : "", u->host, v6 ? "]" : "", u->port);
    hb_add(&req, line, strlen(line));
    hb_add(&req, extra_headers, strlen(extra_headers));
    if (body) { snprintf(line, sizeof(line), "Content-Length: %zu\r\n", body_len); hb_add(&req, line, strlen(line)); }
    hb_add(&req, "\r\n", 2);
    if (body && body_len) hb_add(&req, body, body_len);
    size_t sent = 0;
    while (sent < req.n) {
        int part = req.n - sent < 1 << 30 ? (int)(req.n - sent) : 1 << 30;   /* both take an int */
        int w = ssl ? SSL_write(ssl, req.p + sent, part) : send(s, req.p + sent, part, 0);
        if (w <= 0) break;
        sent += (size_t)w;
    }
    free(req.p);
    if (sent < req.n) { snprintf(err, errsz, "sending the request to %s failed", u->host); if (ssl) SSL_free(ssl); http_closesock(s); return 0; }
    HttpBuf resp = { NULL, 0, 0 };
    char chunk[16384];
    int timed_out = 0;
    for (;;) {
        double waited_from = glow_monotonic_s();
        int n = ssl ? SSL_read(ssl, chunk, sizeof(chunk)) : recv(s, chunk, sizeof(chunk), 0);
        if (n > 0) { hb_add(&resp, chunk, (size_t)n); continue; }
        /* A read that failed after waiting the whole timeout timed out
           (the error codes for that differ between systems and TLS). */
        if (n < 0 || (ssl && SSL_get_error(ssl, n) != SSL_ERROR_ZERO_RETURN))
            timed_out = glow_monotonic_s() - waited_from >= timeout * 0.9;
        break;
    }
    if (ssl) { SSL_shutdown(ssl); SSL_free(ssl); }
    http_closesock(s);
    char *hend = resp.p ? strstr(resp.p, "\r\n\r\n") : NULL;
    if (!hend) {
        free(resp.p);
        snprintf(err, errsz, timed_out ? "%s did not answer within the %g-second timeout" : "%s sent no valid HTTP response", u->host, timeout);
        return 0;
    }
    if (strncmp(resp.p, "HTTP/", 5) != 0 || !strchr(resp.p, ' ')) { free(resp.p); snprintf(err, errsz, "%s sent no valid HTTP response", u->host); return 0; }
    r->status = atoi(strchr(resp.p, ' ') + 1);
    size_t hlen = (size_t)(hend - resp.p);
    const char *first_eol = strstr(resp.p, "\r\n");
    size_t skip = (size_t)(first_eol - resp.p) + 2;
    r->headers_raw.n = 0;
    if (hlen > skip) hb_add(&r->headers_raw, resp.p + skip, hlen - skip);
    else hb_add(&r->headers_raw, "", 0);
    size_t body_start = hlen + 4;
    hb_add(&r->body, resp.p + body_start, resp.n - body_start);
    free(resp.p);
    /* These have no body, and may still say how long it would be. */
    if (strcmp(method, "HEAD") == 0 || r->status == 204 || r->status == 304) return 1;
    char val[256];
    if (http_header(r->headers_raw.p, "Transfer-Encoding", val, sizeof(val)) && strstr(val, "chunked")) {
        if (!http_dechunk(&r->body)) { snprintf(err, errsz, "%s sent a malformed chunked body", u->host); return 0; }
    } else if (http_header(r->headers_raw.p, "Content-Length", val, sizeof(val))) {
        char *end;
        size_t cl = (size_t)strtoull(val, &end, 10);
        if (!isdigit((unsigned char)val[0]) || end[strspn(end, " \t")]) { snprintf(err, errsz, "%s sent a malformed Content-Length", u->host); return 0; }
        if (cl > r->body.n) { snprintf(err, errsz, "%s stopped sending before the end of the body%s", u->host, timed_out ? " (timed out)" : ""); return 0; }
        r->body.n = cl;
        r->body.p[cl] = '\0';
    }
    return 1;
}

static Value http_request_native(int argc, Value *args) {
    char err[512];
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_STRING) {
        pending_exception = value_string_copy("http.request(method, url, options) needs a method and a URL");
        has_exception = 1;
        return value_none();
    }
    char method[16];
    size_t method_len = rope_length(args[0]);
    int plain = method_len > 0 && method_len < sizeof(method);
    for (size_t i = 0; plain && i < method_len; i++) {
        unsigned char c = (unsigned char)AS_STRING(args[0])[i];
        plain = c < 0x80 && (isalnum(c) || c == '-' || c == '_');
        method[i] = (char)toupper(c);
    }
    if (!plain || strlen(AS_STRING(args[1])) != rope_length(args[1])) {
        pending_exception = value_string_copy(plain ? "http.request: the URL contains a control character" : "http.request: the method must be a word such as GET");
        has_exception = 1;
        return value_none();
    }
    method[method_len] = '\0';
    Value options = argc > 2 ? args[2] : value_none();
    double timeout = 30;
    int follow = 1, max_redirects = 10, verify = 1;
    HttpBuf hdrs = { NULL, 0, 0 };
    char *body = NULL;
    size_t body_len = 0;
    int has_ua = 0;
    if (GET_TYPE(options) == VAL_DICT) {
        Dict *o = AS_DICT(options);
        Value v = dict_get(o, "timeout");
        if (GET_TYPE(v) == VAL_INT || GET_TYPE(v) == VAL_FLOAT) timeout = val_to_double(v);
        if (timeout <= 0) timeout = 30;
        v = dict_get(o, "follow_redirects"); if (GET_TYPE(v) == VAL_BOOL) follow = AS_BOOL(v);
        v = dict_get(o, "max_redirects"); if (GET_TYPE(v) == VAL_INT) max_redirects = (int)AS_INT(v);
        v = dict_get(o, "verify"); if (GET_TYPE(v) == VAL_BOOL) verify = AS_BOOL(v);
        v = dict_get(o, "headers");
        if (GET_TYPE(v) == VAL_DICT) {
            Dict *h = AS_DICT(v);
            for (int i = 0; i < h->capacity; i++) {
                if (GET_TYPE(h->keys[i]) != VAL_STRING) continue;
                const char *k = DICT_KEY_TEXT(h->keys[i]);
                char *val = value_to_new_cstring(h->values[i]);
                if (strpbrk(k, "\r\n:") || (val && strpbrk(val, "\r\n"))) {   /* no header injection */
                    free(val); free(hdrs.p);
                    pending_exception = value_string_copy("http.request: a header name or value contains a line break");
                    has_exception = 1;
                    return value_none();
                }
                if (strcasecmp(k, "User-Agent") == 0) has_ua = 1;
                hb_add(&hdrs, k, strlen(k)); hb_add(&hdrs, ": ", 2);
                hb_add(&hdrs, val ? val : "", val ? strlen(val) : 0); hb_add(&hdrs, "\r\n", 2);
                free(val);
            }
        }
        v = dict_get(o, "body");
        const unsigned char *bytes = text_or_uint8_bytes(v, &body_len);
        if (bytes) { body = glow_must(malloc(body_len + 1)); memcpy(body, bytes, body_len); body[body_len] = '\0'; }
        else if (GET_TYPE(v) != VAL_NONE) { char *s = value_to_new_cstring(v); body = s; body_len = s ? strlen(s) : 0; }
    }
    if (!has_ua) { const char *ua = "User-Agent: GlowLang\r\n"; hb_add(&hdrs, ua, strlen(ua)); }
    hb_add(&hdrs, "Connection: close\r\nAccept-Encoding: identity\r\n", 46);

    char *url = strdup(AS_STRING(args[1]));
    HttpResult r;
    memset(&r, 0, sizeof(r));
    int ok = 0, redirects = 0;
    HttpUrl from = {0};   /* the server that sent the redirect */
    glow_gil_release();
    for (;;) {
        HttpUrl u;
        const char *perr = http_parse_url(url, &u);
        if (perr) { snprintf(err, sizeof(err), "%s", perr); break; }
        if (__builtin_expect(glow_perms_active, 0)) {   /* the host itself: a redirect may name another one */
            glow_gil_acquire();
            int allowed = glow_perm_reaches(PERM_NET, u.host);
            glow_gil_release();
            if (!allowed) { snprintf(err, sizeof(err), "permission denied: a limited module may not connect to %s", u.host); ok = 0; free(u.path); break; }
        }
        int same = u.port == from.port && u.ssl == from.ssl;
        int upgrade = u.ssl && u.port == 443 && !from.ssl && from.port == 80;
        if (redirects && (strcasecmp(u.host, from.host) != 0 || (!same && !upgrade))) http_drop_credentials(&hdrs);
        from = u;
        free(r.headers_raw.p); free(r.body.p);
        memset(&r, 0, sizeof(r));
        ok = http_exchange(&u, method, hdrs.p, body, body_len, timeout, verify, &r, err, sizeof(err));
        if (!ok) { free(u.path); break; }
        char loc[2048];
        int is_redirect = r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308;
        if (!follow || !is_redirect || !http_header(r.headers_raw.p, "Location", loc, sizeof(loc))) { free(u.path); break; }
        if (++redirects > max_redirects) { snprintf(err, sizeof(err), "more than %d redirects", max_redirects); ok = 0; free(u.path); break; }
        char *next = http_resolve_location(&u, loc);
        free(u.path);
        free(url);
        url = next;
        /* 303, and 301/302 after a POST, turn into a GET without a body. */
        if (r.status == 303 || ((r.status == 301 || r.status == 302) && strcmp(method, "POST") == 0)) {
            snprintf(method, sizeof(method), "GET");
            free(body); body = NULL; body_len = 0;
        }
    }
    glow_gil_acquire();
    free(hdrs.p);
    free(body);
    if (!ok) {
        free(url); free(r.headers_raw.p); free(r.body.p);
        char msg[600];
        snprintf(msg, sizeof(msg), "http.request: %s", err);
        pending_exception = value_string_copy(msg);
        has_exception = 1;
        return value_none();
    }
    Dict *headers = dict_new(16);
    for (char *line = r.headers_raw.p; line && *line; ) {
        char *eol = strstr(line, "\r\n");
        if (eol) *eol = '\0';
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            char *v = colon + 1;
            while (*v == ' ' || *v == '\t') v++;
            dict_set(headers, line, value_string_copy(v));
        }
        line = eol ? eol + 2 : NULL;
    }
    Dict *result = dict_new(4);
    dict_set(result, "status", value_int(r.status));
    dict_set(result, "body", value_string_copy_len(r.body.p ? r.body.p : "", r.body.n));
    dict_set(result, "headers", value_dict(headers));
    dict_set(result, "url", value_string_copy(url));
    free(url); free(r.headers_raw.p); free(r.body.p);
    return value_dict(result);
}

/* ---- PostgreSQL client: pg.connect / pg.query / pg.script / pg.close ----
 *
 * A native client for the PostgreSQL frontend/backend protocol (version 3),
 * so no libpq is needed. TLS uses the same OpenSSL setup as http.request.
 * Logins: SCRAM-SHA-256, MD5 and cleartext passwords, and trust.
 *
 * pg.query always uses the extended protocol with $1, $2 ... parameters
 * sent apart from the SQL text, so a value can never change the statement.
 * Network waits run without the GIL. The wire work is done into plain C
 * buffers and only turned into GlowLang values once the GIL is held again.
 *
 * lib/postgres.glow is the friendly layer on top of these.
 */
#include <openssl/evp.h>
#include <openssl/rand.h>

#define PG_MAX_CONNS 256
#define PG_MAX_MESSAGE (512u * 1024u * 1024u)

typedef struct {
    http_sock_t s;
    SSL *ssl;
    int busy;          /* a call on another thread is using it */
    int broken;        /* the connection failed; only close() is allowed */
    char tx;           /* last ReadyForQuery status: I, T or E */
    int server_version;
    double timeout;    /* seconds per wait for the server; 0 = no limit */
} PgConn;

static PgConn *pg_conns[PG_MAX_CONNS];
static pthread_mutex_t pg_conns_mutex = PTHREAD_MUTEX_INITIALIZER;   /* taking and freeing slots */

static Value pg_fail(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *buf = malloc((size_t)(n > 0 ? n : 0) + 11);
    memcpy(buf, "postgres: ", 10);
    vsnprintf(buf + 10, (size_t)(n > 0 ? n : 0) + 1, fmt, ap2);
    va_end(ap2);
    pending_exception = value_string_copy(buf);
    has_exception = 1;
    free(buf);
    return value_none();
}

/* Big-endian helpers. */
static void pg_put32(HttpBuf *b, int32_t v) {
    unsigned char x[4] = { (unsigned char)(v >> 24), (unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v };
    hb_add(b, (const char*)x, 4);
}
static void pg_put16(HttpBuf *b, int16_t v) {
    unsigned char x[2] = { (unsigned char)(v >> 8), (unsigned char)v };
    hb_add(b, (const char*)x, 2);
}
static int32_t pg_get32(const unsigned char *p) {
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}
static int16_t pg_get16(const unsigned char *p) { return (int16_t)(((unsigned)p[0] << 8) | (unsigned)p[1]); }

/* Starts a message: type byte (0 for the startup message) and a length
   placeholder. pg_end fills the length in. */
static size_t pg_begin(HttpBuf *b, char type) {
    if (type) hb_add(b, &type, 1);
    size_t at = b->n;
    pg_put32(b, 0);
    return at;
}
static void pg_end(HttpBuf *b, size_t at) {
    int32_t len = (int32_t)(b->n - at);
    unsigned char *p = (unsigned char*)b->p + at;
    p[0] = (unsigned char)(len >> 24); p[1] = (unsigned char)(len >> 16); p[2] = (unsigned char)(len >> 8); p[3] = (unsigned char)len;
}
static void pg_cstr(HttpBuf *b, const char *s) { hb_add(b, s, strlen(s) + 1); }

static int pg_send(PgConn *c, const char *p, size_t n) {
    size_t sent = 0;
    while (sent < n) {
        int chunk = (int)((n - sent) > (1u << 30) ? (1u << 30) : (n - sent));
        int w = c->ssl ? SSL_write(c->ssl, p + sent, chunk) : send(c->s, p + sent, chunk, 0);
        if (w <= 0) return 0;
        sent += (size_t)w;
    }
    return 1;
}
static int pg_recv(PgConn *c, unsigned char *p, size_t n) {
    size_t got = 0;
    while (got < n) {
        int chunk = (int)((n - got) > (1u << 30) ? (1u << 30) : (n - got));
        int r = c->ssl ? SSL_read(c->ssl, p + got, chunk) : recv(c->s, (char*)p + got, chunk, 0);
        if (r <= 0) return 0;
        got += (size_t)r;
    }
    return 1;
}

/* Reads one backend message. body is malloc'd (may be empty). */
static int pg_read_msg(PgConn *c, char *type, unsigned char **body, size_t *len, char *err, size_t errsz) {
    unsigned char hdr[5];
    if (!pg_recv(c, hdr, 5)) { snprintf(err, errsz, "the connection to the server was lost"); return 0; }
    int32_t l = pg_get32(hdr + 1);
    if (l < 4 || (uint32_t)l > PG_MAX_MESSAGE) { snprintf(err, errsz, "the server sent a malformed message"); return 0; }
    *type = (char)hdr[0];
    *len = (size_t)l - 4;
    *body = malloc(*len + 1);
    if (!*body) { snprintf(err, errsz, "out of memory"); return 0; }
    if (*len && !pg_recv(c, *body, *len)) { free(*body); *body = NULL; snprintf(err, errsz, "the connection to the server was lost"); return 0; }
    (*body)[*len] = 0;
    return 1;
}

/* "message [SQLSTATE]" plus detail and hint, from an ErrorResponse body. */
static void pg_error_text(const unsigned char *b, size_t n, char *out, size_t outsz) {
    const char *msg = "unknown error", *code = "", *detail = NULL, *hint = NULL;
    size_t i = 0;
    while (i < n && b[i]) {
        char f = (char)b[i++];
        const char *v = (const char*)b + i;
        size_t vl = strnlen(v, n - i);
        if (f == 'M') msg = v; else if (f == 'C') code = v; else if (f == 'D') detail = v; else if (f == 'H') hint = v;
        i += vl + 1;
    }
    int k = snprintf(out, outsz, "%s [%s]", msg, code);
    if (detail && k > 0 && (size_t)k < outsz) k += snprintf(out + k, outsz - (size_t)k, "\nDETAIL: %s", detail);
    if (hint && k > 0 && (size_t)k < outsz) snprintf(out + k, outsz - (size_t)k, "\nHINT: %s", hint);
}

static void pg_b64(const unsigned char *in, int n, char *out) { EVP_EncodeBlock((unsigned char*)out, in, n); }
static int pg_unb64(const char *in, unsigned char *out, int outmax) {
    int n = (int)strlen(in);
    if (n % 4 || n / 4 * 3 > outmax) return -1;
    int r = EVP_DecodeBlock(out, (const unsigned char*)in, n);
    if (r < 0) return -1;
    if (n >= 1 && in[n - 1] == '=') r--;
    if (n >= 2 && in[n - 2] == '=') r--;
    return r;
}
static void pg_hmac(const unsigned char *key, int keylen, const char *msg, size_t msglen, unsigned char out[32]) {
    unsigned int ol = 32;
    HMAC(EVP_sha256(), key, keylen, (const unsigned char*)msg, msglen, out, &ol);
}
/* The value of "k=" in a SCRAM message, copied into out. */
static int pg_scram_attr(const char *msg, char k, char *out, size_t outsz) {
    const char *p = msg;
    while (p && *p) {
        if (p[0] == k && p[1] == '=') {
            const char *e = strchr(p, ',');
            size_t n = e ? (size_t)(e - p - 2) : strlen(p + 2);
            if (n >= outsz) return 0;
            memcpy(out, p + 2, n); out[n] = 0;
            return 1;
        }
        p = strchr(p, ',');
        if (p) p++;
    }
    return 0;
}

typedef struct {
    char host[256];
    int port;
    char *user, *password, *database, *appname;
    int sslmode;       /* 0 disable, 1 prefer, 2 require, 3 verify-full */
    double connect_timeout, timeout;
} PgOpts;

/* Whether the other end of s is this computer. The address counts, not the
   name in the options, which may lead anywhere. */
static int pg_peer_is_local(http_sock_t s) {
    struct sockaddr_storage a;
    socklen_t n = sizeof(a);
    if (getpeername(s, (struct sockaddr*)&a, &n) != 0) return 0;
    if (a.ss_family == AF_INET) return ntohl(((struct sockaddr_in*)&a)->sin_addr.s_addr) >> 24 == 127;
    return a.ss_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6*)&a)->sin6_addr);
}

/* Logs in. Runs without the GIL. On success the connection is ready. */
static int pg_open(PgConn *c, const PgOpts *o, char *err, size_t errsz) {
    c->s = http_connect(o->host, o->port, o->connect_timeout, err, errsz);
    if (c->s == HTTP_BAD_SOCK) return 0;
    http_set_timeouts(c->s, o->connect_timeout);
    if (o->sslmode > 0) {
        HttpBuf b = { NULL, 0, 0 };
        pg_put32(&b, 8); pg_put32(&b, 80877103);   /* SSLRequest */
        int ok = pg_send(c, b.p, b.n);
        free(b.p);
        unsigned char answer;
        if (!ok || !pg_recv(c, &answer, 1)) { snprintf(err, errsz, "the server closed the connection during TLS negotiation"); return 0; }
        if (answer == 'S') {
            SSL_CTX *ctx = http_get_ssl_ctx();
            if (!ctx || !(c->ssl = SSL_new(ctx))) { snprintf(err, errsz, "cannot start TLS"); return 0; }
            SSL_set_fd(c->ssl, (int)c->s);
            SSL_set_tlsext_host_name(c->ssl, o->host);
            if (o->sslmode == 3) { SSL_set_verify(c->ssl, SSL_VERIFY_PEER, NULL); glow_tls_expect_host(c->ssl, o->host); }
            else SSL_set_verify(c->ssl, SSL_VERIFY_NONE, NULL);
            if (SSL_connect(c->ssl) <= 0) {
                long vr = SSL_get_verify_result(c->ssl);
                if (o->sslmode == 3 && vr != X509_V_OK) snprintf(err, errsz, "TLS certificate of %s not trusted: %s", o->host, X509_verify_cert_error_string(vr));
                else snprintf(err, errsz, "TLS handshake with %s failed", o->host);
                return 0;
            }
        } else if (answer == 'N') {
            if (o->sslmode >= 2) { snprintf(err, errsz, "the server does not support TLS, but sslmode requires it"); return 0; }
        } else { snprintf(err, errsz, "the server did not answer the TLS request properly"); return 0; }
    }

    HttpBuf b = { NULL, 0, 0 };
    size_t at = pg_begin(&b, 0);
    pg_put32(&b, 196608);   /* protocol 3.0 */
    pg_cstr(&b, "user"); pg_cstr(&b, o->user);
    pg_cstr(&b, "database"); pg_cstr(&b, o->database);
    pg_cstr(&b, "application_name"); pg_cstr(&b, o->appname);
    pg_cstr(&b, "client_encoding"); pg_cstr(&b, "UTF8");
    pg_cstr(&b, "DateStyle"); pg_cstr(&b, "ISO");
    hb_add(&b, "\0", 1);
    pg_end(&b, at);
    int ok = pg_send(c, b.p, b.n);
    free(b.p);
    if (!ok) { snprintf(err, errsz, "sending the login to the server failed"); return 0; }

    char client_first_bare[128] = "", nonce[64] = "", server_first[1024] = "";
    unsigned char salted[32];
    char auth_message[2048] = "";
    int scram_done = 0;
    for (;;) {
        char type; unsigned char *body; size_t len;
        if (!pg_read_msg(c, &type, &body, &len, err, errsz)) return 0;
        if (type == 'E') { pg_error_text(body, len, err, errsz); free(body); return 0; }
        if (type == 'Z') { c->tx = len ? (char)body[0] : 'I'; free(body); break; }
        if (type == 'S' && len) {
            if (strcmp((char*)body, "server_version") == 0) {   /* "17.2 (Debian ...)" -> 170002; "9.6.24" -> 90624 */
                const char *v = (char*)body + strlen((char*)body) + 1;
                int major = 0, minor = 0, patch = 0;
                int k = sscanf(v, "%d.%d.%d", &major, &minor, &patch);
                c->server_version = major >= 10 ? major * 10000 + (k >= 2 ? minor : 0) : major * 10000 + minor * 100 + (k >= 3 ? patch : 0);
            }
            free(body); continue;
        }
        if (type != 'R') { free(body); continue; }   /* BackendKeyData, notices ... */
        if (len < 4) { free(body); snprintf(err, errsz, "malformed login message"); return 0; }
        int32_t code = pg_get32(body);
        HttpBuf out = { NULL, 0, 0 };
        if (code == 0) { free(body); continue; }   /* AuthenticationOk */
        if (code == 3) {   /* cleartext password */
            /* With sslmode=prefer anyone on the way can say "no TLS" and then
               ask for the password. sslmode=disable is the user's own choice. */
            if (!c->ssl && o->sslmode && !pg_peer_is_local(c->s)) {
                free(body);
                snprintf(err, errsz, "the server has no TLS and asks for the password as plain text, so it was not sent; "
                                     "turn on TLS in the server, or use sslmode=disable to send it anyway");
                return 0;
            }
            size_t a = pg_begin(&out, 'p'); pg_cstr(&out, o->password); pg_end(&out, a);
        } else if (code == 5) {   /* MD5 */
            if (len < 8) { free(body); snprintf(err, errsz, "malformed MD5 request"); return 0; }
            unsigned char d[16]; char hex1[33], hex2[33];
            size_t pl = strlen(o->password), ul = strlen(o->user);
            char *pu = glow_must(malloc(pl + ul + 1)); memcpy(pu, o->password, pl); memcpy(pu + pl, o->user, ul);
            EVP_Digest(pu, pl + ul, d, NULL, EVP_md5(), NULL); free(pu);
            for (int i = 0; i < 16; i++) snprintf(hex1 + 2 * i, 3, "%02x", d[i]);
            unsigned char salt_in[36]; memcpy(salt_in, hex1, 32); memcpy(salt_in + 32, body + 4, 4);
            EVP_Digest(salt_in, 36, d, NULL, EVP_md5(), NULL);
            for (int i = 0; i < 16; i++) snprintf(hex2 + 2 * i, 3, "%02x", d[i]);
            char resp[40]; snprintf(resp, sizeof(resp), "md5%s", hex2);
            size_t a = pg_begin(&out, 'p'); pg_cstr(&out, resp); pg_end(&out, a);
        } else if (code == 10) {   /* SASL: pick SCRAM-SHA-256 */
            int has = 0;
            for (size_t i = 4; i < len && body[i]; ) { if (strcmp((char*)body + i, "SCRAM-SHA-256") == 0) has = 1; i += strlen((char*)body + i) + 1; }
            if (!has) { free(body); snprintf(err, errsz, "the server asks for a login method GlowLang does not support (SCRAM channel binding)"); return 0; }
            unsigned char rnd[18];
            if (RAND_bytes(rnd, sizeof(rnd)) != 1) { free(body); snprintf(err, errsz, "no secure random numbers available"); return 0; }
            pg_b64(rnd, sizeof(rnd), nonce);
            snprintf(client_first_bare, sizeof(client_first_bare), "n=,r=%s", nonce);
            char first[160]; snprintf(first, sizeof(first), "n,,%s", client_first_bare);
            size_t a = pg_begin(&out, 'p');
            pg_cstr(&out, "SCRAM-SHA-256");
            pg_put32(&out, (int32_t)strlen(first));
            hb_add(&out, first, strlen(first));
            pg_end(&out, a);
        } else if (code == 11) {   /* SASLContinue: server-first */
            size_t sl = len - 4;
            if (!client_first_bare[0] || sl >= sizeof(server_first)) { free(body); snprintf(err, errsz, "unexpected SCRAM message"); return 0; }
            memcpy(server_first, body + 4, sl); server_first[sl] = 0;
            char rnonce[256], salt64[256], iters[32];
            if (!pg_scram_attr(server_first, 'r', rnonce, sizeof(rnonce)) || !pg_scram_attr(server_first, 's', salt64, sizeof(salt64)) ||
                !pg_scram_attr(server_first, 'i', iters, sizeof(iters)) || strncmp(rnonce, nonce, strlen(nonce)) != 0) {
                free(body); snprintf(err, errsz, "the server's SCRAM reply is invalid"); return 0;
            }
            unsigned char salt[192];
            int saltlen = pg_unb64(salt64, salt, sizeof(salt));
            long iter = strtol(iters, NULL, 10);
            if (saltlen <= 0 || iter < 1 || iter > 10000000) { free(body); snprintf(err, errsz, "the server's SCRAM reply is invalid"); return 0; }
            PKCS5_PBKDF2_HMAC(o->password, (int)strlen(o->password), salt, saltlen, (int)iter, EVP_sha256(), 32, salted);
            unsigned char client_key[32], stored_key[32], sig[32], proof[32];
            pg_hmac(salted, 32, "Client Key", 10, client_key);
            SHA256(client_key, 32, stored_key);
            char without_proof[300];
            snprintf(without_proof, sizeof(without_proof), "c=biws,r=%s", rnonce);
            snprintf(auth_message, sizeof(auth_message), "%s,%s,%s", client_first_bare, server_first, without_proof);
            pg_hmac(stored_key, 32, auth_message, strlen(auth_message), sig);
            for (int i = 0; i < 32; i++) proof[i] = client_key[i] ^ sig[i];
            char proof64[64]; pg_b64(proof, 32, proof64);
            char final_msg[400]; snprintf(final_msg, sizeof(final_msg), "%s,p=%s", without_proof, proof64);
            size_t a = pg_begin(&out, 'p'); hb_add(&out, final_msg, strlen(final_msg)); pg_end(&out, a);
        } else if (code == 12) {   /* SASLFinal: check the server knows the password too */
            char v64[128]; unsigned char v[64], server_key[32], expect[32];
            char *sf = glow_must(malloc(len - 4 + 1)); memcpy(sf, body + 4, len - 4); sf[len - 4] = 0;
            int got = pg_scram_attr(sf, 'v', v64, sizeof(v64));
            free(sf);
            if (!got || pg_unb64(v64, v, sizeof(v)) != 32 || !auth_message[0]) { free(body); snprintf(err, errsz, "the server's SCRAM signature is missing"); return 0; }
            pg_hmac(salted, 32, "Server Key", 10, server_key);
            pg_hmac(server_key, 32, auth_message, strlen(auth_message), expect);
            if (CRYPTO_memcmp(v, expect, 32) != 0) { free(body); snprintf(err, errsz, "the server's SCRAM signature is wrong; it may not be the real server"); return 0; }
            scram_done = 1;
            free(body); continue;
        } else {
            free(body);
            snprintf(err, errsz, "the server asks for a login method GlowLang does not support (code %d)", (int)code);
            return 0;
        }
        free(body);
        int sent = pg_send(c, out.p, out.n);
        free(out.p);
        if (!sent) { snprintf(err, errsz, "the connection to the server was lost during login"); return 0; }
    }
    (void)scram_done;
    http_set_timeouts(c->s, o->timeout);
    c->timeout = o->timeout;
    return 1;
}

static void pg_shutdown(PgConn *c) {
    if (c->ssl) { SSL_free(c->ssl); c->ssl = NULL; }
    if (c->s != HTTP_BAD_SOCK) { http_closesock(c->s); c->s = HTTP_BAD_SOCK; }
}

static char *pg_opt_str(Dict *o, const char *key, const char *dflt) {
    Value v = dict_get(o, key);
    if (GET_TYPE(v) == VAL_NONE) return strdup(dflt);
    return value_to_new_cstring(v);
}

/* pg.connect({host, port, user, password, database, sslmode,
               connect_timeout, timeout, application_name}) -> handle */
static Value pg_connect_native(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_DICT) return pg_fail("pg.connect needs a dict of options");
    Dict *d = AS_DICT(args[0]);
    /* Reject incomplete C strings before copying options or opening a socket.
       Never put option contents into the error, even for malformed keys. */
    for (int i = 0; i < d->capacity; i++) {
        Value key = d->keys[i];
        if (GET_TYPE(key) == VAL_NONE) continue;
        if (glow_text_has_nul(key)) return pg_fail("a connection option name contains a NUL character");
        if (glow_text_has_nul(d->values[i])) {
            /* A malformed URL can put private text in an unknown option name. */
            static const char *const names[] = {
                "host", "port", "user", "password", "database", "application_name",
                "sslmode", "connect_timeout", "timeout"
            };
            for (size_t j = 0; j < sizeof(names) / sizeof(names[0]); j++)
                if (strcmp(DICT_KEY_TEXT(key), names[j]) == 0)
                    return pg_fail("connection option %s contains a NUL character", names[j]);
            return pg_fail("a connection option contains a NUL character");
        }
    }
    PgOpts o;
    memset(&o, 0, sizeof(o));
    char *host = pg_opt_str(d, "host", "localhost");
    snprintf(o.host, sizeof(o.host), "%s", host);
    free(host);
    Value v = dict_get(d, "port");
    o.port = GET_TYPE(v) == VAL_INT ? (int)AS_INT(v) : 5432;
    if (o.port <= 0 || o.port > 65535) return pg_fail("port must be between 1 and 65535");
    o.user = pg_opt_str(d, "user", "postgres");
    o.password = pg_opt_str(d, "password", "");
    o.database = pg_opt_str(d, "database", o.user);
    o.appname = pg_opt_str(d, "application_name", "glowlang");
    char *mode = pg_opt_str(d, "sslmode", "prefer");
    if (strcmp(mode, "disable") == 0) o.sslmode = 0;
    else if (strcmp(mode, "prefer") == 0 || strcmp(mode, "allow") == 0) o.sslmode = 1;
    else if (strcmp(mode, "require") == 0) o.sslmode = 2;
    else if (strcmp(mode, "verify-full") == 0 || strcmp(mode, "verify-ca") == 0) o.sslmode = 3;
    else o.sslmode = -1;
    free(mode);
    v = dict_get(d, "connect_timeout");
    o.connect_timeout = (GET_TYPE(v) == VAL_INT || GET_TYPE(v) == VAL_FLOAT) ? val_to_double(v) : 10;
    if (o.connect_timeout <= 0) o.connect_timeout = 10;
    v = dict_get(d, "timeout");
    o.timeout = (GET_TYPE(v) == VAL_INT || GET_TYPE(v) == VAL_FLOAT) ? val_to_double(v) : 0;
    if (o.timeout < 0) o.timeout = 0;
    Value result = value_none();
    if (o.sslmode < 0) { result = pg_fail("sslmode must be disable, prefer, require or verify-full"); goto done; }
    int slot = -1;
    PgConn *c = calloc(1, sizeof(PgConn));
    c->s = HTTP_BAD_SOCK;
    c->busy = 1;
    pthread_mutex_lock(&pg_conns_mutex);
    for (int i = 1; i < PG_MAX_CONNS; i++) if (!pg_conns[i]) { slot = i; break; }
    if (slot >= 0) pg_conns[slot] = c;   /* reserve the slot before letting other threads run */
    pthread_mutex_unlock(&pg_conns_mutex);
    if (slot < 0) { free(c); result = pg_fail("too many open connections"); goto done; }
    char err[1024] = "";
    glow_gil_release();
    int ok = pg_open(c, &o, err, sizeof(err));
    glow_gil_acquire();
    if (!ok) {
        pg_shutdown(c);
        free(c);
        pthread_mutex_lock(&pg_conns_mutex);
        pg_conns[slot] = NULL;
        pthread_mutex_unlock(&pg_conns_mutex);
        if (strncmp(err, "cannot connect", 14) == 0 || strncmp(err, "cannot resolve", 14) == 0) result = pg_fail("%s", err);
        else result = pg_fail("cannot connect to %s:%d: %s", o.host, o.port, err);
        goto done;
    }
    c->busy = 0;
    result = value_int(slot);
done:
    free(o.user); free(o.password); free(o.database); free(o.appname);
    return result;
}

static PgConn *pg_take(Value h, Value *errv) {
    if (GET_TYPE(h) != VAL_INT || AS_INT(h) <= 0 || AS_INT(h) >= PG_MAX_CONNS || !pg_conns[AS_INT(h)]) { *errv = pg_fail("the connection is closed"); return NULL; }
    PgConn *c = pg_conns[AS_INT(h)];
    if (c->broken) { *errv = pg_fail("the connection was lost; open a new one"); return NULL; }
    if (c->busy) { *errv = pg_fail("the connection is in use by another thread; give each thread its own connection"); return NULL; }
    c->busy = 1;
    return c;
}

/* Sends req and reads every message up to ReadyForQuery into raw, as
   [type][int32 length][body] records. Runs without the GIL. */
static int pg_roundtrip(PgConn *c, const HttpBuf *req, HttpBuf *raw, char *err, size_t errsz) {
    if (!pg_send(c, req->p, req->n)) { snprintf(err, errsz, "the connection to the server was lost"); return 0; }
    char last_error[600] = "";
    for (;;) {
        char type; unsigned char *body; size_t len;
        double waited_from = glow_monotonic_s();
        if (!pg_read_msg(c, &type, &body, &len, err, errsz)) {
            if (c->timeout > 0 && glow_monotonic_s() - waited_from >= c->timeout * 0.95)
                snprintf(err, errsz, "the server did not answer within %g second%s; the connection is closed", c->timeout, c->timeout == 1 ? "" : "s");
            else if (last_error[0])   /* the server said why before closing, e.g. an admin ended the session */
                snprintf(err, errsz, "the connection to the server was lost: %s", last_error);
            return 0;
        }
        if (type == 'E') pg_error_text(body, len, last_error, sizeof(last_error));
        if (type == 'N' || type == 'A' || type == 'S') { free(body); continue; }   /* notices, notifications, settings */
        hb_add(raw, &type, 1);
        HttpBuf tmp = { NULL, 0, 0 };
        pg_put32(&tmp, (int32_t)(len + 4));
        hb_add(raw, tmp.p, 4);
        free(tmp.p);
        if (len) hb_add(raw, (const char*)body, len);
        int ready = type == 'Z';
        if (ready) c->tx = len ? (char)body[0] : 'I';
        free(body);
        if (ready) return 1;
    }
}

/* Text of one parameter value, or NULL for SQL NULL. Arrays use the
   PostgreSQL array literal; dicts become JSON. */
static void pg_param_text(Value v, HttpBuf *b, int in_array);
static void pg_array_elem(Value v, HttpBuf *b) {
    int t = GET_TYPE(v);
    if (t == VAL_NONE) { hb_add(b, "NULL", 4); return; }
    if (t == VAL_LIST) { pg_param_text(v, b, 1); return; }
    HttpBuf s = { NULL, 0, 0 };
    pg_param_text(v, &s, 1);
    hb_add(b, "\"", 1);
    for (size_t i = 0; i < s.n; i++) { if (s.p[i] == '"' || s.p[i] == '\\') hb_add(b, "\\", 1); hb_add(b, s.p + i, 1); }
    hb_add(b, "\"", 1);
    free(s.p);
}
static void pg_param_text(Value v, HttpBuf *b, int in_array) {
    int t = GET_TYPE(v);
    if (t == VAL_BOOL) { hb_add(b, AS_BOOL(v) ? "true" : "false", AS_BOOL(v) ? 4 : 5); return; }
    if (t == VAL_FLOAT) {
        double d = AS_FLOAT(v);
        char num[40];
        if (d != d) snprintf(num, sizeof(num), "NaN");
        else if (isinf(d)) snprintf(num, sizeof(num), d > 0 ? "Infinity" : "-Infinity");
        else snprintf(num, sizeof(num), "%.17g", d);
        hb_add(b, num, strlen(num));
        return;
    }
    if (t == VAL_STRING) { hb_add(b, AS_STRING(v), rope_length(v)); return; }
    if (t == VAL_LIST) {
        List *l = AS_LIST(v);
        hb_add(b, "{", 1);
        for (int i = 0; i < l->size; i++) { if (i) hb_add(b, ",", 1); pg_array_elem(l->items[i], b); }
        hb_add(b, "}", 1);
        return;
    }
    if (t == VAL_DICT) {
        JsonBuf jb = { 0 };
        jb_add(&jb, "", 0);
        json_write(v, &jb, 0);
        hb_add(b, jb.p ? jb.p : "null", jb.p ? jb.n : 4);
        free(jb.p);
        return;
    }
    (void)in_array;
    char *s = value_to_new_cstring(v);   /* ints, big ints and anything else */
    if (s) { hb_add(b, s, strlen(s)); free(s); }
}

/* An int column value, exact even past 48 bits. */
static Value pg_int_value(const char *s) {
    errno = 0;
    char *end;
    long long i = strtoll(s, &end, 10);
    if (errno || *end) return value_bigint(bigint_from_string(s));
    if (fits_int48(i)) return value_int(i);
    return value_bigint(bigint_from_int64(i));
}

static Value pg_scalar(uint32_t oid, const char *s, size_t n);

/* A one-dimensional text-format array: {1,2,NULL,"a b"}. Returns 0 if the
   text is not one (for example a multi-dimensional array). */
static int pg_parse_array(uint32_t elem, const char *s, size_t n, Value *out) {
    if (n < 2 || s[0] != '{' || s[n - 1] != '}') return 0;
    List *l = list_new(0);
    Value result = value_list(l);
    size_t i = 1;
    char *buf = glow_must(malloc(n + 1));
    while (i < n - 1) {
        size_t k = 0;
        int quoted = 0;
        if (s[i] == '{') { free(buf); return 0; }
        if (s[i] == '"') {
            quoted = 1; i++;
            while (i < n - 1 && s[i] != '"') { if (s[i] == '\\' && i + 1 < n - 1) i++; buf[k++] = s[i++]; }
            i++;
        } else {
            while (i < n - 1 && s[i] != ',') buf[k++] = s[i++];
        }
        buf[k] = 0;
        if (!quoted && k == 4 && strcmp(buf, "NULL") == 0) list_push(l, value_none());
        else list_push(l, pg_scalar(elem, buf, k));
        if (i < n - 1 && s[i] == ',') i++;
    }
    free(buf);
    *out = result;
    return 1;
}

static uint32_t pg_array_elem_oid(uint32_t oid) {
    switch (oid) {
        case 1000: return 16;   case 1005: return 21;  case 1007: return 23;  case 1016: return 20;
        case 1021: return 700;  case 1022: return 701; case 1009: return 25;  case 1015: return 1043;
        case 1231: return 1700; case 199: return 114;  case 3807: return 3802; case 2951: return 2950;
        default: return 0;
    }
}

static Value pg_scalar(uint32_t oid, const char *s, size_t n) {
    switch (oid) {
        case 16: return value_bool(n > 0 && s[0] == 't');
        case 20: case 21: case 23: case 26: return pg_int_value(s);
        case 700: case 701:
            if (strcmp(s, "NaN") == 0) return value_float(NAN);
            if (strcmp(s, "Infinity") == 0) return value_float(INFINITY);
            if (strcmp(s, "-Infinity") == 0) return value_float(-INFINITY);
            return value_from_double(strtod(s, NULL));
        case 114: case 3802: {
            Value str = value_string_copy_len(s, n);
            Value parsed = native_json_parse(1, &str);
            if (has_exception) { has_exception = 0; pending_exception = value_none(); return str; }
            return parsed;
        }
        default: {
            uint32_t elem = pg_array_elem_oid(oid);
            Value arr;
            if (elem && pg_parse_array(elem, s, n, &arr)) return arr;
            return value_string_copy_len(s, n);
        }
    }
}

/* Turns the raw messages of one exchange into a result dict, or raises. */
static Value pg_build_result(PgConn *c, HttpBuf *raw) {
    List *columns = list_new(0);
    Value columns_v = value_list(columns);
    List *rows = list_new(0);
    Value rows_v = value_list(rows);
    uint32_t oids[1600];
    int ncols = 0;
    char command[128] = "";
    int64_t affected = -1;
    char errtext[1100] = "";
    const unsigned char *p = (const unsigned char*)raw->p, *end = p + raw->n;
    (void)c;
    int malformed = 0;
    while (p + 5 <= end && !malformed) {
        char type = (char)p[0];
        size_t len = (size_t)pg_get32(p + 1) - 4;
        const unsigned char *b = p + 5;
        p = b + len;
        const unsigned char *msg_end = p;   /* every read below stays before this */
        if (type == 'E' && !errtext[0]) pg_error_text(b, len, errtext, sizeof(errtext));
        else if (type == 'T') {
            if (len < 2) { malformed = 1; break; }
            ncols = pg_get16(b);
            if (ncols < 0 || ncols > 1600) { malformed = 1; break; }
            const unsigned char *q = b + 2;
            columns->size = 0;
            for (int i = 0; i < ncols; i++) {
                const char *name = (const char*)q;
                size_t nl = strnlen(name, (size_t)(msg_end - q));
                if (q + nl + 1 + 18 > msg_end) { malformed = 1; break; }
                q += nl + 1;
                oids[i] = (uint32_t)pg_get32(q + 6);
                q += 18;
                list_push(columns, value_string_copy(name));
            }
        } else if (type == 'D') {
            if (len < 2) { malformed = 1; break; }
            int nf = pg_get16(b);
            const unsigned char *q = b + 2;
            List *row = list_new(0);
            Value row_v = value_list(row);
            list_push(rows, row_v);
            for (int i = 0; i < nf; i++) {
                if (q + 4 > msg_end) { malformed = 1; break; }
                int32_t fl = pg_get32(q); q += 4;
                if (fl < 0) { list_push(row, value_none()); continue; }
                if ((size_t)fl > (size_t)(msg_end - q)) { malformed = 1; break; }
                char save = (char)q[fl];
                ((unsigned char*)q)[fl] = 0;   /* the next record's type byte; restored below */
                list_push(row, pg_scalar(i < ncols ? oids[i] : 25, (const char*)q, (size_t)fl));
                ((unsigned char*)q)[fl] = (unsigned char)save;
                q += fl;
            }
        } else if (type == 'C') {
            snprintf(command, sizeof(command), "%.*s", (int)strnlen((const char*)b, len), (const char*)b);
            const char *last = strrchr(command, ' ');
            if (last && isdigit((unsigned char)last[1])) affected = strtoll(last + 1, NULL, 10);
        }
    }
    if (malformed) return pg_fail("the server sent a malformed result");
    if (errtext[0]) return pg_fail("%s", errtext);
    Dict *r = dict_new(4);
    dict_set(r, "columns", columns_v);
    dict_set(r, "rows", rows_v);
    dict_set(r, "command", value_string_copy(command));
    dict_set(r, "affected", value_int(affected));
    return value_dict(r);
}

static Value pg_finish(PgConn *c, HttpBuf *req, int ok_build) {
    if (!ok_build) { free(req->p); c->busy = 0; return value_none(); }
    HttpBuf raw = { NULL, 0, 0 };
    char err[1024] = "";
    glow_gil_release();
    int ok = pg_roundtrip(c, req, &raw, err, sizeof(err));
    glow_gil_acquire();
    free(req->p);
    c->busy = 0;
    if (!ok) {
        free(raw.p);
        c->broken = 1;
        pg_shutdown(c);
        return pg_fail("%s", err);
    }
    Value r = pg_build_result(c, &raw);
    free(raw.p);
    return r;
}

/* pg.query(handle, sql, params) -> {columns, rows, command, affected} */
static Value pg_query_native(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[1]) != VAL_STRING) return pg_fail("query needs SQL text");
    Value e;
    PgConn *c = pg_take(args[0], &e);
    if (!c) return e;
    const char *sql = AS_STRING(args[1]);
    if (strlen(sql) != rope_length(args[1])) { c->busy = 0; return pg_fail("the SQL text contains a NUL character"); }
    List *params = (argc > 2 && GET_TYPE(args[2]) == VAL_LIST) ? AS_LIST(args[2]) : NULL;
    if (argc > 2 && GET_TYPE(args[2]) != VAL_LIST && GET_TYPE(args[2]) != VAL_NONE) { c->busy = 0; return pg_fail("parameters must be a list"); }
    int np = params ? params->size : 0;
    if (np > 65535) { c->busy = 0; return pg_fail("too many parameters (at most 65535)"); }
    HttpBuf req = { NULL, 0, 0 };
    size_t a = pg_begin(&req, 'P');   /* Parse, unnamed statement, types inferred */
    pg_cstr(&req, ""); pg_cstr(&req, sql); pg_put16(&req, 0);
    pg_end(&req, a);
    a = pg_begin(&req, 'B');          /* Bind: all parameters and results in text */
    pg_cstr(&req, ""); pg_cstr(&req, "");
    pg_put16(&req, 0);
    pg_put16(&req, (int16_t)np);
    for (int i = 0; i < np; i++) {
        Value v = params->items[i];
        if (GET_TYPE(v) == VAL_NONE) { pg_put32(&req, -1); continue; }
        HttpBuf t = { NULL, 0, 0 };
        hb_add(&t, "", 0);
        pg_param_text(v, &t, 0);
        if (memchr(t.p, 0, t.n)) { free(t.p); free(req.p); c->busy = 0; return pg_fail("a parameter contains a NUL character"); }
        pg_put32(&req, (int32_t)t.n);
        hb_add(&req, t.p, t.n);
        free(t.p);
    }
    pg_put16(&req, 0);
    pg_end(&req, a);
    a = pg_begin(&req, 'D'); hb_add(&req, "P", 1); pg_cstr(&req, ""); pg_end(&req, a);
    a = pg_begin(&req, 'E'); pg_cstr(&req, ""); pg_put32(&req, 0); pg_end(&req, a);
    a = pg_begin(&req, 'S'); pg_end(&req, a);
    return pg_finish(c, &req, 1);
}

/* pg.script(handle, sql): runs several statements (simple protocol), no
   parameters. For migrations and setup. */
static Value pg_script_native(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[1]) != VAL_STRING) return pg_fail("script needs SQL text");
    Value e;
    PgConn *c = pg_take(args[0], &e);
    if (!c) return e;
    if (strlen(AS_STRING(args[1])) != rope_length(args[1])) { c->busy = 0; return pg_fail("the SQL text contains a NUL character"); }
    HttpBuf req = { NULL, 0, 0 };
    size_t a = pg_begin(&req, 'Q'); pg_cstr(&req, AS_STRING(args[1])); pg_end(&req, a);
    return pg_finish(c, &req, 1);
}

/* pg.status(handle) -> "idle", "transaction" or "failed" */
static Value pg_status_native(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT || AS_INT(args[0]) <= 0 || AS_INT(args[0]) >= PG_MAX_CONNS || !pg_conns[AS_INT(args[0])]) return value_string_copy("closed");
    PgConn *c = pg_conns[AS_INT(args[0])];
    if (c->broken) return value_string_copy("broken");
    return value_string_copy(c->tx == 'T' ? "transaction" : c->tx == 'E' ? "failed" : "idle");
}

static Value pg_server_version_native(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT || AS_INT(args[0]) <= 0 || AS_INT(args[0]) >= PG_MAX_CONNS || !pg_conns[AS_INT(args[0])]) return value_none();
    return value_int(pg_conns[AS_INT(args[0])]->server_version);
}

/* pg.close(handle): says goodbye and closes. Closing twice is fine. */
static Value pg_close_native(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT || AS_INT(args[0]) <= 0 || AS_INT(args[0]) >= PG_MAX_CONNS) return value_none();
    int h = (int)AS_INT(args[0]);
    PgConn *c = pg_conns[h];
    if (!c) return value_none();
    if (c->busy) return pg_fail("the connection is in use by another thread");
    pthread_mutex_lock(&pg_conns_mutex);
    pg_conns[h] = NULL;
    pthread_mutex_unlock(&pg_conns_mutex);
    if (!c->broken) {
        HttpBuf req = { NULL, 0, 0 };
        size_t a = pg_begin(&req, 'X'); pg_end(&req, a);
        glow_gil_release();
        pg_send(c, req.p, req.n);
        if (c->ssl) SSL_shutdown(c->ssl);
        glow_gil_acquire();
        free(req.p);
    }
    pg_shutdown(c);
    free(c);
    return value_none();
}

/* ---- Signing for JWT / OAuth: crypto.base64, crypto.sign, crypto.verify ...
 *
 * GlowLang strings hold text, not arbitrary bytes, so everything binary
 * (digests, signatures, random bytes) stays in C and crosses into GlowLang
 * as base64url text.
 *
 *   crypto.base64(text, url)          text -> base64 (url=true: base64url, no padding)
 *   crypto.unbase64(text)             base64 or base64url -> text (must be UTF-8)
 *   crypto.random_token(n)            n random bytes as base64url
 *   crypto.sha256_b64url(text)        SHA-256 as base64url (PKCE S256)
 *   crypto.sign(alg, key, data)       JWS signature as base64url
 *   crypto.verify(alg, key, data, s)  true / false
 *   crypto.jwk_to_pem(jwk)            a public JWK (RSA or EC) as PEM text
 *
 * alg: HS256 HS384 HS512 (key: a secret), RS256 RS384 RS512 (RSA, at least
 * 2048 bits), ES256 ES384 (EC P-256 / P-384). Private keys and public keys
 * or certificates are PEM text. An HS algorithm refuses a PEM key, which
 * blocks the "algorithm confusion" attack on verifiers.
 */
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <openssl/x509.h>
#include <openssl/ecdsa.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/param_build.h>

static Value jws_fail(const char *fn, const char *msg) {
    char buf[300];
    snprintf(buf, sizeof(buf), "crypto.%s: %s", fn, msg);
    pending_exception = value_string_copy(buf);
    has_exception = 1;
    return value_none();
}

static char *b64_encode(const unsigned char *in, size_t n, int url) {
    size_t cap = 4 * ((n + 2) / 3) + 1;
    char *out = malloc(cap);
    if (!out) return NULL;
    int len = EVP_EncodeBlock((unsigned char*)out, in, (int)n);
    if (url) {
        for (int i = 0; i < len; i++) { if (out[i] == '+') out[i] = '-'; else if (out[i] == '/') out[i] = '_'; }
        while (len > 0 && out[len - 1] == '=') len--;
        out[len] = 0;
    }
    return out;
}

/* Accepts standard and url alphabets, with or without padding.
   Returns malloc'd bytes and their count, or NULL on bad input. */
static unsigned char *b64_decode(const char *in, size_t n, size_t *outn) {
    char *t = malloc(n + 4);
    if (!t) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        if (c == '-') c = '+'; else if (c == '_') c = '/';
        else if (c == '=') continue;
        else if (!(isalnum((unsigned char)c) || c == '+' || c == '/')) { free(t); return NULL; }
        t[k++] = c;
    }
    if (k % 4 == 1) { free(t); return NULL; }
    size_t pad = (4 - k % 4) % 4;
    for (size_t i = 0; i < pad; i++) t[k++] = '=';
    unsigned char *out = glow_must(malloc(k / 4 * 3 + 1));
    int r = k ? EVP_DecodeBlock(out, (unsigned char*)t, (int)k) : 0;
    free(t);
    if (r < 0) { free(out); return NULL; }
    *outn = (size_t)r - pad;
    out[*outn] = 0;
    return out;
}

/* Valid UTF-8 with no NUL (what a GlowLang string can hold). */
static int utf8_ok(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c == 0) return 0;
        if (c < 0x80) { i++; continue; }
        int extra;
        if (c >= 0xC2 && c <= 0xDF) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if (c >= 0xF0 && c <= 0xF4) extra = 3;
        else return 0;
        if (i + (size_t)extra >= n) return 0;
        for (int k = 1; k <= extra; k++) if ((s[i + k] & 0xC0) != 0x80) return 0;
        i += (size_t)extra + 1;
    }
    return 1;
}

/* http.url_decode(text, plus = false): %XX turned back into bytes, as in
   a URL; with plus true, + is a space too (form and query encoding). A %
   not followed by two hex digits stays as it is. If the bytes are not
   valid UTF-8 text, the text is returned unchanged. */
static int hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static Value http_url_decode(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) {
        pending_exception = value_string_copy("http.url_decode: expected text");
        has_exception = 1;
        return value_none();
    }
    int plus = argc > 1 && GET_TYPE(args[1]) == VAL_BOOL && AS_BOOL(args[1]);
    const unsigned char *s = (const unsigned char *)AS_STRING(args[0]);
    size_t n = rope_length(args[0]), k = 0;
    unsigned char *out = malloc(n + 1);
    if (!out) return args[0];
    for (size_t i = 0; i < n; i++) {
        int hi, lo;
        if (s[i] == '%' && i + 2 < n && (hi = hex_val(s[i + 1])) >= 0 && (lo = hex_val(s[i + 2])) >= 0) {
            out[k++] = (unsigned char)(hi * 16 + lo);
            i += 2;
        } else if (plus && s[i] == '+') out[k++] = ' ';
        else out[k++] = s[i];
    }
    out[k] = 0;
    Value v = utf8_ok(out, k) ? value_string_copy((const char *)out) : args[0];
    free(out);
    return v;
}

static int str_arg(Value v, const char **s, size_t *n) {
    if (GET_TYPE(v) != VAL_STRING) return 0;
    *s = (v & MASK_PAYLOAD) ? AS_STRING(v) : "";
    *n = (v & MASK_PAYLOAD) ? rope_length(v) : 0;
    return 1;
}

/* http.url_encode(text): every byte but A-Z a-z 0-9 - . _ ~ as %XX, the
   reverse of url_decode (lib/url.glow's url.encode). */
static Value http_url_encode(int argc, Value *args) {
    const unsigned char *s; size_t n;
    if (argc < 1 || !str_arg(args[0], (const char **)&s, &n)) {
        pending_exception = value_string_copy("http.url_encode: expected text");
        has_exception = 1;
        return value_none();
    }
    static const char hex[] = "0123456789ABCDEF";
    char *out = malloc(n * 3 + 1);
    if (!out) return args[0];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
            out[k++] = (char)c;
        } else {
            out[k++] = '%';
            out[k++] = hex[c >> 4];
            out[k++] = hex[c & 15];
        }
    }
    out[k] = 0;
    Value v = value_string_copy(out);
    free(out);
    return v;
}

static Value crypto_base64_native(int argc, Value *args) {
    size_t n = 0;
    const unsigned char *data = argc ? text_or_uint8_bytes(args[0], &n) : NULL;
    if (!data) return jws_fail("base64", "needs text or a uint8 buffer");
    /* EVP_EncodeBlock returns the padded length as an int. */
    if (n > (INT_MAX / 4) * 3) return jws_fail("base64", "encoded text is too long");
    int url = argc > 1 && GET_TYPE(args[1]) == VAL_BOOL && AS_BOOL(args[1]);
    char *out = b64_encode(data, n, url);
    if (!out) return jws_fail("base64", "out of memory");
    Value v = value_string_copy(out);
    free(out);
    return v;
}

static Value crypto_unbase64_native(int argc, Value *args) {
    const char *s; size_t n, outn = 0;
    if (argc < 1 || !str_arg(args[0], &s, &n)) return jws_fail("unbase64", "needs text");
    unsigned char *out = b64_decode(s, n, &outn);
    if (!out) return jws_fail("unbase64", "the text is not valid base64");
    if (!utf8_ok(out, outn)) { free(out); return jws_fail("unbase64", "the decoded bytes are not text (binary data or invalid UTF-8)"); }
    Value v = value_string_copy_len((const char*)out, outn);
    free(out);
    return v;
}

static Value crypto_random_token_native(int argc, Value *args) {
    int64_t n;
    if (!random_count_arg(argc, args, "crypto.random_token", &n)) return value_none();
    unsigned char *buf = malloc((size_t)n);
    if (!buf || RAND_bytes(buf, (int)n) != 1) { free(buf); return jws_fail("random_token", "the secure random source failed"); }
    char *out = b64_encode(buf, (size_t)n, 1);
    OPENSSL_cleanse(buf, (size_t)n);
    free(buf);
    Value v = value_string_copy(out ? out : "");
    free(out);
    return v;
}

static Value crypto_sha256_b64url_native(int argc, Value *args) {
    const char *s; size_t n;
    if (argc < 1 || !str_arg(args[0], &s, &n)) return jws_fail("sha256_b64url", "needs text");
    unsigned char md[32];
    SHA256((const unsigned char*)s, n, md);
    char *out = b64_encode(md, 32, 1);
    Value v = value_string_copy(out);
    free(out);
    return v;
}

typedef struct { const char *name; int kind; const EVP_MD *(*md)(void); int ec_bytes; const char *curve; } JwsAlg;
/* kind: 1 HMAC, 2 RSA PKCS#1 v1.5, 3 ECDSA */
static const JwsAlg *jws_alg(const char *name, size_t len) {
    if (memchr(name, 0, len)) return NULL;
    static const JwsAlg algs[] = {
        { "HS256", 1, EVP_sha256, 0, NULL }, { "HS384", 1, EVP_sha384, 0, NULL }, { "HS512", 1, EVP_sha512, 0, NULL },
        { "RS256", 2, EVP_sha256, 0, NULL }, { "RS384", 2, EVP_sha384, 0, NULL }, { "RS512", 2, EVP_sha512, 0, NULL },
        { "ES256", 3, EVP_sha256, 32, "prime256v1" }, { "ES384", 3, EVP_sha384, 48, "secp384r1" },
    };
    for (size_t i = 0; i < sizeof(algs) / sizeof(algs[0]); i++) if (strcmp(algs[i].name, name) == 0) return &algs[i];
    return NULL;
}

/* Loads a PEM key. want_private: a private key; otherwise a public key,
   a certificate or a private key (its public half is used). */
static EVP_PKEY *jws_load_key(const char *pem, size_t n, int want_private) {
    EVP_PKEY *k = NULL;
    BIO *b = BIO_new_mem_buf(pem, (int)n);
    if (!b) return NULL;
    if (want_private) k = PEM_read_bio_PrivateKey(b, NULL, NULL, (void*)"");
    else {
        k = PEM_read_bio_PUBKEY(b, NULL, NULL, NULL);
        if (!k) {
            (void)BIO_reset(b);
            X509 *x = PEM_read_bio_X509(b, NULL, NULL, NULL);
            if (x) { k = X509_get_pubkey(x); X509_free(x); }
        }
        if (!k) { (void)BIO_reset(b); k = PEM_read_bio_PrivateKey(b, NULL, NULL, (void*)""); }
    }
    BIO_free(b);
    ERR_clear_error();
    return k;
}

/* NULL if the key suits the algorithm, else why not. */
static const char *jws_check_key(const JwsAlg *a, EVP_PKEY *k) {
    if (a->kind == 2) {
        if (EVP_PKEY_get_base_id(k) != EVP_PKEY_RSA) return "the key is not an RSA key";
        if (EVP_PKEY_get_bits(k) < 2048) return "RSA keys must be at least 2048 bits";
    } else if (a->kind == 3) {
        if (EVP_PKEY_get_base_id(k) != EVP_PKEY_EC) return "the key is not an EC key";
        char group[64] = "";
        size_t gl = 0;
        if (!EVP_PKEY_get_utf8_string_param(k, OSSL_PKEY_PARAM_GROUP_NAME, group, sizeof(group), &gl) || strcmp(group, a->curve) != 0)
            return a->ec_bytes == 32 ? "ES256 needs a P-256 key" : "ES384 needs a P-384 key";
    }
    return NULL;
}

static int looks_like_pem(const char *s, size_t n) {
    for (size_t i = 0; i + 10 <= n; i++) if (memcmp(s + i, "-----BEGIN", 10) == 0) return 1;
    return 0;
}

static Value crypto_sign_native(int argc, Value *args) {
    const char *alg, *key, *data; size_t an, kn, dn;
    if (argc < 3 || !str_arg(args[0], &alg, &an) || !str_arg(args[1], &key, &kn) || !str_arg(args[2], &data, &dn))
        return jws_fail("sign", "needs (alg, key, data) as text");
    const JwsAlg *a = jws_alg(alg, an);
    if (!a) return jws_fail("sign", "unsupported algorithm (use HS256/384/512, RS256/384/512, ES256 or ES384)");
    unsigned char sig[1024];
    size_t sl = sizeof(sig);
    if (a->kind == 1) {
        if (kn == 0) return jws_fail("sign", "the HMAC secret is empty");
        if (looks_like_pem(key, kn)) return jws_fail("sign", "an HS algorithm needs a shared secret, not a PEM key");
        unsigned int ul = 0;
        if (!HMAC(a->md(), key, (int)kn, (const unsigned char*)data, dn, sig, &ul)) return jws_fail("sign", "HMAC failed");
        sl = ul;
    } else {
        EVP_PKEY *k = jws_load_key(key, kn, 1);
        if (!k) return jws_fail("sign", "the key is not a PEM private key");
        const char *why = jws_check_key(a, k);
        if (why) { EVP_PKEY_free(k); return jws_fail("sign", why); }
        EVP_MD_CTX *ctx = EVP_MD_CTX_new();
        unsigned char der[1024];
        size_t derl = sizeof(der);
        int ok = ctx && EVP_DigestSignInit(ctx, NULL, a->md(), NULL, k) == 1 &&
                 EVP_DigestSign(ctx, a->kind == 3 ? der : sig, a->kind == 3 ? &derl : &sl, (const unsigned char*)data, dn) == 1;
        EVP_MD_CTX_free(ctx);
        EVP_PKEY_free(k);
        if (!ok) { ERR_clear_error(); return jws_fail("sign", "signing failed"); }
        if (a->kind == 3) {   /* DER (r, s) -> fixed-size r || s as JWS wants */
            const unsigned char *p = der;
            ECDSA_SIG *es = d2i_ECDSA_SIG(NULL, &p, (long)derl);
            if (!es) return jws_fail("sign", "signing failed");
            const BIGNUM *r, *s;
            ECDSA_SIG_get0(es, &r, &s);
            memset(sig, 0, (size_t)a->ec_bytes * 2);
            BN_bn2binpad(r, sig, a->ec_bytes);
            BN_bn2binpad(s, sig + a->ec_bytes, a->ec_bytes);
            ECDSA_SIG_free(es);
            sl = (size_t)a->ec_bytes * 2;
        }
    }
    char *out = b64_encode(sig, sl, 1);
    OPENSSL_cleanse(sig, sizeof(sig));
    Value v = value_string_copy(out);
    free(out);
    return v;
}

static Value crypto_verify_native(int argc, Value *args) {
    const char *alg, *key, *data, *sig64; size_t an, kn, dn, sn;
    if (argc < 4 || !str_arg(args[0], &alg, &an) || !str_arg(args[1], &key, &kn) || !str_arg(args[2], &data, &dn) || !str_arg(args[3], &sig64, &sn))
        return jws_fail("verify", "needs (alg, key, data, signature) as text");
    const JwsAlg *a = jws_alg(alg, an);
    if (!a) return jws_fail("verify", "unsupported algorithm (use HS256/384/512, RS256/384/512, ES256 or ES384)");
    size_t sigl = 0;
    unsigned char *sig = b64_decode(sig64, sn, &sigl);
    if (!sig) return value_bool(0);
    int good = 0;
    if (a->kind == 1) {
        if (kn == 0 || looks_like_pem(key, kn)) { free(sig); return jws_fail("verify", "an HS algorithm needs a shared secret, not a PEM key"); }
        unsigned char md[EVP_MAX_MD_SIZE]; unsigned int ml = 0;
        HMAC(a->md(), key, (int)kn, (const unsigned char*)data, dn, md, &ml);
        good = ml == sigl && CRYPTO_memcmp(md, sig, ml) == 0;
    } else {
        EVP_PKEY *k = jws_load_key(key, kn, 0);
        if (!k) { free(sig); return jws_fail("verify", "the key is not a PEM public key, certificate or private key"); }
        const char *why = jws_check_key(a, k);
        if (why) { EVP_PKEY_free(k); free(sig); return jws_fail("verify", why); }
        unsigned char der[256];
        const unsigned char *check = sig;
        size_t checkl = sigl;
        int shape_ok = 1;
        if (a->kind == 3) {   /* r || s -> DER for OpenSSL */
            shape_ok = sigl == (size_t)a->ec_bytes * 2;
            if (shape_ok) {
                ECDSA_SIG *es = ECDSA_SIG_new();
                BIGNUM *r = BN_bin2bn(sig, a->ec_bytes, NULL), *s = BN_bin2bn(sig + a->ec_bytes, a->ec_bytes, NULL);
                ECDSA_SIG_set0(es, r, s);
                unsigned char *p = der;
                int dl = i2d_ECDSA_SIG(es, &p);
                ECDSA_SIG_free(es);
                shape_ok = dl > 0;
                check = der; checkl = (size_t)dl;
            }
        }
        if (shape_ok) {
            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            good = ctx && EVP_DigestVerifyInit(ctx, NULL, a->md(), NULL, k) == 1 &&
                   EVP_DigestVerify(ctx, check, checkl, (const unsigned char*)data, dn) == 1;
            EVP_MD_CTX_free(ctx);
        }
        EVP_PKEY_free(k);
        ERR_clear_error();
    }
    free(sig);
    return value_bool(good);
}

/* A public JWK ({"kty": "RSA", "n", "e"} or {"kty": "EC", "crv", "x", "y"})
   as PEM, for verifying tokens from a provider's JWKS endpoint. */
static unsigned char *jwk_field(Dict *d, const char *name, size_t *n) {
    Value v = dict_get(d, name);
    if (GET_TYPE(v) != VAL_STRING || !(v & MASK_PAYLOAD)) return NULL;
    return b64_decode(AS_STRING(v), rope_length(v), n);
}

static Value crypto_jwk_to_pem_native(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_DICT) return jws_fail("jwk_to_pem", "needs a JWK dict");
    Dict *d = AS_DICT(args[0]);
    Value kty = dict_get(d, "kty");
    if (GET_TYPE(kty) != VAL_STRING) return jws_fail("jwk_to_pem", "the JWK has no kty");
    Value crv = dict_get(d, "crv");
    if (crypto_has_nul(kty) || crypto_has_nul(crv))
        return jws_fail("jwk_to_pem", "the key type or curve contains a NUL character");
    EVP_PKEY *k = NULL;
    EVP_PKEY_CTX *pc = NULL;
    OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
    OSSL_PARAM *params = NULL;
    BIGNUM *bn_n = NULL, *bn_e = NULL;
    unsigned char *a = NULL, *b = NULL, *pt = NULL;
    size_t an = 0, bnl = 0;
    const char *err = NULL;
    if (strcmp(AS_STRING(kty), "RSA") == 0) {
        a = jwk_field(d, "n", &an); b = jwk_field(d, "e", &bnl);
        if (!a || !b || an == 0 || bnl == 0) err = "an RSA JWK needs n and e";
        else {
            bn_n = BN_bin2bn(a, (int)an, NULL); bn_e = BN_bin2bn(b, (int)bnl, NULL);
            OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_N, bn_n);
            OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_E, bn_e);
            params = OSSL_PARAM_BLD_to_param(bld);
            pc = EVP_PKEY_CTX_new_from_name(NULL, "RSA", NULL);
        }
    } else if (strcmp(AS_STRING(kty), "EC") == 0) {
        const char *group = NULL; size_t len = 0;
        if (GET_TYPE(crv) == VAL_STRING && strcmp(AS_STRING(crv), "P-256") == 0) { group = "prime256v1"; len = 32; }
        else if (GET_TYPE(crv) == VAL_STRING && strcmp(AS_STRING(crv), "P-384") == 0) { group = "secp384r1"; len = 48; }
        a = jwk_field(d, "x", &an); b = jwk_field(d, "y", &bnl);
        if (!group) err = "only the P-256 and P-384 curves are supported";
        else if (!a || !b || an != len || bnl != len) err = "an EC JWK needs x and y of the curve's size";
        else {
            pt = malloc(1 + 2 * len);
            pt[0] = 4; memcpy(pt + 1, a, len); memcpy(pt + 1 + len, b, len);
            OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, group, 0);
            OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, pt, 1 + 2 * len);
            params = OSSL_PARAM_BLD_to_param(bld);
            pc = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
        }
    } else err = "kty must be RSA or EC";
    if (!err && (!pc || !params || EVP_PKEY_fromdata_init(pc) != 1 || EVP_PKEY_fromdata(pc, &k, EVP_PKEY_PUBLIC_KEY, params) != 1))
        err = "the key data is invalid";
    Value result = value_none();
    if (!err) {
        BIO *out = BIO_new(BIO_s_mem());
        if (out && PEM_write_bio_PUBKEY(out, k)) {
            char *p; long n = BIO_get_mem_data(out, &p);
            result = value_string_copy_len(p, (size_t)n);
        } else err = "cannot write the key";
        BIO_free(out);
    }
    EVP_PKEY_free(k); EVP_PKEY_CTX_free(pc); OSSL_PARAM_free(params); OSSL_PARAM_BLD_free(bld);
    BN_free(bn_n); BN_free(bn_e); free(a); free(b); free(pt);
    ERR_clear_error();
    if (err) return jws_fail("jwk_to_pem", err);
    return result;
}

/* crypto.generate_keypair(alg) -> {"private": PEM, "public": PEM} for
   RS256/384/512 (RSA 2048, or "bits" 3072/4096 as a second argument),
   ES256 (P-256) or ES384 (P-384). */
static Value crypto_generate_keypair_native(int argc, Value *args) {
    const char *alg; size_t an;
    if (argc < 1 || !str_arg(args[0], &alg, &an)) return jws_fail("generate_keypair", "needs an algorithm such as RS256 or ES256");
    const JwsAlg *a = jws_alg(alg, an);
    if (!a || a->kind == 1) return jws_fail("generate_keypair", "use RS256, RS384, RS512, ES256 or ES384 (HS algorithms use crypto.random_token(32) as the secret)");
    EVP_PKEY *k = NULL;
    if (a->kind == 2) {
        int bits = argc > 1 && GET_TYPE(args[1]) == VAL_INT ? (int)AS_INT(args[1]) : 2048;
        if (bits != 2048 && bits != 3072 && bits != 4096) return jws_fail("generate_keypair", "RSA keys are 2048, 3072 or 4096 bits");
        glow_gil_release();
        k = EVP_RSA_gen((unsigned int)bits);
        glow_gil_acquire();
    } else {
        k = EVP_EC_gen(a->curve);
    }
    if (!k) { ERR_clear_error(); return jws_fail("generate_keypair", "key generation failed"); }
    BIO *priv = BIO_new(BIO_s_mem()), *pub = BIO_new(BIO_s_mem());
    Value result = value_none();
    if (priv && pub && PEM_write_bio_PrivateKey(priv, k, NULL, NULL, 0, NULL, NULL) && PEM_write_bio_PUBKEY(pub, k)) {
        char *p1, *p2;
        long n1 = BIO_get_mem_data(priv, &p1), n2 = BIO_get_mem_data(pub, &p2);
        Dict *d = dict_new(2);
        dict_set(d, "private", value_string_copy_len(p1, (size_t)n1));
        dict_set(d, "public", value_string_copy_len(p2, (size_t)n2));
        result = value_dict(d);
    }
    BIO_free(priv); BIO_free(pub); EVP_PKEY_free(k);
    if (GET_TYPE(result) == VAL_NONE) return jws_fail("generate_keypair", "cannot write the keys");
    return result;
}

/* crypto.pem_to_jwk(pem) -> the public JWK of a PEM key or certificate
   ({"kty": "RSA", "n", "e"} or {"kty": "EC", "crv", "x", "y"}), for
   publishing your own JWKS. */
static void jwk_put_bn(Dict *d, const char *name, const BIGNUM *bn, int pad) {
    int n = pad ? pad : BN_num_bytes(bn);
    unsigned char *buf = malloc((size_t)(n ? n : 1));
    BN_bn2binpad(bn, buf, n);
    char *t = b64_encode(buf, (size_t)n, 1);
    dict_set(d, name, value_string_copy(t));
    free(t); free(buf);
}

static Value crypto_pem_to_jwk_native(int argc, Value *args) {
    const char *pem; size_t n;
    if (argc < 1 || !str_arg(args[0], &pem, &n)) return jws_fail("pem_to_jwk", "needs PEM text");
    EVP_PKEY *k = jws_load_key(pem, n, 0);
    if (!k) return jws_fail("pem_to_jwk", "the text is not a PEM key or certificate");
    Dict *d = dict_new(4);
    Value result = value_dict(d);
    const char *err = NULL;
    if (EVP_PKEY_get_base_id(k) == EVP_PKEY_RSA) {
        BIGNUM *bn_n = NULL, *bn_e = NULL;
        if (EVP_PKEY_get_bn_param(k, OSSL_PKEY_PARAM_RSA_N, &bn_n) && EVP_PKEY_get_bn_param(k, OSSL_PKEY_PARAM_RSA_E, &bn_e)) {
            dict_set(d, "kty", value_string_copy("RSA"));
            jwk_put_bn(d, "n", bn_n, 0);
            jwk_put_bn(d, "e", bn_e, 0);
        } else err = "cannot read the RSA key";
        BN_free(bn_n); BN_free(bn_e);
    } else if (EVP_PKEY_get_base_id(k) == EVP_PKEY_EC) {
        char group[64] = ""; size_t gl = 0;
        EVP_PKEY_get_utf8_string_param(k, OSSL_PKEY_PARAM_GROUP_NAME, group, sizeof(group), &gl);
        int len = strcmp(group, "prime256v1") == 0 ? 32 : strcmp(group, "secp384r1") == 0 ? 48 : 0;
        BIGNUM *x = NULL, *y = NULL;
        if (!len) err = "only P-256 and P-384 keys are supported";
        else if (EVP_PKEY_get_bn_param(k, OSSL_PKEY_PARAM_EC_PUB_X, &x) && EVP_PKEY_get_bn_param(k, OSSL_PKEY_PARAM_EC_PUB_Y, &y)) {
            dict_set(d, "kty", value_string_copy("EC"));
            dict_set(d, "crv", value_string_copy(len == 32 ? "P-256" : "P-384"));
            jwk_put_bn(d, "x", x, len);
            jwk_put_bn(d, "y", y, len);
        } else err = "cannot read the EC key";
        BN_free(x); BN_free(y);
    } else err = "only RSA and EC keys are supported";
    EVP_PKEY_free(k);
    ERR_clear_error();
    if (err) return jws_fail("pem_to_jwk", err);
    return result;
}

static Value os_time(int argc, Value *args) { (void)argc; (void)args; struct timeval tv; gettimeofday(&tv, NULL); return value_float(tv.tv_sec + tv.tv_usec / 1000000.0); }

#include <time.h>
/* Regular expressions use GlowLang's own engine (regex.c) on every platform,
   so patterns behave identically on Windows, Linux and macOS. */
typedef struct GlowRegex GlowRegex;

/* A growable byte buffer for building re results. */
typedef struct { char *p; size_t n, cap; } ReBuf;
static void rb_add(ReBuf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *more = realloc(b->p, cap);
        if (!more) { glow_no_memory(); return; }
        b->p = more; b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}

GlowRegex *glow_regex_compile(const char *pattern, char *err, size_t errlen);
void glow_regex_free(GlowRegex *re);
GlowRegex *glow_regex_cached(const char *pattern, char *err, size_t errlen);
int glow_regex_groups(const GlowRegex *re);
const char *glow_regex_group_name(const GlowRegex *re, int i);
int glow_regex_each(const GlowRegex *re, const char *text, int len, int limit,
                    int (*on_match)(void *ctx, const int *caps), void *ctx);

/* The compiled args[0], raising the error if it is not a valid pattern. It
   comes from a cache and is shared: callers must not free it. */
static GlowRegex *re_compile_arg(Value pattern, const char *fn) {
    char err[160];
    if (GET_TYPE(pattern) != VAL_STRING) {
        snprintf(err, sizeof(err), "re.%s: the pattern must be a string", fn);
        pending_exception = value_string_copy(err); has_exception = 1;
        return NULL;
    }
    const char *p = AS_STRING(pattern);
    if (strlen(p) != rope_length(pattern)) {
        snprintf(err, sizeof(err), "re.%s: the pattern contains a zero byte", fn);
        pending_exception = value_string_copy(err); has_exception = 1;
        return NULL;
    }
    GlowRegex *re = glow_regex_cached(p, err, sizeof(err));
    if (!re) { pending_exception = value_string_copy(err); has_exception = 1; }
    return re;
}

static int re_text_arg(Value text, const char *fn) {
    if (GET_TYPE(text) == VAL_STRING) return 1;
    char err[120];
    snprintf(err, sizeof(err), "re.%s: the text must be a string", fn);
    pending_exception = value_string_copy(err); has_exception = 1;
    return 0;
}

/* A match as a dict: text, start, end, groups (a list, none for a group
   that did not take part) and named (name -> text). */
static Value re_match_dict(const GlowRegex *re, const char *text, const int *caps, int64_t start_char, int64_t end_char) {
    Dict *m = dict_new(8);
    dict_set(m, "text", value_string_copy_len(text + caps[0], (size_t)(caps[1] - caps[0])));
    dict_set(m, "start", value_int(start_char));
    dict_set(m, "end", value_int(end_char));
    int ng = glow_regex_groups(re);
    List *groups = list_new(ng);
    Dict *named = dict_new(4);
    for (int g = 1; g <= ng; g++) {
        Value v = caps[2 * g] >= 0 && caps[2 * g + 1] >= 0
            ? value_string_copy_len(text + caps[2 * g], (size_t)(caps[2 * g + 1] - caps[2 * g]))
            : value_none();
        list_push(groups, v);
        const char *name = glow_regex_group_name(re, g);
        if (name) dict_set(named, name, v);
    }
    dict_set(m, "groups", value_list(groups));
    dict_set(m, "named", value_dict(named));
    return value_dict(m);
}

/* text_v is the text as a value; (byte, ch) is a cursor for turning the
   byte offsets the matcher reports into character positions, moved forward
   as matches arrive in order. */
typedef struct { const GlowRegex *re; const char *text; List *out; int mode; Value text_v; size_t byte; int64_t ch; } ReCollect;

/* The character position of byte offset `at` (matches come in order). */
static int64_t re_char_pos(ReCollect *c, size_t at) {
    if (at < c->byte) { c->byte = 0; c->ch = 0; }
    size_t n = rope_length(c->text_v);
    while (c->byte < at && c->byte < n) { c->byte = glow_utf8_step(c->text, c->byte, n); c->ch++; }
    return c->ch;
}

/* mode 0: match dicts; 1: findall values (the match, its one group, or a
   list of its groups). */
static int re_collect(void *ctx, const int *caps) {
    ReCollect *c = ctx;
    if (c->mode == 0) {
        int64_t a = re_char_pos(c, (size_t)caps[0]), b = re_char_pos(c, (size_t)caps[1]);
        list_push(c->out, re_match_dict(c->re, c->text, caps, a, b));
        return has_exception;
    }
    int ng = glow_regex_groups(c->re);
    if (ng == 0) {
        list_push(c->out, value_string_copy_len(c->text + caps[0], (size_t)(caps[1] - caps[0])));
    } else {
        List *row = list_new(ng);
        for (int g = 1; g <= ng; g++) {
            int s = caps[2 * g], e = caps[2 * g + 1];
            list_push(row, s >= 0 && e >= 0 ? value_string_copy_len(c->text + s, (size_t)(e - s)) : value_string_copy(""));
        }
        list_push(c->out, ng == 1 ? row->items[0] : value_list(row));
    }
    return has_exception;
}

/* re_native.find(pattern, text): the first match or none. */
static Value native_re_find(int argc, Value *args) {
    if (argc < 2) return value_none();
    GlowRegex *re = re_compile_arg(args[0], "find");
    if (!re) return value_none();
    if (!re_text_arg(args[1], "find")) return value_none();
    const char *text = AS_STRING(args[1]);
    ReCollect c = { re, text, list_new(1), 0, args[1], 0, 0 };
    glow_regex_each(re, text, (int)rope_length(args[1]), 1, re_collect, &c);
    Value r = c.out->size ? c.out->items[0] : value_none();
    return r;
}

/* re_native.all(pattern, text, findall_mode): every match, as match dicts
   or (findall_mode) as findall values. */
static Value native_re_all(int argc, Value *args) {
    if (argc < 2) return value_list(list_new(0));
    GlowRegex *re = re_compile_arg(args[0], "findall");
    if (!re) return value_none();
    if (!re_text_arg(args[1], "findall")) return value_none();
    const char *text = AS_STRING(args[1]);
    ReCollect c = { re, text, list_new(4), argc > 2 && GET_TYPE(args[2]) == VAL_BOOL && AS_BOOL(args[2]), args[1], 0, 0 };
    glow_regex_each(re, text, (int)rope_length(args[1]), 0, re_collect, &c);
    return value_list(c.out);
}

typedef struct {
    const GlowRegex *re; const char *text; const char *repl; size_t repl_len;
    ReBuf sb; int last; const char *err;
    int plain;   /* the replacement has no backslash */
} ReReplace;

/* Appends the replacement for one match: \1..\99 and \g<name> / \g<1>
   insert groups, \\ a backslash; other text is copied. */
static int re_replace_one(void *ctx, const int *caps) {
    ReReplace *r = ctx;
    rb_add(&r->sb, r->text + r->last, (size_t)(caps[0] - r->last));
    if (r->plain) { rb_add(&r->sb, r->repl, r->repl_len); r->last = caps[1]; return has_exception; }
    int ng = glow_regex_groups(r->re);
    for (const char *p = r->repl, *stop = p + r->repl_len; p < stop; p++) {
        if (*p != '\\' || !p[1]) { rb_add(&r->sb, p, 1); continue; }
        int g = -1;
        if (p[1] == '\\') { rb_add(&r->sb, "\\", 1); p++; continue; }
        if (p[1] >= '0' && p[1] <= '9') {
            g = p[1] - '0'; p++;
            if (p[1] >= '0' && p[1] <= '9' && g * 10 + (p[1] - '0') <= ng) { g = g * 10 + (p[1] - '0'); p++; }
        } else if (p[1] == 'g' && p[2] == '<') {
            const char *name = p + 3, *end = strchr(name, '>');
            if (!end) { r->err = "re.replace: unterminated \\g<...> in the replacement"; return 1; }
            size_t nlen = (size_t)(end - name);
            char buf[64];
            if (nlen == 0 || nlen >= sizeof(buf)) { r->err = "re.replace: bad group name in the replacement"; return 1; }
            memcpy(buf, name, nlen); buf[nlen] = '\0';
            if (buf[0] >= '0' && buf[0] <= '9') g = atoi(buf);
            else for (int i = 1; i <= ng; i++) {
                const char *gn = glow_regex_group_name(r->re, i);
                if (gn && strcmp(gn, buf) == 0) { g = i; break; }
            }
            if (g < 0) { r->err = "re.replace: unknown group name in the replacement"; return 1; }
            p = end;
        } else { rb_add(&r->sb, p, 1); continue; }
        if (g > ng) { r->err = "re.replace: the replacement refers to a group the pattern does not have"; return 1; }
        int s = caps[2 * g], e = caps[2 * g + 1];
        if (s >= 0 && e >= 0) rb_add(&r->sb, r->text + s, (size_t)(e - s));
    }
    r->last = caps[1];
    return has_exception;   /* no memory: stop */
}

/* re_native.replace(pattern, text, replacement, count): count 0 replaces
   every match. */
static Value native_re_replace(int argc, Value *args) {
    if (argc < 3) return value_none();
    GlowRegex *re = re_compile_arg(args[0], "replace");
    if (!re) return value_none();
    if (!re_text_arg(args[1], "replace") || !re_text_arg(args[2], "replace")) return value_none();
    const char *text = AS_STRING(args[1]);
    int count = argc > 3 && GET_TYPE(args[3]) == VAL_INT ? (int)AS_INT(args[3]) : 0;
    ReReplace r = { re, text, AS_STRING(args[2]), rope_length(args[2]), { NULL, 0, 0 }, 0, NULL, 0 };
    r.plain = !memchr(r.repl, '\\', r.repl_len);
    glow_regex_each(re, text, (int)rope_length(args[1]), count, re_replace_one, &r);
    if (r.err) { free(r.sb.p); pending_exception = value_string_copy(r.err); has_exception = 1; return value_none(); }
    rb_add(&r.sb, text + r.last, rope_length(args[1]) - (size_t)r.last);
    Value out = value_string_copy_len(r.sb.p ? r.sb.p : "", r.sb.n);
    free(r.sb.p);
    return out;
}

typedef struct { const GlowRegex *re; const char *text; List *out; int last; } ReSplit;

/* Text between matches, plus each match's groups (as Python does). An
   empty match at the very start splits nothing off. */
static int re_split_one(void *ctx, const int *caps) {
    ReSplit *s = ctx;
    if (caps[1] == 0 && caps[0] == 0) return 0;
    list_push(s->out, value_string_copy_len(s->text + s->last, (size_t)(caps[0] - s->last)));
    int ng = glow_regex_groups(s->re);
    for (int g = 1; g <= ng; g++) {
        int a = caps[2 * g], b = caps[2 * g + 1];
        list_push(s->out, a >= 0 && b >= 0 ? value_string_copy_len(s->text + a, (size_t)(b - a)) : value_none());
    }
    s->last = caps[1];
    return has_exception;
}

/* re_native.split(pattern, text, maxsplit): maxsplit 0 splits at every
   match. */
static Value native_re_split(int argc, Value *args) {
    if (argc < 2) return value_none();
    GlowRegex *re = re_compile_arg(args[0], "split");
    if (!re) return value_none();
    if (!re_text_arg(args[1], "split")) return value_none();
    const char *text = AS_STRING(args[1]);
    int maxsplit = argc > 2 && GET_TYPE(args[2]) == VAL_INT ? (int)AS_INT(args[2]) : 0;
    ReSplit s = { re, text, list_new(4), 0 };
    glow_regex_each(re, text, (int)rope_length(args[1]), maxsplit, re_split_one, &s);
    list_push(s.out, value_string_copy_len(text + s.last, rope_length(args[1]) - (size_t)s.last));
    return value_list(s.out);
}

/* re_native.escape(text): text with every regex metacharacter escaped. */
static Value native_re_escape(int argc, Value *args) {
    if (argc < 1 || !re_text_arg(args[0], "escape")) return value_none();
    ReBuf sb = { NULL, 0, 0 };
    for (const char *p = AS_STRING(args[0]), *stop = p + rope_length(args[0]); p < stop; p++) {
        if (*p && strchr("\\.^$|?*+()[]{}-/", *p)) rb_add(&sb, "\\", 1);
        rb_add(&sb, p, 1);
    }
    Value out = value_string_copy_len(sb.p ? sb.p : "", sb.n);
    free(sb.p);
    return out;
}

static int re_first(void *ctx, const int *caps) {
    memcpy(ctx, caps, 2 * sizeof *caps);
    return 1;
}

/* Whether args[0] matches somewhere in args[1], and where. */
static int re_first_match(int argc, Value *args, const char *fn, int span[2]) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_STRING) return 0;
    GlowRegex *re = re_compile_arg(args[0], fn);
    return re && glow_regex_each(re, AS_STRING(args[1]), (int)rope_length(args[1]), 1, re_first, span);
}

static Value native_re_match(int argc, Value *args) {
    int span[2];
    return value_bool(re_first_match(argc, args, "match", span));
}

static Value native_re_search(int argc, Value *args) {
    int span[2];
    if (!re_first_match(argc, args, "search", span)) return value_none();
    return value_string_copy_len(AS_STRING(args[1]) + span[0], (size_t)(span[1] - span[0]));
}

/* A socket listening at host:port (port 0: one the system picks), or -1.
   Without a host it listens on 127.0.0.1, so only this computer can
   connect: a server is reachable from the network only when the program
   asks for it, with "0.0.0.0" (every network) or one of the computer's
   addresses. A port another socket listens on fails everywhere: on Windows
   SO_REUSEADDR would let this socket take that port over, so it is set only
   where it just allows binding a port whose old connections are closing. */
static int listen_socket(int64_t port, const char *host, int backlog) {
    if (port < 0 || port > 65535) return -1;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    if (getaddrinfo(host ? host : "127.0.0.1", NULL, &hints, &res) != 0 || !res) return -1;
    struct sockaddr_in addr;
    memcpy(&addr, res->ai_addr, sizeof(addr));
    freeaddrinfo(res);
    addr.sin_port = htons((uint16_t)port);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
#ifndef _WIN32
    int opt = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
#endif
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(s, backlog) < 0) { close(s); return -1; }
    return s;
}
/* The optional host argument of the listen functions: none means this
   computer only. */
static const char *listen_host(int argc, Value *args, int i) {
    return argc > i && GET_TYPE(args[i]) == VAL_STRING ? AS_STRING(args[i]) : NULL;
}
static SSL_CTX *ssl_ctx = NULL;
static void ssl_init_native() { SSL_library_init(); OpenSSL_add_all_algorithms(); SSL_load_error_strings(); ssl_ctx = SSL_CTX_new(TLS_server_method()); }
static Value ssl_listen(int argc, Value *args) {
    if (argc < 3 || !IS_INT(args[0]) || GET_TYPE(args[1]) != VAL_STRING || GET_TYPE(args[2]) != VAL_STRING) return value_int(-1);
    if (!glow_check_os_text(args[1], "ssl.listen") || !glow_check_os_text(args[2], "ssl.listen")) return value_none();
    int64_t port = AS_INT(args[0]); const char *cert = AS_STRING(args[1]), *key = AS_STRING(args[2]);
    pthread_mutex_lock(&tls_ctx_mutex);
    if (!ssl_ctx) ssl_init_native();
    pthread_mutex_unlock(&tls_ctx_mutex);
    if (SSL_CTX_use_certificate_file(ssl_ctx, cert, SSL_FILETYPE_PEM) <= 0) return value_int(-2);
    if (SSL_CTX_use_PrivateKey_file(ssl_ctx, key, SSL_FILETYPE_PEM) <= 0) return value_int(-3);
    int sockfd = listen_socket(port, listen_host(argc, args, 3), 10);
    return value_int(sockfd < 0 ? -4 : sockfd);
}
/* ssl.accept(listener): the next client's connection, a tcp value whose send
   and recv go through TLS; none when the client does not speak TLS or goes
   quiet for 10 seconds during the handshake. */
static Value ssl_accept(int argc, Value *args) {
    if (argc < 1 || !IS_INT(args[0])) return value_none();
    if (!ssl_ctx) return tcp_fail("ssl.accept: open the listener with ssl.listen");
    int server_fd = AS_INT(args[0]);
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    glow_gil_release();
    http_sock_t client = accept(server_fd, (struct sockaddr *)&addr, &len);
    SSL *ssl = client == HTTP_BAD_SOCK ? NULL : SSL_new(ssl_ctx);
    int ok = 0;
    if (ssl && SSL_set_fd(ssl, (int)client)) {
        http_set_timeouts(client, 10);
        ERR_clear_error();
        ok = SSL_accept(ssl) == 1;
        http_set_timeouts(client, 0);
    }
    glow_gil_acquire();
    if (!ok) {
        SSL_free(ssl);
        if (client != HTTP_BAD_SOCK) http_closesock(client);
        return value_none();
    }
    GlowTcp *t = gc_alloc(sizeof(GlowTcp), OBJ_TCP);
    t->sock = (intptr_t)client;
    t->wait = 0;
    t->busy = t->plain_io = 0;
    t->ssl = ssl;
    snprintf(t->where, sizeof t->where, "%s:%d", inet_ntoa(addr.sin_addr), ntohs(addr.sin_port));
    return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)t);
}
static Value net_listen(int argc, Value *args) {
    if (argc < 1) return value_int(-1);
    return value_int(listen_socket(AS_INT(args[0]), listen_host(argc, args, 1), 10));
}
/* A socket is a plain number in GlowLang code. On Linux and macOS files have
   such numbers too, so the functions below must work on sockets only: with
   read(), write() and close() a module without permissions could reach every
   file the program has open. recv() and send() refuse a file themselves. */
int glow_is_socket(Value v) {
    int type;
    socklen_t len = sizeof type;
    return GET_TYPE(v) == VAL_INT && getsockopt((int)AS_INT(v), SOL_SOCKET, SO_TYPE, (char *)&type, &len) == 0;
}
static Value socket_close(int argc, Value *args) {
    if (argc < 1 || !glow_is_socket(args[0])) return value_int(-1);
    close((int)AS_INT(args[0]));
    return value_none();
}
static Value http_listen(int argc, Value *args) {
    if (argc < 1) return value_int(-1);
    return value_int(listen_socket(AS_INT(args[0]), listen_host(argc, args, 1), 1024));
}
/* The port a listener is bound to: the one the system picked for listen(0). */
static Value http_port(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT) return value_int(-1);
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname((int)AS_INT(args[0]), (struct sockaddr *)&addr, &len) != 0) return value_int(-1);
    return value_int(ntohs(addr.sin_port));
}
static Value http_accept(int argc, Value *args) {
    if (argc < 1) return value_int(-1);
    int sockfd = AS_INT(args[0]);
    struct sockaddr_in client_addr; socklen_t client_len = sizeof(client_addr);
    glow_gil_release();
    int client_fd = accept(sockfd, (struct sockaddr *)&client_addr, &client_len);
    glow_gil_acquire();
    return value_int(client_fd);
}
/* hdr starts with the lower-case name, in any case. */
static int http_name_is(const char *hdr, const char *name, size_t len) {
    for (size_t k = 0; k < len; k++) {
        char c = hdr[k];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != name[k]) return 0;
    }
    return 1;
}

/* The bytes of body the header block hdr[0..n) announces, or an error. Two
   readers that disagree on where a request ends can be made to see different
   requests, so a length that is not one plain number is refused. */
static const char *http_body_length(const char *hdr, size_t n, long long *body) {
    static const char length[] = "content-length", coding[] = "transfer-encoding";
    *body = -1;
    for (size_t i = 0; i < n; ) {
        const char *nl = memchr(hdr + i, '\n', n - i);
        size_t end = nl ? (size_t)(nl - hdr) : n;
        const char *colon = memchr(hdr + i, ':', end - i);
        size_t name = colon ? (size_t)(colon - hdr) - i : 0, at = i + name + 1;
        while (name && (hdr[i + name - 1] == ' ' || hdr[i + name - 1] == '\t')) name--;
        if (name == sizeof(coding) - 1 && http_name_is(hdr + i, coding, name)) return "http.read: a Transfer-Encoding is not supported, only a Content-Length";
        if (name == sizeof(length) - 1 && http_name_is(hdr + i, length, name)) {
            long long v = 0;
            int digits = 0;
            while (at < end && (hdr[at] == ' ' || hdr[at] == '\t')) at++;
            for (; at < end && hdr[at] >= '0' && hdr[at] <= '9'; at++, digits++) v = v > LLONG_MAX / 100 ? v : v * 10 + (hdr[at] - '0');
            while (at < end && (hdr[at] == ' ' || hdr[at] == '\t' || hdr[at] == '\r')) at++;
            if (!digits || at < end || (*body >= 0 && *body != v)) return "http.read: the Content-Length is not valid";
            *body = v;
        }
        i = end + 1;
    }
    if (*body < 0) *body = 0;
    return NULL;
}

static const char *http_find_crlf2(const char *p, size_t n) {
    for (size_t i = 0; i + 3 < n; i++)
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') return p + i;
    return NULL;
}

/* Whether the first line of buf[0..n) holds "HTTP/" (a request line). */
static int http_first_line_is_http(const char *buf, size_t n) {
    const char *nl = memchr(buf, '\n', n);
    size_t first = nl ? (size_t)(nl - buf) : n;
    for (size_t i = 0; i + 5 <= first; i++) if (memcmp(buf + i, "HTTP/", 5) == 0) return 1;
    return 0;
}

/* How far the request in buf[0..n) is: 1 when it is whole, 0 when more must
   come, -1 when it is refused (the reason is in msg). *want is its size in
   bytes once its headers have arrived, else -1. Data that does not start like
   an HTTP request is whole as soon as a line has arrived. */
#define HTTP_READ_MAX_HEADERS (64 * 1024)
static int http_frame(const char *buf, size_t n, long long max_body, long long *want, char *msg, size_t msgsz) {
    if (*want < 0) {
        const char *end = http_find_crlf2(buf, n);
        if (!end) {
            int http_like = http_first_line_is_http(buf, n);
            if (!http_like && (memchr(buf, '\n', n) || n >= HTTP_READ_MAX_HEADERS)) { *want = (long long)n; return 1; }
            if (n < HTTP_READ_MAX_HEADERS) return 0;
            snprintf(msg, msgsz, "http.read: headers are over the limit of %d bytes", HTTP_READ_MAX_HEADERS);
            return -1;
        }
        size_t head = (size_t)(end - buf) + 4;
        long long body;
        const char *bad = http_body_length(buf, head, &body);
        if (bad) { snprintf(msg, msgsz, "%s", bad); return -1; }
        if (body > max_body) {
            snprintf(msg, msgsz, "http.read: body of %lld bytes is over the limit of %lld", body, max_body);
            return -1;
        }
        *want = (long long)head + body;
    }
    return (long long)n >= *want;
}

/* http.read(client, seconds, max_body): one whole HTTP request, the headers
   and the Content-Length bytes of body. With seconds, the client must send
   the request line and headers within that time, and may pause no longer
   than that while it sends the body; without it, the wait has no end. A
   client that sends a byte now and then can no longer hold a connection
   open. Headers over 64 KB, or a body over max_body bytes (64 MB when left
   out), raise an error starting "http.read:", before the body is read, and
   so does a body whose length is not one plain Content-Length.
   Returns none when the connection closes or the time runs out before the
   whole request has arrived: a part of a request is not a request. Data
   that does not start like an HTTP request is returned as soon as it
   arrives. */
#define HTTP_READ_MAX_BODY (64LL * 1024 * 1024)
static Value http_read(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT) return value_none();
    int fd = AS_INT(args[0]);
    double secs = -1;
    if (argc > 1 && IS_INT(args[1])) secs = (double)AS_INT(args[1]);
    else if (argc > 1 && GET_TYPE(args[1]) == VAL_FLOAT) secs = AS_FLOAT(args[1]);
    long long max_body = HTTP_READ_MAX_BODY;
    if (argc > 2 && IS_INT(args[2])) {
        max_body = AS_INT(args[2]);
        if (max_body < 0) {
            pending_exception = value_string_copy("http.read: max_body must be 0 or more");
            has_exception = 1;
            return value_none();
        }
    }
    size_t cap = 16384, n = 0;
    char *buf = malloc(cap);
    if (!buf) return value_none();
    long long want = -1;          /* total bytes of the request, once known */
    int complete = 0, closed = 0;
    char msg[160];
    double deadline = secs >= 0 ? glow_monotonic_s() + secs : 0;
    int got = 0, held = 1;
#ifndef _WIN32
    /* A small request has mostly arrived already. Reading that much keeps the
       GIL: other threads would wait longer for the switch than for the read. */
    if (secs != 0) got = (int)recv(fd, buf, cap, MSG_DONTWAIT);
#endif
    for (;;) {
        if (got > 0) n += (size_t)got;
        if (got > 0 && (complete = http_frame(buf, n, max_body, &want, msg, sizeof(msg))) != 0) break;
        if (held) { glow_gil_release(); held = 0; }
        if (secs >= 0) {
            /* The headers by the deadline; then no pause longer than secs. */
            double ms = want < 0 ? (deadline - glow_monotonic_s()) * 1000 : secs * 1000;
            if (ms <= 0 || sock_wait(fd, 0, ms) == 0) break;
        }
        if (n == cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if (!nb) break;
            buf = nb; cap = ncap;
        }
        got = (int)recv(fd, buf + n, (int)(cap - n), 0);
        if (got <= 0) { closed = 1; break; }
    }
    if (!held) glow_gil_acquire();
    if (complete < 0) {
        free(buf);
        pending_exception = value_string_copy(msg);
        has_exception = 1;
        return value_none();
    }
    /* A first line the peer closed the connection before ending, without
       "HTTP/", is handed over as it is, as before. */
    if (!complete && closed && n > 0 && want < 0 && !http_first_line_is_http(buf, n)) complete = 1;
    if (!complete || n == 0) { free(buf); return value_none(); }
    Value r = value_string_copy_len(buf, n);
    free(buf);
    return r;
}
static Value http_raise(const char *msg) {
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

/* Turns waiting on or off for a socket where MSG_DONTWAIT does not do it: on
   Windows, which has none, and on macOS, where send() waits in spite of it. */
static void http_may_wait(int fd, int yes) {
#ifdef _WIN32
    u_long off = !yes;
    ioctlsocket((SOCKET)fd, FIONBIO, &off);
#elif !defined(__linux__)
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) fcntl(fd, F_SETFL, yes ? flags & ~O_NONBLOCK : flags | O_NONBLOCK);
#else
    (void)fd; (void)yes;
#endif
}
#ifdef _WIN32
#define HTTP_NO_WAIT 0
#define http_would_wait() (WSAGetLastError() == WSAEWOULDBLOCK)
#else
#define HTTP_NO_WAIT MSG_DONTWAIT
#define http_would_wait() (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
#endif

/* http.take(client, text, want, max_body): adds what has arrived to text, the
   start of a request taken before, without waiting. Returns [want, text] while
   more must come: want is the size of the request in bytes, -1 until its
   headers are whole; give both back with the next call. Returns [0, request,
   rest] once it is whole, and none when the connection is closed. Raises what
   http.read raises. GlowWeb collects its requests with it, so a slow client
   costs no thread. */
static Value http_take(int argc, Value *args) {
    if (argc < 4 || GET_TYPE(args[0]) != VAL_INT || GET_TYPE(args[1]) != VAL_STRING || GET_TYPE(args[2]) != VAL_INT || GET_TYPE(args[3]) != VAL_INT)
        return http_raise("http.take(client, text, want, max_body): needs a socket, text and two numbers");
    int fd = (int)AS_INT(args[0]);
    long long want = AS_INT(args[2]);
    char buf[65536], msg[160];
    http_may_wait(fd, 0);
    int got = (int)recv(fd, buf, sizeof(buf), HTTP_NO_WAIT);
    int later = got < 0 && http_would_wait();
    http_may_wait(fd, 1);
    if (got <= 0 && !later) return value_none();
    List *out = list_new(3);
    Value result = value_list(out);
    Value text = args[1];
    if (got > 0) {
        text = value_string_copy_len(buf, (size_t)got);
        if ((args[1] & MASK_PAYLOAD) && rope_length(args[1])) text = rope_new(args[1], text);
    }
    size_t n = (text & MASK_PAYLOAD) ? rope_length(text) : 0;
    int whole = has_exception || got <= 0 || (want >= 0 && (long long)n < want) ? 0 : http_frame(AS_STRING(text), n, AS_INT(args[3]), &want, msg, sizeof(msg));
    if (whole > 0) {
        list_push(out, value_int(0));
        if ((long long)n > want) {
            list_push(out, value_string_copy_len(AS_STRING(text), (size_t)want));
            list_push(out, value_string_copy_len(AS_STRING(text) + want, n - (size_t)want));
        } else {
            list_push(out, text);
            list_push(out, value_string_copy(""));
        }
    } else if (whole == 0) {
        list_push(out, value_int(want));
        list_push(out, text);
    }
    return whole < 0 ? http_raise(msg) : result;
}

/* http.give(client, text, sent): sends what the connection takes at once of
   text, from byte sent on. Returns how many bytes of it are sent now, or -1
   when the connection is closed. */
static Value http_give(int argc, Value *args) {
    if (argc < 3 || GET_TYPE(args[0]) != VAL_INT || GET_TYPE(args[1]) != VAL_STRING || GET_TYPE(args[2]) != VAL_INT)
        return http_raise("http.give(client, text, sent): needs a socket, text and a number");
    int fd = (int)AS_INT(args[0]);
    size_t total = (args[1] & MASK_PAYLOAD) ? rope_length(args[1]) : 0, sent = (size_t)AS_INT(args[2]);
    const char *text = total ? AS_STRING(args[1]) : "";
    http_may_wait(fd, 0);
    while (sent < total) {
        int res = (int)send(fd, text + sent, (int)(total - sent), HTTP_NO_WAIT);
        if (res <= 0) {
            if (res < 0 && http_would_wait()) break;
            http_may_wait(fd, 1);
            return value_int(-1);
        }
        sent += (size_t)res;
    }
    http_may_wait(fd, 1);
    return value_int((int64_t)sent);
}

static Value http_write(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_INT || GET_TYPE(args[1]) != VAL_STRING) return value_int(-1);
    int fd = AS_INT(args[0]);
    const char *resp = AS_STRING(args[1]);
    size_t total = rope_length(args[1]), sent = 0;
#ifdef __linux__
    /* What fits in the socket's buffer is sent without giving up the GIL, as
       in http_read. Not on macOS: there send() waited in spite of the flag,
       and with the GIL held the thread that would read never ran. */
    if (total <= 16384) {
        int res = (int)send(fd, resp, total, MSG_DONTWAIT);
        if (res == (int)total) return value_none();
        if (res > 0) sent = (size_t)res;
    }
#endif
    glow_gil_release();
    /* A socket write may take only part of the data; keep going. */
    while (sent < total) {
        int res = (int)send(fd, resp + sent, (int)(total - sent), 0);
        if (res <= 0) break;
        sent += (size_t)res;
    }
    glow_gil_acquire();
    if (sent < total) return value_int(-1);
    return value_none();
}

/* http.wait(sockets, ms, senders): the sockets of the list that have data to
   read, a connection to accept, or were closed by the peer, and those of the
   list senders that take data again, after waiting up to ms milliseconds for
   one (none: no limit). An empty list when the time runs
   out, or at once for an empty list. GlowWeb waits here for all of its
   connections at once, so one waiting for a request holds no thread. */
#ifdef _WIN32
#define http_poll WSAPoll
#else
#define http_poll poll
#endif
static Value http_wait(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return http_raise("http.wait(sockets, ms): sockets must be a list");
    List *l = AS_LIST(args[0]);
    double ms = argc >= 2 && GET_TYPE(args[1]) != VAL_NONE ? val_to_double(args[1]) : -1;
    List *senders = argc >= 3 && GET_TYPE(args[2]) == VAL_LIST ? AS_LIST(args[2]) : NULL;
    int readers = l->size, n = readers + (senders ? senders->size : 0);
    if (n == 0) return value_list(list_new(0));
    struct pollfd *p = calloc((size_t)n, sizeof *p);
    if (!p) return http_raise("http.wait: out of memory");
    for (int i = 0; i < n; i++) {
        Value s = i < readers ? l->items[i] : senders->items[i - readers];
        if (GET_TYPE(s) != VAL_INT) { free(p); return http_raise("http.wait: a socket must be an int"); }
        p[i].fd = (http_sock_t)AS_INT(s);
        p[i].events = i < readers ? POLLIN : POLLOUT;
    }
    glow_gil_release();
    double end = glow_monotonic_s() + ms / 1000;
    int r;
    for (;;) {
        int wait = -1;
        if (ms >= 0) {
            double left = (end - glow_monotonic_s()) * 1000;
            wait = left <= 0 ? 0 : left >= INT_MAX ? INT_MAX : (int)ceil(left);
        }
        r = http_poll(p, (unsigned long)n, wait);
#ifndef _WIN32
        if (r < 0 && errno == EINTR) continue;
#endif
        break;
    }
    glow_gil_acquire();
    if (r < 0) { free(p); return http_raise("http.wait: a socket is not open"); }
    /* Made only now: while the GIL was free, a collection in another thread
       would have freed a list nothing refers to yet. */
    List *out = list_new(0);
    for (int i = 0; i < n && r > 0; i++)
        if (p[i].revents) list_push(out, value_int((int64_t)p[i].fd));
    free(p);
    return value_list(out);
}

#ifdef _WIN32
int glow_win_socket_pair(SOCKET s[2]) {
    /* Windows has no socketpair(): connect through a listener on 127.0.0.1,
       and take only the connection whose address is our own socket's. */
    s[0] = s[1] = HTTP_BAD_SOCK;
    SOCKET lis = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a, mine, peer;
    int alen = sizeof a, mlen = sizeof mine, plen = sizeof peer;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (lis != INVALID_SOCKET && bind(lis, (struct sockaddr *)&a, sizeof a) == 0 && listen(lis, 1) == 0 &&
        getsockname(lis, (struct sockaddr *)&a, &alen) == 0 &&
        (s[0] = socket(AF_INET, SOCK_STREAM, 0)) != INVALID_SOCKET &&
        connect(s[0], (struct sockaddr *)&a, sizeof a) == 0 &&
        getsockname(s[0], (struct sockaddr *)&mine, &mlen) == 0) {
        s[1] = accept(lis, (struct sockaddr *)&peer, &plen);
        if (s[1] != INVALID_SOCKET && (peer.sin_port != mine.sin_port || peer.sin_addr.s_addr != mine.sin_addr.s_addr)) {
            closesocket(s[1]);
            s[1] = INVALID_SOCKET;
        }
    }
    if (lis != INVALID_SOCKET) closesocket(lis);
    if (s[1] == INVALID_SOCKET) {
        if (s[0] != INVALID_SOCKET) closesocket(s[0]);
        return 0;
    }
    return 1;
}
#endif

/* http.pair(): two sockets connected to each other, as a list [a, b]: what
   is sent on one can be read on the other. GlowWeb's threads wake its
   http.wait through one. */
static Value http_pair(int argc, Value *args) {
    (void)argc; (void)args;
    http_sock_t s[2];
#ifdef _WIN32
    if (!glow_win_socket_pair(s)) return http_raise("http.pair: cannot connect two sockets");
#else
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return http_raise("http.pair: cannot connect two sockets");
    s[0] = sv[0];
    s[1] = sv[1];
#endif
    List *out = list_new(2);
    list_push(out, value_int((int64_t)s[0]));
    list_push(out, value_int((int64_t)s[1]));
    return value_list(out);
}

static Value native_packed_int(int argc, Value *args) { int sz = argc > 0 ? (int)AS_INT(args[0]) : 0; return value_packed(packed_array_new(PACKED_INT64, sz)); }
static Value native_packed_float(int argc, Value *args) { int sz = argc > 0 ? (int)AS_INT(args[0]) : 0; return value_packed(packed_array_new(PACKED_FLOAT64, sz)); }

/* Whether b repeats evenly across a, so a op b can broadcast it: an empty b
   cannot be repeated (and would divide by zero). */
static int packed_broadcasts(PackedArray *pa, PackedArray *pb) {
    return pb->size > 0 && pa->size % pb->size == 0;
}

static Value native_packed_add(int argc, Value *args) {
    if (argc < 2) return value_none();
    Value a = args[0], b = args[1];
    if (GET_TYPE(a) == VAL_OBJECT && GET_OBJ_TYPE(a) == OBJ_PACKED_ARRAY &&
        GET_TYPE(b) == VAL_OBJECT && GET_OBJ_TYPE(b) == OBJ_PACKED_ARRAY) {
        PackedArray *pa = AS_PACKED_ARRAY(a), *pb = AS_PACKED_ARRAY(b);
        if (pa->type == pb->type) {
            if (pa->size == pb->size) {
                PackedArray *res = packed_array_new_uninit(pa->type, pa->size);
                int sz = pa->size;
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    int i = glow_cpu_has_avx2_fma() ? simd_add_f64(dr, da, db, sz) : 0;
                    for (; i < sz; i++) dr[i] = da[i] + db[i];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    int i = glow_cpu_has_avx2_fma() ? simd_add_i64(ir, ia, ib, sz) : 0;
                    for (; i < sz; i++) ir[i] = ia[i] + ib[i];
                }
                // Copy shape from pa
                res->ndims = pa->ndims;
                for (int d=0; d<pa->ndims; d++) { res->shape[d] = pa->shape[d]; res->strides[d] = pa->strides[d]; }
                return value_packed(res);
            } else if (packed_broadcasts(pa, pb)) { // Broadcast bias to tensor
                PackedArray *res = packed_array_new_uninit(pa->type, pa->size);
                int sz = pa->size;
                int bsz = pb->size;
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    for (int i=0; i<sz; i++) dr[i] = da[i] + db[i % bsz];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    for (int i=0; i<sz; i++) ir[i] = ia[i] + ib[i % bsz];
                }
                res->ndims = pa->ndims;
                for (int d=0; d<pa->ndims; d++) { res->shape[d] = pa->shape[d]; res->strides[d] = pa->strides[d]; }
                return value_packed(res);
            }
        }
    }
    return value_none();
}

static Value native_packed_sub(int argc, Value *args) {
    if (argc < 2) return value_none();
    Value a = args[0], b = args[1];
    if (GET_TYPE(a) == VAL_OBJECT && GET_OBJ_TYPE(a) == OBJ_PACKED_ARRAY &&
        GET_TYPE(b) == VAL_OBJECT && GET_OBJ_TYPE(b) == OBJ_PACKED_ARRAY) {
        PackedArray *pa = AS_PACKED_ARRAY(a), *pb = AS_PACKED_ARRAY(b);
        if (pa->type == pb->type) {
            if (pa->size == pb->size) {
                PackedArray *res = packed_array_new_uninit(pa->type, pa->size);
                int sz = pa->size;
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    int i = glow_cpu_has_avx2_fma() ? simd_sub_f64(dr, da, db, sz) : 0;
                    for (; i < sz; i++) dr[i] = da[i] - db[i];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    int i = glow_cpu_has_avx2_fma() ? simd_sub_i64(ir, ia, ib, sz) : 0;
                    for (; i < sz; i++) ir[i] = ia[i] - ib[i];
                }
                res->ndims = pa->ndims;
                for (int d=0; d<pa->ndims; d++) { res->shape[d] = pa->shape[d]; res->strides[d] = pa->strides[d]; }
                return value_packed(res);
            } else if (packed_broadcasts(pa, pb)) {
                PackedArray *res = packed_array_new_uninit(pa->type, pa->size);
                int sz = pa->size;
                int bsz = pb->size;
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    for (int i=0; i<sz; i++) dr[i] = da[i] - db[i % bsz];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    for (int i=0; i<sz; i++) ir[i] = ia[i] - ib[i % bsz];
                }
                res->ndims = pa->ndims;
                for (int d=0; d<pa->ndims; d++) { res->shape[d] = pa->shape[d]; res->strides[d] = pa->strides[d]; }
                return value_packed(res);
            }
        }
    }
    return value_none();
}

static Value native_packed_mul(int argc, Value *args) {
    if (argc < 2) return value_none();
    Value a = args[0], b = args[1];
    if (GET_TYPE(a) == VAL_OBJECT && GET_OBJ_TYPE(a) == OBJ_PACKED_ARRAY &&
        GET_TYPE(b) == VAL_OBJECT && GET_OBJ_TYPE(b) == OBJ_PACKED_ARRAY) {
        PackedArray *pa = AS_PACKED_ARRAY(a), *pb = AS_PACKED_ARRAY(b);
        if (pa->type == pb->type) {
            if (pa->size == pb->size) {
                PackedArray *res = packed_array_new_uninit(pa->type, pa->size);
                int sz = pa->size;
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    int i = glow_cpu_has_avx2_fma() ? simd_mul_f64(dr, da, db, sz) : 0;
                    for (; i < sz; i++) dr[i] = da[i] * db[i];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    int i = 0;
                    // No direct 64-bit integer multiplication in AVX2, simple loop
                    for (; i < sz; i++) ir[i] = ia[i] * ib[i];
                }
                res->ndims = pa->ndims;
                for (int d=0; d<pa->ndims; d++) { res->shape[d] = pa->shape[d]; res->strides[d] = pa->strides[d]; }
                return value_packed(res);
            } else if (packed_broadcasts(pa, pb)) {
                PackedArray *res = packed_array_new_uninit(pa->type, pa->size);
                int sz = pa->size;
                int bsz = pb->size;
                if (pa->type == PACKED_FLOAT64) {
                    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
                    for (int i=0; i<sz; i++) dr[i] = da[i] * db[i % bsz];
                } else {
                    int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, *ir = (int64_t*)res->data;
                    for (int i=0; i<sz; i++) ir[i] = ia[i] * ib[i % bsz];
                }
                res->ndims = pa->ndims;
                for (int d=0; d<pa->ndims; d++) { res->shape[d] = pa->shape[d]; res->strides[d] = pa->strides[d]; }
                return value_packed(res);
            }
        }
    }
    return value_none();
}

static Value native_packed_dot(int argc, Value *args) {
    if (argc < 2) return value_none();
    Value a = args[0], b = args[1];
    if (GET_TYPE(a) == VAL_OBJECT && GET_OBJ_TYPE(a) == OBJ_PACKED_ARRAY &&
        GET_TYPE(b) == VAL_OBJECT && GET_OBJ_TYPE(b) == OBJ_PACKED_ARRAY) {
        PackedArray *pa = AS_PACKED_ARRAY(a), *pb = AS_PACKED_ARRAY(b);
        if (pa->type == pb->type && pa->size == pb->size) {
            int sz = pa->size;
            if (pa->type == PACKED_FLOAT64) {
                double *da = (double*)pa->data, *db = (double*)pb->data;
                double sum = 0;
                int i = glow_cpu_has_avx2_fma() ? simd_dot_f64(da, db, sz, &sum) : 0;
                for (; i < sz; i++) sum += da[i] * db[i];
                return value_float(sum);
            } else {
                int64_t *ia = (int64_t*)pa->data, *ib = (int64_t*)pb->data, sum = 0;
                for (int i=0; i<sz; i++) sum += ia[i] * ib[i];
                return value_int(sum);
            }
        }
    }
    return value_none();
}

/* SQLite asks this before it runs a statement. ATTACH and VACUUM INTO open
   a file of their own, so they need what sqlite.open needs for it. file is
   NULL when the name is not written in the SQL as text. */
static int sqlite_authorize(void *unused, int action, const char *file, const char *b, const char *c, const char *d) {
    (void)unused; (void)b; (void)c; (void)d;
    if (action != SQLITE_ATTACH || (file && (!file[0] || strcmp(file, ":memory:") == 0))) return SQLITE_OK;
    return glow_perm_reaches(PERM_READ, file) && glow_perm_reaches(PERM_WRITE, file) ? SQLITE_OK : SQLITE_DENY;
}

static Value sqlite_error(const char *what, const char *msg);

static Value native_sqlite_open(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT) { argc--; args++; }
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return sqlite_error("open", "expected a text path");
    if (!glow_check_os_text(args[0], "sqlite.open")) return value_none();
    sqlite3 *db;
    const char *path = AS_STRING(args[0]);
    if (sqlite3_open(path, &db) != SQLITE_OK) return value_none();
    SQLiteHandle *h = gc_alloc(sizeof(SQLiteHandle), OBJ_SQLITE_HANDLE);
    h->db = db;
    h->guarded = 0;
    if (trace_mode) printf("DEBUG: sqlite.open(%s) -> Handle %p, Object %p\n", path, (void*)db, (void*)h);
    return make_value(VAL_OBJECT, (uintptr_t)h);
}

/* ---- SQLite ----
   exec(db, sql, params) and query(db, sql, params) bind params to the
   statement's ? (a list) or :name (a dict) placeholders, so values are never
   parsed as SQL. Errors raise "sqlite: <message>" instead of being printed. */

static Value sqlite_error(const char *what, const char *msg) {
    char buf[600];
    snprintf(buf, sizeof(buf), "sqlite: %s%s%s", what, msg ? ": " : "", msg ? msg : "");
    pending_exception = value_string_copy(buf);
    has_exception = 1;
    return value_none();
}

/* The open connection behind args[0], or NULL with an error set. */
static sqlite3 *sqlite_db_arg(int argc, Value *args, const char *fn) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_OBJECT || !(args[0] & MASK_PAYLOAD) || GET_OBJ_TYPE(args[0]) != OBJ_SQLITE_HANDLE) {
        sqlite_error(fn, "expected a database from sqlite.open");
        return NULL;
    }
    SQLiteHandle *h = (SQLiteHandle*)(uintptr_t)(args[0] & MASK_PAYLOAD);
    if (!h->db) { sqlite_error(fn, "the database is closed"); return NULL; }
    if (__builtin_expect(glow_perms_active, 0) && !h->guarded) {   /* costs a call per column, so only once there are limits */
        sqlite3_set_authorizer((sqlite3*)h->db, sqlite_authorize, NULL);
        h->guarded = 1;
    }
    return (sqlite3*)h->db;
}

static int sqlite_bind_value(sqlite3_stmt *st, int idx, Value v) {
    int64_t i;
    if (GET_TYPE(v) == VAL_NONE) return sqlite3_bind_null(st, idx);
    if (GET_TYPE(v) == VAL_BOOL) return sqlite3_bind_int64(st, idx, AS_BOOL(v) ? 1 : 0);
    if (GET_TYPE(v) == VAL_INT) return sqlite3_bind_int64(st, idx, AS_INT(v));
    if (is_bigint(v)) {
        if (bigint_fits_int64(AS_BIGINT(v), &i)) return sqlite3_bind_int64(st, idx, i);
        char *txt = bigint_to_new_string(AS_BIGINT(v));
        int rc = sqlite3_bind_text(st, idx, txt, -1, SQLITE_TRANSIENT);
        free(txt);
        return rc;
    }
    if (GET_TYPE(v) == VAL_FLOAT) {
        double d = AS_FLOAT(v);
        if (d == floor(d) && fabs(d) <= 9007199254740992.0) return sqlite3_bind_int64(st, idx, (int64_t)d);
        return sqlite3_bind_double(st, idx, d);
    }
    if (GET_TYPE(v) == VAL_STRING) return sqlite3_bind_text(st, idx, AS_STRING(v), (int)rope_length(v), SQLITE_TRANSIENT);
    return SQLITE_MISMATCH;
}

/* Bind a list (positional) or dict (named) of parameters. */
static int sqlite_bind_params(sqlite3_stmt *st, Value params, const char *fn) {
    int want = sqlite3_bind_parameter_count(st);
    if (GET_TYPE(params) == VAL_NONE) {
        if (want) { sqlite_error(fn, "the statement has placeholders but no values were given"); return 0; }
        return 1;
    }
    if (GET_TYPE(params) == VAL_LIST) {
        List *l = AS_LIST(params);
        if (l->size != want) {
            char msg[128];
            snprintf(msg, sizeof(msg), "the statement has %d placeholder%s but %d value%s given", want, want == 1 ? "" : "s", l->size, l->size == 1 ? " was" : "s were");
            sqlite_error(fn, msg);
            return 0;
        }
        for (int i = 0; i < l->size; i++)
            if (sqlite_bind_value(st, i + 1, l->items[i]) != SQLITE_OK) { sqlite_error(fn, "a value cannot be stored (use numbers, strings, bools or none)"); return 0; }
        return 1;
    }
    if (GET_TYPE(params) == VAL_DICT) {
        Dict *d = AS_DICT(params);
        for (int i = 1; i <= want; i++) {
            const char *name = sqlite3_bind_parameter_name(st, i);
            if (!name) { sqlite_error(fn, "use :name placeholders with a dict of values"); return 0; }
            int at = dict_get_idx(d, name + 1);
            if (at < 0) { char msg[200]; snprintf(msg, sizeof(msg), "no value for %s", name); sqlite_error(fn, msg); return 0; }
            if (sqlite_bind_value(st, i, d->values[at]) != SQLITE_OK) { sqlite_error(fn, "a value cannot be stored (use numbers, strings, bools or none)"); return 0; }
        }
        return 1;
    }
    sqlite_error(fn, "parameters must be a list (for ?) or a dict (for :name)");
    return 0;
}

static Value sqlite_int_value(int64_t v) {
    if (fits_int48(v)) return value_int(v);
    if (v >= -INT53_MAX && v <= INT53_MAX) return value_float((double)v);
    return value_bigint(bigint_from_int64(v));
}

/* The current row of a statement as a dict. 64-bit integers stay exact (they
   used to be cut to 48 bits) and BLOBs come back as bytes. */
Value glow_sqlite_row(void *stmt) {
    sqlite3_stmt *st = (sqlite3_stmt*)stmt;
    int cols = sqlite3_column_count(st);
    Dict *row = dict_new(cols > 0 ? cols : 1);
    Value rv = value_dict(row);
    for (int i = 0; i < cols; i++) {
        Value val = value_none();
        switch (sqlite3_column_type(st, i)) {
            case SQLITE_INTEGER: val = sqlite_int_value(sqlite3_column_int64(st, i)); break;
            case SQLITE_FLOAT: val = value_float(sqlite3_column_double(st, i)); break;
            case SQLITE_TEXT: val = value_string_copy_len((const char*)sqlite3_column_text(st, i), (size_t)sqlite3_column_bytes(st, i)); break;
            case SQLITE_BLOB: val = value_string_copy_len((const char*)sqlite3_column_blob(st, i), (size_t)sqlite3_column_bytes(st, i)); break;
            default: break;
        }
        dict_set(row, sqlite3_column_name(st, i), val);
    }
    return rv;
}

/* SQLite stops at the first zero even when given the full SQL length.
   Values bound to placeholders have their own lengths and may contain zeros. */
static const char *sqlite_sql_arg(int argc, Value *args, const char *fn) {
    if (argc < 2 || GET_TYPE(args[1]) != VAL_STRING) sqlite_error(fn, "expected SQL text");
    else if (glow_text_has_nul(args[1])) sqlite_error(fn, "SQL text contains a NUL character");
    else return AS_STRING(args[1]);
    return NULL;
}

static Value native_sqlite_exec(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT && GET_TYPE(args[1]) == VAL_OBJECT) { argc--; args++; }
    sqlite3 *db = sqlite_db_arg(argc, args, "exec");
    if (!db) return value_none();
    const char *sql = sqlite_sql_arg(argc, args, "exec");
    if (!sql) return value_none();
    Value params = argc >= 3 ? args[2] : value_none();
    if (GET_TYPE(params) == VAL_NONE) {
        /* No values: may run several statements separated by ';'. */
        char *err_msg = NULL;
        if (sqlite3_exec(db, sql, 0, 0, &err_msg) != SQLITE_OK) {
            Value e = sqlite_error("exec", err_msg ? err_msg : sqlite3_errmsg(db));
            sqlite3_free(err_msg);
            return e;
        }
        return value_int(sqlite3_changes(db));
    }
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) return sqlite_error("exec", sqlite3_errmsg(db));
    if (!sqlite_bind_params(st, params, "exec")) { sqlite3_finalize(st); return value_none(); }
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {}
    if (rc != SQLITE_DONE) { Value e = sqlite_error("exec", sqlite3_errmsg(db)); sqlite3_finalize(st); return e; }
    sqlite3_finalize(st);
    return value_int(sqlite3_changes(db));
}

/* step_query(db, sql, params): rows one at a time, for `for each row in ...`. */
static Value native_sqlite_step_query(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT && GET_TYPE(args[1]) == VAL_OBJECT) { argc--; args++; }
    sqlite3 *db = sqlite_db_arg(argc, args, "step_query");
    if (!db) return value_none();
    const char *sql = sqlite_sql_arg(argc, args, "step_query");
    if (!sql) return value_none();
    sqlite3_stmt *res;
    if (sqlite3_prepare_v2(db, sql, -1, &res, 0) != SQLITE_OK) return sqlite_error("step_query", sqlite3_errmsg(db));
    /* It runs where the rows are read, which may be outside the limits of
       this code: a limited module cannot leave a VACUUM INTO for the program. */
    if (sqlite3_column_count(res) == 0 && !sqlite3_stmt_readonly(res) && !glow_perm_reaches(PERM_WRITE, NULL)) {
        sqlite3_finalize(res);
        return sqlite_error("step_query", "a limited module may only read rows with it; use sqlite.exec");
    }
    if (!sqlite_bind_params(res, argc >= 3 ? args[2] : value_none(), "step_query")) { sqlite3_finalize(res); return value_none(); }
    SQLiteIter *it = gc_alloc(sizeof(SQLiteIter), OBJ_SQLITE_ITER);
    it->stmt = res;
    it->done = 0;
    return make_value(VAL_OBJECT, (uintptr_t)it);
}

/* query(db, sql, params): all rows as a list of dicts. */
static Value native_sqlite_query(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT && GET_TYPE(args[1]) == VAL_OBJECT) { argc--; args++; }
    sqlite3 *db = sqlite_db_arg(argc, args, "query");
    if (!db) return value_none();
    const char *sql = sqlite_sql_arg(argc, args, "query");
    if (!sql) return value_none();
    sqlite3_stmt *res;
    if (sqlite3_prepare_v2(db, sql, -1, &res, 0) != SQLITE_OK) return sqlite_error("query", sqlite3_errmsg(db));
    if (!sqlite_bind_params(res, argc >= 3 ? args[2] : value_none(), "query")) { sqlite3_finalize(res); return value_none(); }
    List *rows = list_new(8);
    Value rows_v = value_list(rows);
    vm_stack[vm_stack_top++] = rows_v;   /* keep the list alive while rows are built */
    int rc;
    while ((rc = sqlite3_step(res)) == SQLITE_ROW && !has_exception) list_push(rows, glow_sqlite_row(res));
    vm_stack_top--;
    if (has_exception) { sqlite3_finalize(res); return value_none(); }   /* no memory */
    if (rc != SQLITE_DONE) { Value e = sqlite_error("query", sqlite3_errmsg(db)); sqlite3_finalize(res); return e; }
    sqlite3_finalize(res);
    return rows_v;
}

/* last_insert_id(db) and changes(db): from the most recent statement. */
static Value native_sqlite_last_insert_id(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT) { argc--; args++; }
    sqlite3 *db = sqlite_db_arg(argc, args, "last_insert_id");
    return db ? sqlite_int_value(sqlite3_last_insert_rowid(db)) : value_none();
}

static Value native_sqlite_changes(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT) { argc--; args++; }
    sqlite3 *db = sqlite_db_arg(argc, args, "changes");
    return db ? value_int(sqlite3_changes(db)) : value_none();
}

/* ---- redis: a Redis client on a tcp connection ----
   redis.connect gives a tcp connection (conn.close() and `with` work on it).
   Each command goes out as a RESP array of bulk strings, so a key or value
   may hold any bytes, at any length. A reply is read whole, and a length the
   server announces is checked before anything is allocated for it. A
   connection is for one thread at a time. */
#define REDIS_MAX_BULK ((size_t)512 * 1024 * 1024)   /* Redis's own limit, proto-max-bulk-len */
#define REDIS_MAX_LINE (64 * 1024)
#define REDIS_RECV_CHUNK ((size_t)1 << 20)

/* A reply: kind is '+' (status), '-' (error) or '$' (bulk); data is the
   text, malloc'd, or NULL for a nil bulk. */
typedef struct { char kind; char *data; size_t len; } RedisReply;

/* The command as RESP: "*N\r\n" then "$len\r\n" bytes "\r\n" for each
   part. NULL when out of memory. */
static char *redis_encode(int n, const char **part, const size_t *plen, size_t *out_len) {
    size_t total = 32;
    for (int i = 0; i < n; i++) {
        if (plen[i] > SIZE_MAX - total - 32) return NULL;
        total += plen[i] + 32;
    }
    char *buf = malloc(total);
    if (!buf) return NULL;
    size_t at = (size_t)snprintf(buf, total, "*%d\r\n", n);
    for (int i = 0; i < n; i++) {
        at += (size_t)snprintf(buf + at, total - at, "$%zu\r\n", plen[i]);
        memcpy(buf + at, part[i], plen[i]);
        at += plen[i];
        buf[at++] = '\r'; buf[at++] = '\n';
    }
    *out_len = at;
    return buf;
}

/* Reads more of the reply into *buf, growing it to hold at least need
   bytes, waiting up to secs for it (0: as long as it takes). Returns NULL,
   or what went wrong. Call it without the GIL. */
static const char *redis_fill(http_sock_t s, double secs, char **buf, size_t *n, size_t *cap, size_t need) {
    if (need > *cap) {
        char *bigger = realloc(*buf, need);
        if (!bigger) return "out of memory";
        *buf = bigger; *cap = need;
    }
    size_t room = *cap - *n;
    if (room > REDIS_RECV_CHUNK) room = REDIS_RECV_CHUNK;
    if (secs > 0) {
        int ready = sock_wait(s, 0, secs * 1000);
        if (ready == 0) return "no reply within the time limit";
        if (ready < 0) return "the connection failed";
    }
    int got;
    do got = (int)recv(s, *buf + *n, (int)room, 0);
    while (got < 0 && errno == EINTR);
    if (got == 0) return "the server closed the connection";
    if (got < 0) return "the connection failed";
    *n += (size_t)got;
    return NULL;
}

/* Reads exactly one reply. Returns NULL, or what went wrong; after that the
   connection is out of step with the server and must not be used again.
   Call it without the GIL. */
static const char *redis_read_reply(http_sock_t s, double secs, RedisReply *r) {
    size_t cap = 4096, n = 0, eol;
    char *buf = malloc(cap);
    if (!buf) return "out of memory";
    const char *err;
    for (;;) {   /* the first line */
        char *cr = n ? memchr(buf, '\r', n) : NULL;
        if (cr && (size_t)(cr - buf) + 1 < n) {
            if (cr[1] != '\n') { free(buf); return "the server sent a malformed reply"; }
            eol = (size_t)(cr - buf);
            break;
        }
        if (n >= REDIS_MAX_LINE) { free(buf); return "a reply line is over 64 KB"; }
        if ((err = redis_fill(s, secs, &buf, &n, &cap, n + 1 > cap ? cap * 2 : cap))) { free(buf); return err; }
    }
    r->kind = buf[0];
    size_t body = eol + 2, end;
    if (r->kind == '+' || r->kind == '-') {
        r->len = eol - 1;
        memmove(buf, buf + 1, r->len);
        end = body;
    } else if (r->kind == '$') {
        if (eol == 3 && buf[1] == '-' && buf[2] == '1') {   /* nil */
            if (n != body) { free(buf); return "the server sent more than one reply"; }
            free(buf);
            r->data = NULL; r->len = 0;
            return NULL;
        }
        /* Digits only, read one by one: strtoul would also take a sign. */
        uint64_t size = 0;
        if (eol < 2) { free(buf); return "the server sent a malformed reply"; }
        for (size_t i = 1; i < eol; i++) {
            if (buf[i] < '0' || buf[i] > '9') { free(buf); return "the server sent a malformed reply"; }
            size = size * 10 + (uint64_t)(buf[i] - '0');
            if (size > REDIS_MAX_BULK) { free(buf); return "the server announced a value over 512 MB"; }
        }
        end = body + (size_t)size + 2;
        /* The buffer grows as the bytes arrive, not to the announced size at
           once: a server cannot make it allocate what it never sends. */
        while (n < end) {
            size_t want = n < cap ? cap : (cap * 2 < end ? cap * 2 : end);
            if ((err = redis_fill(s, secs, &buf, &n, &cap, want))) { free(buf); return err; }
        }
        if (buf[end - 2] != '\r' || buf[end - 1] != '\n') { free(buf); return "the server sent a malformed reply"; }
        r->len = (size_t)size;
        memmove(buf, buf + body, (size_t)size);
    } else {
        free(buf);
        return "the server sent a reply of a kind GET and SET do not give";
    }
    if (n != end) { free(buf); return "the server sent more than one reply"; }
    r->data = buf;
    return NULL;
}

/* Sends one command on the connection in args[0] and reads its reply.
   Returns 1 with *r filled, or 0 with an error raised. A failure of the
   connection or the protocol closes the connection, since what the server
   sends next would no longer match. */
static int redis_call(const char *who, Value conn, int n, const char **part, const size_t *plen, RedisReply *r) {
    char msg[160];
    GlowTcp *t = AS_TCP(conn);
    if (t->sock < 0) { snprintf(msg, sizeof msg, "%s: the connection is closed", who); tcp_fail(msg); return 0; }
    size_t len;
    if (t->ssl || t->busy) { tcp_fail("redis: cannot send plain commands over TLS"); return 0; }
    char *cmd = redis_encode(n, part, plen, &len);
    if (!cmd) { snprintf(msg, sizeof msg, "%s: out of memory", who); tcp_fail(msg); return 0; }
    http_sock_t s = (http_sock_t)t->sock;
    double secs = t->wait;
    t->plain_io++;
    glow_gil_release();
    const char *err = tcp_send_all(s, cmd, len) < len ? "the connection failed" : redis_read_reply(s, secs, r);
    glow_gil_acquire();
    t->plain_io--;
    free(cmd);
    if (err) {
        glow_tcp_destroy(t);
        snprintf(msg, sizeof msg, "%s: %s", who, err);
        tcp_fail(msg);
        return 0;
    }
    if (r->kind == '-') {   /* the server refused the command; the connection is fine */
        size_t wl = strlen(who), total = wl + 2 + r->len;
        char *text = malloc(total);
        Value e;
        if (text) {
            memcpy(text, who, wl); memcpy(text + wl, ": ", 2); memcpy(text + wl + 2, r->data, r->len);
            e = value_string_copy_len(text, total);
            free(text);
        } else e = value_string_copy(who);
        free(r->data);
        pending_exception = e;
        has_exception = 1;
        return 0;
    }
    return 1;
}

/* The connection and string arguments of who(conn, ...): 1 when they are
   right, else 0 with an error that names the call. */
static int redis_args(const char *usage, int argc, Value *args, int want) {
    int ok = argc >= want && is_tcp(args[0]);
    for (int i = 1; ok && i < want; i++) ok = GET_TYPE(args[i]) == VAL_STRING;
    if (!ok) { char msg[160]; snprintf(msg, sizeof msg, "%s needs a connection from redis.connect and text", usage); tcp_fail(msg); }
    return ok;
}

/* redis.connect(host, port, seconds = 10): a connection. seconds limits
   connecting, and then how long the server may go quiet while it replies. */
static Value native_redis_connect(int argc, Value *args) {
    return tcp_open("redis.connect", argc, args, TCP_REDIS);
}

/* redis.set(conn, key, value): true once the server has stored it. */
static Value native_redis_set(int argc, Value *args) {
    if (!redis_args("redis.set(conn, key, value)", argc, args, 3)) return value_none();
    const char *part[3] = { "SET", AS_STRING(args[1]), AS_STRING(args[2]) };
    size_t plen[3] = { 3, rope_length(args[1]), rope_length(args[2]) };
    RedisReply r;
    if (!redis_call("redis.set", args[0], 3, part, plen, &r)) return value_none();
    int ok = r.kind == '+';
    free(r.data);
    return value_bool(ok);
}

/* redis.get(conn, key): the value as text, or none when the key is not set. */
static Value native_redis_get(int argc, Value *args) {
    if (!redis_args("redis.get(conn, key)", argc, args, 2)) return value_none();
    const char *part[2] = { "GET", AS_STRING(args[1]) };
    size_t plen[2] = { 3, rope_length(args[1]) };
    RedisReply r;
    if (!redis_call("redis.get", args[0], 2, part, plen, &r)) return value_none();
    if (r.kind != '$') { free(r.data); return tcp_fail("redis.get: the server sent a status where a value belongs"); }
    if (!r.data) return value_none();
    Value v = value_string_copy_len(r.data, r.len);
    free(r.data);
    return v;
}

static Value native_sqlite_close(int argc, Value *args) {
    if (argc >= 2 && GET_TYPE(args[0]) == VAL_DICT) { argc--; args++; }
    if (argc < 1) return value_int(-1);
    if (GET_TYPE(args[0]) != VAL_OBJECT || GET_OBJ_TYPE(args[0]) != OBJ_SQLITE_HANDLE) return value_int(-2);
    SQLiteHandle *h = (SQLiteHandle*)(uintptr_t)(args[0] & MASK_PAYLOAD);
    if (!h->db) return value_int(SQLITE_OK);
    /* Clear the handle so neither a second close nor the collector's
       finalizer closes the same connection again (that was a use after free).
       close_v2 defers the real close until open query iterators finish. */
    int rc = sqlite3_close_v2(h->db);
    h->db = NULL;
    return value_int(rc);
}

static Value native_stacktrace(int argc, Value *args) {
    (void)argc; (void)args;
    print_stack_trace();
    return value_none();
}

/* Compiled code does not count instructions, so profiling runs everything
   in the interpreter (the counts are then exact and repeatable). */
static int profile_saved_nojit = 0;
/* Time per function while profiling: call_stack_push and call_stack_pop
   call glow_prof_enter and glow_prof_leave. A function's self time leaves
   out the GlowLang functions it calls (native calls count as its own); its
   total time is counted once per outermost call, so recursion does not
   count the same time twice. The tables exist only while profiling. */
typedef struct { FuncEntry *fe; uint64_t calls, self_ns, total_ns; int active; } ProfTime;
#define PROF_SLOTS 4096
#define PROF_DEPTH 65536
static ProfTime *prof_times;
static uint64_t *prof_start, *prof_child;   /* by call-stack depth */
static uint64_t prof_began;

/* The entry for fe, made on first use; NULL once the table is full. */
static ProfTime *prof_slot(FuncEntry *fe) {
    size_t h = ((uintptr_t)fe >> 4) & (PROF_SLOTS - 1);
    for (int n = 0; n < PROF_SLOTS; n++, h = (h + 1) & (PROF_SLOTS - 1)) {
        if (prof_times[h].fe == fe) return &prof_times[h];
        if (!prof_times[h].fe) { prof_times[h].fe = fe; return &prof_times[h]; }
    }
    return NULL;
}

void glow_prof_enter(FuncEntry *fe, int depth) {
    if (!prof_start || depth < 0 || depth >= PROF_DEPTH) return;
    prof_start[depth] = glow_monotonic_ns();
    prof_child[depth] = 0;
    ProfTime *t = fe ? prof_slot(fe) : NULL;
    if (t) t->active++;
}

void glow_prof_leave(FuncEntry *fe, int depth) {
    /* A frame entered before profiling began has no start time. */
    if (!prof_start || depth < 0 || depth >= PROF_DEPTH || !prof_start[depth]) return;
    uint64_t elapsed = glow_monotonic_ns() - prof_start[depth];
    prof_start[depth] = 0;
    if (depth > 0) prof_child[depth - 1] += elapsed;
    ProfTime *t = fe ? prof_slot(fe) : NULL;
    if (!t) return;
    t->calls++;
    t->self_ns += elapsed - (prof_child[depth] < elapsed ? prof_child[depth] : elapsed);
    if (t->active > 0 && --t->active == 0) t->total_ns += elapsed;
}

static int prof_time_compare(const void *a, const void *b) {
    const ProfTime *x = a, *y = b;
    if (x->self_ns != y->self_ns) return x->self_ns < y->self_ns ? 1 : -1;
    return strcmp(x->fe && x->fe->name ? x->fe->name : "", y->fe && y->fe->name ? y->fe->name : "");
}

/* The second table of the report: the functions that took the most time. */
static void prof_time_report(uint64_t stopped) {
    if (!prof_times) return;
    uint64_t run = stopped - prof_began, counted = 0;
    int n = 0;
    for (int i = 0; i < PROF_SLOTS; i++)
        if (prof_times[i].fe && prof_times[i].calls > 0) prof_times[n++] = prof_times[i];
    /* With no function calls seen, the line counts above say it all. */
    if (n == 0) return;
    for (int i = 0; i < n; i++) counted += prof_times[i].self_ns;
    qsort(prof_times, n, sizeof(ProfTime), prof_time_compare);
    printf("\n--- Time by Function ---\n");
    printf("  %10s | %10s | %10s | %s\n", "Calls", "Self ms", "Total ms", "Function");
    printf("  -----------+------------+------------+---------\n");
    for (int i = 0; i < n && i < 15; i++) {
        const char *name = prof_times[i].fe->name ? prof_times[i].fe->name : "(anonymous)";
        printf("  %10llu | %10.2f | %10.2f | %s\n", (unsigned long long)prof_times[i].calls,
               prof_times[i].self_ns / 1e6, prof_times[i].total_ns / 1e6, name);
    }
    /* Time in no call the profile saw start (the top-level code around
       debug.profile_start and debug.profile_stop), when it is 1% or more. */
    if (run > counted && (run - counted) * 100 >= run) printf("  %10s | %10.2f | %10s | %s\n", "", (run - counted) / 1e6, "", "(outside these functions)");
    printf("  Profiling turns the JIT off: compare these times with each other.\n");
    printf("------------------------------\n");
}

static Value native_profile_start(int argc, Value *args) {
    (void)argc; (void)args;
    if (!profiling_active) profile_saved_nojit = glow_nojitexec;
    profiling_active = 1;
    glow_nojitexec = 1;
    if (!prof_times) {
        prof_times = calloc(PROF_SLOTS, sizeof(ProfTime));
        prof_start = calloc(PROF_DEPTH, sizeof(uint64_t));
        prof_child = calloc(PROF_DEPTH, sizeof(uint64_t));
        if (!prof_times || !prof_start || !prof_child) {
            free(prof_times); free(prof_start); free(prof_child);
            prof_times = NULL; prof_start = prof_child = NULL;
        }
    }
    prof_began = glow_monotonic_ns();
    return value_none();
}

static int profile_compare(const void *a, const void *b) {
    typedef struct { const char *file; int line; long count; } ProfileEntry;
    const ProfileEntry *x = a, *y = b;
    /* Most executions first; ties by file and line so the report is the
       same on every platform (qsort is not stable). */
    if (x->count != y->count) return x->count < y->count ? 1 : -1;
    int f = strcmp(x->file ? x->file : "", y->file ? y->file : "");
    if (f) return f;
    return (x->line > y->line) - (x->line < y->line);
}

static Value native_profile_stop(int argc, Value *args) {
    (void)argc; (void)args;
    uint64_t stopped = glow_monotonic_ns();
    if (profiling_active) glow_nojitexec = profile_saved_nojit;
    profiling_active = 0;
    typedef struct { const char *file; int line; long count; } ProfileEntry;
    int max_entries = 10000;
    ProfileEntry *entries = malloc(sizeof(ProfileEntry) * max_entries);
    int count = 0;

    // Collect from glow_vm->funcs
    for (int i=0; i<glow_vm->func_cap; i++) {
        if (glow_vm->funcs[i] && glow_vm->funcs[i]->body) {
            Bytecode *bc = glow_vm->funcs[i]->body;
            for (int j=0; j<bc->count; j++) {
                Instruction *pc = &bc->code[j];
                if (pc->exec_count > 0 && pc->line > 0 && pc->file) {
                     int found = -1;
                     for (int k=0; k<count; k++) {
                         if (entries[k].line == pc->line && strcmp(entries[k].file, pc->file) == 0) {
                             found = k; break;
                         }
                     }
                     if (found != -1) entries[found].count += pc->exec_count;
                     else if (count < max_entries) {
                         entries[count].file = pc->file;
                         entries[count].line = pc->line;
                         entries[count].count = pc->exec_count;
                         count++;
                     }
                }
            }
        }
    }
    // Collect from glow_vm->main_fe
    if (glow_vm->main_fe.body) {
        Bytecode *bc = glow_vm->main_fe.body;
        for (int j=0; j<bc->count; j++) {
            Instruction *pc = &bc->code[j];
            if (pc->exec_count > 0 && pc->line > 0 && pc->file) {
                 int found = -1;
                 for (int k=0; k<count; k++) {
                     if (entries[k].line == pc->line && strcmp(entries[k].file, pc->file) == 0) {
                         found = k; break;
                     }
                 }
                 if (found != -1) entries[found].count += pc->exec_count;
                 else if (count < max_entries) {
                     entries[count].file = pc->file;
                     entries[count].line = pc->line;
                     entries[count].count = pc->exec_count;
                     count++;
                 }
            }
        }
    }

    qsort(entries, count, sizeof(ProfileEntry), profile_compare);

    printf("\n--- Performance Hot-Spots ---\n");
    printf("  %10s | %s\n", "Executions", "Source Location");
    printf("  -----------+------------------\n");
    for (int i=0; i<count && i < 10; i++) {
        printf("  %10ld | %s:%d\n", entries[i].count, entries[i].file, entries[i].line);
        print_error_line(entries[i].file, entries[i].line);
    }
    printf("------------------------------\n");

    free(entries);
    prof_time_report(stopped);
    free(prof_times); free(prof_start); free(prof_child);
    prof_times = NULL; prof_start = prof_child = NULL;
    return value_none();
}

/* glowlang profile program.glow: count each line's runs, report at the end. */
void glow_profile_begin(void) { native_profile_start(0, NULL); }
void glow_profile_report(void) { native_profile_stop(0, NULL); }

/* glowlang profile --energy program.glow: the energy the CPU used while the
   program ran, from the processor's own counters (RAPL). */
#define MAX_PACKAGES 16
static double energy_before[MAX_PACKAGES], energy_watts;
static int energy_packages;
static uint64_t energy_began;

/* Reads every CPU package's counter into joules[] and returns how many there
   are; with none, says why on stderr. */
#ifdef _WIN32
#include <pdh.h>
#include <pdhmsg.h>
static int energy_read(double *joules) {
    static PDH_HQUERY query;
    static PDH_HCOUNTER counters[MAX_PACKAGES];
    static PDH_STATUS (WINAPI *collect)(PDH_HQUERY);
    static PDH_STATUS (WINAPI *raw_value)(PDH_HCOUNTER, LPDWORD, PPDH_RAW_COUNTER);
    if (!query) {
        /* Loaded here, not linked: every other run would load it as well. */
        HMODULE pdh = LoadLibraryExW(L"pdh.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        PDH_STATUS (WINAPI *open_query)(LPCWSTR, DWORD_PTR, PDH_HQUERY *) = NULL;
        PDH_STATUS (WINAPI *add)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER *) = NULL;
        if (pdh) {
            open_query = (void *)GetProcAddress(pdh, "PdhOpenQueryW");
            add = (void *)GetProcAddress(pdh, "PdhAddEnglishCounterW");
            collect = (void *)GetProcAddress(pdh, "PdhCollectQueryData");
            raw_value = (void *)GetProcAddress(pdh, "PdhGetRawCounterValue");
        }
        if (open_query && add && collect && raw_value && open_query(NULL, 0, &query) == ERROR_SUCCESS)
            for (int i = 0; i < MAX_PACKAGES; i++) {
                wchar_t name[64];
                swprintf(name, 64, L"\\Energy Meter(RAPL_Package%d_PKG)\\Energy", i);
                if (add(query, name, 0, &counters[i]) != ERROR_SUCCESS) counters[i] = NULL;
            }
    }
    int n = 0;
    if (query && collect(query) == ERROR_SUCCESS)
        for (; n < MAX_PACKAGES && counters[n]; n++) {
            PDH_RAW_COUNTER raw;
            if (raw_value(counters[n], NULL, &raw) != ERROR_SUCCESS ||
                (raw.CStatus != PDH_CSTATUS_VALID_DATA && raw.CStatus != PDH_CSTATUS_NEW_DATA)) break;
            joules[n] = raw.FirstValue * 3.6e-9;   /* picowatt-hours */
        }
    if (!n) fprintf(stderr, "glowlang profile --energy: Windows has no CPU energy counter on this computer\n");
    return n;
}
#elif defined(__linux__)
/* A number from one package's folder, in joules. */
static int energy_file(int package, const char *name, double *joules) {
    char path[96];
    snprintf(path, sizeof(path), "/sys/class/powercap/intel-rapl:%d/%s", package, name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int ok = fscanf(f, "%lf", joules) == 1;
    fclose(f);
    *joules /= 1e6;
    return ok;
}
static int energy_read(double *joules) {
    int n = 0;
    while (n < MAX_PACKAGES && energy_file(n, "energy_uj", &joules[n])) n++;
    if (!n) fprintf(stderr, access("/sys/class/powercap/intel-rapl:0", F_OK) == 0
        ? "glowlang profile --energy: only root may read the CPU's energy counter here (docs/profiler_guide.md says what to do)\n"
        : "glowlang profile --energy: Linux has no CPU energy counter on this computer\n");
    return n;
}
#else
static int energy_read(double *joules) {
    (void)joules;
    fprintf(stderr, "glowlang profile --energy: works on Linux and Windows only\n");
    return 0;
}
#endif

/* Joules used since before[] was read for n packages, or -1 when they can no
   longer all be read. */
static double energy_since(const double *before, int n) {
    double now[MAX_PACKAGES], used = 0;
    if (energy_read(now) != n) return -1;
    for (int i = 0; i < n; i++) {
        double d = now[i] - before[i];
#ifdef __linux__
        /* shortcut: sees one restart of the counter from zero; it restarts
           every 262 kJ on most CPUs, 44 minutes at 100 W. */
        double range;
        if (d < 0 && energy_file(i, "max_energy_range_uj", &range)) d += range;
#endif
        used += d;
    }
    return used;
}

/* What the CPU draws, in watts, while the program is not running. */
static double energy_idle(void) {
    double before[MAX_PACKAGES];
    int n = energy_read(before);
    if (!n) return -1;
    uint64_t t = glow_monotonic_ns();
    sleep(2);
    double used = energy_since(before, n);
    return used < 0 ? -1 : used / ((glow_monotonic_ns() - t) / 1e9);
}

/* 0 when there is no counter to read. */
int glow_energy_begin(void) {
    energy_watts = energy_idle();
    if (energy_watts < 0) return 0;
    energy_packages = energy_read(energy_before);
    energy_began = glow_monotonic_ns();
    return energy_packages;
}

/* 0 when the counter could no longer be read. */
int glow_energy_report(void) {
    double used = energy_since(energy_before, energy_packages), secs = (glow_monotonic_ns() - energy_began) / 1e9;
    double after = used < 0 ? -1 : energy_idle();
    if (after < 0) {
        fprintf(stderr, "glowlang profile --energy: the CPU's energy counter stopped working during the run\n");
        return 0;
    }
    /* The idle draw during the run is taken to lie between the two readings. */
    double own = used - (energy_watts + after) / 2 * secs, off = fabs(energy_watts - after) / 2 * secs;
    printf("\n--- Energy ---\n");
    printf("  Time:         %10.2f s\n", secs);
    printf("  Whole CPU:    %10.2f J (%.1f W)\n", used, used / secs);
    printf("  Idle:         %10.1f W before, %.1f W after\n", energy_watts, after);
    if (own > off) printf("  This program: %10.2f J above idle, give or take %.2f J\n", own, off);
    else printf("  This program: too little to tell from what else was running\n");
    printf("--------------\n");
    return 1;
}

void print_error_trace(Value exception);

static void sleep_ms(double ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000.0);
    ts.tv_nsec = (long)((ms - (double)ts.tv_sec * 1000.0) * 1000000.0);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
#endif
}

static Value os_sleep(int argc, Value *args) {
    if (argc > 0) {
        /* Milliseconds, int or float (`whenever` polls with 0.01). Reading a
           float with AS_INT used to turn 0.01 into an endless sleep. */
        double ms = val_to_double(args[0]);
        if (!(ms > 0)) ms = 0;
        if (ms > 86400000.0) ms = 86400000.0;
        // Drop GIL while sleeping so other threads can run
        glow_gil_release();
        sleep_ms(ms);
        glow_gil_acquire();
    }
    return value_none();
}

static Value native_tensor_create(int argc, Value *args) {
    if (argc < 1 || (GET_TYPE(args[0]) != VAL_INT && GET_TYPE(args[0]) != VAL_FLOAT)) return value_none();
    int sz = (int)val_to_double(args[0]);
    if (sz < 0 || sz > 10000000) return value_none();
    return value_packed(packed_array_new(PACKED_FLOAT64, sz));
}

static Value native_tensor_zeros(int argc, Value *args) {
    if (argc < 1 || (GET_TYPE(args[0]) != VAL_INT && GET_TYPE(args[0]) != VAL_FLOAT)) return value_none();
    int sz = (int)val_to_double(args[0]);
    if (sz < 0 || sz > 10000000) return value_none();
    PackedArray *pa = packed_array_new(PACKED_FLOAT64, sz);
    if (pa->data && sz > 0) {
        memset(pa->data, 0, sz * sizeof(double));
    }
    return value_packed(pa);
}

static Value native_tensor_ones(int argc, Value *args) {
    if (argc < 1 || (GET_TYPE(args[0]) != VAL_INT && GET_TYPE(args[0]) != VAL_FLOAT)) return value_none();
    int sz = (int)val_to_double(args[0]);
    if (sz < 0 || sz > 10000000) return value_none();
    PackedArray *pa = packed_array_new(PACKED_FLOAT64, sz);
    if (pa->data && sz > 0) {
        double *data = (double*)pa->data;
        for (int i = 0; i < sz; i++) data[i] = 1.0;
    }
    return value_packed(pa);
}

/* Where in t->data `at` points: a position, or a list with one index per
   dimension. -1 when it is outside the tensor. */
static int tensor_index(PackedArray *t, Value at) {
    int64_t idx = t->offset;
    if (GET_TYPE(at) == VAL_INT || GET_TYPE(at) == VAL_FLOAT) {
        idx += (int)val_to_double(at);
    } else if (GET_TYPE(at) == VAL_LIST) {
        List *l = (List*)(uintptr_t)(at & MASK_PAYLOAD);
        if (l->size != t->ndims) return -1;
        for (int i = 0; i < t->ndims; i++) {
            int d = (int)val_to_double(l->items[i]);
            if (d < 0 || d >= t->shape[i]) return -1;
            idx += (int64_t)d * t->strides[i];
        }
    } else {
        return -1;
    }
    return idx >= 0 && idx < t->size ? (int)idx : -1;
}

static Value native_tensor_get(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_OBJECT || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    PackedArray *pa = AS_PACKED_ARRAY(args[0]);
    int idx = tensor_index(pa, args[1]);
    return idx < 0 ? value_none() : packed_array_get(pa, idx);
}

static Value native_tensor_set(int argc, Value *args) {
    if (argc < 3 || GET_TYPE(args[0]) != VAL_OBJECT || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    PackedArray *pa = AS_PACKED_ARRAY(args[0]);
    int idx = tensor_index(pa, args[1]);
    if (idx >= 0) packed_array_set(pa, idx, args[2]);
    return value_none();
}

Value native_tensor_shape(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_OBJECT || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    PackedArray *pa = AS_PACKED_ARRAY(args[0]);
    List *l = list_new(pa->ndims);
    for (int i = 0; i < pa->ndims; i++) {
        list_push(l, value_int(pa->shape[i]));
    }
    return value_list(l);
}

static Value native_tensor_reshape(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_OBJECT || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) {
        printf("reshape fail: invalid arg0\n");
        return value_none();
    }
    PackedArray *orig = AS_PACKED_ARRAY(args[0]);
    /* The shape is a list, or a tensor holding the dimensions. */
    PackedArray *dims = GET_TYPE(args[1]) == VAL_OBJECT && GET_OBJ_TYPE(args[1]) == OBJ_PACKED_ARRAY ? AS_PACKED_ARRAY(args[1]) : NULL;
    if (!dims && GET_TYPE(args[1]) != VAL_LIST) {
        printf("reshape fail: arg1 is not a list or packed array. type = %d\n", GET_TYPE(args[1]));
        return value_none();
    }
    List *list = dims ? NULL : (List*)(uintptr_t)(args[1] & MASK_PAYLOAD);
    int new_ndims = dims ? dims->size : list->size;
    if (new_ndims > 8) {
        printf("reshape fail: ndims > 8\n");
        return value_none();
    }

    int new_shape[8];
    int64_t total_elements = 1;
    for (int i = 0; i < new_ndims; i++) {
        new_shape[i] = (int)val_to_double(dims ? packed_array_get(dims, i) : list->items[i]);
        /* Checked at each step, so the product cannot overflow. */
        if (new_shape[i] < 0 || total_elements * new_shape[i] > INT32_MAX) return value_none();
        total_elements *= new_shape[i];
    }

    if (total_elements != orig->size) {
        printf("reshape fail: size mismatch. expected %d got %d\n", orig->size, (int)total_elements);
        return value_none();
    }

    // Create view
    PackedArray *view = gc_alloc(sizeof(PackedArray), OBJ_PACKED_ARRAY);
    view->type = orig->type;
    view->size = orig->size;
    view->capacity = orig->capacity;
    view->data = orig->data;
    view->is_view = true;
    view->base = orig->base ? orig->base : orig;

    view->ndims = new_ndims;
    int current_stride = 1;
    for (int i = new_ndims - 1; i >= 0; i--) {
        view->shape[i] = new_shape[i];
        view->strides[i] = current_stride;
        current_stride *= new_shape[i];
    }
    view->offset = orig->offset;

    return value_packed(view);
}

/* Whether a rows x cols matrix has at most `size` elements. In 64 bits: an
   int product can wrap around to a small number. */
static int matrix_fits(int rows, int cols, int size) {
    return rows >= 0 && cols >= 0 && (int64_t)rows * cols <= size;
}

static Value native_tensor_transpose(int argc, Value *args) {
    if (argc < 3) return value_none(); // tensor, rows, cols
    if (GET_TYPE(args[0]) != VAL_OBJECT || !(args[0] & MASK_PAYLOAD) || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    PackedArray *src = AS_PACKED_ARRAY(args[0]);
    int rows = (int)val_to_double(args[1]), cols = (int)val_to_double(args[2]);
    if (!matrix_fits(rows, cols, src->size)) return value_none();
    PackedArray *res = packed_array_new(src->type, src->size);
    if (!res->data) return value_none();
    if (src->type == PACKED_FLOAT64) {
        double *s = (double*)src->data, *r = (double*)res->data;
        for (int i = 0; i < rows; i++) for (int j = 0; j < cols; j++) r[j * rows + i] = s[i * cols + j];
    }

    res->ndims = 2;
    res->shape[0] = cols;
    res->shape[1] = rows;
    res->strides[0] = rows;
    res->strides[1] = 1;

    return value_packed(res);
}

#if defined(__x86_64__) || defined(_M_X64)

typedef struct {
    int start_row;
    int end_row;
    double *da;
    double *db;
    double *dr;
    int cA;
    int cB;
} MatmulThreadData;

static void* matmul_worker(void* arg) {
    MatmulThreadData *data = (MatmulThreadData*)arg;
    int use_simd = glow_cpu_has_avx2_fma();
    for (int i = data->start_row; i < data->end_row; i++) {
        for (int j = 0; j < data->cB; j++) {
            double sum = 0;
            int k = use_simd ? simd_matmul_cell(&data->da[i * data->cA], data->db, data->cA, data->cB, j, &sum) : 0;
            for (; k < data->cA; k++) sum += data->da[i * data->cA + k] * data->db[k * data->cB + j];
            data->dr[i * data->cB + j] = sum;
        }
    }
    return NULL;
}

static Value native_tensor_matmul(int argc, Value *args) {
    if (argc < 6) return value_none(); // A, rowsA, colsA, B, rowsB, colsB
    if (GET_TYPE(args[0]) != VAL_OBJECT || !(args[0] & MASK_PAYLOAD) || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    if (GET_TYPE(args[3]) != VAL_OBJECT || !(args[3] & MASK_PAYLOAD) || GET_OBJ_TYPE(args[3]) != OBJ_PACKED_ARRAY) return value_none();

    PackedArray *pa = AS_PACKED_ARRAY(args[0]);
    int rA = (int)val_to_double(args[1]), cA = (int)val_to_double(args[2]);
    PackedArray *pb = AS_PACKED_ARRAY(args[3]);
    int rB = (int)val_to_double(args[4]), cB = (int)val_to_double(args[5]);

    if (!matrix_fits(rA, cA, pa->size) || !matrix_fits(rB, cB, pb->size) || !matrix_fits(rA, cB, INT32_MAX)) return value_none();
    if (cA != rB) return value_none();

    PackedArray *res;
    if (strcmp(pa->device, "cuda") == 0) {
#ifdef GLOW_USE_CUDA
        res = packed_array_new(pa->type, 0);
        res->size = rA * cB;
        res->capacity = rA * cB;
        size_t elem_sz = (pa->type == PACKED_FLOAT64) ? sizeof(double) : sizeof(int64_t);
        res->data = cuda_tensor_malloc(res->size * elem_sz);
        cuda_tensor_matmul((const double*)pa->data, rA, cA, (const double*)pb->data, cB, (double*)res->data);
        strncpy(res->device, "cuda", 15);
        res->device[15] = '\0';
        res->ndims = 2;
        res->shape[0] = rA;
        res->shape[1] = cB;
        res->strides[0] = cB;
        res->strides[1] = 1;
        return value_packed(res);
#else
        runtime_error_thrown = 1;
        return value_none();
#endif
    } else {
        res = packed_array_new(pa->type, rA * cB);
        if (!res || !res->data) return value_none();
        if (pa->type == PACKED_FLOAT64) {
            double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;
            if (rA < 32 || cB < 32 || rA * cB < 4096) {
                MatmulThreadData tdata;
                tdata.start_row = 0;
                tdata.end_row = rA;
                tdata.da = da;
                tdata.db = db;
                tdata.dr = dr;
                tdata.cA = cA;
                tdata.cB = cB;
                matmul_worker(&tdata);
            } else {
                int num_threads = 4;
                if (rA < num_threads) num_threads = rA;
                if (num_threads < 1) num_threads = 1;

                pthread_t threads[8];
                MatmulThreadData tdata[8];
                int rows_per_thread = rA / num_threads;

                for (int t = 0; t < num_threads; t++) {
                    tdata[t].start_row = t * rows_per_thread;
                    tdata[t].end_row = (t == num_threads - 1) ? rA : (t + 1) * rows_per_thread;
                    tdata[t].da = da;
                    tdata[t].db = db;
                    tdata[t].dr = dr;
                    tdata[t].cA = cA;
                    tdata[t].cB = cB;
                    pthread_create(&threads[t], NULL, matmul_worker, &tdata[t]);
                }

                for (int t = 0; t < num_threads; t++) {
                    pthread_join(threads[t], NULL);
                }
            }
        } // end of if (pa->type == PACKED_FLOAT64)
    } // end of else

    res->ndims = 2;
    res->shape[0] = rA;
    res->shape[1] = cB;
    res->strides[0] = cB;
    res->strides[1] = 1;

    return value_packed(res);
}
#else

static Value native_tensor_matmul(int argc, Value *args) {
    if (argc < 6) return value_none();
    if (GET_TYPE(args[0]) != VAL_OBJECT || !(args[0] & MASK_PAYLOAD) || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    if (GET_TYPE(args[3]) != VAL_OBJECT || !(args[3] & MASK_PAYLOAD) || GET_OBJ_TYPE(args[3]) != OBJ_PACKED_ARRAY) return value_none();

    PackedArray *pa = AS_PACKED_ARRAY(args[0]);
    int rA = (int)val_to_double(args[1]), cA = (int)val_to_double(args[2]);
    PackedArray *pb = AS_PACKED_ARRAY(args[3]);
    int rB = (int)val_to_double(args[4]), cB = (int)val_to_double(args[5]);

    if (!matrix_fits(rA, cA, pa->size) || !matrix_fits(rB, cB, pb->size) || !matrix_fits(rA, cB, INT32_MAX)) return value_none();
    if (cA != rB) return value_none();

    PackedArray *res;
    if (strcmp(pa->device, "cuda") == 0) {
#ifdef GLOW_USE_CUDA
        res = packed_array_new(pa->type, 0);
        res->size = rA * cB;
        res->capacity = rA * cB;
        size_t elem_sz = (pa->type == PACKED_FLOAT64) ? sizeof(double) : sizeof(int64_t);
        res->data = cuda_tensor_malloc(res->size * elem_sz);
        cuda_tensor_matmul((const double*)pa->data, rA, cA, (const double*)pb->data, cB, (double*)res->data);
        strncpy(res->device, "cuda", 15);
        res->device[15] = '\0';
        res->ndims = 2;
        res->shape[0] = rA;
        res->shape[1] = cB;
        res->strides[0] = cB;
        res->strides[1] = 1;
        return value_packed(res);
#else
        runtime_error_thrown = 1;
        return value_none();
#endif
    }

    res = packed_array_new(pa->type, rA * cB);
    if (!res || !res->data) return value_none();
    double *da = (double*)pa->data, *db = (double*)pb->data, *dr = (double*)res->data;

    for (int i = 0; i < rA; i++) {
        for (int j = 0; j < cB; j++) {
            double sum = 0.0;
            for (int k = 0; k < cA; k++) {
                sum += da[i * cA + k] * db[k * cB + j];
            }
            dr[i * cB + j] = sum;
        }
    }
    /* The result is an rA x cB matrix, as on x86. */
    res->ndims = 2;
    res->shape[0] = rA;
    res->shape[1] = cB;
    res->strides[0] = cB;
    res->strides[1] = 1;
    return value_packed(res);
}
#endif

static Value native_tensor_to(int argc, Value *args) {
    if (argc < 2) return value_none();
    if (GET_TYPE(args[0]) != VAL_OBJECT || !(args[0] & MASK_PAYLOAD) || GET_OBJ_TYPE(args[0]) != OBJ_PACKED_ARRAY) return value_none();
    if (GET_TYPE(args[1]) != VAL_STRING) return value_none();

    PackedArray *pa = AS_PACKED_ARRAY(args[0]);
    const char *target_device = AS_STRING(args[1]);

    if (strcmp(target_device, pa->device) == 0) {
        return args[0]; // Already on target device
    }

    if (strcmp(target_device, "cuda") == 0) {
#ifdef GLOW_USE_CUDA
        PackedArray *new_pa = packed_array_new(pa->type, 0); // No CPU mem
        new_pa->size = pa->size;
        new_pa->capacity = pa->size;
        size_t elem_sz = (pa->type == PACKED_FLOAT64) ? sizeof(double) : sizeof(int64_t);
        new_pa->data = cuda_tensor_malloc(pa->size * elem_sz);
        if (pa->size > 0 && new_pa->data && pa->data) {
            cuda_tensor_to_device(new_pa->data, pa->data, pa->size * elem_sz);
        }
        new_pa->ndims = pa->ndims;
        for (int i = 0; i < pa->ndims; i++) {
            new_pa->shape[i] = pa->shape[i];
            new_pa->strides[i] = pa->strides[i];
        }
        new_pa->offset = pa->offset;
        strncpy(new_pa->device, "cuda", 15);
        new_pa->device[15] = '\0';
        return value_packed(new_pa);
#else
        runtime_error_thrown = 1;
        return value_none();
#endif
    } else if (strcmp(target_device, "cpu") == 0) {
        PackedArray *new_pa = packed_array_new(pa->type, pa->size); // Allocates CPU mem
        size_t elem_sz = (pa->type == PACKED_FLOAT64) ? sizeof(double) : sizeof(int64_t);
#ifdef GLOW_USE_CUDA
        if (pa->size > 0 && new_pa->data && pa->data) {
            if (strcmp(pa->device, "cuda") == 0) {
                cuda_tensor_to_host(new_pa->data, pa->data, pa->size * elem_sz);
            } else {
                memcpy(new_pa->data, pa->data, pa->size * elem_sz);
            }
        }
#else
        if (pa->size > 0 && new_pa->data && pa->data) {
            memcpy(new_pa->data, pa->data, pa->size * elem_sz);
        }
#endif
        new_pa->ndims = pa->ndims;
        for (int i = 0; i < pa->ndims; i++) {
            new_pa->shape[i] = pa->shape[i];
            new_pa->strides[i] = pa->strides[i];
        }
        new_pa->offset = pa->offset;
        strncpy(new_pa->device, "cpu", 15);
        new_pa->device[15] = '\0';
        return value_packed(new_pa);
    }
    return value_none();
}

#ifdef __linux__
#include <dlfcn.h>

/* Load libX11 on demand so CLI programs, servers and containers run without
   libX11 installed unless gui.open() is called. */
typedef void X11Display;
typedef unsigned long X11Window;
typedef void *X11GC;
typedef union { int type; long pad[24]; } X11Event;

#define X11_KEY_PRESS_MASK    (1L << 0)
#define X11_BUTTON_PRESS_MASK (1L << 2)
#define X11_EXPOSURE_MASK     (1L << 15)
#define X11_KEY_PRESS         2
#define X11_BUTTON_PRESS      4

static struct {
    int tried;
    int ready;
    X11Display *(*OpenDisplay)(const char *);
    int (*DefaultScreen)(X11Display *);
    X11Window (*RootWindow)(X11Display *, int);
    unsigned long (*BlackPixel)(X11Display *, int);
    unsigned long (*WhitePixel)(X11Display *, int);
    X11Window (*CreateSimpleWindow)(X11Display *, X11Window, int, int,
                                    unsigned int, unsigned int, unsigned int,
                                    unsigned long, unsigned long);
    int (*SelectInput)(X11Display *, X11Window, long);
    int (*MapWindow)(X11Display *, X11Window);
    X11GC (*CreateGC)(X11Display *, X11Window, unsigned long, void *);
    int (*ClearWindow)(X11Display *, X11Window);
    int (*FillRectangle)(X11Display *, X11Window, X11GC, int, int,
                         unsigned int, unsigned int);
    int (*Flush)(X11Display *);
    int (*Pending)(X11Display *);
    int (*NextEvent)(X11Display *, X11Event *);
    int (*CloseDisplay)(X11Display *);
} x11;

static int gui_load_x11(void) {
    if (x11.tried) return x11.ready;
    x11.tried = 1;
    void *lib = dlopen("libX11.so.6", RTLD_LAZY);
    if (!lib) lib = dlopen("libX11.so", RTLD_LAZY);
    if (!lib) return 0;
#define LOAD_X11(name) do { \
    *(void **)&x11.name = dlsym(lib, "X" #name); \
    if (!x11.name) { memset(&x11, 0, sizeof(x11)); x11.tried = 1; dlclose(lib); return 0; } \
} while (0)
    LOAD_X11(OpenDisplay);
    LOAD_X11(DefaultScreen);
    LOAD_X11(RootWindow);
    LOAD_X11(BlackPixel);
    LOAD_X11(WhitePixel);
    LOAD_X11(CreateSimpleWindow);
    LOAD_X11(SelectInput);
    LOAD_X11(MapWindow);
    LOAD_X11(CreateGC);
    LOAD_X11(ClearWindow);
    LOAD_X11(FillRectangle);
    LOAD_X11(Flush);
    LOAD_X11(Pending);
    LOAD_X11(NextEvent);
    LOAD_X11(CloseDisplay);
#undef LOAD_X11
    x11.ready = 1;
    return 1;
}

static X11Display *gui_display = NULL;
static X11Window gui_window;
static X11GC gui_gc;
static int gui_screen;

static Value native_gui_open(int argc, Value *args) {
    (void)argc; (void)args;
    if (!gui_load_x11()) return value_bool(0);
    gui_display = x11.OpenDisplay(NULL);
    if (!gui_display) return value_bool(0);
    gui_screen = x11.DefaultScreen(gui_display);
    gui_window = x11.CreateSimpleWindow(gui_display, x11.RootWindow(gui_display, gui_screen), 10, 10, 800, 600, 1,
                                        x11.BlackPixel(gui_display, gui_screen), x11.WhitePixel(gui_display, gui_screen));
    x11.SelectInput(gui_display, gui_window, X11_EXPOSURE_MASK | X11_KEY_PRESS_MASK | X11_BUTTON_PRESS_MASK);
    x11.MapWindow(gui_display, gui_window);
    gui_gc = x11.CreateGC(gui_display, gui_window, 0, NULL);
    return value_bool(1);
}

static Value native_gui_clear(int argc, Value *args) {
    (void)argc; (void)args;
    if (!gui_display) return value_none();
    x11.ClearWindow(gui_display, gui_window);
    return value_none();
}

static Value native_gui_rect(int argc, Value *args) {
    if (argc < 4 || !gui_display) return value_none();
    int x = (int)val_to_double(args[0]), y = (int)val_to_double(args[1]);
    int w = (int)val_to_double(args[2]), h = (int)val_to_double(args[3]);
    x11.FillRectangle(gui_display, gui_window, gui_gc, x, y, (unsigned int)w, (unsigned int)h);
    x11.Flush(gui_display);
    return value_none();
}

static Value native_gui_poll(int argc, Value *args) {
    (void)argc; (void)args;
    if (!gui_display) return value_none();
    if (x11.Pending(gui_display)) {
        X11Event ev; x11.NextEvent(gui_display, &ev);
        if (ev.type == X11_KEY_PRESS) return value_string_copy("key");
        if (ev.type == X11_BUTTON_PRESS) return value_string_copy("click");
    }
    return value_none();
}
static void gui_cleanup(void) {
    if (gui_display && x11.CloseDisplay) {
        x11.CloseDisplay(gui_display);
        gui_display = NULL;
    }
}
#else
static Value native_gui_open(int argc, Value *args) { (void)argc; (void)args; return value_bool(0); }
static Value native_gui_clear(int argc, Value *args) { (void)argc; (void)args; return value_none(); }
static Value native_gui_rect(int argc, Value *args) { (void)argc; (void)args; return value_none(); }
static Value native_gui_poll(int argc, Value *args) { (void)argc; (void)args; return value_none(); }
static void gui_cleanup(void) {}
#endif

static Value native_collision_aabb(int argc, Value *args) {
    if (argc < 8) return value_bool(0);
    double x1 = val_to_double(args[0]), y1 = val_to_double(args[1]), w1 = val_to_double(args[2]), h1 = val_to_double(args[3]);
    double x2 = val_to_double(args[4]), y2 = val_to_double(args[5]), w2 = val_to_double(args[6]), h2 = val_to_double(args[7]);
    return value_bool(x1 < x2 + w2 && x1 + w1 > x2 && y1 < y2 + h2 && y1 + h1 > y2);
}

static Value math_vec2_add(int argc, Value *args) {
    if (argc < 4) return value_none();
    double x1 = val_to_double(args[0]), y1 = val_to_double(args[1]), x2 = val_to_double(args[2]), y2 = val_to_double(args[3]);
    List *l = list_new(2); list_push(l, value_from_double(x1 + x2)); list_push(l, value_from_double(y1 + y2));
    return value_list(l);
}

static Value math_vec2_dist(int argc, Value *args) {
    if (argc < 4) return value_none();
    double x1 = val_to_double(args[0]), y1 = val_to_double(args[1]), x2 = val_to_double(args[2]), y2 = val_to_double(args[3]);
    return value_from_double(sqrt(pow(x2 - x1, 2) + pow(y2 - y1, 2)));
}

static Value native_os_getenv(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_none();
    if (!glow_check_os_text(args[0], "os.getenv")) return value_none();
    char *v = getenv(AS_STRING(args[0]));
    return v ? value_string_copy(v) : value_none();
}

static Value native_string_builder_new(int argc, Value *args) {
    (void)argc; (void)args;
    StringBuilder *sb = gc_alloc(sizeof(StringBuilder), OBJ_STRING_BUILDER);
    sb->capacity = 32;
    sb->size = 0;
    sb->buffer = glow_must(malloc(sb->capacity));
    sb->buffer[0] = '\0';
    return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)sb);
}

static Value native_string_builder_append(int argc, Value *args) {
    if (argc < 2) return args[0];
    if (GET_TYPE(args[0]) == VAL_LIST) {
        list_push(AS_LIST(args[0]), args[1]);
        return args[0];
    }
    if (GET_TYPE(args[0]) != VAL_OBJECT) return args[0];
    GCObject *obj = (GCObject*)(uintptr_t)(args[0] & MASK_PAYLOAD);
    if (obj->type != OBJ_STRING_BUILDER) return args[0];
    StringBuilder *sb = (StringBuilder*)obj;
    const char *s = AS_STRING(args[1]);
    int len = strlen(s);
    if ((long long)sb->size + len > 64 * 1024 * 1024LL) {
        pending_exception = value_string_copy("StringBuilder size limit exceeded");
        has_exception = 1;
        return args[0];
    }
    if (sb->size + len >= sb->capacity) {
        sb->capacity = (sb->size + len + 1) * 2;
        sb->buffer = glow_must(realloc(sb->buffer, sb->capacity));
    }
    memcpy(sb->buffer + sb->size, s, len);
    sb->size += len;
    sb->buffer[sb->size] = '\0';
    return args[0];
}

static Value native_string_builder_build(int argc, Value *args) {
    (void)argc; (void)args;
    if (GET_TYPE(args[0]) != VAL_OBJECT) return value_none();
    GCObject *obj = (GCObject*)(uintptr_t)(args[0] & MASK_PAYLOAD);
    if (obj->type != OBJ_STRING_BUILDER) return value_none();
    StringBuilder *sb = (StringBuilder*)obj;
    return value_string_copy(sb->buffer);
}

/* The name type() gives v. */
const char *glow_type_name(Value v) {
    uint64_t t = GET_TYPE(v);
    if (t == VAL_INT) return "int";
    if (t == VAL_FLOAT) {
        /* Integers past the 48-bit inline range are stored as exact doubles
           (up to 2^53); they are still integers. */
        double d = AS_FLOAT(v);
        if (d == floor(d) && fabs(d) > 140737488355327.0 && fabs(d) <= 9007199254740992.0)
            return "int";
        return "float";
    }
    if (t == VAL_BOOL) return "bool";
    if (t == VAL_STRING) return "string";
    if (t == VAL_LIST) return "list";
    if (t == VAL_DICT) return "dict";
    if (is_set(v)) return "set";
    if (t == VAL_NONE) return "none";
    if (t == VAL_OBJECT) {
        if (!(v & MASK_PAYLOAD)) return "object";
        ObjType ot = GET_OBJ_TYPE(v);
        if (ot == OBJ_CLASS) return "class";
        if (ot == OBJ_INSTANCE) return "instance";
        /* A function is stored like a method with no object attached. */
        if (ot == OBJ_BOUND_METHOD) return GET_TYPE(AS_BOUND_METHOD(v)->instance) == VAL_NONE ? "function" : "method";
        if (ot == OBJ_CLOSURE) return "function";
        if (ot == OBJ_NATIVE_FUNC) return "native_func";
        if (ot == OBJ_PACKED_ARRAY) return "tensor";
        if (ot == OBJ_BIGINT) return "int";
        if (ot == OBJ_TRAIT) return "trait";
        if (ot == OBJ_GENERATOR) return "generator";
        if (ot == OBJ_LOCK) return "lock";
        if (ot == OBJ_TCP) return "tcp";
        if (ot == OBJ_BUFFER) return "buffer";
        return "object";
    }
    return "none";
}

/* ---- Declared types (`n: int`, `n as int`), checked by OP_CHECK_TYPE ---- */

static const char *const type_labels[GT_COUNT] = { NULL, "int", "float", "bool", "string", "list", "dict", "set",
    [GT_BUFFER + BUF_FLOAT32] = "buffer[float32]", [GT_BUFFER + BUF_FLOAT16] = "buffer[float16]",
    [GT_BUFFER + BUF_INT32] = "buffer[int32]", [GT_BUFFER + BUF_INT8] = "buffer[int8]",
    [GT_BUFFER + BUF_UINT8] = "buffer[uint8]" };

GlowType glow_type_by_name(const char *name) {
    for (int t = 1; t < GT_COUNT; t++) if (!strcmp(name, type_labels[t])) return (GlowType)t;
    return 0;
}

const char *glow_type_label(GlowType t) { return t > 0 && t < GT_COUNT ? type_labels[t] : "?"; }

Value glow_type_check(Value v, GlowType t) {
    if (is_buffer_type(t))
        return is_buffer(v) && AS_BUFFER(v)->dtype == t - GT_BUFFER ? v : VAL_DEOPT_SENTINEL;
    uint64_t tag = GET_TYPE(v);
    /* The common cases without naming the type. */
    if ((t == GT_INT && tag == VAL_INT) || (t == GT_FLOAT && tag == VAL_FLOAT) || (t == GT_BOOL && tag == VAL_BOOL) ||
        (t == GT_STRING && tag == VAL_STRING) || (t == GT_LIST && tag == VAL_LIST) || (t == GT_DICT && tag == VAL_DICT)) return v;
    const char *name = glow_type_name(v);
    if (t > 0 && t < GT_COUNT && !strcmp(name, type_labels[t])) return v;
    /* A float parameter or variable takes an int as the same number. */
    if (t == GT_FLOAT && !strcmp(name, "int")) return value_float(val_to_double(v));
    return VAL_DEOPT_SENTINEL;
}

/* ---- Classes: super, class_name, is_a ---- */

static int is_obj_type(Value v, ObjType t) {
    return GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == t;
}

static Value class_error(const char *msg) {
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

/* The GlowLang function a callable value runs (for a class, its init), or
   NULL for a native function or anything else. */
GLOW_INLINE FuncEntry *callee_function(Value f) {
    if (GET_TYPE(f) != VAL_OBJECT || !(f & MASK_PAYLOAD)) return NULL;
    ObjType ot = GET_OBJ_TYPE(f);
    if (ot == OBJ_CLOSURE) return AS_CLOSURE(f)->body ? AS_CLOSURE(f)->body->owner : NULL;
    if (ot == OBJ_BOUND_METHOD) return AS_BOUND_METHOD(f)->native_method ? NULL : AS_BOUND_METHOD(f)->method;
    if (ot == OBJ_CLASS) {
        Value init = class_init_method(AS_CLASS(f));
        if (is_obj_type(init, OBJ_BOUND_METHOD) && !AS_BOUND_METHOD(init)->native_method) return AS_BOUND_METHOD(init)->method;
    }
    return NULL;
}
/* A function's name for messages: "area" rather than "Shape::area". Only
   errors use it, so it is kept out of the hot code. */
static GLOW_COLD const char *callee_label(FuncEntry *fe, Value f) {
    if (fe && fe->name && fe->name[0] == '@') return fe->name + 1;   /* decorated */
    if (fe && fe->name) {
        const char *c = strstr(fe->name, "::");
        if (c) return strcmp(c + 2, "init") == 0 && is_obj_type(f, OBJ_CLASS) ? AS_CLASS(f)->name : c + 2 + (c[2] == '@');
        if (strncmp(fe->name, "lambda_", 7) == 0) return "lambda";
        return fe->name;
    }
    if (is_obj_type(f, OBJ_NATIVE_FUNC) && AS_NATIVE_FUNC(f)->name) return AS_NATIVE_FUNC(f)->name;
    if (is_obj_type(f, OBJ_CLASS) && AS_CLASS(f)->name) return AS_CLASS(f)->name;
    return "function";
}

/* Keep the argument buffer off the stack of ordinary callbacks. */
static GLOW_NOINLINE Value call_packed(Value fn, FuncEntry *fe, int argc, Value *args) {
    Value packed[256];
    int n = argc > 256 ? 256 : argc;
    for (int i = 0; i < n; i++) packed[i] = args[i];
    n = glow_pack_rest(fe, packed, n);
    return jit_call_helper_val(fn, n, packed, NULL);
}

/* Native callers such as list.map have no call instruction. Dispatch once
   for the common cases and leave methods with self and classes to the VM. */
Value glow_call_value(Value fn, int argc, Value *args) {
    if (is_obj_type(fn, OBJ_NATIVE_FUNC)) return glow_call_native(AS_NATIVE_FUNC(fn), argc, args);
    FuncEntry *fe = callee_function(fn);
    if (fe && fe->rest_param) return call_packed(fn, fe, argc, args);
    if (is_obj_type(fn, OBJ_CLOSURE)) return jit_call_closure(AS_CLOSURE(fn), argc, args, NULL);
    if (fe && is_obj_type(fn, OBJ_BOUND_METHOD) && GET_TYPE(AS_BOUND_METHOD(fn)->instance) == VAL_NONE && !glow_calldbg)
        return jit_call_helper(fe, argc, args, NULL);
    return jit_call_helper_val(fn, argc, args, NULL);
}

static Value glow_call_fail(const char *msg) { pending_exception = value_string_copy(msg); has_exception = 1; return value_none(); }
static int glow_place_named(Value f, Value *buf, int *n, int nkw, const Value *knames, const Value *kvals, Value *extra, FuncEntry **fe_out);
static Value glow_call_kw(Value f, FuncEntry *fe, Value *buf, int n, int npos, Value extra);
/* Call f with the arguments in buf (n of them, the first npos given by
   position) once name = value ones are placed; extra is the dict of those
   no parameter took (or 0). */
static Value glow_call_placed(Value f, FuncEntry *fe, Value *buf, int n, int npos, Value extra) {
    /* fe is f's function when glow_place_named found it (name = value
       arguments), else NULL: positional calls (...spread) take the plain
       path, which packs ...rest and leaves **opts to its default. */
    Value r = (fe && (fe->rest_param & REST_KW)) ? glow_call_kw(f, fe, buf, n, npos, extra) : glow_call_value(f, n, buf);
    if (IS_DEOPT(r)) {
        char msg[160];
        snprintf(msg, sizeof msg, "Cannot call a %s", glow_type_name(f));
        return glow_call_fail(msg);
    }
    return r;
}
/* __glow_range(f, ...): what `for each i in f(...)` walks when f is called
   range in the program. If it is the built-in one, the numbers are counted
   and no list of them is made. */
static Value native_glow_range(int argc, Value *args) {
    if (argc < 1) return value_none();
    if (!is_obj_type(args[0], OBJ_NATIVE_FUNC) || AS_NATIVE_FUNC(args[0])->func != native_range) {
        Value r = glow_call_value(args[0], argc - 1, args + 1);
        return IS_DEOPT(r) ? glow_call_fail("Attempted to call a non-callable value") : r;
    }
    int64_t start, step, count = range_count(argc - 1, args + 1, &start, &step);
    if (count < 0) return value_none();
    int64_t stop = start + count * step, most = (int64_t)1 << 47;
    if (start < -most || start >= most || step < -most || step >= most || stop < -most || stop >= most) return native_range(argc - 1, args + 1);
    Counter *c = gc_alloc(sizeof(Counter), OBJ_COUNTER);
    c->next = start * 65536; c->stop = stop * 65536; c->step = step * 65536;
    c->index = 0;
    return make_value(VAL_OBJECT, (uintptr_t)c);
}
/* A call with very many ...spread or name = value arguments:
   __glow_call(f, positional, [names], [values]) (see call_node in
   glowlang.y; __glow_callv below is the usual form). */
static Value native_glow_call(int argc, Value *args) {
    if (argc < 4 || GET_TYPE(args[1]) != VAL_LIST || GET_TYPE(args[2]) != VAL_LIST || GET_TYPE(args[3]) != VAL_LIST)
        return glow_call_fail("call: bad arguments");
    Value f = args[0];
    List *pos = AS_LIST(args[1]), *names = AS_LIST(args[2]), *vals = AS_LIST(args[3]);
    if (pos->size > 255) return glow_call_fail("A call can pass at most 255 arguments");
    Value buf[256];
    int n = pos->size;
    for (int i = 0; i < n; i++) buf[i] = pos->items[i];
    int nkw = names->size < vals->size ? names->size : vals->size, npos = n;
    Value extra = 0;
    FuncEntry *fe = NULL;
    if (nkw && !glow_place_named(f, buf, &n, nkw, names->items, vals->items, &extra, &fe)) return value_none();
    return glow_call_placed(f, fe, buf, n, npos, extra);
}

/* A call of a function with a **opts parameter, its arguments placed (see
   glow_call_placed): lay out the whole frame here, ...rest list and opts
   dict included, so nothing packs it again. */
static Value glow_call_kw(Value f, FuncEntry *fe, Value *buf, int n, int npos, Value extra) {
    int has_rest = (fe->rest_param & REST_LIST) != 0;
    int fixed = fe->param_count - 1 - has_rest;
    if (npos > fixed && !has_rest) { glow_arity_error(fe->name, npos + 1, fe->param_count); return value_none(); }
    Value frame[256];
    int k = 0;
    for (; k < fixed; k++) frame[k] = k < n ? buf[k] : value_none();
    if (has_rest) {
        if (npos > fixed) {
            List *l = list_new(npos - fixed);
            frame[k] = value_list(l);
            for (int i = fixed; i < npos; i++) list_push(l, buf[i]);
        } else {
            frame[k] = value_none();   /* the default: an empty list */
        }
        k++;
    }
    frame[k++] = extra ? extra : value_none();   /* none: an empty dict */
    Value r = jit_call_helper_val(f, k, frame, NULL);
    volatile Value *w = frame;
    for (int i = 0; i < k; i++) w[i] = 0;
    return r;
}

/* Put the name = value arguments of a call into buf: each goes to the
   parameter of that name, and parameters left between get none, so their
   defaults apply. *n is the count of positional arguments on entry and the
   count of arguments on return; 0 means an error was raised. */
static int glow_place_named(Value f, Value *buf, int *n, int nkw, const Value *knames, const Value *kvals, Value *extra, FuncEntry **fe_out) {
    char msg[240];
    FuncEntry *fe = callee_function(f);
    *extra = 0;
    *fe_out = fe;
    if (!fe || (fe->param_count > 0 && !fe->params)) {
        if (GET_TYPE(f) != VAL_OBJECT || !(f & MASK_PAYLOAD)) snprintf(msg, sizeof msg, "Cannot call a %s", glow_type_name(f));
        else snprintf(msg, sizeof msg, "%.80s() does not take name = value arguments", callee_label(fe, f));
        glow_call_fail(msg);
        return 0;
    }
    int has_kw = (fe->rest_param & REST_KW) != 0, has_rest = (fe->rest_param & REST_LIST) != 0;
    int fixed = fe->param_count - has_rest - has_kw, npos = *n;
    for (int k = 0; k < nkw; k++) {
        const char *nm = AS_STRING(knames[k]);
        int idx = -1;
        for (int j = 0; j < fixed; j++) {
            const char *p = fe->params[j];
            if (p && (p == nm || strcmp(p, nm) == 0)) { idx = j; break; }
        }
        if (idx < 0 && has_kw) {
            /* No parameter of that name: it goes in the **opts dict. */
            if (!*extra) *extra = value_dict(dict_new(4));
            dict_set(AS_DICT(*extra), nm, kvals[k]);
            continue;
        }
        if (idx < 0) {
            const char *label = callee_label(fe, f);
            if (has_rest && fe->params[fixed] && strcmp(fe->params[fixed], nm) == 0)
                snprintf(msg, sizeof msg, "%.80s(): ...%.80s collects the extra arguments, so it cannot be given by name", label, nm);
            else
                snprintf(msg, sizeof msg, "%.80s() has no parameter named '%.80s'", label, nm);
            glow_call_fail(msg);
            return 0;
        }
        if (idx < npos) {
            snprintf(msg, sizeof msg, "%.80s() got two values for '%.80s'", callee_label(fe, f), nm);
            glow_call_fail(msg);
            return 0;
        }
        while (*n <= idx) buf[(*n)++] = value_none();
        buf[idx] = kvals[k];
    }
    return 1;
}

/* f(a, ...xs, name = value): the parser makes __glow_callv(f, kinds, args...)
   (see call_node in glowlang.y). kinds has a letter per argument: p is a
   positional value, s a list or set whose items are spread, and k a name =
   value pair, which takes two arguments (the name, then the value). Named
   arguments come after the others. */
static Value native_glow_callv(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[1]) != VAL_STRING) return glow_call_fail("call: bad arguments");
    Value f = args[0];
    const char *kinds = AS_STRING(args[1]);
    Value buf[256];
    Value knames[128], kvals[128];
    int n = 0, nkw = 0, a = 2;
    for (const char *c = kinds; *c && a < argc; c++) {
        if (*c == 'k') {
            if (a + 1 >= argc || nkw >= 128) return glow_call_fail("call: bad arguments");
            knames[nkw] = args[a]; kvals[nkw] = args[a + 1]; nkw++;
            a += 2;
            continue;
        }
        if (*c == 'd') {
            /* **d: each entry is a name = value argument. */
            Value d = args[a++];
            if (GET_TYPE(d) != VAL_DICT) {
                char msg[160];
                snprintf(msg, sizeof msg, "Cannot spread %s with **: it needs a dict", glow_type_name(d));
                return glow_call_fail(msg);
            }
            Dict *dd = AS_DICT(d);
            for (int i = 0; i < dd->used; i++) {
                Value key = dd->keys[i];
                if (GET_TYPE(key) == VAL_NONE) continue;   /* a removed entry */
                if (nkw >= 128) return glow_call_fail("A call can pass at most 128 name = value arguments");
                /* A key holds its interned text directly (see dict_set). */
                knames[nkw] = key;
                kvals[nkw] = dd->values[i]; nkw++;
            }
            continue;
        }
        Value v = args[a++];
        if (*c == 's') {
            if (is_set(v)) v = glow_set_to_list(v);   /* a set spreads its items */
            if (GET_TYPE(v) != VAL_LIST) {
                char msg[160];
                snprintf(msg, sizeof msg, "Cannot spread %s with ...: it needs a list or a set", glow_type_name(v));
                return glow_call_fail(msg);
            }
            List *l = AS_LIST(v);
            if (n + l->size > 255) return glow_call_fail("A call can pass at most 255 arguments");
            for (int i = 0; i < l->size; i++) buf[n++] = l->items[i];
            continue;
        }
        if (n >= 255) return glow_call_fail("A call can pass at most 255 arguments");
        buf[n++] = v;
    }
    /* A name given twice (by name = value and a **dict, or two dicts). */
    for (int i = 1; i < nkw; i++) {
        for (int j = 0; j < i; j++) {
            if (strcmp(AS_STRING(knames[i]), AS_STRING(knames[j])) == 0) {
                char msg[240];
                snprintf(msg, sizeof msg, "%.80s() got two values for '%.80s'", callee_label(callee_function(f), f), AS_STRING(knames[i]));
                return glow_call_fail(msg);
            }
        }
    }
    int npos = n;
    Value extra = 0;
    FuncEntry *fe = NULL;
    if (nkw && !glow_place_named(f, buf, &n, nkw, knames, kvals, &extra, &fe)) return value_none();
    return glow_call_placed(f, fe, buf, n, npos, extra);
}

/* __glow_gen_new("name", body, args...): what a generator function returns
   (see make_generator in compiler.c). body is the hidden lambda holding the
   function's code; the arguments become its first registers. Nothing runs
   until the generator is first stepped. */
static Value native_glow_gen_new(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || !is_obj_type(args[1], OBJ_CLOSURE) ||
        !AS_CLOSURE(args[1])->body || !AS_CLOSURE(args[1])->body->is_generator)
        return glow_call_fail("generator: bad call");
    const char *name = AS_STRING(args[0]);
    const char *colons = strstr(name, "::");
    if (colons && strcmp(colons + 2, "init") == 0) {
        char msg[200];
        snprintf(msg, sizeof msg, "%.*s's init cannot use yield: making an object runs init to its end", (int)(colons - name) > 80 ? 80 : (int)(colons - name), name);
        return glow_call_fail(msg);
    }
    Bytecode *bc = AS_CLOSURE(args[1])->body;
    int n = bc->local_count > 0 ? bc->local_count : 1;
    Value *regs = malloc(sizeof(Value) * (size_t)n);
    if (!regs) return glow_call_fail("generator: out of memory");
    for (int i = 0; i < n; i++) regs[i] = value_none();
    for (int i = 0; i + 2 < argc && i < n; i++) regs[i] = args[i + 2];
    Generator *g = gc_alloc(sizeof(Generator), OBJ_GENERATOR);
    g->body = args[1];
    g->regs = regs;
    g->nregs = n;
    g->pc = 0;
    g->state = GEN_CREATED;
    g->yielded = 0;
    /* "Shape::points" shows as points, a decorated "@count" as count. */
    const char *shown = colons ? colons + 2 : name;
    if (shown[0] == '@') shown++;
    g->name = intern_string(shown);
    return make_value(VAL_OBJECT, (uintptr_t)g);
}

/* next(g): g's next value. next(g, default): default once g has finished
   (without it, a finished generator raises). */
static Value native_next(int argc, Value *args) {
    if (argc < 1 || !glow_is_generator(args[0])) {
        char msg[160];
        snprintf(msg, sizeof msg, "next() needs a generator (got %s)", argc < 1 ? "nothing" : glow_type_name(args[0]));
        return glow_call_fail(msg);
    }
    Generator *g = (Generator*)(uintptr_t)(args[0] & MASK_PAYLOAD);
    int done;
    Value v = glow_gen_resume(g, &done);
    if (has_exception) return value_none();
    if (!done) return v;
    if (argc >= 2) return args[1];
    char msg[200];
    snprintf(msg, sizeof msg, "generator %.80s has no more values (next(g, default) returns default instead)", g->name ? g->name : "");
    return glow_call_fail(msg);
}

/* __glow_cache_key(args): the key functools.cache files a call under.
   Numbers, text, true / false and none are compared by value (1 and 1.0
   alike, as == has them); any other object by identity, as Python's cache
   does. Lists, dicts and sets can change after the call, so they are
   refused. */
static int cache_key_part(DStr *d, Value v) {
    char nb[64];
    ValueType t = GET_TYPE(v);
    if (t == VAL_NONE) { ds_puts(d, "n;"); return 1; }
    if (t == VAL_BOOL) { ds_puts(d, AS_BOOL(v) ? "b1;" : "b0;"); return 1; }
    if (t == VAL_INT) {
        nb[0] = 'd';
        int n = 1 + glow_int_to_text(AS_INT(v), nb + 1);
        nb[n] = ';';
        ds_putn(d, nb, (size_t)n + 1);
        return 1;
    }
    if (t == VAL_FLOAT) {
        double x = AS_FLOAT(v);
        if (x == floor(x) && fabs(x) < 9.2e18) {
            nb[0] = 'd';
            int n = 1 + glow_int_to_text((int64_t)x, nb + 1);
            nb[n] = ';';
            nb[n + 1] = '\0';
        } else snprintf(nb, sizeof nb, "f%.17g;", x);
        ds_puts(d, nb);
        return 1;
    }
    if (t == VAL_STRING) {
        size_t len = rope_length(v);
        snprintf(nb, sizeof nb, "s%zu:", len);
        ds_puts(d, nb);
        ds_putn(d, AS_STRING(v), len);
        return 1;
    }
    if (t == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_BIGINT) {
        char *bb = bigint_to_new_string(AS_BIGINT(v));
        ds_puts(d, "d"); ds_puts(d, bb); ds_puts(d, ";");
        free(bb);
        return 1;
    }
    if (t == VAL_LIST || t == VAL_DICT || is_set(v) || is_buffer(v)) {
        char msg[200];
        snprintf(msg, sizeof msg, "cache: a %s cannot be an argument of a cached function (it can change after the call); pass numbers, text, true / false, none or objects", glow_type_name(v));
        glow_call_fail(msg);
        return 0;
    }
    snprintf(nb, sizeof nb, "o%llx;", (unsigned long long)(v & MASK_PAYLOAD));
    ds_puts(d, nb);
    return 1;
}
static Value native_glow_cache_key(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return glow_call_fail("cache: bad call");
    List *l = AS_LIST(args[0]);
    DStr d = {0};
    ds_putn(&d, "", 0);
    for (int i = 0; i < l->size; i++) {
        if (!cache_key_part(&d, l->items[i])) { free(d.p); return value_none(); }
    }
    Value key = value_string_copy_len(d.p, d.n);
    free(d.p);
    return key;
}

/* `with m as name:` (see with_one in glowlang.y). Objects take part by
   having methods: enter() (optional) gives the value bound by `as` (m
   itself when there is none); exit(error) runs when the block is left, with
   the error or none, and a true result swallows the error. Objects with
   only close() (connections, sockets, channels) are closed instead, and so
   are SQLite handles. Anything else is a mistake worth reporting at once. */
/* __glow_caught(): where the error just caught was raised, as
   [file, line, stack trace]. __glow_rethrow(error, where) raises it again
   with that place, so an error a with block passes on is reported at the
   line that failed, not at the with. */
static Value native_glow_caught(int argc, Value *args) {
    (void)argc; (void)args;
    List *l = list_new(3);
    Value out = value_list(l);
    list_push(l, caught_error_file ? value_string_copy(caught_error_file) : value_none());
    list_push(l, value_int(caught_error_line));
    char *trace = caught_stack_trace ? stack_trace_text(caught_stack_trace) : NULL;
    list_push(l, trace ? value_string_copy(trace) : value_none());
    free(trace);
    return out;
}
static Value native_glow_rethrow(int argc, Value *args) {
    pending_exception = argc >= 1 ? args[0] : value_none();
    has_exception = 1;
    if (argc >= 2 && GET_TYPE(args[1]) == VAL_LIST && AS_LIST(args[1])->size == 3) {
        List *w = AS_LIST(args[1]);
        free(exception_stack_trace);
        exception_stack_trace = GET_TYPE(w->items[2]) == VAL_STRING ? stack_trace_from_text(AS_STRING(w->items[2])) : NULL;
        if (GET_TYPE(w->items[0]) == VAL_STRING) error_file = intern_string(AS_STRING(w->items[0]));
        if (GET_TYPE(w->items[1]) == VAL_INT) error_line = (int)AS_INT(w->items[1]);
    }
    return value_none();
}
static FuncEntry *with_method(Value m, const char *name) {
    return is_obj_type(m, OBJ_INSTANCE) && AS_INSTANCE(m)->klass ? glow_class_method(AS_INSTANCE(m)->klass, name) : NULL;
}
static Value native_glow_with_enter(int argc, Value *args) {
    Value m = argc >= 1 ? args[0] : value_none();
    if (is_obj_type(m, OBJ_SQLITE_HANDLE) || glow_is_generator(m)) return m;
    if (is_lock(m)) { glow_lock_acquire(1, &m); return m; }
    if (is_tcp(m)) return m;
    FuncEntry *enter = with_method(m, "enter");
    if (enter) return glow_call_method_fe(enter, m, 0, NULL);
    if (with_method(m, "exit") || with_method(m, "close")) return m;
    char msg[240];
    if (is_obj_type(m, OBJ_INSTANCE) && AS_INSTANCE(m)->klass && AS_INSTANCE(m)->klass->name)
        snprintf(msg, sizeof msg, "with: %.80s has no exit() or close() method, so with has nothing to do when the block ends", AS_INSTANCE(m)->klass->name);
    else
        snprintf(msg, sizeof msg, "with needs an object with an exit() or close() method (got %s)", glow_type_name(m));
    return glow_call_fail(msg);
}
static Value native_glow_with_exit(int argc, Value *args) {
    Value m = argc >= 1 ? args[0] : value_none();
    Value err = argc >= 2 ? args[1] : value_none();
    if (is_obj_type(m, OBJ_SQLITE_HANDLE)) { native_sqlite_close(1, &m); return value_bool(0); }
    if (is_lock(m)) { glow_lock_release(1, &m); return value_bool(0); }
    if (is_tcp(m)) { glow_tcp_close(1, &m); return value_bool(0); }
    if (glow_is_generator(m)) {
        /* A generator: close it, so its finally blocks run. */
        Value saved = pending_exception; int had = has_exception;
        has_exception = 0;
        glow_gen_close((Generator*)(uintptr_t)(m & MASK_PAYLOAD));
        if (!has_exception && had) { pending_exception = saved; has_exception = had; }
        return value_bool(0);
    }
    FuncEntry *ex = with_method(m, "exit");
    if (ex) {
        /* exit() may leave out the error parameter. */
        Value r = ex->param_count >= 1 ? glow_call_method_fe(ex, m, 1, &err) : glow_call_method_fe(ex, m, 0, NULL);
        if (has_exception) return value_none();
        return value_bool(GET_TYPE(err) != VAL_NONE && value_truthy(r));
    }
    FuncEntry *close = with_method(m, "close");
    if (close) glow_call_method_fe(close, m, 0, NULL);
    return value_bool(0);
}

/* For a `case [a, b]` pattern: len(x) when x is a list, -1 otherwise. */
static Value native_glow_list_len(int argc, Value *args) {
    return value_int(argc >= 1 && GET_TYPE(args[0]) == VAL_LIST ? AS_LIST(args[0])->size : -1);
}

/* enum Name: ... end (see NODE_ENUM in compiler.c): a dict from each name to
   a member made by the enum's class. A member left without a value gets the
   previous whole-number value + 1 (the first gets 0). */
static Value native_glow_enum(int argc, Value *args) {
    if (argc < 3 || GET_TYPE(args[1]) != VAL_LIST || GET_TYPE(args[2]) != VAL_LIST)
        return glow_call_fail("enum: bad call");
    List *names = AS_LIST(args[1]), *vals = AS_LIST(args[2]);
    Value out = value_dict(dict_new(names->size > 4 ? names->size * 2 : 8));
    int64_t next = 0;
    for (int i = 0; i < names->size && i < vals->size; i++) {
        Value v = vals->items[i];
        if (GET_TYPE(v) == VAL_NONE) v = value_int(next);
        if (GET_TYPE(v) == VAL_INT) next = AS_INT(v) + 1;
        Value ctor_args[2] = { names->items[i], v };
        Value member = glow_call_value(args[0], 2, ctor_args);
        if (has_exception) return value_none();
        dict_set(AS_DICT(out), AS_STRING(names->items[i]), member);
    }
    return out;
}

/* [a, ...b, c]: the parser makes __glow_concat([a], b, [c]). Every part is a
   list; one that is not came from a ...spread. */
static Value native_glow_concat(int argc, Value *args) {
    int total = 0;
    for (int i = 0; i < argc; i++) {
        if (is_set(args[i])) args[i] = glow_set_to_list(args[i]);   /* a set spreads its items */
        if (GET_TYPE(args[i]) != VAL_LIST) {
            char msg[160];
            snprintf(msg, sizeof msg, "Cannot spread %s with ...: it needs a list or a set", glow_type_name(args[i]));
            return glow_call_fail(msg);
        }
        total += AS_LIST(args[i])->size;
    }
    List *out = list_new(total > 0 ? total : 1);
    Value r = value_list(out);
    for (int i = 0; i < argc; i++) {
        List *l = AS_LIST(args[i]);
        int size = l->size;
        for (int j = 0; j < size && j < l->size; j++) list_push(out, l->items[j]);
    }
    return r;
}

/* super.m with ...spread or name = value arguments: the parent's method m
   (found from the parent upward) bound to self, for __glow_call. */
static Value native_glow_super_bind(int argc, Value *args) {
    if (argc < 3 || GET_TYPE(args[1]) != VAL_STRING) return class_error("super: bad call");
    const char *name = AS_STRING(args[1]);
    /* A trait: its own method (a decorated trait method's hidden one, see
       lower_method_decorators in compiler.c). */
    if (is_obj_type(args[0], OBJ_TRAIT)) {
        Value m = dict_get(AS_TRAIT(args[0])->methods, name);
        if (is_obj_type(m, OBJ_BOUND_METHOD) && AS_BOUND_METHOD(m)->method && AS_BOUND_METHOD(m)->method->body)
            return bound_method_new(args[2], AS_BOUND_METHOD(m)->method);
        char msg[200];
        snprintf(msg, sizeof msg, "%.80s has no method '%.80s'", AS_TRAIT(args[0])->name ? AS_TRAIT(args[0])->name : "trait", name);
        return class_error(msg);
    }
    if (!is_obj_type(args[0], OBJ_CLASS)) {
        const char *why = GET_TYPE(args[0]) == VAL_STRING && strcmp(AS_STRING(args[0]), "no-parent") == 0
            ? "super can only be used in a class that extends another class"
            : "super can only be used inside a method of a class";
        char msg[200];
        snprintf(msg, sizeof msg, "%s (super.%.80s)", why, name);
        return class_error(msg);
    }
    for (Class *k = AS_CLASS(args[0]); k; k = k->parent) {
        Value m = dict_get(k->methods, name);
        if (is_obj_type(m, OBJ_BOUND_METHOD) && AS_BOUND_METHOD(m)->method && AS_BOUND_METHOD(m)->method->body)
            return bound_method_new(args[2], AS_BOUND_METHOD(m)->method);
    }
    char msg[240];
    snprintf(msg, sizeof msg, "super: %.80s and the classes it extends have no method '%.80s'", AS_CLASS(args[0])->name, name);
    return class_error(msg);
}

/* The compiler turns super.m(args) inside a method of a class C that extends
   P into __glow_super(P, "m", self, args...). It runs P's m, looked up from P
   upward, on the same self. */
static Value native_glow_super(int argc, Value *args) {
    if (argc < 3 || GET_TYPE(args[1]) != VAL_STRING) return class_error("super: bad call");
    const char *name = AS_STRING(args[1]);
    if (!is_obj_type(args[0], OBJ_CLASS)) {
        const char *why = GET_TYPE(args[0]) == VAL_STRING && strcmp(AS_STRING(args[0]), "no-parent") == 0
            ? "super can only be used in a class that extends another class"
            : "super can only be used inside a method of a class";
        char msg[200];
        snprintf(msg, sizeof msg, "%s (super.%.80s)", why, name);
        return class_error(msg);
    }
    for (Class *k = AS_CLASS(args[0]); k; k = k->parent) {
        Value m = dict_get(k->methods, name);
        if (is_obj_type(m, OBJ_BOUND_METHOD) && AS_BOUND_METHOD(m)->method && AS_BOUND_METHOD(m)->method->body) {
            FuncEntry *fe = AS_BOUND_METHOD(m)->method;
            Value packed[256];
            int n = argc - 3 > 256 ? 256 : argc - 3;
            Value *a = args + 3;
            if (fe->rest_param) {
                for (int i = 0; i < n; i++) packed[i] = a[i];
                n = glow_pack_rest(fe, packed, n);
                a = packed;
            }
            return glow_call_method_fe(fe, args[2], n, a);
        }
    }
    char msg[240];
    snprintf(msg, sizeof msg, "super: %.80s and the classes it extends have no method '%.80s'", AS_CLASS(args[0])->name, name);
    return class_error(msg);
}

/* class_name(x): the class of an object ("Dog"), a class's own name, or
   type(x) for anything else. */
static Value native_class_name(int argc, Value *args) {
    if (argc < 1) return class_error("class_name(x) needs a value");
    Value v = args[0];
    if (is_obj_type(v, OBJ_INSTANCE) && AS_INSTANCE(v)->klass && AS_INSTANCE(v)->klass->name)
        return value_string_copy(AS_INSTANCE(v)->klass->name);
    if (is_obj_type(v, OBJ_CLASS) && AS_CLASS(v)->name) return value_string_copy(AS_CLASS(v)->name);
    return value_string_copy(glow_type_name(v));
}

/* is_a(x, C): x was made from C or from a class that extends it (or x is C
   or a subclass of it). C may be the class or its name. A type name such
   as "int" or "list" checks type(x). */
static Value native_is_a(int argc, Value *args) {
    if (argc < 2) return class_error("is_a(x, class) needs a value and a class");
    Value v = args[0], c = args[1];
    Class *k = is_obj_type(v, OBJ_INSTANCE) ? AS_INSTANCE(v)->klass : is_obj_type(v, OBJ_CLASS) ? AS_CLASS(v) : NULL;
    if (is_obj_type(c, OBJ_CLASS)) {
        for (; k; k = k->parent) if (k == AS_CLASS(c)) return value_bool(1);
        return value_bool(0);
    }
    if (GET_TYPE(c) == VAL_STRING && (c & MASK_PAYLOAD)) {
        const char *want = AS_STRING(c);
        for (; k; k = k->parent) if (k->name && strcmp(k->name, want) == 0) return value_bool(1);
        return value_bool(strcmp(glow_type_name(v), want) == 0);
    }
    return class_error("is_a(x, class): the second argument must be a class or a name");
}

Value native_type(int argc, Value *args) {
    if (argc < 1) return value_none();
    /* Made once for each name. The names are C constants, so their addresses can be the keys. */
    return jit_const_string(glow_type_name(args[0]));
}

static Value native_dump_stack(int argc, Value *args) {
    int64_t start = argc > 0 && GET_TYPE(args[0]) == VAL_INT ? AS_INT(args[0]) : 0;
    int64_t count = argc > 1 && GET_TYPE(args[1]) == VAL_INT ? AS_INT(args[1]) : 20;
    if (start < 0) start = 0;
    /* The slots the collector marks: past them a slot may hold a freed object. */
    int64_t end = (int64_t)vm_stack_top + 65536;
    if (end > vm_stack_size) end = vm_stack_size;
    printf("DEBUG STACK [abs %lld to %lld]:\n", (long long)start, (long long)(start + count));
    for (int64_t idx = start; idx < start + count && idx < end; idx++) {
        Value v = vm_stack[idx];
        printf("  [%lld]: ", (long long)idx);
        if (IS_FLOAT_BITS(v)) printf("float(%g)\n", AS_FLOAT(v));
        else {
            uint64_t t = GET_TYPE(v);
            if (t == VAL_INT) printf("int(%lld)\n", (long long)AS_INT(v));
            else if (t == VAL_STRING) printf("string(\"%s\")\n", AS_STRING(v));
            else if (t == VAL_BOOL) printf("bool(%s)\n", AS_BOOL(v) ? "true" : "false");
            else if (t == VAL_LIST) printf("list(size=%d)\n", AS_LIST(v)->size);
            else if (t == VAL_DICT) printf("dict(size=%d)\n", AS_DICT(v)->size);
            else if (t == VAL_OBJECT) printf("obj(type=%d)\n", (int)GET_OBJ_TYPE(v));
            else printf("unknown(0x%lx)\n", (unsigned long)v);
        }
    }
    return value_none();
}

static Value native_dict(int argc, Value *args) {
    Dict *d = dict_new(argc > 0 ? (argc / 2 + 1) : 4);
    for (int i = 0; i + 1 < argc; i += 2) {
        if (GET_TYPE(args[i]) == VAL_STRING) {
            dict_set_v(d, args[i], args[i + 1]);
        }
    }
    return value_dict(d);
}

static Value native_assert(int argc, Value *args) {
    if (argc < 1 || !value_truthy(args[0])) {
        const char *msg = "Assertion failed";
        if (argc > 1 && GET_TYPE(args[1]) == VAL_STRING) {
            msg = AS_STRING(args[1]);
        }
        /* An error like any other: try/catch can handle it, and when nothing
           does, the program stops with the line and the stack trace. (It
           used to end the whole program on the spot.) */
        char buf[600];
        if (strcmp(msg, "Assertion failed") == 0) snprintf(buf, sizeof buf, "Assertion failed");
        else snprintf(buf, sizeof buf, "Assertion failed: %.500s", msg);
        pending_exception = value_string_copy(buf);
        has_exception = 1;
        return value_none();
    }
    return value_bool(1);
}

/* __glow_whenever_wait(ran, len): what a `whenever` monitor does between two
   checks of a condition that reads only variables (compiler.c). ran: the
   body just ran. len: the program's `len`, which it may have replaced with a
   function that reads anything; the monitor then keeps checking every
   millisecond. */
static Value native_whenever_wait(int argc, Value *args) {
    int ran = argc > 0 && value_truthy(args[0]);
    int plain = argc > 1 && is_obj_type(args[1], OBJ_NATIVE_FUNC) && AS_NATIVE_FUNC(args[1])->func == native_len;
    glow_gil_release();
    sleep_ms(1);
    if (plain) glow_gil_wait_run(ran);
    else glow_gil_acquire();
    return value_none();
}

static Value native_threads_join_all(int argc, Value *args) {
    (void)argc; (void)args;
    glow_threads_join_all();
    return value_none();
}

static Value native_threads_active(int argc, Value *args) {
    (void)argc; (void)args;
    return value_int(glow_threads_alive());
}

void std_init(void) {
#ifdef _WIN32
    /* Sockets (http, net, ssl, redis) need Winsock started once per process;
       without it every socket() call failed and http.listen returned -1. */
    static int winsock_started = 0;
    if (!winsock_started) { WSADATA wsa; winsock_started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0; }
#endif
    /* Detected now, while the program's interpreter is the only one: workers
       only read the answer. */
    glow_cpu_has_avx2_fma();
    var_set("assert", native_func_new("assert", native_assert));
    var_set("dict", native_func_new("dict", native_dict));
    var_set("len", native_func_new("len", native_len));
    var_set("time", native_func_new("time", os_time));
    var_set("type", native_func_new("type", native_type));
    var_set("class_name", native_func_new("class_name", native_class_name));
    var_set("is_a", native_func_new("is_a", native_is_a));
    var_set("__glow_super", native_func_new("__glow_super", native_glow_super));
    var_set("__glow_super_bind", native_func_new("__glow_super_bind", native_glow_super_bind));
    var_set("__glow_call", native_func_new("__glow_call", native_glow_call));
    var_set("__glow_callv", native_func_new("__glow_callv", native_glow_callv));
    var_set("__glow_gen_new", native_func_new("__glow_gen_new", native_glow_gen_new));
    var_set("next", native_func_new("next", native_next));
    var_set("__glow_with_enter", native_func_new("__glow_with_enter", native_glow_with_enter));
    var_set("__glow_cache_key", native_func_new("__glow_cache_key", native_glow_cache_key));
    var_set("__glow_with_exit", native_func_new("__glow_with_exit", native_glow_with_exit));
    var_set("__glow_caught", native_func_new("__glow_caught", native_glow_caught));
    var_set("__glow_rethrow", native_func_new("__glow_rethrow", native_glow_rethrow));
    var_set("__glow_concat", native_func_new("__glow_concat", native_glow_concat));
    var_set("__glow_list_len", native_func_new("__glow_list_len", native_glow_list_len));
    var_set("__glow_whenever_wait", native_func_new("__glow_whenever_wait", native_whenever_wait));
    var_set("__glow_enum", native_func_new("__glow_enum", native_glow_enum));
    var_set("range", native_func_new("range", native_range));
    var_set("__glow_range", native_func_new("__glow_range", native_glow_range));
    var_set("__glow_slice", native_func_new("__glow_slice", native_glow_slice));
    var_set("__glow_slice_set", native_func_new("__glow_slice_set", native_glow_slice_set));
    var_set("__glow_params", native_func_new("__glow_params", native_glow_params));
    { extern Value native_glow_unpack(int, Value*); var_set("__glow_unpack", native_func_new("__glow_unpack", native_glow_unpack)); }
    var_set("format", native_func_new("format", native_format));
    var_set("__glow_format", native_func_new("__glow_format", native_format));
    var_set("__glow_fstring_error", native_func_new("__glow_fstring_error", native_fstring_error));
    var_set("enumerate", native_func_new("enumerate", native_enumerate));
    var_set("zip", native_func_new("zip", native_zip));
    var_set("floor", native_func_new("floor", math_floor));
    var_set("ceil", native_func_new("ceil", math_ceil));
    var_set("round", native_func_new("round", math_round));
    var_set("int", native_func_new("int", native_int));
    var_set("str", native_func_new("str", native_str));
    var_set("string", native_func_new("string", native_str));
    /* `none` is a predefined name rather than a keyword, and `pass` (the
       Python-style do-nothing statement) reads one; declaring them keeps
       them working now that undeclared names raise. */
    var_set("none", value_none());
    var_set("pass", value_none());
    var_set("pairs", native_func_new("pairs", native_pairs));
    var_set("__pairs_flat", native_func_new("__pairs_flat", native_pairs_flat));
    var_set("__glow_gen_closing", native_func_new("__glow_gen_closing", native_glow_gen_closing));
    var_set("input", native_func_new("input", native_input));
    var_set("ask", native_func_new("ask", native_input));

    Dict *debug = dict_new(4);
    dict_set(debug, "dump_stack", native_func_new("dump_stack", native_dump_stack));
    dict_set(debug, "stacktrace", native_func_new("stacktrace", native_stacktrace));
    dict_set(debug, "profile_start", native_func_new("profile_start", native_profile_start));
    dict_set(debug, "profile_stop", native_func_new("profile_stop", native_profile_stop));
    var_set("debug", value_dict(debug));

    var_set("packed_int", native_func_new("packed_int", native_packed_int));
    var_set("packed_float", native_func_new("packed_float", native_packed_float));
    var_set("packed_add", native_func_new("packed_add", native_packed_add));
    var_set("packed_sub", native_func_new("packed_sub", native_packed_sub));
    var_set("net_close", native_func_new("net_close", socket_close));
    var_set("text_builder", native_func_new("text_builder", native_string_builder_new));
    var_set("append", native_func_new("append", native_string_builder_append));
    var_set("build", native_func_new("build", native_string_builder_build));

    Dict *math = dict_new(4);
    dict_set(math, "sin", native_func_new("sin", math_sin));
    dict_set(math, "cos", native_func_new("cos", math_cos));
    dict_set(math, "sqrt", native_func_new("sqrt", math_sqrt));
    dict_set(math, "pow", native_func_new("pow", math_pow));
    dict_set(math, "floor", native_func_new("floor", math_floor));
    dict_set(math, "ceil", native_func_new("ceil", math_ceil));
    dict_set(math, "round", native_func_new("round", math_round));
    dict_set(math, "vec2_add", native_func_new("vec2_add", math_vec2_add));
    dict_set(math, "vec2_dist", native_func_new("vec2_dist", math_vec2_dist));
    dict_set(math, "log2", native_func_new("log2", math_log2));
    dict_set(math, "sinh", native_func_new("sinh", math_sinh));
    dict_set(math, "cosh", native_func_new("cosh", math_cosh));
    dict_set(math, "tanh", native_func_new("tanh", math_tanh));
    dict_set(math, "trunc", native_func_new("trunc", math_trunc));
    dict_set(math, "isnan", native_func_new("isnan", math_isnan));
    dict_set(math, "isinf", native_func_new("isinf", math_isinf));
    dict_set(math, "tau", value_float(6.28318530717958647692));
    dict_set(math, "nan", value_float(NAN));
    var_set("math", value_dict(math));

    Dict *collision = dict_new(4);
    dict_set(collision, "aabb", native_func_new("aabb", native_collision_aabb));
    var_set("collision", value_dict(collision));

    Dict *gzip = dict_new(4);
    dict_set(gzip, "pack", native_func_new("pack", gzip_pack));
    dict_set(gzip, "compress", native_func_new("compress", gzip_pack));
    dict_set(gzip, "unpack", native_func_new("unpack", gzip_unpack));
    dict_set(gzip, "decompress", native_func_new("decompress", gzip_unpack));
    var_set("gzip", value_dict(gzip));

    Dict *crypto = dict_new(4);
    dict_set(crypto, "sha256", native_func_new("sha256", crypto_sha256));
    dict_set(crypto, "hmac", native_func_new("hmac", crypto_hmac_sha256));
    dict_set(crypto, "hmac_sha256", native_func_new("hmac_sha256", crypto_hmac_sha256));
    dict_set(crypto, "blake3", native_func_new("blake3", native_crypto_blake_fast));
    dict_set(crypto, "random_bytes", native_func_new("random_bytes", crypto_random_bytes));
    dict_set(crypto, "random_hex", native_func_new("random_hex", crypto_random_hex));
    dict_set(crypto, "equal", native_func_new("equal", crypto_equal));
    dict_set(crypto, "uuid4", native_func_new("uuid4", crypto_uuid4));
    dict_set(crypto, "password_hash", native_func_new("password_hash", crypto_password_hash));
    dict_set(crypto, "password_check", native_func_new("password_check", crypto_password_check));
    dict_set(crypto, "base64", native_func_new("base64", crypto_base64_native));
    dict_set(crypto, "unbase64", native_func_new("unbase64", crypto_unbase64_native));
    dict_set(crypto, "random_token", native_func_new("random_token", crypto_random_token_native));
    dict_set(crypto, "sha256_b64url", native_func_new("sha256_b64url", crypto_sha256_b64url_native));
    dict_set(crypto, "sign", native_func_new("sign", crypto_sign_native));
    dict_set(crypto, "verify", native_func_new("verify", crypto_verify_native));
    dict_set(crypto, "jwk_to_pem", native_func_new("jwk_to_pem", crypto_jwk_to_pem_native));
    dict_set(crypto, "pem_to_jwk", native_func_new("pem_to_jwk", crypto_pem_to_jwk_native));
    dict_set(crypto, "generate_keypair", native_func_new("generate_keypair", crypto_generate_keypair_native));
    var_set("crypto", value_dict(crypto));

    Dict *tensor = dict_new(4);
    dict_set(tensor, "create", native_func_new("create", native_tensor_create));
    dict_set(tensor, "zeros", native_func_new("zeros", native_tensor_zeros));
    dict_set(tensor, "ones", native_func_new("ones", native_tensor_ones));
    dict_set(tensor, "shape", native_func_new("shape", native_tensor_shape));
    dict_set(tensor, "reshape", native_func_new("reshape", native_tensor_reshape));
    dict_set(tensor, "get", native_func_new("get", native_tensor_get));
    dict_set(tensor, "set", native_func_new("set", native_tensor_set));
    dict_set(tensor, "add", native_func_new("add", native_packed_add));
    dict_set(tensor, "sub", native_func_new("sub", native_packed_sub));
    dict_set(tensor, "mul", native_func_new("mul", native_packed_mul));
    dict_set(tensor, "dot", native_func_new("dot", native_packed_dot));
    dict_set(tensor, "transpose", native_func_new("transpose", native_tensor_transpose));
    dict_set(tensor, "matmul", native_func_new("matmul", native_tensor_matmul));
    dict_set(tensor, "to_device", native_func_new("to_device", native_tensor_to));
    dict_set(tensor, "dequantize_int4", native_func_new("dequantize_int4", native_tensor_dequant_int4));
    var_set("tensor", value_dict(tensor));

#ifndef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
    Dict *sqlite = dict_new(4);
    dict_set(sqlite, "open", native_func_new("open", native_sqlite_open));
    dict_set(sqlite, "exec", native_func_new("exec", native_sqlite_exec));
    dict_set(sqlite, "query", native_func_new("query", native_sqlite_query));
    dict_set(sqlite, "step_query", native_func_new("step_query", native_sqlite_step_query));
    dict_set(sqlite, "close", native_func_new("close", native_sqlite_close));
    dict_set(sqlite, "last_insert_id", native_func_new("last_insert_id", native_sqlite_last_insert_id));
    dict_set(sqlite, "changes", native_func_new("changes", native_sqlite_changes));
    var_set("sqlite", value_dict(sqlite));

    Dict *redis = dict_new(4);
    dict_set(redis, "connect", native_func_new("connect", native_redis_connect));
    dict_set(redis, "set", native_func_new("set", native_redis_set));
    dict_set(redis, "get", native_func_new("get", native_redis_get));
    var_set("redis", value_dict(redis));

    Dict *gui = dict_new(4);
    dict_set(gui, "open", native_func_new("open", native_gui_open));
    dict_set(gui, "clear", native_func_new("clear", native_gui_clear));
    dict_set(gui, "draw_rect", native_func_new("draw_rect", native_gui_rect));
    dict_set(gui, "poll", native_func_new("poll", native_gui_poll));
    var_set("gui", value_dict(gui));

    Dict *os = dict_new(4);
    dict_set(os, "exit", native_func_new("exit", os_exit));
    dict_set(os, "time", native_func_new("time", os_time));
    dict_set(os, "format_time", native_func_new("format_time", glow_os_format_time));
    dict_set(os, "sleep", native_func_new("sleep", os_sleep));
    dict_set(os, "getenv", native_func_new("getenv", native_os_getenv));
    dict_set(os, "gc_info", native_func_new("gc_info", native_os_gc_info));
    dict_set(os, "verify_gc", native_func_new("verify_gc", native_verify_gc));
    dict_set(os, "system", native_func_new("system", os_system));
    var_set("os", value_dict(os));
    glow_process_init();
#ifndef __EMSCRIPTEN__
    /* The FFI needs dlopen and 64-bit pointers, so the WebAssembly build leaves out ffi.c. */
    glow_ffi_init();
#endif
#endif

    Dict *threads = dict_new(4);
    dict_set(threads, "join_all", native_func_new("join_all", native_threads_join_all));
    dict_set(threads, "active", native_func_new("active", native_threads_active));
    dict_set(threads, "lock", native_func_new("lock", glow_lock_new));
    var_set("threads", value_dict(threads));

    Dict *re_native = dict_new(8);
    dict_set(re_native, "match", native_func_new("match", native_re_match));
    dict_set(re_native, "search", native_func_new("search", native_re_search));
    dict_set(re_native, "find", native_func_new("find", native_re_find));
    dict_set(re_native, "all", native_func_new("all", native_re_all));
    dict_set(re_native, "replace", native_func_new("replace", native_re_replace));
    dict_set(re_native, "split", native_func_new("split", native_re_split));
    dict_set(re_native, "escape", native_func_new("escape", native_re_escape));
    var_set("re_native", value_dict(re_native));

#ifndef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
    Dict *fs = dict_new(4);
    glow_fswatch_register(fs);
    var_set("fs", value_dict(fs));
    glow_scripting_init();   /* os.args, os.env, fs.glob, ... (process.c) */

    Dict *pg = dict_new(8);
    dict_set(pg, "connect", native_func_new("connect", pg_connect_native));
    dict_set(pg, "query", native_func_new("query", pg_query_native));
    dict_set(pg, "script", native_func_new("script", pg_script_native));
    dict_set(pg, "status", native_func_new("status", pg_status_native));
    dict_set(pg, "server_version", native_func_new("server_version", pg_server_version_native));
    dict_set(pg, "close", native_func_new("close", pg_close_native));
    var_set("pg", value_dict(pg));
    glow_websocket_init();
    glow_worker_init();
    Dict *net = dict_new(4); dict_set(net, "listen", native_func_new("listen", net_listen)); dict_set(net, "close", native_func_new("close", socket_close)); var_set("net", value_dict(net));
    Dict *tcp = dict_new(4);
    dict_set(tcp, "connect", native_func_new("connect", native_tcp_connect));
    dict_set(tcp, "tls", native_func_new("tls", native_tcp_tls));
    var_set("tcp", value_dict(tcp));
    Dict *http = dict_new(4);
    dict_set(http, "listen", native_func_new("listen", http_listen));
    dict_set(http, "port", native_func_new("port", http_port));
    dict_set(http, "accept", native_func_new("accept", http_accept));
    dict_set(http, "read", native_func_new("read", http_read));
    dict_set(http, "send", native_func_new("send", http_write));
    dict_set(http, "close", native_func_new("close", socket_close));
    dict_set(http, "wait", native_func_new("wait", http_wait));
    dict_set(http, "take", native_func_new("take", http_take));
    dict_set(http, "give", native_func_new("give", http_give));
    dict_set(http, "pair", native_func_new("pair", http_pair));
    dict_set(http, "request", native_func_new("request", http_request_native));
    dict_set(http, "url_decode", native_func_new("url_decode", http_url_decode));
    dict_set(http, "url_encode", native_func_new("url_encode", http_url_encode));
    var_set("http", value_dict(http));
    Dict *ssl = dict_new(4); dict_set(ssl, "listen", native_func_new("listen", ssl_listen)); dict_set(ssl, "accept", native_func_new("accept", ssl_accept)); var_set("ssl", value_dict(ssl));
#else
    /* Pure string codecs stay available to fuzz harnesses without exposing
       network or file-system syscalls. */
    Dict *http = dict_new(2);
    dict_set(http, "url_decode", native_func_new("url_decode", http_url_decode));
    dict_set(http, "url_encode", native_func_new("url_encode", http_url_encode));
    var_set("http", value_dict(http));
#endif
    Dict *json = dict_new(4);
    dict_set(json, "stringify", native_func_new("stringify", native_json_stringify));
    dict_set(json, "parse", native_func_new("parse", native_json_parse));
    dict_set(json, "scan_fast", native_func_new("scan_fast", native_fast_json_scan));
    var_set("json", value_dict(json));

    Dict *net_ext = dict_new(2);
    dict_set(net_ext, "poll_fast", native_func_new("poll_fast", native_net_poll_fast));
    var_set("net_fast", value_dict(net_ext));

    Dict *media = dict_new(2);
    dict_set(media, "png_dims", native_func_new("png_dims", native_media_png_dims));
    var_set("media", value_dict(media));

    glow_corelib_init();
    glow_buffer_init();
    glow_excel_init();
    glow_datetime_init();
    glow_perms_tag_builtins();
}

Value glow_native_pairs(int argc, Value *args) { return native_pairs(argc, args); }

static void func_table_cleanup(void) {
    if (glow_vm->funcs) {
        for (int i = 0; i < glow_vm->func_cap; i++) {
            if (glow_vm->funcs[i]) {
                func_entry_cleanup(glow_vm->funcs[i]);
                free(glow_vm->funcs[i]);
            }
        }
        free(glow_vm->funcs);
        glow_vm->funcs = NULL;
    }
    func_entry_cleanup(&glow_vm->main_fe);
}

void glow_vm_free_tables(void) {
    GlowVM *vm = glow_vm;
    free(vm->globals.names);
    free(vm->globals.values);
    free(vm->globals.index);
    vm->globals = (GlobalTable){0};
    free(vm->declared);
    free(vm->declared_type);
    vm->declared = vm->declared_type = NULL;
    vm->declared_cap = 0;
    free(vm->const_keys);
    free(vm->const_vals);
    vm->const_keys = NULL;
    vm->const_vals = NULL;
    vm->const_cap = vm->const_len = 0;
    memset(vm->ascii_chars, 0, sizeof(vm->ascii_chars));
    memset(vm->number_keys, 0, sizeof(vm->number_keys));
    free(vm->compiled.assigned);
    free(vm->compiled.defs);
    free(vm->compiled.def_index);
    free(vm->compiled.methods);
    vm->compiled = (GlowCompiled){0};
    for (int i = 0; i < GLOW_REGEX_CACHE; i++) {
        free(vm->regex_cache[i].pattern);
        glow_regex_free(vm->regex_cache[i].re);
        vm->regex_cache[i] = (GlowRegexSlot){0};
    }
    vm_stack_cleanup();
    func_table_cleanup();
    intern_cleanup();
    free(stack_arena);
    stack_arena = NULL;
    stack_arena_used = 0;
    arena_free_all();
}

void std_cleanup(void) {
    gui_cleanup();
    // 1. Clear all global table values so they can be GC'd
    for (int i = 0; i < glow_vm->globals.count; i++) {
        glow_vm->globals.values[i] = value_none();
    }

    // 2. Clear VM stack values and reset top to allow them to be GC'd.
    // Only the slots the collector scans (the used part and 64K above it);
    // writing all 1M slots touched 8 MB the program never used, which made
    // every run's peak memory 18 MB instead of 11.
    if (vm_stack) {
        int lim = vm_stack_top + 65536;
        if (lim > vm_stack_size) lim = vm_stack_size;
        for (int i = 0; i < lim; i++) {
            vm_stack[i] = value_none();
        }
    }
    vm_stack_top = 0;

    // 3. Clear pending exceptions
    pending_exception = value_none();

    // 3.5 Clear GC roots
    glow_vm->last_class = NULL;
    glow_vm->last_trait = NULL;

    // 4. Perform a full garbage collection sweep to free now-unreferenced objects
    gc_full_collect();

    glow_vm_free_tables();
    lexer_cleanup();
}
