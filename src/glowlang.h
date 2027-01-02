#ifdef _MSC_VER
#define THREAD_LOCAL __declspec(thread)
#else
#define THREAD_LOCAL __thread
#endif
#ifndef GLOWLANG_H
#define GLOWLANG_H

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdbool.h>
#include <setjmp.h>
#include <time.h>
#ifdef _WIN32
#include "win_pthread.h"
#else
#include <pthread.h>
#endif
#include "arena.h"
#include "glowlang_embed.h"

/* Nanoseconds on a clock that never goes back (unlike the time of day),
   for timeouts and for timing. */
static inline uint64_t glow_monotonic_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER freq, c;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
/* The same clock in seconds. */
static inline double glow_monotonic_s(void) { return (double)glow_monotonic_ns() / 1e9; }

#if defined(_MSC_VER) && !defined(__clang__)
#ifndef __builtin_expect
#define __builtin_expect(x, expected_value) (x)
#endif
#endif

/* Writes i in decimal, NUL-terminated, to out (at least GLOW_INT_TEXT bytes)
   and returns its length. Every integer the runtime turns into text goes
   through here: snprintf("%lld") parses its format string on each call and
   costs several times as much. */
#define GLOW_INT_TEXT 24
static inline int glow_int_to_text(int64_t i, char *out) {
    char tmp[GLOW_INT_TEXT], *p = tmp + sizeof(tmp);
    uint64_t u = i < 0 ? 0 - (uint64_t)i : (uint64_t)i;
    if (u < 1000000) {   /* at most 7 characters: put together in a register and stored at once */
        uint64_t w = 0;
        int len = 0;
        do { w = w << 8 | ('0' + u % 10); u /= 10; len++; } while (u);
        if (i < 0) { w = w << 8 | '-'; len++; }
        memcpy(out, &w, 8);
        return len;
    }
    do { *--p = (char)('0' + u % 10); u /= 10; } while (u);
    if (i < 0) *--p = '-';
    int n = (int)(tmp + sizeof(tmp) - p);
    memcpy(out, p, (size_t)n);
    out[n] = '\0';
    return n;
}

/* Atomic access, with no ordering, to an int that threads read without a
   lock. MSVC has no __atomic builtins; its volatile access to an aligned
   int is atomic. */
#if defined(_MSC_VER) && !defined(__clang__)
#define GLOW_LOAD_RELAXED(p) (*(volatile int *)(p))
#define GLOW_STORE_RELAXED(p, v) (*(volatile int *)(p) = (v))
#else
#define GLOW_LOAD_RELAXED(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define GLOW_STORE_RELAXED(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#endif

/* True when the compiler supports GNU labels-as-values (computed goto). MSVC
   does not; clang-cl and GCC do, so the VM uses threaded dispatch with them. */
#if defined(__GNUC__) || defined(__clang__)
#define GLOW_COMPUTED_GOTO 1
#endif

/* Keeps a rarely taken path out of its caller, so the caller's common path
   does not pay for the registers the rare one needs. */
#if defined(__GNUC__) || defined(__clang__)
#define GLOW_NOINLINE __attribute__((noinline))
#define GLOW_COLD __attribute__((cold, noinline))   /* only errors come here */
#define GLOW_INLINE static inline __attribute__((always_inline))
#else
#define GLOW_NOINLINE __declspec(noinline)
#define GLOW_COLD __declspec(noinline)
#define GLOW_INLINE static __forceinline
#endif

/* ================================================================
 *  VALUE TYPES
 * ================================================================ */
typedef enum {
    VAL_INT=0, VAL_FLOAT=1, VAL_BOOL=2, VAL_STRING=3, VAL_LIST=4, VAL_DICT=5, VAL_OBJECT=6, VAL_NONE=7, VAL_DEOPT=15, VAL_TRACE_EXIT=16
} ValueType;


typedef uint64_t Value;


/* Forward declarations */
typedef struct List List;
typedef struct Dict Dict;
typedef struct Closure Closure;
typedef struct Class Class;
typedef struct Instance Instance;
typedef struct BoundMethod BoundMethod;
typedef struct Trait Trait;
typedef struct NativeFunc NativeFunc;
typedef struct Node Node;
typedef struct Bytecode Bytecode;
typedef struct Instruction Instruction;
typedef struct FuncEntry FuncEntry;
/* daemon: a background thread (a `whenever` monitor) that program exit and
   threads.join_all() do not wait for. */
typedef struct {
    Value callee; int argc; Value *args; const char *name; int daemon;
    struct GlowVM *vm; struct GlowHeap *heap;   /* the spawning thread's: the new one runs in them */
    const struct GlowPerms **perms; int perms_count;   /* the spawner's limits (glow_perms_on_stack) */
} ThreadData;

/* ================================================================
 *  GC & OBJECTS
 * ================================================================ */
typedef enum {
    OBJ_STRING, OBJ_ROPE, OBJ_LIST, OBJ_DICT, OBJ_CLOSURE, OBJ_CLASS, OBJ_INSTANCE, OBJ_BOUND_METHOD, OBJ_TRAIT, OBJ_NATIVE_FUNC, OBJ_PACKED_ARRAY, OBJ_ITERATOR, OBJ_STRING_BUILDER, OBJ_BIGINT, OBJ_SQLITE_ITER, OBJ_SQLITE_HANDLE,
    OBJ_SET,
    OBJ_GENERATOR,
    OBJ_LOCK,
    OBJ_TCP,
    OBJ_BUFFER,
    OBJ_COUNTER,
    OBJ_TYPE_COUNT   /* not a type: one past the last, for range checks */
} ObjType;

typedef struct GCObject {
    struct GCObject *next;
    unsigned char type;
    unsigned char marked;
    unsigned char is_block_allocated;
    unsigned char generation;
    unsigned char in_remembered_set;
    unsigned char is_stack_allocated;
    /* 1 only in the header of the Dict inside an Instance, which is not a
       GC object of its own: block_ptr then points at that Instance. */
    unsigned char embedded;
    /* Minor collections this young object has survived (see gc.c). */
    unsigned char age;
    void *block_ptr;
    size_t sz;
} GCObject;

/* A set's items in the order they were added, each with its hash, and an index
   of 2 * capacity slots (a power of two) that finds an item by its hash. All
   are in one block outside the heap; an empty set has none. */
typedef struct { Value item; uint32_t hash; int32_t live; } SetEntry;   /* live: 0 once removed */
typedef struct GlowSet {
    GCObject obj;
    int size, used, capacity;           /* live items, entries taken (live or removed), entries there are */
    SetEntry *entries;
    int32_t *index;
} GlowSet;

/* A lock for threads (threads.lock(); methods in corelib.c). The flag and
   owner are guarded by m, which is held only briefly or while waiting on
   one of the conditions. */
typedef struct GlowLock {
    GCObject obj;
    pthread_mutex_t m;
    pthread_cond_t freed;      /* the lock was released */
    pthread_cond_t notified;   /* notify() / notify_all() */
    void *owner;               /* &glow_thread_ctx of the holder, or NULL */
} GlowLock;

/* A TCP connection (tcp.connect(); functions in stdlib.c, methods listed in
   corelib.c). sock is -1 once closed. */
typedef struct GlowTcp {
    GCObject obj;
    intptr_t sock;
    double wait;               /* seconds a reply may take (redis); 0: no limit */
    void *ssl;                 /* the TLS session, or NULL */
    int busy;                  /* a TLS operation is in progress */
    int plain_io;              /* plain operations that must finish before TLS */
    char where[272];           /* "host:port", for printing */
} GlowTcp;

/* Numbers outside every heap, which buffers of several heaps can use: those of
   buffer.shared() or of a mapped file. The last user frees them (buffer.c). */
typedef struct BufferMemory {
    int64_t users;             /* the buffer objects that point here (not their slices), and transfers */
    void *data;
    size_t bytes;              /* taken from the system's memory; 0 for a mapped file */
    struct MappedFile *mapped; /* the file mapped at data (process.c), or NULL */
    int jobs;                  /* the parallel calls reading it, or -1 for the fill that writes it (worker.c) */
} BufferMemory;

/* A typed buffer (buffer.zeros(); buffer.c): count numbers of one type side
   by side at data. For a slice, owner is the buffer they lie in; otherwise it
   is NULL, and they lie in memory, or inside this object when that is NULL. */
typedef enum { BUF_FLOAT32, BUF_FLOAT16, BUF_INT32, BUF_INT8, BUF_UINT8, BUF_DTYPE_COUNT } BufferDtype;
typedef struct GlowBuffer {
    GCObject obj;
    void *data;
    int64_t count;
    struct GlowBuffer *owner;
    BufferMemory *memory;
    BufferDtype dtype;
    int readonly;              /* compiled stores compare it together with dtype */
} GlowBuffer;

typedef struct {
    GCObject obj;
    void *db;
    int guarded;   /* sqlite_authorize is set */
} SQLiteHandle;

typedef enum {
    PACKED_INT64,
    PACKED_FLOAT64
} PackedType;

typedef struct PackedArray {
    GCObject obj;
    void *data;
    PackedType type;
    int size;          // total number of elements
    int capacity;      // allocated capacity
    int ndims;         // number of dimensions
    int shape[8];      // shape of each dimension (up to 8D)
    int strides[8];    // strides for each dimension
    int offset;        // offset from the start of data pointer
    bool is_view;      // if true, do not free data directly without base check
    struct PackedArray *base; // parent tensor if this is a view
    char device[16];   // "cpu", "cuda", etc.
} PackedArray;

/* size is in bytes (UTF-8). nchars1 caches the number of characters (code
   points) plus one; 0 means not counted yet. It is negative when some bytes
   are not valid UTF-8 and stand alone as characters. So a string is pure ASCII
   when nchars1 is size + 1, and character and byte positions agree. */
typedef struct {
    GCObject obj;
    int size;
    int nchars1;
    uint32_t key_hash;  /* glow_key_hash(chars) once used as a dict key; 0: not yet */
    char chars[];
} GCString;

/* Arbitrary-precision signed integer (numeric tower stage 2). Stored as a heap
   GC object carried in a VAL_OBJECT Value, so it reuses the existing object
   machinery (the 8-slot ValueType tag space is already full). Little-endian
   base-2^32 limbs. */
typedef struct BigInt {
    GCObject obj;
    int neg;      /* 1 if negative, 0 if >= 0 */
    int nlimbs;   /* number of used limbs (>= 1) */
    uint32_t limbs[]; /* flexible array member */
} BigInt;

typedef struct RopeNode {
    GCObject obj;
    size_t length;
    int64_t nchars1;   /* as in GCString, when known at concatenation; else 0 */
    bool is_leaf;
    union {
        struct {
            struct RopeNode *left;
            struct RopeNode *right;
        } internal;
        struct {
            Value flat_string;
            int offset;
        } leaf;
    };
} RopeNode;

typedef struct {
    GCObject obj;
    Value iterable;
    int64_t index;
} Iterator;

/* What `for each i in range(...)` steps instead of a list of the numbers
   (native_glow_range). They are shifted left by 16, as compiled loops hold
   whole numbers; the loop is over when next is stop. */
typedef struct {
    GCObject obj;
    int64_t next, stop, step, index;
} Counter;

enum { ITER_NUMBERED = 2 };  /* a step whose first value jit_iter_index gives */

/* What calling a function that contains `yield` returns. The function's body
   runs in the interpreter a piece at a time (glow_gen_resume): each `yield`
   saves its registers and where it stopped here, and the next resume puts
   them back on the VM stack and carries on from there. */
enum { GEN_CREATED, GEN_SUSPENDED, GEN_RUNNING, GEN_DONE };
typedef struct Generator {
    GCObject obj;
    Value body;          /* the hidden lambda holding the function's code */
    Value *regs;         /* its registers while it is paused (nregs of them) */
    int nregs;
    int pc;              /* the instruction to resume at */
    int state;           /* GEN_* */
    int yielded;         /* set by OP_YIELD during the resume in progress */
    const char *name;    /* the function's name, for messages */
    unsigned char closing;     /* close(): the next resume raises at the yield */
    unsigned char registered;  /* in the GC's list of generators paused in a try */
} Generator;

typedef struct {
    GCObject obj;
    void *stmt;
    int done;
} SQLiteIter;

typedef struct {
    GCObject obj;
    char *buffer;
    int size;
    int capacity;
} StringBuilder;

#define MASK_NAN      ((uint64_t)0x7FF8000000000000)
/* Tags never set the sign bit, so a pattern with it set is always a double.
   NaN doubles are stored as CANON_NAN (x86's default NaN): a NaN with the
   sign clear would look like a tagged value (it used to read as the int 0). */
#define MASK_SIGN     ((uint64_t)0x8000000000000000)
#define CANON_NAN     ((uint64_t)0xFFF8000000000000)
#define IS_FLOAT_BITS(v) ((((uint64_t)(v)) & (MASK_NAN | MASK_SIGN)) != MASK_NAN)
#define MASK_TYPE     ((uint64_t)0x0007000000000000)
#define MASK_PAYLOAD  ((uint64_t)0x0000FFFFFFFFFFFF)

/* Inline integer range: GlowLang packs integers into the 48-bit VALUE payload.
   Results that exceed this signed range are promoted to a double (stage 1 of the
   numeric tower). Doubles are exact integers up to 2^53. */
#define INT48_MIN  ((int64_t)0xFFFF800000000000LL)  /* -2^47 */
#define INT48_MAX  ((int64_t)0x00007FFFFFFFFFFFLL)  /*  2^47 - 1 */
static inline int fits_int48(int64_t v) { return v >= INT48_MIN && v <= INT48_MAX; }
/* 2^53: largest integer a double represents exactly. Beyond this, integer
   literals are kept exact as heap big-ints (stage 2 of the numeric tower). */
#define INT53_MAX ((int64_t)9007199254740992LL)

#define VAL_DEOPT_SENTINEL (MASK_NAN | ((uint64_t)VAL_NONE << 48) | 0xDE0FULL)
/* jit_iter_next's answer when the loop is over. */
#define JIT_ITER_DONE (MASK_NAN | ((uint64_t)VAL_NONE << 48) | 0xD0E1ULL)
#define IS_DEOPT(v)      ((v) == VAL_DEOPT_SENTINEL)
#define IS_TRACE_EXIT(v) ((v) == (MASK_NAN | ((uint64_t)VAL_TRACE_EXIT << 48)))

/* Extract bits to type */
#define IS_INT(v) (((v) & 0xFFFF000000000000ULL) == 0x7FF8000000000000ULL)
static inline ValueType GET_TYPE(Value v) {
    return IS_FLOAT_BITS(v) ? VAL_FLOAT : (ValueType)(((v) & MASK_TYPE) >> 48);
}
#define GET_OBJ_TYPE(v) (((GCObject*)(uintptr_t)((v) & MASK_PAYLOAD))->type)

static inline size_t rope_length(Value v) {
    if (GET_TYPE(v) == VAL_STRING) {
        GCObject *obj = (GCObject*)(uintptr_t)(v & MASK_PAYLOAD);
        if (obj->type == OBJ_STRING) return (size_t)((GCString*)obj)->size;
        if (obj->type == OBJ_ROPE) return ((RopeNode*)obj)->length;
    }
    return 0;
}

/* Accessors */
static inline double AS_FLOAT(Value v) { double d; memcpy(&d, &v, sizeof(v)); return d; }
static inline int64_t AS_INT(Value v) {
    uint64_t payload = v & MASK_PAYLOAD;
    if (payload & 0x0000800000000000ULL) return (int64_t)(payload | 0xFFFF000000000000ULL);
    return (int64_t)payload;
}
static inline int AS_BOOL(Value v) { return (int)(v & MASK_PAYLOAD); }
extern const char* rope_flatten(Value v);
static inline const char* AS_STRING(Value v) {
    if (GET_TYPE(v) != VAL_STRING) return "";
    return rope_flatten(v);
}
/* The text of a dict key (keys[e]). */
static inline const char *DICT_KEY_TEXT(Value k) { return ((GCString*)(uintptr_t)(k & MASK_PAYLOAD))->chars; }
static inline List* AS_LIST(Value v) { return (List*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline Dict* AS_DICT(Value v) { return (Dict*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline Closure* AS_CLOSURE(Value v) { return (Closure*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline Class* AS_CLASS(Value v) { return (Class*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline Instance* AS_INSTANCE(Value v) { return (Instance*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline BoundMethod* AS_BOUND_METHOD(Value v) { return (BoundMethod*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline Trait* AS_TRAIT(Value v) { return (Trait*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline NativeFunc* AS_NATIVE_FUNC(Value v) { return (NativeFunc*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline PackedArray* AS_PACKED_ARRAY(Value v) { return (PackedArray*)(uintptr_t)(v & MASK_PAYLOAD); }
static inline BigInt* AS_BIGINT(Value v) { return (BigInt*)(uintptr_t)(v & MASK_PAYLOAD); }
/* v points to an object in a heap. Any other value (a number, true/false,
   none) means the same in every heap. */
static inline int value_is_heap_ref(Value v) {
    ValueType t = GET_TYPE(v);
    return (t == VAL_OBJECT || t == VAL_LIST || t == VAL_DICT || t == VAL_STRING) && (v & MASK_PAYLOAD);
}
static inline int is_bigint(Value v) { return GET_TYPE(v) == VAL_OBJECT && ((GCObject*)(uintptr_t)(v & MASK_PAYLOAD))->type == OBJ_BIGINT; }

/* Value Constructors */
static inline Value make_value(uint64_t type, uint64_t payload) {
    Value v = MASK_NAN | (type << 48) | (payload & MASK_PAYLOAD);
    return v;
}

static inline Value value_int(int64_t v) { return make_value(VAL_INT, (uint64_t)v); }
static inline Value value_float(double v) { Value val; if (v != v) return CANON_NAN; memcpy(&val, &v, sizeof(v)); return val; }
static inline Value value_bool(int v) { return make_value(VAL_BOOL, v ? 1 : 0); }
static inline Value value_list(List *l) { return make_value(VAL_LIST, (uint64_t)(uintptr_t)l); }
static inline Value value_packed(PackedArray *pa) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)pa); }
static inline Value value_dict(Dict *d) { return make_value(VAL_DICT, (uint64_t)(uintptr_t)d); }
static inline Value value_closure(Closure *c) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)c); }
static inline Value value_class(Class *c) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)c); }
static inline Value value_trait(Trait *t) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)t); }
static inline Value value_instance(Instance *i) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)i); }
static inline Value value_obj(void *ptr) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)ptr); }
static inline Value value_bound_method(BoundMethod *bm) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)bm); }
static inline Value value_native_func(NativeFunc *nf) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)nf); }
static inline Value value_none(void) { return make_value(VAL_NONE, 0); }
static inline Value value_bigint(BigInt *b) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)b); }

/* Big integer operations (numeric tower stage 2). */
BigInt* bigint_from_int64(int64_t v);
void bigint_floor_divmod(BigInt *a, BigInt *b, BigInt **q, BigInt **r);
BigInt* bigint_from_string(const char *s);
char* bigint_to_new_string(BigInt *b);
int bigint_cmp(BigInt *a, BigInt *b);          /* -1, 0, 1 */
BigInt* bigint_add(BigInt *a, BigInt *b);
BigInt* bigint_sub(BigInt *a, BigInt *b);
BigInt* bigint_negate(BigInt *a);
BigInt* bigint_mul(BigInt *a, BigInt *b);
double bigint_to_double(BigInt *b);
double bigint_divide(BigInt *a, BigInt *b);           /* the nearest double to a / b */
int bigint_fits_int64(BigInt *b, int64_t *out);
BigInt* bigint_pow2(int64_t n);                       /* 2 ** n, n >= 0 */
BigInt* bigint_bitop(BigInt *a, BigInt *b, char op);  /* '&', '|' or '^' */

typedef uint64_t TypeSignature;

typedef struct GlobalTable {
    const char **names;
    Value *values;
    int count;
    int capacity;
    int *index;      // open-addressed hash: name-hash bucket -> slot, -1 = empty
    int index_cap;   // power-of-two size of index (0 = not yet built)
} GlobalTable;

int global_get_slot(const char *name);

typedef struct CallFrame {
    struct FuncEntry *fe;
    struct Instruction *pc;
} CallFrame;
extern THREAD_LOCAL CallFrame *call_stack;
extern THREAD_LOCAL int call_stack_ptr;
void call_stack_push(struct FuncEntry *fe, struct Instruction *pc);
void call_stack_pop(void);

extern TypeSignature compute_signature(Value *regs, int count);
extern Value glow_not(Value v);
extern Value glow_in(Value elem, Value coll);
extern Value glow_slice(Value obj, Value startV, Value endV);
/* GCC turns small copy loops into "rep movs", whose start-up cost made a
   compiled call with arguments three times slower; keep them as loops. */
#if defined(__GNUC__) && !defined(__clang__)
#define GLOW_PLAIN_LOOPS __attribute__((optimize("no-tree-loop-distribute-patterns")))
#else
#define GLOW_PLAIN_LOOPS
#endif
extern Value jit_call_helper(struct FuncEntry *fe, int argc, Value *args, struct Instruction *pc);
extern Value jit_call_helper_val(Value callee, int argc, Value *args, struct Instruction *pc);
extern Value jit_self_call_direct(struct FuncEntry *fe, Value *args, int argc);
extern Value jit_call_closure(struct Closure *c, int argc, Value *args, struct Instruction *pc);
extern Value jit_call_helper_name(const char *name, int argc, Value *args, struct Instruction *pc);
extern Value jit_call_nested_helper(const char *name, int argc, Value *args, struct Instruction *pc);
extern Value jit_load_captured(struct Instruction *pc);
extern void jit_store_captured(struct Instruction *pc, Value v);
/* What a direct call between compiled functions needs from the running
   thread, behind one pointer (compiled code cannot name thread-local
   variables). The field offsets are written into machine code: keep
   jit.c's JTS_* numbers in step with this layout. */
typedef struct JitThreadState {
    Value *stack;            /*  0: vm_stack */
    int *top;                /*  8: &vm_stack_top */
    int64_t size;            /* 16: vm_stack_size */
    int *frames_len;         /* 24: &call_stack_ptr */
    struct CallFrame *frames;/* 32: call_stack */
    int *has_exception;      /* 40: &has_exception */
    char *machine_limit;     /* 48: the machine stack must stay above this */
    char *machine_early;     /* 56: below this, or with more than half of the VM stack */
    int64_t half;            /* 64: in use, methods run in the interpreter (glow_closure_stack_low) */
    struct Closure **closure;/* 72: &glow_thread_ctx.closure */
} JitThreadState;
extern JitThreadState *jit_thread_state(void);
extern Value jit_direct_finish(Value callee, Value *frame, int *pc_idx, int old_top);
extern Value vm_call_jit_direct(void *code, struct FuncEntry *fe, struct Closure *c, int callee_base, int *deopt_pc, int *frame_base);
extern Value jit_call_method_helper(Value obj, const char *n, int argc, Value *args, struct Instruction *pc);
extern Value jit_call_builtin_method(Value obj, const char *n, int argc, Value *args, struct Instruction *pc);
extern Value jit_get_property_helper(Value o, const char *n, struct Instruction *pc);
extern Value jit_set_property_helper(Value o, const char *n, Value v, struct Instruction *pc);
extern Value packed_array_get_jit(Value v_pa, Value v_idx);
extern void packed_array_set_jit(Value v_pa, Value v_idx, Value v_val);
extern Value glow_index_jit(Value coll, Value v_idx);
extern Value glow_dict_read_in_loop(Value dict, Value key);
extern Value glow_dict_has_in_loop(Value dict, Value key);
extern Value glow_dict_write_in_loop(Value dict, Value key, Value v);
extern Value glow_join_in_loop(Value a, Value b);
extern Value glow_store_index_jit(Value coll, Value v_idx, Value v_val);
extern Value glow_index_key_jit(Value coll, Value v_idx);
extern Value glow_store_index_key_jit(Value coll, Value v_idx, Value v_val);
/* Wide-integer helpers used by the JIT so integer arithmetic matches the
   interpreter (promote to double on overflow / cross-type compare). */
extern Value jit_int_add(Value a, Value b);
extern Value jit_int_sub(Value a, Value b);
extern Value jit_int_mul(Value a, Value b);
/* Compiled code calls these for the operations it does not do inline; each
   does what the interpreter does, and returns VAL_DEOPT_SENTINEL where the
   interpreter would raise, so it raises there. */
Value jit_mod_helper(Value a, Value b);
Value jit_pow_helper(Value a, Value b);
Value jit_neg_helper(Value v);
/* What a + b, a - b, a * b and a // b do with two numbers. */
Value jit_int_add(Value a, Value b);
Value jit_int_sub(Value a, Value b);
Value jit_int_mul(Value a, Value b);
Value jit_floordiv_helper(Value a, Value b);
Value jit_bitand_helper(Value a, Value b);
Value jit_bitor_helper(Value a, Value b);
Value jit_bitxor_helper(Value a, Value b);
Value jit_floordiv_helper(Value a, Value b);
Value jit_shl_helper(Value a, Value b);
Value jit_shr_helper(Value a, Value b);
Value jit_bitnot_helper(Value v);
Value jit_check_unpack(Value v, int64_t n);
Value jit_const_string(const char *s);
Value jit_list_literal(Value *regs, int n);
void jit_show(Value *regs, int n);
Value jit_dict_literal(Value *regs, int n);
Value jit_join_text(Value *regs, int n);
Value jit_to_text(Value v);
void jit_append(Value list, Value v);
void jit_make_closure(Instruction *pc, Value *regs, int captures);
Value jit_iter_start(Value coll);
Value jit_iter_next(Value it, Instruction *pc);
Value jit_iter_index(Value it);
extern Value jit_int_lt(Value a, Value b);
extern Value jit_int_gt(Value a, Value b);
extern Value jit_int_lte(Value a, Value b);
extern Value jit_int_gte(Value a, Value b);
extern Value jit_int_eq(Value a, Value b);
extern Value value_from_double(double d);
extern void* tensor_malloc(size_t size);
extern void tensor_free(void *ptr, size_t size, const char *device);

/* ================================================================
 *  BYTECODE
 * ================================================================ */
typedef enum {
    OP_CONST_INT,
    OP_CONST_FLOAT,
    OP_CONST_STRING,
    OP_CONST_BOOL,
    OP_LOAD_VAR,
    OP_STORE_VAR,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_POW,
    OP_NEG,
    OP_LT,
    OP_GT,
    OP_LTE,
    OP_GTE,
    OP_EQ,
    OP_NEQ,
    OP_AND,
    OP_OR,
    OP_NOT,
    OP_JUMP,
    OP_JUMP_IF_FALSE,
    OP_JUMP_IF_TRUE,
    OP_LEN,
    OP_RANGE,
    OP_TYPE,
    OP_APPEND,
    OP_INPUT,
    OP_SHOW,
    OP_WRITE,
    OP_LIST_LITERAL,
    OP_DICT_LITERAL,
    OP_INDEX,
    OP_SLICE,
    OP_STORE_INDEX,
    OP_FUNC_DEF,
    OP_CALL,
    OP_CALL_SELF_FAST,
    OP_TAIL_CALL,
    OP_RETURN,
    OP_FOR_EACH,
    OP_FOR_EACH_PAIR,
    OP_STOP,
    OP_SKIP,
    OP_POP,
    OP_PUSH_SCOPE,
    OP_POP_SCOPE,
    OP_STORE_LET,
    OP_LOAD_LOCAL,
    OP_STORE_LOCAL,
    OP_DICT_KEYS,
    OP_DICT_VALUES,
    OP_DICT_HAS,
    OP_DICT_REMOVE,
    OP_DICT_MERGE,
    OP_MATH_ABS,
    OP_MATH_MIN,
    OP_MATH_MAX,
    OP_MATH_ROUND,
    OP_MATH_FLOOR,
    OP_MATH_CEIL,
    OP_MATH_SQRT,   /* r0 = the square root of the number r1; only in the fast copies of loops (jit_loops.h) */
    OP_MATH_CALL,   /* r0 = a function of the C library (loop_math[arg]) of the number r1; only there as well */
    OP_STR_UPPER,
    OP_STR_LOWER,
    OP_STR_TRIM,
    OP_STR_FIND,
    OP_STR_REPLACE,
    OP_STR_STARTSWITH,
    OP_STR_ENDSWITH,
    OP_STR_SPLIT,
    OP_LIST_PUSH,
    OP_LIST_POP,
    OP_LIST_INSERT,
    OP_LIST_REMOVE,
    OP_LIST_CONTAINS,
    OP_LIST_SORT,
    OP_LIST_REVERSE,
    OP_FILE_READ,
    OP_FILE_WRITE,
    OP_FILE_APPEND,
    OP_JOIN_TEXT,   /* r0 = the arg pieces from r1 on, which OP_TO_TEXT made, as one text */
    OP_LIST_COMP,
    OP_THROW,
    OP_TRY_START,
    OP_TRY_END,
    OP_LAMBDA,
    OP_CALL_VALUE,
    OP_CLASS_DEF,
    OP_METHOD_DEF,
    OP_TRAIT_DEF,
    OP_USE_TRAIT,
    OP_GET_PROPERTY,
    OP_SET_PROPERTY,
    OP_SPAWN,
    OP_MOVE,
    OP_NOP,
    OP_TRACE_ENTER,
    OP_PACKED_ADD,
    OP_PACKED_SUB,
    OP_PACKED_MUL,
    OP_PACKED_LOAD,
    OP_PACKED_STORE,
    OP_PACKED_FUSED_MUL_ADD,
    OP_MATRIX_MUL,
    OP_USE_FILE,
    OP_ITER_START,
    OP_ITER_NEXT,
    OP_IN,
    OP_ADD_INT,
    OP_SUB_INT,
    OP_MUL_INT,
    OP_LT_INT,
    OP_GT_INT,
    OP_LTE_INT,
    OP_GTE_INT,
    OP_EQ_INT,
    OP_CALL_METHOD,
    OP_ITER_NEXT2,  /* r0, r2 = the next pair of r1 (always ITER_NUMBERED) */
    OP_BITAND,      /* r0 = r1 & r2 */
    OP_BITOR,       /* r0 = r1 | r2 */
    OP_BITXOR,      /* r0 = r1 ^ r2 */
    OP_SHL,         /* r0 = r1 << r2 */
    OP_SHR,         /* r0 = r1 >> r2 */
    OP_FLOORDIV,    /* r0 = r1 // r2 */
    OP_BITNOT,      /* r0 = ~r1 */
    OP_CHECK_UNPACK, /* r0 must be a list of arg items */
    OP_YIELD,       /* hand r0 to whoever resumed this generator and pause */
    OP_CHECK_TYPE,  /* r0 = r1 when it has type arg (a GlowType), else raise;
                       ptr is the interned name of what was checked ("fib: n"
                       in "fib: n must be int, not string") */
    OP_C_BODY,      /* return the result of C body ptr (a GlowCBody) on the
                       r1 parameters, whose GlowTypes are 2 bits each in arg (0 for a buffer),
                       as GlowType r2; carry on when it declines */
    OP_TO_TEXT,     /* r0 = r1 as a text; a small int stays, OP_JOIN_TEXT writes it */
    OP_ITER_INDEX,  /* r0 = position of the value just taken from r1, or its key */
    OP_WHOLE,       /* r0 = the number r1 as a whole one, arg a LoopWhole; this and the next
                       only in the fast copies of loops (jit_loops.h) */
    OP_TO_FLOAT,    /* r0 = the number r1 as a float */
    OP_ORD,         /* r0 = the code of the text r1, one ASCII character */
    OP_CHR,         /* r0 = the ASCII character with code r1 */
    OP_SELF,        /* r0 = the object r1, which is of the class with number ptr */
    OP_SAME_FUNCTION /* r1 holds the function whose body (a closure) or entry (r2: a function with a name) is ptr */
} OpCode;

/* The types a parameter or return value can be declared with (`n: int`,
   `n as int`). Their names are the ones type() gives. */
typedef enum { GT_INT = 1, GT_FLOAT, GT_BOOL, GT_STRING, GT_LIST, GT_DICT, GT_SET,
               GT_BUFFER, GT_COUNT = GT_BUFFER + BUF_DTYPE_COUNT } GlowType;
static inline int is_buffer_type(GlowType t) { return t >= GT_BUFFER && t < GT_COUNT; }
GlowType glow_type_by_name(const char *name);   /* 0 when it is not a type */
const char *glow_type_label(GlowType t);
/* The value if it has type t (an int made a float for GT_FLOAT), else
   VAL_DEOPT_SENTINEL. */
Value glow_type_check(Value v, GlowType t);
typedef Value (*JitUnaryHelper)(Value v);
JitUnaryHelper jit_type_check_helper(GlowType t);   /* the JIT's OP_CHECK_TYPE */
GlowCBody glow_c_body_find(const char *name);       /* see glow_embed_set_c_body */
extern int glow_compiling_module;   /* > 0 while a module loaded by `use` is compiled */
int glow_cgen_write(Node *root, const char *c_path);   /* cgen.c: glowlang build --c */
int glow_cgen_link(const char *c_path, const char *lib_dir, const char *exe_path);
/* process.c: runs argv (argv[0] looked up on PATH) with this program's stdin,
   stdout and stderr and waits for it. Its exit code, or -1 with err set when
   it could not be started. */
int glow_run_program(char **argv, char *err, size_t errsz);
struct ssl_st;
int glow_tls_expect_host(struct ssl_st *ssl, const char *host);   /* stdlib.c */

typedef struct {
    void *key;
    intptr_t val;
} CacheEntry;
struct Instruction {
    OpCode op;
    OpCode original_op;
    int arg;
    intptr_t ptr;
    CacheEntry cache[4];
    unsigned char cache_next;
    long exec_count;
    unsigned short r0, r1, r2;
    unsigned char type; // 0=Unknown, 1=Int, 2=Float, 3=String, 4=Bool; OP_ITER_NEXT: 1 = range, 2 = numbered range; OP_CALL_VALUE: CALL_FOR_JOIN
    unsigned char is_stack_alloc;
    unsigned char is_method;
    int line;
    const char *file;
    void *trace;
};

/* The instruction a jump of i lands on, or -1 when i does not jump. Code
   that tracks register contents must forget them at every such target. */
static inline int glow_jump_target(const Instruction *i) {
    switch (i->op) {
        case OP_JUMP: case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
        case OP_ITER_NEXT: case OP_ITER_NEXT2: case OP_SKIP: case OP_STOP:
            return i->arg;   /* -1 for a SKIP or STOP outside a loop */
        default:
            return -1;
    }
}

typedef struct Trace {
    Instruction *instructions;
    int *original_offsets;
    int count;
    int capacity;
    void *jit_code;
    size_t jit_size;
    Instruction *start_pc;
} Trace;

typedef struct {
    int start_pc;
    int end_pc;
    int handler_pc;
    int exc_reg;      /* register that receives the caught exception */
} ExceptionEntry;

typedef enum {
    JIT_TIER_INTERP = 0,
    JIT_TIER_BASELINE = 1,
    JIT_TIER_OPTIMIZING = 2
} JITTier;

struct OldCode { struct OldCode *next; void *code; size_t size; };

struct Bytecode {
    Instruction *code;
    int capacity;
    int count;
    void *jit_code;
    size_t jit_size;
    uint32_t *jit_offsets;
    int jit_failed;
    int local_count;
    struct FuncEntry *owner;
    ExceptionEntry *exception_table;
    int exception_count;
    int preserved_locals;
    JITTier jit_tier;
    uint32_t exec_count;
    uint32_t tier_up_threshold;
    void *baseline_jit_code;
    size_t baseline_jit_size;
    uint32_t *baseline_jit_offsets;
    /* On-stack replacement: native entry points at loop headers (indexed by
       instruction), so a hot loop can switch into compiled code mid-call.
       osr_code may contain side exits back to the interpreter for opcodes the
       JIT does not handle; it is only ever entered through osr_entries. */
    void **osr_entries;
    void *osr_code;
    size_t osr_code_size;
    int osr_failed;
    int is_generator;   /* a generator's body: runs only through glow_gen_resume */
    int captures;       /* written inside another function, whose variables it can use:
                           compiled code finds them in the running closure (jit_enter) */
    /* The names its closures captured, shared by all that captured the same
       (see OP_LAMBDA): the names of the closure around them were captured_outer. */
    const char **captured_names;
    int captured_count;
    const char **captured_outer;
    uint32_t loop_iterations;
    /* Where compiled code enters this function's best compiled code for a
       direct call (see emit_self_call_direct); NULL until there is one. */
    void *direct_entry;
    /* What this code may reach outside the program, from the module it was
       compiled in (`use "m.glow" with [...]`). NULL: no limit. */
    const struct GlowPerms *perms;
    uint64_t jit_inputs;         /* what the baseline code was made from (jit_code_inputs) */
    unsigned int *loop_misses;   /* two per loop head: how often in a row its fast copy gave up in its first round, and whether it was just left (jit_loops.h) */
    unsigned char *loop_floats;  /* per register: it held a float when loops_hot was set */
    int loops_hot;               /* its loops have run long enough to get fast copies (jit_loops_hot) */
    int loop_rounds;             /* how many rounds are left until then */
    struct OldCode *old_code;    /* compiled before that; a caller may still be running it */
};

/* The permissions of a module loaded with `use "m.glow" with [...]`. The
   importer's, when it is limited too, apply as well (parent). Never freed. */
typedef struct GlowPerms {
    const struct GlowPerms *parent;
    const char *module;
    int count;
    unsigned char *kinds;   /* PERM_READ, ... */
    const char **args;      /* resolved path, host or variable name; NULL = any */
} GlowPerms;
enum { PERM_NONE, PERM_READ, PERM_WRITE, PERM_NET, PERM_LISTEN, PERM_ENV, PERM_RUN, PERM_FFI };

/* What a native function needs: up to two kinds, each with the index of the
   argument naming its target (-1: none), read as `target` says. */
typedef struct GlowPermRule {
    unsigned char kind[2];
    signed char arg[2];
    unsigned char target;
} GlowPermRule;

/* Set once a module is loaded with limits; until then no check runs. */
extern int glow_perms_active;
/* The permissions code compiled now gets (bc_new reads it). */
extern THREAD_LOCAL const GlowPerms *glow_compiling_perms;
/* Limits a spawned thread carries from the code that spawned it. */
extern THREAD_LOCAL const GlowPerms **glow_thread_perms;
extern THREAD_LOCAL int glow_thread_perms_count;
int glow_perm_allowed(const GlowPermRule *rule, const char *fn, int argc, Value *args);
int glow_perm_reaches(int kind, const char *what);
const GlowPerms *glow_perms_from_list(Value list, const char *module, const GlowPerms *parent);
const GlowPerms *glow_perms_parse(const char *const *entries, int n, const char *module,
                                  const GlowPerms *parent, char *err, size_t errsz);
/* Applies p, the limits of the program script, to the whole process through
   the OS (Landlock on Linux), so C code and started programs are held to it
   too. Returns 1 when the OS enforces it, 0 when it cannot (another system,
   or an older kernel), -1 with the reason in err when a path is missing or
   the kernel refuses. */
int glow_perms_enforce_os(const GlowPerms *p, const char *script, char *err, size_t errsz);
const GlowPerms **glow_perms_on_stack(int *count);
void glow_perms_tag_builtins(void);

/* ================================================================
 *  NODE TYPES
 * ================================================================ */
typedef enum {
    NODE_INT_LIT, NODE_FLOAT_LIT, NODE_BOOL_LIT, NODE_STRING_LIT,
    NODE_VAR,
    NODE_ASSIGN,
    NODE_COMPOUND_ADD, NODE_COMPOUND_SUB, NODE_COMPOUND_MUL,
    NODE_COMPOUND_DIV, NODE_COMPOUND_MOD,
    NODE_ADD, NODE_SUB, NODE_MUL, NODE_DIV, NODE_MOD, NODE_POW, NODE_NEG,
    NODE_LT, NODE_GT, NODE_LTE, NODE_GTE, NODE_EQ, NODE_NEQ,
    NODE_AND, NODE_OR, NODE_NOT,
    NODE_IF, NODE_WHILE, NODE_UNTIL, NODE_REPEAT,
    NODE_FOR_EACH,
    NODE_FOR_RANGE,
    NODE_STOP, NODE_SKIP,
    NODE_LET,
    NODE_FUNC_DEF, NODE_CALL, NODE_RETURN,
    NODE_LIST_LITERAL, NODE_DICT_LITERAL,
    NODE_INDEX, NODE_SLICE,
    NODE_SHOW, NODE_WRITE,
    NODE_LEN, NODE_RANGE, NODE_TYPE, NODE_APPEND, NODE_INPUT,
    NODE_SEQ,
    NODE_EXPR_STMT,
    NODE_FILE_READ, NODE_FILE_WRITE, NODE_FILE_APPEND,
    NODE_FSTRING,
    NODE_TRY_CATCH, NODE_THROW,
    NODE_LIST_COMP,
    NODE_LAMBDA,
    NODE_CALL_EXPR,
    NODE_INDEX_ASSIGN,
    NODE_IMPORT,
    NODE_IN,
    NODE_CLASS,
    NODE_TRAIT,
    NODE_USE_TRAIT,
    NODE_SPAWN,
    NODE_PACKED_ADD,
    NODE_PACKED_SUB,
    NODE_WHENEVER,
    NODE_COND,         /* value when condition otherwise other */
    NODE_UNPACK,       /* let a, b = value / a, b = b, a (see compiler.c) */
    NODE_BITAND, NODE_BITOR, NODE_BITXOR, NODE_SHL, NODE_SHR, NODE_FLOORDIV, NODE_BITNOT,
    NODE_SPREAD,       /* ...expr in a call or list (the parser rewrites it) */
    NODE_NULLISH,      /* left ?? right */
    NODE_ENUM,         /* enum Name: members end (compiled in compiler.c) */
    NODE_OPTCHAIN,     /* left?.rest: right is the rest of the chain, built on
                          the NODE_REG in third; none when left is none */
    NODE_KWARG,        /* name = expr in a call (the parser rewrites it) */
    NODE_REG,          /* a value the compiler already holds in register `reg` */
    NODE_COMPOUND_INDEX, /* x.name op= v / x[i] op= v: left is x, right is i (NULL
                          for a field), third the store, written with the
                          NODE_REGs in comp_expr (x) and comp_filter (i) */
    NODE_YIELD,        /* yield left (none when left is NULL) */
    NODE_DECORATED,    /* @decorator ... func: left is what it becomes (see
                          decorate in glowlang.y); name is the function's */
    NODE_CHECK_TYPE    /* raise unless variable name has type decl_type;
                          second_name says what it is ("fib: n") */
} NodeType;

struct Node {
    NodeType type;
    Value value;
    const char *name;
    const char *second_name;
    Node *left, *right, *third;
    Node **elements; int element_count;
    Node **print_items; int print_count;
    Node **dict_keys, **dict_values; int dict_count;
    Node **call_args; int call_arg_count;
    char **func_params; int func_param_count;
    int uses_let;
    Node **fstring_parts; int fstring_part_count;
    Node *comp_expr;
    const char *comp_var;
    Node *comp_filter;
    struct Closure *closure;
    int line;
    const char *parent_name;
    Node **methods; int method_count;
    Node **fields; int field_count;
    int reg;                 /* NODE_REG: the register holding the value */
    int closed;              /* NODE_OPTCHAIN: in parentheses, so a later .x
                                applies to the whole chain */
    int has_rest;            /* function: REST_LIST / REST_KW bits (see FuncEntry);
                                NODE_UNPACK: 1 + the index of the ...rest name */
    int generator;           /* NODE_LAMBDA: the hidden body of a generator
                                function (see make_generator in compiler.c) */
    GlowType *param_types;   /* function: each parameter's declared type, 0 for none */
    GlowType decl_type;      /* function: the declared return type, 0 for none;
                                NODE_CHECK_TYPE: the type to check */
};

typedef Value (*NativeFuncPtr)(int argc, Value *args);

struct NativeFunc {
    GCObject obj;
    const char *name;
    NativeFuncPtr func;
    /* Per-function state (an FFI function's C signature), read through
       glow_current_native; finalize frees it when the GC frees the object. */
    void *data;
    void (*finalize)(void *data);
    const GlowPermRule *perm;   /* set for natives that reach files, the network, ... */
};

/* The native function being called on this thread: every call goes through
   glow_call_native, so a native can find its own data, and the permission
   check runs here once for every caller. */
extern THREAD_LOCAL NativeFunc *glow_current_native;
static inline Value glow_call_native(NativeFunc *nf, int argc, Value *args) {
    if (__builtin_expect(glow_perms_active, 0) && nf->perm &&
        !glow_perm_allowed(nf->perm, nf->name, argc, args))
        return value_none();
    NativeFunc *saved = glow_current_native;
    glow_current_native = nf;
    Value r = nf->func(argc, args);
    glow_current_native = saved;
    return r;
}

typedef struct FuncEntry FuncEntry;

typedef uint64_t TypeSignature;

typedef struct {
    TypeSignature signature;
    void *jit_code;
    size_t jit_size;
} Specialization;

#define REST_LIST 1
#define REST_KW   2
struct FuncEntry {
    const char *name;
    const char *nested;   /* defined inside another function: its plain name there */
    int nested_at;        /* and the instruction that defines it */
    int param_count;
    int rest_param;   /* REST_LIST: a ...rest parameter (extra positional arguments
                         arrive as a list there); REST_KW: the last parameter is
                         **opts (unmatched name = value arguments, as a dict). The
                         ...rest one, when both, comes just before it. Any bit set
                         sends calls through glow_pack_rest. */
    char **params;
    Bytecode *body;
    int used;
    int uses_let;
    char **local_names;
    int *local_regs;  /* register assigned to each local (not its index) */
    unsigned char *local_types;  /* each local's declared GlowType, 0 for none */
    int reg_floor;    /* first register above every local; temps start here */
    int local_count;
    int local_capacity;
    Specialization *specs;
    int spec_count;
    int spec_capacity;
    JITTier jit_tier;
    uint32_t exec_count;
    uint32_t tier_up_threshold;
    void *baseline_jit_code;
    size_t baseline_jit_size;
    uint32_t *baseline_jit_offsets;
    /* Code of earlier definitions of this name. A thread started before the
       new definition may still be running it, so it is freed with the entry. */
    struct RetiredCode *retired;
};

struct BoundMethod {
    GCObject obj;
    Value instance;
    FuncEntry *method;
    NativeFuncPtr native_method;
};

struct Trait {
    GCObject obj;
    const char *name;
    Dict *methods;
};

/* The fields of a class's objects in the order they are first set, with the
   index over them: an object holds only its values while it sets the same
   fields in the same order. Keys are shared strings, which live for good. */
#define LAYOUT_FIELDS 32
typedef struct FieldLayout {
    int used;
    Value keys[LAYOUT_FIELDS];
    int32_t index[2 * LAYOUT_FIELDS];
} FieldLayout;

struct Class {
    GCObject obj;
    const char *name;
    struct Class *parent;
    Dict *methods;
    FieldLayout *layout;
    int own_keys;       /* its objects do not fit the layout: each gets keys of its own */
    int field_hint;     /* most fields an instance has had: new ones start that big */
    Value init_method;  /* class_init_method's cache, valid while init_epoch == glow_vm->method_epoch */
    unsigned init_epoch;
    uint64_t id;        /* never reused, unlike the address; see CLASS_CACHE_KEY */
};

/* What a call site's method cache stores to recognise a class. Not the
   class's address: a freed class's memory can hold a new class, which
   would then get the old class's cached method. */
#define CLASS_CACHE_KEY(c) ((void*)(uintptr_t)(c)->id)

struct List {
    GCObject obj;
    int refcount;
    int size;
    int capacity;
    Value *items;
    /* While an old list is in the remembered set: the lowest index written
       since the last collection, so a minor collection rescans only the
       items from there (appending to a big old list does not make every
       collection walk all of it). Kept after the fields compiled code
       reads at fixed offsets. */
    int dirty_from;
};

/* Insertion-ordered: keys/values are the entries in the order they were
   added (capacity slots, the first `used` of them taken; a removed entry's
   key becomes none). Walking 0..capacity and skipping none keys visits the
   entries in insertion order. `index` is the hash table over them: each
   slot holds an entry number, DICT_EMPTY or DICT_REMOVED. */
struct Dict {
    GCObject obj;
    int refcount;
    int size;               /* live entries */
    int capacity;           /* entry slots */
    Value *keys;
    Value *values;
    int used;               /* entry slots taken, live or removed */
    int index_cap;          /* power of two, at least 2 * capacity */
    int32_t *index;
};
#define DICT_EMPTY   (-1)
/* A key is a flat string; its hash is kept in it (GCString.key_hash). */
#define DICT_KEY_HASH(d, e) (((GCString*)(uintptr_t)((d)->keys[e] & MASK_PAYLOAD))->key_hash)
#define DICT_REMOVED (-2)

/* An instance's fields are a dict embedded in the instance (properties
   points at `fields`), so creating an object is one GC allocation. While
   `slots` is not 0 the values follow the instance, with room for that many,
   keys and index are those of the class's layout, and `capacity` is the
   number of fields set: that is how far the keys count for this object.
   Else the keys are its own, as in any dict. The
   embedded dict is not a GC object of its own: the instance traces and
   frees it. Nothing hands `properties` out as a value. */
struct Instance {
    GCObject obj;
    struct Class *klass;
    Dict *properties;
    int slots;
    struct Dict fields;     /* must stay last: its inline slots follow it */
};
void dict_init(Dict *d, int sz);
Dict* dict_alloc(int sz, int stack);
Dict* dict_copied(const Dict *src);
void dict_free_storage(Dict *d);

struct Closure {
    GCObject obj;
    int refcount;
    int param_count;
    char **params;
    Bytecode *body;
    int captured_count;
    const char **captured_names;
    int own_names;           /* captured_names is this closure's, not its body's */
    Value *captured_values;
    int64_t scope;           /* a nested function: which run of the outer one defined it */
};

extern int line_num;
extern Node *root;
int glow_parse_file(FILE *f);
int yyparse(void);
void yyerror(const char *s);
int glow_repl_parse(const char *src, int first_line, int final);
int compile_repl_value(Node *e);
int glow_name_reassigned(const char *name);
const char *glow_strip_underscores(char *text);
const char *glow_radix_literal(const char *text);
void glow_bad_literal(const char *text);
void glow_bad_char(unsigned char c);

/* ================================================================
 *  AST HELPER FUNCTION CONSTRUCTORS
 * ================================================================ */
Node *node_new(NodeType type);
Node* newIntNode(int64_t v);
Node* newIntNodeStr(const char *s);
Node* newFloatNode(double v);
Node* newBoolNode(int v);
Node* newStringNode(const char *s);
Node* newVarNode(const char *s);
Node* newAssignNode(const char *s, Node *e);
Node* newBinOp(NodeType t, Node *l, Node *r);
Node* newSeqNode(Node *l, Node *r);
Node* newPairLoopNode(const char *a, const char *b, Node *coll, Node *body);
Node* newFuncNode(const char *n, int pc, char **ps, Node *b);
Node* newReturnNode(Node *e);
Node* newIfNode(Node *c, Node *t, Node *e);
Node* newWhileNode(Node *c, Node *b);
Node* newUntilNode(Node *c, Node *b);
Node* newRepeatNode(Node *c, Node *b);
Node* newCompoundAssignNode(NodeType t, const char *s, Node *e);
Node* newShowNode(Node **is, int c);
Node* newWriteNode(Node **is, int c);
Node* newExprStmtNode(Node *e);
Node* newCallExprNode(Node *e, Node **as, int c);

/* ================================================================
 *  GC & ALLOCATOR FUNCTIONS (gc.c)
 * ================================================================ */
void* gc_alloc(size_t sz, ObjType type);
void* gc_alloc_or_null(size_t sz, ObjType type);   /* NULL, not the end of the program, when memory runs out */
void* gc_alloc_stack(size_t sz, ObjType type);
void gc_free_stack_arena_range(size_t old_used, size_t new_used);
/* Generational write barrier (see gc.c): storing into an object that
   survived a collection ("old") puts it in the remembered set, so the next
   minor collection finds the young objects it may now point to. Every store
   of a value into an existing heap object must call it (or the list form
   below). An instance's embedded field dict is old exactly when the
   instance is, and is remembered on its own (the collector traces it as a
   dict). */
void gc_remember(GCObject *o);
static inline void gc_write_barrier(GCObject *src, Value target) {
    (void)target;
    if (src && src->generation && !src->in_remembered_set) gc_remember(src);
}
/* Items of a list moved within it from position `from` on (sort, reverse,
   remove): a young item may now sit below the remembered range. */
static inline void gc_list_moved(List *l, int from) {
    if (l->obj.in_remembered_set && from < l->dirty_from) l->dirty_from = from;
}
/* The barrier for a store into list item `index` (or several from index on). */
static inline void gc_write_barrier_list(List *l, int index) {
    if (!l->obj.generation) return;
    if (!l->obj.in_remembered_set) { gc_remember(&l->obj); l->dirty_from = index; }
    else if (index < l->dirty_from) l->dirty_from = index;
}
void gc_full_collect(void);
int gc_make_room(void);
void gc_minor_collect(void);
void gc_collect_external(void);
void gc_register_constant_root(Value v);
/* Call when object o (or the Instance owning an embedded Dict) gets storage
   of its own outside the GC heap, so the sweep frees it when o dies. */
void gc_note_external_storage(GCObject *o);
void glow_advise_huge_pages(void *p, size_t n);
size_t gc_system_blocks(void);
/* Everything one garbage-collected heap owns (gc.c works on it). A thread
   allocates in, and collects, the heap glow_heap points to; a spawned
   thread shares its parent's. The comments in gc.c's header say how the
   collector uses each part. */
struct GCBlock;
typedef struct { uintptr_t *addr; int count; int cap; } GCAddrIndex;
typedef struct { long full, minor; double roots, mark, sweep, longest_minor, longest_full; long long freed, kept; int peak_blocks; } GCStats;
typedef struct GlowHeap {
    struct GCBlock *block_list;
    struct GCBlock *current_block;      /* small objects are bump-allocated here */
    /* Blocks not searched for free space since the last collection. */
    struct GCBlock *alloc_scan;
    GCObject *large_objects;            /* objects too big for a block */
    /* Sorted address indexes of blocks and of large objects, and the bounds
       of all of them, for address -> object lookups in conservative scans. */
    GCAddrIndex block_index, large_index;
    uintptr_t lo, hi;
    size_t allocated;                   /* bytes allocated since the last collection */
    size_t threshold;                   /* collect once allocated passes this */
    size_t allocated_at_last_gc;
    /* The memory the heap holds on to after a sweep: blocks with anything
       live in them (a block of mostly garbage costs all of it until its
       gaps are allocated from again) plus the large objects. Minor
       collections keep short-lived survivors in otherwise empty blocks, so
       this, not the bytes that survived, decides when to run a major one. */
    size_t footprint;
    size_t external;                    /* bytes of the shared memory its buffers use */
    /* Bytes that lists and dicts hold outside the heap (gc_count_outside), and
       how many start a collection: allocated does not count them. */
    int64_t outside, outside_limit;
    size_t major_threshold;
    size_t old_bytes;                   /* bytes that survived (estimate between majors) */
    size_t live_bytes;                  /* bytes marked by the current collection */
    long collections;
    unsigned char epoch;                /* number (1..254) of the current collection */
    int in_collection;
    /* Built by one thread to be handed to another (gc_heap_adopt): never
       collected, as everything in it is in use until then. */
    int transfer;
    int minor;                          /* a minor collection is marking */
    int verifying;                      /* the GLOW_GC_VERIFY walk is running */
    /* Old objects written to since the last collection (gc_write_barrier). */
    GCObject **remset; int remset_len, remset_cap;
    /* Built during a minor collection: the old objects that will still point
       to a young object after it (the remembered set from then on). */
    GCObject **remset_next; int remset_next_len, remset_next_cap;
    /* Minor collection: the object being traced points to a young object
       that stays young. */
    int young_child;
    /* Block objects that survived their first minor collection this time:
       their mark bits are cleared after the sweep, so they stay young. */
    GCObject **aged; size_t aged_len, aged_cap, aged_bytes;
    GCObject **grey_stack; int grey_capacity, grey_count;
    /* Generators paused inside a try, and the unreachable ones of them
       waiting for their finally to run (a root until then). */
    Generator **gen_reg; int gen_reg_len, gen_reg_cap;
    Generator **gen_pending; int gen_pending_cap, gen_pending_first, gen_pending_count;   /* waiting: from first up to count */
    Value *const_roots; int const_roots_cap, const_roots_len;
    /* GLOW_GC_VERIFY: the objects visited, and the walk's stack. */
    GCObject **gcv_seen; size_t gcv_cap, gcv_count;
    GCObject **gcv_stack; size_t gcv_len, gcv_stack_cap;
    GCObject *gcv_parent;
    GCStats stats;                      /* GLOW_GC_STATS=1 */
    /* The last non-ASCII string position looked up (glow_str_byte_offset).
       The collector resets it, as the string may be freed. [0] is for short
       texts, the others for the last two texts over 256 bytes. Once long
       jumps in one have walked over more characters than it has bytes, marks
       gets the byte offset of every STR_MARK-th character. */
    struct StrCursor { GCString *g; int64_t ch; size_t byte, walked; uint32_t *marks; size_t marks_cap; int marked; } str_cursor[3];
    int str_recent;                     /* the long text used last: 0 or 1 */
} GlowHeap;
extern THREAD_LOCAL GlowHeap *glow_heap;
/* A list or dict got (or, below 0, gave back) this many bytes outside the
   heap. When they have doubled since the last collection, and grown by
   GC_OUTSIDE, the next object made starts one. */
#define GC_OUTSIDE ((int64_t)256 * 1024 * 1024)
static inline void gc_count_outside(int64_t bytes) {
    GlowHeap *h = glow_heap;
    h->outside += bytes;
    if (h->outside > h->outside_limit) h->threshold = 0;
}
/* A new, empty heap, for a worker (worker.c). */
GlowHeap *gc_heap_new(void);
/* Moves every object of transfer heap `from` into glow_heap, as young
   objects, and frees `from`. No thread may be using `from`. */
void gc_heap_adopt(GlowHeap *from);
/* Frees glow_heap and every object in it, live or not, and what they own,
   for an interpreter that ends (worker.c). Nothing may use them after. */
void gc_heap_free(void);
extern pthread_mutex_t gc_mutex;
extern THREAD_LOCAL char *stack_arena;
extern THREAD_LOCAL size_t stack_arena_used;
Value native_verify_gc(int argc, Value *args);

/* ================================================================
 *  VM INTERPRETER & THREADING (vm.c)
 * ================================================================ */
Value run_bytecode(Bytecode *bc, Instruction *start_pc, Closure *current_closure, int base_reg);
void glow_run_main(Bytecode *bc);
void print_bytecode(Bytecode *bc);
void glow_check_names(const Bytecode *main_bc);
extern int quiet_parse;   /* set: syntax errors are not printed */
void print_error_trace(Value exception);
typedef struct {
    FILE *file;
    const char *data;
    size_t left;
} DiagnosticSource;
void glow_pack_main_source(const char *name, const char *data, size_t len);
int diagnostic_open(DiagnosticSource *src, const char *name);
int diagnostic_read(DiagnosticSource *src, char *buf, size_t cap);
void print_error_line(const char *file, int line);
void print_stack_trace(void);
/* Where an error was raised: the innermost calls, as names and lines. Most
   errors are caught, so the text is made only when somebody wants it. One
   block of memory; free() releases it. */
typedef struct {
    int depth;            /* calls on the stack */
    int shown;            /* how many of them are in frames */
    const char *text;     /* the text, when it is known already (then there are no frames) */
    struct { const char *name, *file; int line; } frames[];
} StackTrace;
StackTrace *stack_trace_take(void);
StackTrace *stack_trace_from_text(const char *text);
char *stack_trace_text(const StackTrace *t);
void vm_stack_init(void);
void vm_stack_cleanup(void);
void call_stack_push(FuncEntry *fe, Instruction *pc);
void call_stack_pop(void);
int val_eq(Value a, Value b);
int list_find(List *l, Value v);
int value_truthy(Value v);
extern THREAD_LOCAL Value *vm_stack;
extern THREAD_LOCAL int vm_stack_size;
extern THREAD_LOCAL int sp;
extern THREAD_LOCAL int vm_stack_top;
extern THREAD_LOCAL Value pending_exception;
extern THREAD_LOCAL int has_exception;
extern THREAD_LOCAL int runtime_error_thrown;
extern THREAD_LOCAL StackTrace *exception_stack_trace;
extern THREAD_LOCAL const char *error_file;
extern THREAD_LOCAL int error_line;
extern THREAD_LOCAL StackTrace *caught_stack_trace;
extern THREAD_LOCAL const char *caught_error_file;
extern THREAD_LOCAL int caught_error_line;
extern THREAD_LOCAL int profiling_active;
extern THREAD_LOCAL int trace_mode;
extern THREAD_LOCAL int debug_mode;
extern THREAD_LOCAL Bytecode *g_dbg_bc;
extern THREAD_LOCAL Instruction *g_dbg_pc;
extern int next_free_reg;
/* Frame size needed by the top-level code compiled so far. */
int compiler_reg_peak(void);
void compiler_set_reg_peak(int peak);
extern int global_lambda_count;
/* Per-thread machine-stack bounds and a register snapshot, used by the GC to
   scan native C stacks conservatively. stack_lo/regs are refreshed every time
   the thread releases the GIL, so a parked thread's roots are always visible. */
typedef struct GlowThreadCtx {
    void *stack_hi;
    void *volatile stack_lo;
    jmp_buf regs;
    /* Lowest address recursion may reach before it must raise a recursion
       error instead of overflowing the machine stack (limit plus a margin). */
    void *stack_limit;
    void *compile_limit;   /* the same for the compiler, which calls nothing deep: half the reserve */
    Closure *closure;   /* what compiled code of a nested function runs with, or NULL */
} GlowThreadCtx;
/* One frame of a call that run_bytecode makes without recursing in C. */
typedef struct {
    Bytecode *bc;
    Instruction *pc;
    Closure *closure;
    int base_reg;
    int ret_reg;
    size_t old_arena_used;
    int my_frame_idx;
    int old_top;
} VMFrame;
typedef struct ThreadStack { struct ThreadStack *next; Value **vm_stack_ptr; int *top_ptr; Value *pending_exc_ptr; GlowThreadCtx *ctx; VMFrame **frames_ptr; int *frames_used_ptr; } ThreadStack;
extern THREAD_LOCAL GlowThreadCtx glow_thread_ctx;

/* Run compiled code with its registers at R. captures is that of its
   Bytecode: it then runs with closure c (NULL: it captured nothing). */
static inline Value jit_enter(int captures, Closure *c, void *code, Value *R, int *pc_idx) {
    Value (*fn)(Value *, int *) = (Value (*)(Value *, int *))code;
    if (__builtin_expect(!captures, 1)) return fn(R, pc_idx);
    Closure *outer = glow_thread_ctx.closure;
    glow_thread_ctx.closure = c;
    Value res = fn(R, pc_idx);
    glow_thread_ctx.closure = outer;
    return res;
}

/* True when the current thread is close to the end of its machine stack.
   Every path that nests native frames per GlowLang call checks this. */
/* The current machine-stack position. The address of a local is not good
   enough: AddressSanitizer may place locals on a heap "fake stack". */
#if defined(__GNUC__) || defined(__clang__)
#define GLOW_STACK_POS() ((char*)__builtin_frame_address(0))
#else
#include <intrin.h>
#define GLOW_STACK_POS() ((char*)_AddressOfReturnAddress())
#endif

/* The frame address would keep a register busy in all of run_bytecode, which
   has none to spare, so the stack pointer is compared where C can read it. */
static inline char *glow_stack_pointer(void) {
    char *sp;
#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)
    __asm__("movq %%rsp, %0" : "=r"(sp));
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__)
    __asm__("mov %0, sp" : "=r"(sp));
#else
    sp = GLOW_STACK_POS();
#endif
    return sp;
}
/* No room for one more call: the machine stack is nearly full, or the call
   stack is. Every call that call_stack_push records asks this first. */
#define GLOW_MAX_CALLS 65500
#define MAX_CALL_STACK (GLOW_MAX_CALLS + 1)   /* the size of call_stack */
static inline int glow_stack_low(void) {
    return glow_stack_pointer() < (char*)glow_thread_ctx.stack_limit || call_stack_ptr >= GLOW_MAX_CALLS;
}

/* Compiled calls of closures use the machine stack, the interpreter's do not,
   and take more of the VM stack: before either is low they go on in the
   interpreter, so that a recursion can go as deep as it could without them. */
#define GLOW_CLOSURE_STACK (64 * 1024)
static inline int glow_closure_stack_low(void) {
    return glow_stack_pointer() < (char*)glow_thread_ctx.stack_limit + GLOW_CLOSURE_STACK || vm_stack_top > vm_stack_size / 2;
}

/* Global interpreter lock, one per interpreter (GlowVM.gil). Exactly one of
   its threads runs GlowLang code at a time; blocking natives release it
   (glow_gil_release / glow_gil_acquire) and the interpreter hands it over at
   calls and loop back-edges once another thread has waited a switch
   interval (gil.waiters, set by that thread). */
void glow_gil_acquire(void);
void glow_gil_release(void);
void glow_gil_yield(void);
void glow_gil_wait_run(int ran);
#define GLOW_GIL_POLL(vm) do { if (__builtin_expect(GLOW_LOAD_RELAXED(&(vm)->gil.waiters) != 0, 0)) glow_gil_yield(); } while (0)
/* Wait on c (with m held) for at most ms; true when the time ran out. */
int glow_cond_timed_wait(pthread_cond_t *c, pthread_mutex_t *m, long ms);
void glow_threads_join_all(void);
int glow_threads_alive(void);
void glow_thread_ctx_init(void);
extern THREAD_LOCAL int call_stack_ptr;
/* Cached debug environment flags (defined in vm.c, checked once at startup) */
extern int glow_jit_debug;
extern int glow_nojitexec;
extern int glow_nobaseexec;
extern int glow_jitdbg;
extern int glow_calldbg;
extern int glow_noarenafree;
/* ================================================================
 *  COMPILER ROUTINES (compiler.c)
 * ================================================================ */
Bytecode* bc_new(FuncEntry *owner);
void bc_free(Bytecode *bc);
int bc_emit(Bytecode *bc, OpCode op, int arg, intptr_t ptr);
void optimize_bytecode(Bytecode *bc);
void compile(Node *n);
/* Ask after compiling: nonzero, with the syntax error reported, when the code
   was nested too deeply to compile. It must not run then. */
int glow_compile_failed(void);
/* Around every parse and compile: one thread at a time (compiler.c). */
void glow_compile_begin(void);
void glow_compile_end(void);
void func_entry_cleanup(FuncEntry *fe);
extern Bytecode *compiling_bc;
extern FuncEntry *compiling_func;
extern Class *last_compiling_class;
extern Trait *last_compiling_trait;

/* ================================================================
 *  OBJECT MODEL, NATIVE MODULES & RUNTIME HELPERS (stdlib.c)
 * ================================================================ */
Dict* dict_new(int sz);
void dict_set(Dict *d, const char *key, Value val);
/* The same, for a key of len bytes whose hash h (glow_key_hash) the caller
   has. The functions that take only a C string are for names from C: they
   would cut a key at a zero byte. */
void dict_set_h(Dict *d, const char *key, size_t len, uint32_t h, Value val);
/* d[key] = val for a string value key, which becomes the key if new. */
void dict_set_v(Dict *d, Value key, Value val);
void dict_set_named(Dict *d, const char *n, Value v, struct Instruction *pc);
int dict_get_idx_h(Dict *d, const char *key, size_t len, uint32_t h);
int dict_get_idx_v(Dict *d, Value key);
int dict_get_idx_shared(Dict *d, Value name);
int dict_remove_h(Dict *d, const char *key, size_t len, uint32_t h, Value *out);
uint32_t glow_string_key_hash(Value s);
Value dict_get(Dict *d, const char *key);
int dict_get_idx(Dict *d, const char *key);
List* list_new(int sz);
List* list_alloc(int sz, int stack);
void list_free_storage(List *l);
void list_push(List *l, Value val);
int list_reserve(List *l, size_t need);
List *list_joined(List *a, List *b);
PackedArray* packed_array_new(PackedType type, int capacity);
Value packed_array_get(PackedArray *pa, int idx);
void packed_array_set(PackedArray *pa, int idx, Value v);
void visualize_stack(int base_reg, int local_count);

Value native_dict_has(int argc, Value *args);
Value native_dict_keys(int argc, Value *args);
Value native_dict_values(int argc, Value *args);
Value native_dict_remove(int argc, Value *args);
Value native_dict_merge(int argc, Value *args);
Value native_str_contains(int argc, Value *args);
Value native_str_find(int argc, Value *args);
Value native_str_slice(int argc, Value *args);
Value native_str_split(int argc, Value *args);
Value native_list_append(int argc, Value *args);
Value native_list_pop(int argc, Value *args);
Value native_list_len(int argc, Value *args);
Value native_val_type(int argc, Value *args);
Value native_type(int argc, Value *args);
const char *glow_type_name(Value v);
/* Sets (corelib.c). */
#define AS_SET(v) ((GlowSet*)(uintptr_t)((v) & MASK_PAYLOAD))
/* The entry number of the first item from entry i on, or -1. */
static inline int glow_set_next(const GlowSet *s, int i) {
    while (i < s->used && !s->entries[i].live) i++;
    return i < s->used ? i : -1;
}
static inline int is_set(Value v) { return GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_SET; }
/* Locks (corelib.c). */
static inline int is_lock(Value v) { return GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_LOCK; }
Value glow_lock_new(int argc, Value *args);  /* threads.lock() */
Value glow_lock_acquire(int argc, Value *args);
Value glow_lock_release(int argc, Value *args);
void glow_lock_destroy(GlowLock *l);         /* called by the GC */
/* TCP connections (stdlib.c). */
static inline int is_tcp(Value v) { return GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_TCP; }
Value glow_tcp_start_tls(int argc, Value *args);
Value glow_tcp_send(int argc, Value *args);
Value glow_tcp_recv(int argc, Value *args);
Value glow_tcp_close(int argc, Value *args);
void glow_tcp_destroy(GlowTcp *t);           /* called by the GC */
/* Typed buffers (buffer.c). */
#define AS_BUFFER(v) ((GlowBuffer*)(uintptr_t)((v) & MASK_PAYLOAD))
static inline int is_buffer(Value v) { return GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_BUFFER; }
const char *glow_buffer_dtype_name(BufferDtype t);
int glow_buffer_dtype_find(const char *s, size_t n);
double glow_half_to_double(uint16_t h);
int glow_buffer_pos(const GlowBuffer *b, Value idx, int64_t *i);
void glow_buffer_index_error(const GlowBuffer *b, Value idx);
Value glow_buffer_at(const GlowBuffer *b, int64_t i);
int glow_buffer_put(GlowBuffer *b, int64_t i, Value v);
void glow_buffer_value_error(const GlowBuffer *b, Value v);
Value glow_buffer_slice(int argc, Value *args);
Value glow_buffer_fill(int argc, Value *args);
Value glow_buffer_copy_from(int argc, Value *args);
Value glow_buffer_to_list(int argc, Value *args);
Value glow_buffer_sum(const GlowBuffer *b);
Value glow_buffer_extreme(const GlowBuffer *b, int want);
int glow_buffer_has(const GlowBuffer *b, double d);
int glow_buffer_dtype_size(BufferDtype t);
int glow_buffer_dtype_arg(int argc, Value *args, const char *fn);
Value glow_buffer_copy(BufferDtype dtype, int64_t count, const void *data);
BufferMemory *glow_buffer_memory(const GlowBuffer *b);
int glow_buffer_memory_exists(void);
void glow_buffer_memory_keep(BufferMemory *m);
void glow_buffer_memory_drop(BufferMemory *m);
void glow_buffer_free(GlowBuffer *b);        /* called by the GC */
Value glow_buffer_view(BufferMemory *m, void *data, int64_t count, BufferDtype dtype, int readonly);
Value glow_buffer_of_mapping(void *data, size_t bytes, struct MappedFile *mapped, BufferDtype dtype);
void glow_unmap_file(void *data, struct MappedFile *m);
void glow_buffer_init(void);
void glow_excel_init(void);
/* An index or a whole-number argument, and its errors (vm.c). */
int index_value(Value v, int64_t *out);
void index_error(const char *what, int64_t i, int64_t size);
Value glow_set_new(void);
int glow_set_add(Value s, Value x);          /* 0 (with an error) for an item a set cannot hold */
int glow_set_has(Value s, Value x);
int glow_set_size(Value s);
int glow_set_eq(Value a, Value b);
Value glow_set_op(Value a, Value b, char op); /* '|' union, '&' intersection, '-' difference, '^' symmetric */
Value glow_set_to_list(Value s);
/* Can < order a and b? (numbers with numbers, text with text, lists with lists) */
int glow_values_comparable(Value a, Value b);
/* Calls and functions with a ...rest parameter (see PACK_REST in vm.c). */
int glow_pack_rest(FuncEntry *fe, Value *args, int argc);
Value glow_call_value(Value fn, int argc, Value *args);
Value glow_call_method_fe(FuncEntry *fe, Value self, int nargs, Value *args);
/* Generators (vm.c). glow_gen_resume runs g's body to its next `yield` and
   returns the value; *done is set instead when the body has finished (or
   raised, with has_exception set). */
int glow_is_generator(Value v);
Value glow_gen_resume(Generator *g, int *done);
/* close(): run a paused generator's finally blocks (see vm.c). */
Value glow_gen_close(Generator *g);
Value glow_native_gen_close(int argc, Value *args);   /* g.close() */
int glow_gen_needs_close(Generator *g);
void glow_gen_run_pending(void);
void glow_gen_close_all(void);
/* gc.c: generators paused inside a try, and the unreachable ones of them
   waiting for their finally to run. */
void gc_gen_register(Generator *g);
void gc_gen_pending_add(Generator *g);
Generator *gc_gen_pending_peek(void);
void gc_gen_pending_pop(void);
void gc_gen_for_each_registered(void (*fn)(Generator *));
/* Can k be a dict key: text, a number or true/false? */
static inline int glow_is_dict_key(Value k) {
    int t = GET_TYPE(k);
    return t == VAL_STRING || t == VAL_INT || t == VAL_FLOAT || t == VAL_BOOL ||
           (t == VAL_OBJECT && (k & MASK_PAYLOAD) && GET_OBJ_TYPE(k) == OBJ_BIGINT);
}
/* The key text of a value: text is the string itself, num (an int) or owned,
   which the caller frees. */
typedef struct { const char *text; size_t len; uint32_t hash; char num[GLOW_INT_TEXT]; char *owned; } DictKey;
int glow_dict_key(Value k, DictKey *out);
Value glow_dict_missing(Value d, Value key);
NativeFuncPtr glow_dict_method(Value key);
int glow_dict_store(Dict *d, Value k, Value v);
int glow_arity_error(const char *name, int given, int params);
Value native_tensor_shape(int argc, Value *args);
Value glow_get_property(Value o, const char *n, Instruction *pc, int *missing);
Value glow_property_error(Value o, const char *n);
int global_slot_declared(int slot);
void global_declare_type(int slot, GlowType t);
GlowType global_declared_type(int slot);
/* For "did you mean ...?" in error messages: the candidate closest to word,
   or NULL when none is close enough. */
const char *glow_closest(const char *word, const char *const *cands, int n);
/* The built-in method (or, for a dict, key) of v nearest to name, or NULL. */
const char *glow_suggest_method(Value v, const char *name);
void glow_profile_begin(void);
void glow_profile_report(void);
int glow_energy_begin(void);
int glow_energy_report(void);
/* Called by call_stack_push and call_stack_pop while profiling (stdlib.c). */
void glow_prof_enter(struct FuncEntry *fe, int depth);
void glow_prof_leave(struct FuncEntry *fe, int depth);
Value native_len(int argc, Value *args);
Value native_str(int argc, Value *args);
/* type of a call str(x) whose result goes to OP_JOIN_TEXT: that writes a small
   int itself, so the built-in str need not make a text of it first. */
enum { CALL_FOR_JOIN = 1 };
static inline Value glow_call_native_at(const Instruction *pc, NativeFunc *nf, int argc, Value *args) {
    if (pc && pc->type == CALL_FOR_JOIN && argc == 1 && IS_INT(args[0]) && nf->func == native_str) return args[0];
    return glow_call_native(nf, argc, args);
}
FuncEntry *glow_class_method(Class *k, const char *name);
Value native_int(int argc, Value *args);
Value math_sqrt(int argc, Value *args);
Value math_floor(int argc, Value *args);
Value math_sin(int argc, Value *args);
Value math_cos(int argc, Value *args);
Value math_tan(int argc, Value *args);
Value math_exp(int argc, Value *args);
Value math_log(int argc, Value *args);
Value math_ceil(int argc, Value *args);
Value math_round(int argc, Value *args);
Value core_abs(int argc, Value *args);
Value core_float(int argc, Value *args);
Value core_ord(int argc, Value *args);
Value core_chr(int argc, Value *args);
Value core_min(int argc, Value *args);
Value core_max(int argc, Value *args);
Value list_pop(List *l);
void list_insert(List *l, int idx, Value val);
void list_remove(List *l, int idx);
int list_contains(List *l, Value val);
void list_sort(List *l);
void list_reverse(List *l);
Value value_string_copy(const char *s);
Value value_string_alloc(size_t len, char **chars);   /* *chars is NULL, and an error raised, without memory for it */
void glow_no_memory(void);
Value value_string_copy_len(const char *s, size_t len);
/* A new flat string with the text of string s, which is left as it was
   (a rope is not flattened). */
Value value_string_copy_of(Value s);
/* Strings are UTF-8; lengths, indexes and positions seen by programs count
   characters (code points). A byte that is not part of a valid UTF-8
   sequence counts as one character, so no input is lost. */
size_t glow_utf8_put(char *out, int32_t c);   /* writes c (1 to 4 bytes); returns how many */
size_t glow_utf8_step(const char *s, size_t i, size_t n);
const char *glow_find_bytes(const char *p, const char *end, const char *needle, size_t m);
int64_t glow_text_find(Value s, Value sub, size_t from);
size_t glow_utf8_count(const char *s, size_t n, int *stray);
int64_t glow_str_len(Value v);
size_t glow_str_byte_offset(Value v, int64_t char_index);
int64_t glow_str_char_index(Value v, size_t byte_offset);
int glow_str_has_stray(Value v);
int glow_utf8_ok(const unsigned char *p, size_t n);   /* websocket.c: RFC 3629, the whole text */
Value glow_str_flat_ascii(Value v);
Value glow_str_counted_ascii(Value v);
void glow_str_mark_ascii(Value v);
Value glow_str_char_at(Value v, int64_t char_index);
Value value_char(const char *s, size_t len);
Value rope_new(Value left, Value right);
Value glow_string_concat(Value a, Value b);
#define JOIN_TEXT_MAX 16
Value glow_join_text(const Value *v, int n);   /* 2 to JOIN_TEXT_MAX pieces */
const char* rope_flatten(Value v);
Class* class_new(const char *name, Class *parent);
Value class_get_method(Class *c, const char *name);
Value class_init_method(Class *k);
Instance* instance_new(Class *c);
Value instance_get(Instance *inst, const char *name);
void instance_set(Instance *inst, const char *name, Value val);
int instance_field(Instance *inst, const char *name);
void instance_set_cached(Instance *inst, const char *n, Value v, Instruction *pc);
Trait* trait_new(const char *name);
Value bound_method_new(Value inst, FuncEntry *fe);
Value bound_native_method_new(Value inst, NativeFuncPtr native_m);
/* Core library (corelib.c): built-in list/string/dict methods and globals. */
NativeFuncPtr glow_builtin_method(Value v, const char *name);
/* The kind of a string, list or dict in an instruction's cache[2]: its type
   number, which is too small to be an address. */
#define METHOD_KIND(v) ((void*)(uintptr_t)GET_TYPE(v))
NativeFuncPtr glow_method_lookup(Value v, const char *name, struct Instruction *pc, Value *member);
int glow_is_builtin_method_name(const char *name);
void glow_corelib_init(void);
void glow_datetime_init(void);
Value glow_os_format_time(int argc, Value *args);
void glow_websocket_init(void);
int glow_is_socket(Value v);   /* an int that is an open socket, not a file */
/* Workers for lib/parallel.glow (worker.c). */
void glow_worker_init(void);
/* process module (process.c): run and talk to other programs. */
void glow_process_init(void);
/* The result of an allocation, which has to succeed: without memory the
   program stops here instead of writing to a bad address. */
static inline void *glow_must(void *p) {
    if (!p) { fputs("Fatal: out of memory\n", stderr); abort(); }
    return p;
}

static inline int glow_text_has_nul(Value v) {
    return GET_TYPE(v) == VAL_STRING && (v & MASK_PAYLOAD) && memchr(AS_STRING(v), 0, rope_length(v));
}
int glow_check_os_text(Value v, const char *fn);
void glow_fswatch_register(Dict *fs);   /* fs.watch, fs.changes, fs.unwatch (fswatch.c) */
/* ffi module (ffi.c): call functions in C libraries. */
void glow_ffi_init(void);
Value native_func_new(const char *name, NativeFuncPtr ptr);
Value native_func_new_data(const char *name, NativeFuncPtr ptr, void *data, void (*finalize)(void *data));
/* The current row of a SQLite statement as a dict (stdlib.c). */
Value glow_sqlite_row(void *stmt);
const char *intern_string(const char *s);
/* Full path of the running glowlang executable, written to out
   (NUL-terminated). Returns its length, or -1 when it is not known. */
int glow_self_exe_path(char *out, size_t outsz);
const char *intern_find(const char *s, size_t len, uint32_t h);
void glow_key_hash_init(void);
uint32_t glow_key_hash(const char *s, size_t len);
void intern_table_init(void);
void intern_cleanup(void);
void lexer_cleanup(void);
void var_table_init(void);
int global_get_slot(const char *name);
int global_find_slot(const char *name);
void global_mark_declared(int slot);
int global_is_declared(const char *name);
char *value_to_new_cstring(Value v);
Value value_to_string_value(Value v);
void var_set(const char *name, Value val);
Value var_get(const char *name);
void glow_scripting_init(void);
void glow_set_script_args(const char *script, int n, char **argv);
void func_table_init(void);
FuncEntry* func_table_add(const char *name);
FuncEntry* func_get(const char *name);
void std_init(void);
void std_cleanup(void);
void print_value(Value v);
/* glowlang package: modules packed into the program, and the module file
   `use path` would load from importer. */
void glow_embed_module(const char *name, const char *data, size_t len);
FILE *glow_find_module(const char *path, const char *importer, const char **found);
void format_double(char *buf, size_t n, double d);
double val_to_double(Value v);
extern const char *compiling_file;

/* Slots GlowVM.funcs starts with; it doubles when half full. */
#define FUNC_TABLE_INITIAL 1024
/* spawn raises an error once an interpreter has this many threads. A thread
   counts from when it first runs, so a burst of spawns can make more. */
#define GLOW_MAX_THREADS 128
/* Spawns waiting for a thread to pick them up. */
#define MAX_PENDING_SPAWNS 1024

/* Compiled regular expressions one interpreter keeps by pattern (regex.c). */
#define GLOW_REGEX_CACHE 64
struct GlowRegex;
typedef struct { char *pattern; struct GlowRegex *re; } GlowRegexSlot;
struct Worker;
/* What the compiler learned from an interpreter's code, which code it
   compiles later depends on (compiler.c): the names assigned to, the
   definitions calls with name = value arguments resolve to, the methods. */
struct NamedDef;
typedef struct {
    const char **assigned; int assigned_cap, assigned_count;
    struct NamedDef *defs; int def_count, def_cap, unit_start;
    int *def_index;   /* 2 * def_cap slots by name: the place of its newest in defs plus 1, or 0 */
    const char **methods; int method_count, method_cap;
} GlowCompiled;
typedef struct { const char *str; uint32_t hash; } InternSlot;
typedef struct {
    InternSlot *slots;
    uint32_t cap, count;
} GlowInterns;

/* What one interpreter owns: its global names, functions and classes, the
   caches that hold its heap's values, its GIL and its threads. Threads made
   by spawn share their parent's; each reaches it through the thread-local
   glow_vm. */
#define GLOW_NUMBER_KEYS 1024
typedef struct GlowVM {
    GlobalTable globals;
    unsigned char *declared;     /* declared[slot]: the global was assigned or defined */
    unsigned char *declared_type;  /* declared_type[slot]: its GlowType from `let x: int`, 0 for none */
    int declared_cap;
    /* Functions, methods and lambdas by name hash (open addressing, func_cap
       slots, a power of two). Each entry is its own allocation, so pointers to
       it in frames, bound methods and compiled code stay valid as it grows. */
    FuncEntry **funcs;
    int func_cap, func_count;
    FuncEntry main_fe;           /* the program's top level */
    Class *last_class;           /* the class or trait being defined */
    Trait *last_trait;
    /* Bumped whenever a class or trait gains a method, which invalidates
       every class's cached init method. */
    unsigned method_epoch;
    GlowCompiled compiled;
    /* OP_CONST_STRING's frozen strings, by the interned char* of the
       literal: open addressing, const_cap a power of two. */
    const char **const_keys;
    Value *const_vals;
    uint32_t const_cap, const_len;
    Value ascii_chars[128];      /* value_char's shared texts, 0 until first used */
    Value gen_exit;              /* what a closed generator raises inside */
    GlowInterns interns;
    struct Worker *worker;       /* the worker this interpreter is, or NULL (worker.c) */
    GlowBuffer *fill_part;       /* the part of a buffer it writes for parallel.fill, or NULL */
    uint64_t rng[4];             /* random(): xoshiro256** state (corelib.c) */
    int rng_seeded;
    int64_t nested_scopes;       /* runs of functions that defined nested ones (OP_LAMBDA) */
    GlowRegexSlot regex_cache[GLOW_REGEX_CACHE];
    /* The GIL (vm.c explains the hand-over). waiters is read at every poll
       without the mutex, so C code uses GLOW_LOAD_RELAXED / GLOW_STORE_RELAXED
       on it, and compiled code embeds its address. */
    struct {
        pthread_mutex_t mutex;
        pthread_cond_t freed;        /* the lock became free */
        pthread_cond_t taken;        /* someone took the lock */
        pthread_cond_t ran;          /* runs went up while a monitor was idle */
        int locked, waiting, waiters;
        int idle;                    /* `whenever` monitors waiting for ran */
        unsigned long switches;      /* how many times the lock was taken */
        unsigned long runs;          /* the same without monitors taking it to check their condition */
    } gil;
    struct {
        /* Every thread's stacks, which the GC scans; guarded by mutex. A
           list, so that no thread can be left out: the GC would free what
           it is using. */
        pthread_mutex_t mutex;
        ThreadStack *stacks;
        int count;
        /* Spawned threads still running, for threads.join_all(). */
        pthread_mutex_t done_mutex;
        pthread_cond_t done;
        int alive;
        /* Arguments of spawns no thread has copied onto its VM stack yet:
           GC roots until then. Guarded by the GIL. */
        ThreadData *pending[MAX_PENDING_SPAWNS];
        int pending_count;
    } threads;
    /* Threads whose spawned function returned, waiting to run the next. */
    struct {
        pthread_mutex_t mutex;
        pthread_cond_t ready;
        ThreadData *queue[MAX_PENDING_SPAWNS];
        int queue_len, idle;
    } pool;
    Value number_keys[GLOW_NUMBER_KEYS];   /* glow_number_key's shared texts, 0 until first used */
} GlowVM;
extern THREAD_LOCAL GlowVM *glow_vm;
/* A dict keeps a number under its text. For a small whole number that is one
   shared text, the same object as its literal and with its hash in it, so
   d[7] writes no digits and hashes nothing. Any other value comes back as it is. */
Value glow_number_key_new(int64_t n);
static inline Value glow_number_key(Value k) {
    if (GET_TYPE(k) != VAL_INT || (uint64_t)AS_INT(k) >= GLOW_NUMBER_KEYS) return k;
    Value shared = glow_vm->number_keys[AS_INT(k)];
    return shared ? shared : glow_number_key_new(AS_INT(k));
}
/* A new interpreter's GlowVM, for a worker (worker.c). */
GlowVM *glow_vm_new(void);
/* Frees what glow_vm owns outside its heap: its globals, functions,
   compiled code, interned strings, caches and this thread's stacks. Its
   heap's objects must be done with (collected, or freed by gc_heap_free). */
void glow_vm_free_tables(void);
/* Frees a GlowVM from glow_vm_new once no thread uses it. */
void glow_vm_free(GlowVM *vm);

/* Method Specialization Helpers */
TypeSignature compute_signature(Value *regs, int count);
void* func_get_specialization(FuncEntry *fe, TypeSignature sig);
void func_add_specialization(FuncEntry *fe, TypeSignature sig, void *code, size_t size);

typedef struct {
    int line;
    char *message;
} GlowError;

extern GlowError *glow_errors;
extern int glow_error_count;
extern THREAD_LOCAL int glow_quiet_errors;
void glow_clear_errors(void);
void glow_add_error(int line, const char *msg);
void lexer_block_reset(void);
int glow_main(int argc, char **argv);

typedef struct yy_buffer_state *YY_BUFFER_STATE;
extern YY_BUFFER_STATE yy_scan_string(const char * str);
extern void yy_delete_buffer(YY_BUFFER_STATE buffer);
extern YY_BUFFER_STATE get_current_buffer(void);
extern void yy_switch_to_buffer(YY_BUFFER_STATE buffer);

#endif
