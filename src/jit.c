#include "jit.h"
#include "opt.h"
#include <math.h>
#ifndef _WIN32
#include <sys/mman.h>
#else
#include <windows.h>
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_PRIVATE 0
#define MAP_ANONYMOUS 0
#define MAP_FAILED NULL
static void* mmap(void *addr, size_t length, int prot, int flags, int fd, size_t offset) {
    (void)addr; (void)prot; (void)flags; (void)fd; (void)offset;
    return VirtualAlloc(NULL, length, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}
static int mprotect(void *addr, size_t len, int prot) {
    DWORD oldProtect;
    DWORD newProtect = PAGE_READONLY;
    if ((prot & PROT_READ) && (prot & PROT_EXEC)) newProtect = PAGE_EXECUTE_READ;
    else if ((prot & PROT_READ) && (prot & PROT_WRITE)) newProtect = PAGE_READWRITE;
    BOOL res = VirtualProtect(addr, len, newProtect, &oldProtect);
    if (res && (prot & PROT_EXEC)) {
        FlushInstructionCache(GetCurrentProcess(), addr, len);
    }
    return res ? 0 : -1;
}
static int munmap(void *addr, size_t length) {
    (void)length;
    return VirtualFree(addr, 0, MEM_RELEASE) ? 0 : -1;
}
#endif

#if defined(_WIN32) || defined(__CYGWIN__)
#define GLOW_JIT_WIN64 1
#else
#define GLOW_JIT_SYSV 1
#endif

/* JIT helper function declarations */
extern Value jit_val_lt(Value a, Value b);
extern Value jit_val_gt(Value a, Value b);
extern Value jit_val_lte(Value a, Value b);
extern Value jit_val_gte(Value a, Value b);
extern Value jit_val_eq(Value a, Value b);
extern Value jit_val_neq(Value a, Value b);

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

extern FuncEntry* func_get(const char *name);

typedef struct {
    uint8_t *code; size_t size; size_t capacity;
    int broken;                /* a branch did not reach (ARM64) */
    uint8_t *cold; uint32_t ncold, cold_cap;   /* what emit_cold took out */
    uint32_t slow[24]; int nslow;              /* jumps to a call's slow way, while it is being written */
} JITBuffer;

#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
/* GLOW_JIT_DEBUG=1: report every function compiled, on stderr.
   GLOW_JIT_DUMP=<dir>: also write its machine code to <dir>/<name>.<tier>.bin
   (for `objdump -D -b binary -m i386:x86-64` or `-m aarch64`). */
/* Does the code tail-call a function with a ...rest parameter? Compiled
   tail calls jump straight to the helper, which leaves such calls to the
   interpreter, so the function stays interpreted. (The optimizer makes no
   such tail calls; this covers a function redefined after the caller.) */
static int jit_tail_calls_rest(const Bytecode *bc) {
    for (int i = 0; i < bc->count; i++) {
        const Instruction *p = &bc->code[i];
        if (p->op == OP_TAIL_CALL && p->ptr) {
            FuncEntry *t = func_get((const char*)p->ptr);
            if (t && t->rest_param) return 1;
        }
    }
    return 0;
}

/* Does pc, in the code of a nested function, call by name one that may need
   captured variables too? */
static int jit_calls_nested(const Bytecode *bc, const Instruction *pc, const FuncEntry *target) {
    return bc->captures && pc->op != OP_CALL_VALUE && pc->ptr && (!target || target->nested);
}

/* The runtime helper for a binary bitwise instruction or a // b. */
static uintptr_t jit_bitop_fn(int op) {
    switch (op) {
        case OP_BITAND: return (uintptr_t)jit_bitand_helper;
        case OP_BITOR:  return (uintptr_t)jit_bitor_helper;
        case OP_BITXOR: return (uintptr_t)jit_bitxor_helper;
        case OP_SHL:    return (uintptr_t)jit_shl_helper;
        case OP_FLOORDIV: return (uintptr_t)jit_floordiv_helper;
        default:        return (uintptr_t)jit_shr_helper;
    }
}

/* GLOW_JIT_DUMP: a folder to write every compiled function into (read by
   glow_jit_init). */
static const char *jit_dump_dir = NULL;

static void jit_debug_compiled(Bytecode *bc, FuncEntry *fe, const char *tier, const void *code, size_t bytes) {
    const char *dump_dir = jit_dump_dir;
    if (!glow_jit_debug && !dump_dir) return;
    if (!fe) fe = bc->owner;
    const char *name = (fe && fe->name) ? fe->name : "script";
    if (glow_jit_debug) fprintf(stderr, "[jit] %s: %s (%zu bytes)\n", tier, name, bytes);
    if (dump_dir && code) {
        char path[1024];
        int n = snprintf(path, sizeof path, "%s/%s.%s.bin", dump_dir, name, tier);
        if (n < 0 || (size_t)n >= sizeof path) return;
        for (char *p = path + strlen(dump_dir) + 1; *p; p++) if (*p == ':' || *p == '/' || *p == '\\') *p = '_';
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(code, 1, bytes, f); fclose(f); }
    }
}
/* ... and every function the JIT declines, with the reason. */
extern const char *op_names[];
static void jit_debug_skipped(Bytecode *bc, FuncEntry *fe, const char *why, int op) {
    if (!glow_jit_debug) return;
    if (!fe) fe = bc->owner;
    const char *name = (fe && fe->name) ? fe->name : "<script>";
    if (op >= 0) fprintf(stderr, "[jit] skipped: %s (%s %s)\n", name, why, op < 256 ? op_names[op] : "?");
    else fprintf(stderr, "[jit] skipped: %s (%s)\n", name, why);
}

/* ---- Compare and branch in one ----
   `while i < n:` compiles to a comparison into a temporary register and a
   jump on it. When the comparison is the only way to reach the jump and the
   boolean is dead after it, the pair compiles to cmp + jcc, without making
   the boolean at all. */

/* Instructions some jump can land on (instruction 0 counts: a tail call
   jumps back to the start). The caller frees the array. */
/* Does instruction i index with a string literal loaded by the instruction
   just before it (with nothing jumping in between)? The key register then
   holds that literal's shared string. */
static int jit_const_key(const Instruction *pc, int i, const unsigned char *targets, int key_reg) {
    if (i < 1 || !targets || targets[i]) return 0;
    return pc[-1].op == OP_CONST_STRING && pc[-1].r0 == key_reg && pc[-1].ptr;
}
/* What compiled code needs to look such a key up in a dict by itself: the
   shared string, its hash, and whether a dict without it gives none (the name
   of a built-in method gives the method, see glow_dict_missing). */
typedef struct { Value key; uint32_t hash; int none; } ConstKey;
static ConstKey jit_const_key_of(const Instruction *pc) {
    Value key = jit_const_string((const char*)pc[-1].ptr);
    return (ConstKey){ key, glow_string_key_hash(key), !glow_is_builtin_method_name((const char*)pc[-1].ptr) };
}

/* The types compiled code handles; the helper does float16. */
static const BufferDtype jit_dtypes[] = { BUF_FLOAT32, BUF_INT32, BUF_UINT8, BUF_INT8 };

/* Instruction i calls the value the instruction before it loaded from a
   global. If that global holds a built-in function right now, returns that
   value, else 0. */
static Value jit_builtin_callee(const Instruction *pc, int i, const unsigned char *targets) {
    if (pc->op != OP_CALL_VALUE || pc->is_method) return 0;
    if (i < 1 || !targets || targets[i]) return 0;
    if (pc[-1].op != OP_LOAD_VAR || pc[-1].r0 != pc->r1) return 0;
    if (pc[-1].arg < 0 || pc[-1].arg >= glow_vm->globals.count) return 0;
    Value fn = glow_vm->globals.values[pc[-1].arg];
    if (GET_TYPE(fn) != VAL_OBJECT || !(fn & MASK_PAYLOAD) || GET_OBJ_TYPE(fn) != OBJ_NATIVE_FUNC) return 0;
    return fn;
}

/* The same for the built-in len with one argument. The JIT then emits: "still
   that very value, and the argument is a list, a buffer, a text counted
   before, a dict or a set -> its size", with the ordinary call for the rest. */
static Value jit_len_callee(const Instruction *pc, int i, const unsigned char *targets) {
    Value fn = jit_builtin_callee(pc, i, targets);
    if (!fn || pc->arg != 1 || AS_NATIVE_FUNC(fn)->func != native_len) return 0;
    /* The code compares against this object's address, so it must never be
       freed (and its address reused) while the code lives. */
    static THREAD_LOCAL Value rooted = 0;
    if (rooted != fn) { gc_register_constant_root(fn); rooted = fn; }
    return fn;
}

static unsigned char *jit_jump_targets(const Bytecode *bc) {
    unsigned char *t = calloc((size_t)bc->count + 1, 1);
    if (!t) return NULL;
    t[0] = 1;
    for (int k = 0; k < bc->count; k++) {
        int a = glow_jump_target(&bc->code[k]);
        if (a >= 0 && a <= bc->count) t[a] = 1;
    }
    return t;
}

/* ---- Buffers looked at once per loop ----
   Where a buffer's numbers are, how many and of what type never changes, so a
   loop that indexes a buffer in a register it does not write needs to look
   only once. Code before the loop puts the buffer's data and count in a slot
   of the frame, or a count of 0 when the register holds anything but a buffer
   of the type the interpreter saw there. Inside the loop an index below that
   count needs no other check; every other access goes the ordinary way.
   Only for loops without a loop inside, where nearly all the time is spent. */
#define JIT_LOOP_SLOTS 4
#define LOOP_COPY_ROOM(n) ((n) * 400 + 16384)
#define LOOP_COPY_JUMPS(n) ((n) * 3 + 1)

static int jit_text_loop(const Instruction *p) {
    return p->op == OP_ITER_NEXT && !p->type && p->cache[0].val == VAL_STRING;
}

typedef struct { int head, reg, slot, put; BufferDtype type; } JitLoopBuffer;   /* put: the loop writes to it */
typedef struct {
    size_t copy_room, extra_jumps;
    int nslots, nfills;       /* slots the frame needs; fills used */
    JitLoopBuffer *fills;     /* what to put in the slots before the loop at head */
    unsigned char *slot;      /* per instruction: 1 + the slot it can use, or 0 */
    uint32_t *fill_at;        /* per instruction: the code that fills the slots before it, or 0 */
    int *end;                 /* per instruction: the last one of the innermost loop that starts there, or 0 */
    uint32_t *again;          /* per instruction: where the ordinary code of a loop with a fast copy starts a next round, or 0 */
} JitLoops;

/* The register whose value instruction i finds in reg: the one a move in the
   same straight run of code copied there, or reg. */
static int jit_moved_from(const Bytecode *bc, const unsigned char *targets, int i, int reg) {
    while (i > 0 && !targets[i]) {
        const Instruction *p = &bc->code[--i];
        if (op_may_write(p, reg)) return p->op == OP_MOVE ? p->r1 : p->op == OP_LOAD_LOCAL ? p->arg : reg;
    }
    return reg;
}

static void jit_loops_free(JitLoops *l) { free(l->fills); free(l->slot); free(l->fill_at); free(l->end); free(l->again); }

static JitLoops jit_find_loops(const Bytecode *bc) {
    JitLoops l = {0};
    size_t n = (size_t)bc->count + 1;
    int *last = calloc(n, sizeof(int));   /* per instruction: the last jump back to it, or 0 */
    unsigned char *targets = jit_jump_targets(bc);
    l.fills = calloc(n, sizeof(*l.fills)); l.slot = calloc(n, 1); l.fill_at = calloc(n, sizeof(uint32_t)); l.end = calloc(n, sizeof(int)); l.again = calloc(n, sizeof(uint32_t));
    if (!last || !targets || !l.fills || !l.slot || !l.fill_at || !l.end || !l.again) { free(last); free(targets); jit_loops_free(&l); return (JitLoops){0}; }
    for (int k = 1; k < bc->count; k++) {
        int to = glow_jump_target(&bc->code[k]);
        if (to >= 0 && to <= k) last[to] = k;
    }
    for (int head = 0; head < bc->count; head++) {
        int end = last[head], ok = end > 0, first = l.nfills;
        for (int k = head + 1; ok && k <= end; k++) if (last[k]) ok = 0;   /* a loop inside */
        for (int k = 0; ok && k < bc->count; k++) {                        /* a way in that skips the head */
            int to = glow_jump_target(&bc->code[k]);
            if ((k < head || k > end) && to > head && to <= end) ok = 0;
        }
        if (ok) {
            size_t count = (size_t)(end - head + 1);
            l.end[head] = end;
            l.copy_room += LOOP_COPY_ROOM(count);
            if (jit_text_loop(&bc->code[head])) {
                l.copy_room += LOOP_COPY_ROOM(count);
                l.extra_jumps += LOOP_COPY_JUMPS(count);
            }
        }
        for (int i = head; ok && i <= end; i++) {
            const Instruction *p = &bc->code[i];
            if ((p->op != OP_INDEX && p->op != OP_STORE_INDEX) || !p->type) continue;
            int reg = jit_moved_from(bc, targets, i, p->op == OP_INDEX ? p->r1 : p->r0), known = 0, f = first;
            while (f < l.nfills && (l.fills[f].reg != reg || 1 + l.fills[f].type != p->type)) f++;
            if (f == l.nfills) {
                for (int k = 0; k < 4 && f - first < JIT_LOOP_SLOTS; k++) known |= p->type == 1 + jit_dtypes[k];
                for (int k = head; known && k <= end; k++) known = !op_may_write(&bc->code[k], reg);
                if (!known) continue;
                l.fills[l.nfills++] = (JitLoopBuffer){ head, reg, f - first, 0, p->type - 1 };
            }
            l.fills[f].put |= p->op == OP_STORE_INDEX;
            l.slot[i] = (unsigned char)(1 + f - first);
            if (l.nslots < 1 + f - first) l.nslots = 1 + f - first;
        }
    }
    free(last); free(targets);
    return l;
}

/* Where a jump at code offset from to instruction i goes: into a loop through
   the code that fills its slots, back to its start past that code, or into
   its fast copy when it has just left that. */
static uint32_t jit_jump_to(const JitLoops *l, const uint32_t *offsets, int i, uint32_t from) {
    if (!l->fill_at || !l->fill_at[i]) return offsets[i];
    return from < offsets[i] ? l->fill_at[i] : l->again[i] ? l->again[i] : offsets[i];
}

/* Does the conditional jump at i test what the instruction before it made,
   and is that always a bool? Not when something else can jump to i. */
static int jit_tests_bool(const Bytecode *bc, int i, const unsigned char *targets) {
    if (!targets || i == 0 || targets[i] || bc->code[i - 1].r0 != bc->code[i].r0) return 0;
    switch (bc->code[i - 1].op) {
        case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ: case OP_NOT:
        case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            return 1;
        default:
            return 0;
    }
}

/* Does == or != at i have a bool or none on its right, going by the
   instruction before it? Only a hint, for which checks to compile: `none` is a
   global like any other, and a jump may land on i. */
static int jit_bits_right(const Bytecode *bc, int i) {
    const Instruction *p = &bc->code[i];
    if (i < 1 || p[-1].r0 != p->r2 || (p->op != OP_EQ && p->op != OP_EQ_INT && p->op != OP_NEQ)) return 0;
    if (p[-1].op == OP_CONST_BOOL) return 1;
    if (p[-1].op != OP_LOAD_VAR || bc->captures) return 0;
    Value v = glow_vm->globals.values[p[-1].arg];
    return v == value_none() || (v & ~(Value)1) == value_bool(0);
}

/* How many bytes of a text compiled code compares by itself. */
#define TEXT_CMP_INLINE 8
/* The text on the right of the comparison at i, when it always is the literal
   loaded just before; else NULL. The literal is never freed. */
static const GCString *jit_text_right(const Bytecode *bc, int i, const unsigned char *targets) {
    const Instruction *p = &bc->code[i];
    if (!targets || i < 1 || targets[i] || p[-1].op != OP_CONST_STRING || p[-1].r0 != p->r2 || p->r1 == p->r2) return NULL;
    return (const GCString*)(uintptr_t)(jit_const_string((const char*)p[-1].ptr) & MASK_PAYLOAD);
}

/* Is op, of the comparisons that compiled code does itself, == or !=? */
static int jit_is_equality(int op) { return op == OP_EQ || op == OP_EQ_INT || op == OP_NEQ; }

/* The constant on the right of instruction i, when it always is the whole
   number loaded just before and fits in an instruction shifted up 16 bits;
   else NULL. */
static const Instruction *jit_small_right(const Bytecode *bc, int i, const unsigned char *targets) {
    const Instruction *p = &bc->code[i];
    if (!targets || i < 1 || targets[i] || p[-1].op != OP_CONST_INT || p[-1].r0 != p->r2 || p->r1 == p->r2) return NULL;
    return p[-1].arg >= -32768 && p[-1].arg <= 32767 ? p - 1 : NULL;
}

/* Is the constant loaded at i read by nothing but instruction i + 1, which
   has it inside its own code (jit_small_right) and loads it first where it
   needs the register after all? */
static int jit_const_unstored(const Bytecode *bc, int i, const unsigned char *targets) {
    if (i + 1 >= bc->count || !jit_small_right(bc, i + 1, targets)) return 0;
    const Instruction *p = &bc->code[i + 1];
    switch (p->op) {
        case OP_ADD: case OP_SUB: case OP_ADD_INT: case OP_SUB_INT:
        case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
        case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            return p->r0 == p->r2 || bc_reg_dead_from(bc, i + 2, p->r2);
        default: return 0;
    }
}

/* Instruction i compares into pc->r0; can it fuse with the jump after it?
   Returns the jump's sense (0: jump if false, 1: jump if true) or -1. */
static int jit_fusable_branch(const Bytecode *bc, int i, const unsigned char *targets) {
    if (!targets || i + 1 >= bc->count) return -1;
    const Instruction *c = &bc->code[i], *j = &bc->code[i + 1];
    if (j->op != OP_JUMP_IF_FALSE && j->op != OP_JUMP_IF_TRUE) return -1;
    if (j->r0 != c->r0 || targets[i + 1]) return -1;
    if (j->arg <= i + 1 || j->arg > bc->count) return -1;   /* forward jumps only (no GIL poll) */
    if (!bc_reg_dead_from(bc, i + 2, c->r0) || !bc_reg_dead_from(bc, j->arg, c->r0)) return -1;
    return j->op == OP_JUMP_IF_TRUE;
}

#define LOOP_CALLEE 64   /* longer functions are never written into a loop (jit_loops.h) */

/* The method that this call (an OP_CALL_METHOD) found the last time it ran,
   when compiled code can call it directly for objects of that class: the call
   site keeps the class's number, never used again for another class, and the
   method. NULL when it has not run yet, or for any other kind of method. */
static FuncEntry *jit_method_target(const Instruction *pc) {
    if (pc->op != OP_CALL_METHOD || !pc->is_method || !pc->cache[0].key || (uintptr_t)pc->cache[0].key > INT32_MAX) return NULL;
    FuncEntry *fe = (FuncEntry *)pc->cache[0].val;
    return fe && fe->body && !fe->rest_param && !fe->body->captures && pc->arg <= fe->param_count && fe->param_count < 16 ? fe : NULL;
}

/* What an OP_CALL_METHOD without a direct call goes through:
   jit_call_builtin_method, which is quicker for the built-in methods of
   strings, lists and dicts, or jit_call_method_helper, which knows every kind.
   NULL when the call has not run yet: the code then chooses by the receiver. */
static const void *jit_method_helper(const Instruction *pc) {
    void *none = (void*)-1, *kind = pc->cache[2].key;
    if (pc->cache[0].key != none || (kind != none && (uintptr_t)kind > 0xFFFF) || (pc->ptr && strcmp((const char*)pc->ptr, "type") == 0))
        return (const void*)jit_call_method_helper;
    return kind != none ? (const void*)jit_call_builtin_method : NULL;
}

/* Both tiers make the same code, unless something it depends on has changed in
   between: an instruction's kind (the interpreter turns LT into LT_INT), the
   type of buffer it has seen, a function or method it calls, a global being
   declared, or the global that a call or an == looks at. This is all of that in one number. 0 when the tiers always
   differ: they call the function itself another way (x86_direct_cell, a64_direct_cell). */
static uint64_t jit_code_inputs(const Bytecode *bc) {
    uint64_t h = 1469598103934665603ULL;
#define MIX(x) (h = (h ^ (uint64_t)(x)) * 1099511628211ULL, h ^= h >> 29)
    for (int i = 0; i < bc->count; i++) {
        const Instruction *p = &bc->code[i];
        MIX(p->op); MIX(p->type);
        switch (p->op) {
            case OP_CALL_SELF_FAST: return 0;
            case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET: {
                int next = i + 1 < bc->count ? (int)p[1].op : -1;
                MIX(global_slot_declared(p->arg));
                if ((next == OP_CALL_VALUE || next == OP_EQ || next == OP_EQ_INT || next == OP_NEQ) &&
                    p->arg >= 0 && p->arg < glow_vm->globals.count) MIX(glow_vm->globals.values[p->arg]);
                break;
            }
            case OP_CALL: case OP_TAIL_CALL: case OP_CALL_METHOD: {
                const FuncEntry *t = p->op == OP_CALL_METHOD ? jit_method_target(p) : p->ptr ? func_get((const char *)p->ptr) : NULL;
                MIX((uintptr_t)t);
                if (t && p->op == OP_CALL_METHOD) MIX((uintptr_t)p->cache[0].key);
                if (p->op == OP_CALL_METHOD) MIX((uintptr_t)jit_method_helper(p));
                if (t && t->body && t->body->count <= LOOP_CALLEE)   /* may be written into a loop */
                    for (int k = 0; k < t->body->count; k++) { MIX(t->body->code[k].op); MIX(t->body->code[k].type); }
                if (t) { MIX((uintptr_t)t->body); MIX(t->param_count * 4 + (t->rest_param ? 2 : 0) + (t->nested ? 1 : 0)); }
                break;
            }
            case OP_GET_PROPERTY: MIX(p->cache[1].val > 0); break;
            default: break;
        }
    }
#undef MIX
    return h | 1;
}

/* The optimizing tier takes over the baseline code when compiling again would
   make the same. */
static int jit_keep_baseline(Bytecode *bc, FuncEntry *fe) {
    if (!bc->baseline_jit_code || !bc->jit_inputs || bc->jit_inputs != jit_code_inputs(bc)) return 0;
    bc->jit_code = bc->baseline_jit_code; bc->jit_size = bc->baseline_jit_size;
    bc->baseline_jit_code = NULL; bc->baseline_jit_size = 0;
    if (glow_jit_debug) fprintf(stderr, "[jit] kept: %s\n", fe && fe->name ? fe->name : "script");
    return 1;
}

#endif

static void jit_emit_byte(JITBuffer *buf, uint8_t b) {
    if (buf->size < buf->capacity) buf->code[buf->size++] = b;
}
static void jit_emit_u32(JITBuffer *buf, uint32_t v) {
    if (buf->size + 4 <= buf->capacity) { memcpy(buf->code + buf->size, &v, 4); buf->size += 4; }
}
static void jit_emit_u64(JITBuffer *buf, uint64_t v) {
    if (buf->size + 8 <= buf->capacity) { memcpy(buf->code + buf->size, &v, 8); buf->size += 8; }
}

/*
 * NOTE: The machine-code emitter below targets the System V AMD64 ABI
 * (integer args in RDI, RSI, RDX, RCX, R8, R9; RSI/RDI caller-saved).
 * Windows x64 uses a different calling convention (Microsoft x64 ABI:
 * integer args in RCX, RDX, R8, R9; 32-byte shadow space; RSI/RDI and
 * XMM6-15 callee-saved). Running this SysV-targeted code under the
 * Microsoft x64 ABI corrupts argument passing / callee-saved registers,
 * causing access violations in JIT-compiled function calls. Until a
 * dedicated Windows x64 ABI backend is implemented, exclude Windows so it
 * uses the proven interpreter fallback (same path as macOS arm64). This
 * mirrors the existing idiom in stdlib.c. Linux/macOS x86-64 are
 * unaffected and keep the full JIT.
 */
/* The registers of fe's variables that are not parameters: they start as none
   in every call. Those above *end are temporaries, written before they are
   read, and cleared only so that the collector finds no old values there. */
static void jit_variables(const Bytecode *bc, const FuncEntry *fe, int *start, int *end) {
    *start = fe && fe->body ? fe->body->preserved_locals : 0;
    *end = fe && fe->reg_floor < bc->local_count ? fe->reg_floor : bc->local_count;
    if (*end < *start) *end = *start;
}

#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
/* Is this list.push(v), or append or add: one item put at the end of a list? */
static int jit_is_list_append(Instruction *pc) {
    const char *n = (const char*)pc->ptr;
    return pc->op == OP_CALL_METHOD && pc->arg == 1 && n &&
           (strcmp(n, "push") == 0 || strcmp(n, "append") == 0 || strcmp(n, "add") == 0);
}
#define APPEND_VALUE(pc) ((pc)->r2 + ((pc)->is_method ? 1 : 0))

/* Can instruction pc (an OP_CALL of the function target) be a direct call?
   The helper copes with too many arguments, and stays the path for those, and
   for nested functions, which need their closure (jit_enter). */
static int jit_direct_target(const Instruction *pc, const FuncEntry *target) {
    return pc->op == OP_CALL && !pc->is_method && target && target->body && !target->rest_param && !target->body->captures &&
           pc->arg <= target->param_count && target->param_count <= 16;
}

/* Offsets into JitThreadState (glowlang.h). */
#define JTS_STACK 0
#define JTS_TOP 8
#define JTS_SIZE 16
#define JTS_FRAMES_LEN 24
#define JTS_FRAMES 32
#define JTS_EXC 40
#define JTS_MACHINE 48
#define JTS_MACHINE_EARLY 56
#define JTS_HALF 64
#define JTS_CLOSURE 72

/* Is instruction i a call of a value that can be a function? A global that
   holds something else right now, such as a built-in or a blueprint, is not. */
static int jit_calls_function(const Bytecode *bc, int i) {
    const Instruction *p = &bc->code[i];
    if (p->op != OP_CALL_VALUE || p->is_method || p->arg > 16) return 0;
    if (i < 1 || p[-1].op != OP_LOAD_VAR || p[-1].r0 != p->r1) return 1;
    if (p[-1].arg < 0 || p[-1].arg >= glow_vm->globals.count) return 0;
    Value v = glow_vm->globals.values[p[-1].arg];
    if (GET_TYPE(v) != VAL_OBJECT || !(v & MASK_PAYLOAD)) return 0;
    return GET_OBJ_TYPE(v) == OBJ_CLOSURE || (GET_OBJ_TYPE(v) == OBJ_BOUND_METHOD && AS_BOUND_METHOD(v)->method);
}

/* A call of a parent's method, super.m(args). It is compiled as the built-in
   __glow_super(Parent, "m", self, args...), so self and the arguments lie side by side. */
typedef struct {
    FuncEntry *fe;       /* the method */
    Value parent;        /* the class that the first argument must be */
    Instruction call;    /* the call of the method itself, marked as OP_CALL_VALUE: self is its first argument */
} JitSuper;

/* The last instruction before i that writes register r, or NULL. */
static const Instruction *jit_writer_before(const Bytecode *bc, int i, int r) {
    while (--i >= 0) {
        OpTouch t;
        op_touch(&bc->code[i], &t);
        if (t.w == r) return &bc->code[i];
    }
    return NULL;
}

/* Is instruction i such a call that can be a direct one? The code checks that
   the parent is still the same class; the methods of a class never change. */
static int jit_super_target(const Bytecode *bc, int i, JitSuper *s) {
    const Instruction *p = &bc->code[i];
    if (p->op != OP_CALL || !p->ptr || p->arg < 3 || strcmp((const char *)p->ptr, "__glow_super") != 0) return 0;
    const Instruction *parent = jit_writer_before(bc, i, p->r2), *name = jit_writer_before(bc, i, p->r2 + 1);
    if (!parent || parent->op != OP_LOAD_VAR || parent->arg < 0 || parent->arg >= glow_vm->globals.count || !name || name->op != OP_CONST_STRING) return 0;
    s->parent = glow_vm->globals.values[parent->arg];
    if (GET_TYPE(s->parent) != VAL_OBJECT || !(s->parent & MASK_PAYLOAD) || GET_OBJ_TYPE(s->parent) != OBJ_CLASS) return 0;
    s->fe = glow_class_method(AS_CLASS(s->parent), (const char *)name->ptr);
    s->call = *p;
    s->call.op = OP_CALL_VALUE; s->call.r2 += 2; s->call.arg -= 2;
    return s->fe && s->fe->body && !s->fe->rest_param && !s->fe->body->captures && s->call.arg <= s->fe->param_count + 1 && s->fe->param_count < 16;
}

/* Does this code make direct calls, so that its frame needs the thread
   state? Self-calls count only at function entry (in OSR code they are side
   exits). */
static int jit_wants_state(const Bytecode *bc, const FuncEntry *fe, int osr_mode) {
    for (int k = 0; k < bc->count; k++) {
        const Instruction *p = &bc->code[k];
        if (p->op == OP_CALL_SELF_FAST && fe && fe->body && !osr_mode) return 1;
        if (p->op == OP_CALL && p->ptr && jit_direct_target(p, func_get((const char*)p->ptr))) return 1;
        JitSuper super;
        if (jit_method_target(p) || jit_calls_function(bc, k) || jit_super_target(bc, k, &super)) return 1;
    }
    return 0;
}

/* A function often begins with its simple case, such as
   `when n < 2: return n`. A caller that sees the case can take the result
   without making the call. */
typedef struct {
    int op;        /* the comparison, one of OP_LT_INT ... OP_EQ_INT, or OP_NEQ */
    int tested;    /* of this parameter, which must hold an int */
    int with;      /* with this number (16 bits) */
    int param;     /* returns this parameter, or -1 for `number` */
    int number;
} JitSimpleCase;

/* Does the call pc of fe have a simple case that needs no call? Only when
   all the arguments are given. A method has its object before them. Not looked
   for in a call of a parent's method (jit_super_target). */
static int jit_simple_case(const Instruction *pc, const FuncEntry *fe, JitSimpleCase *c) {
    const Bytecode *body = fe->body;
    if (!body || body->captures || body->exception_count || fe->rest_param || pc->op == OP_CALL_VALUE || pc->arg != fe->param_count || body->count < 5) return 0;
    const Instruction *p = body->code;
    int params = fe->param_count + (pc->op == OP_CALL_METHOD);
    if (p[0].op != OP_CONST_INT || p[0].r0 < params || p[0].arg < -32768 || p[0].arg > 32767) return 0;
    if (p[1].r1 >= params || p[1].r2 != p[0].r0 || p[1].r0 < params) return 0;
    switch (p[1].op) {
        case OP_LT: case OP_LT_INT: c->op = OP_LT_INT; break;
        case OP_GT: case OP_GT_INT: c->op = OP_GT_INT; break;
        case OP_LTE: case OP_LTE_INT: c->op = OP_LTE_INT; break;
        case OP_GTE: case OP_GTE_INT: c->op = OP_GTE_INT; break;
        case OP_EQ: case OP_EQ_INT: c->op = OP_EQ_INT; break;
        case OP_NEQ: c->op = OP_NEQ; break;
        default: return 0;
    }
    if (p[2].op != OP_JUMP_IF_FALSE || p[2].r0 != p[1].r0) return 0;
    c->tested = p[1].r1; c->with = p[0].arg;
    if (p[3].op == OP_RETURN && p[3].r0 < params) { c->param = p[3].r0; return 1; }
    if (p[3].op != OP_CONST_INT || p[4].op != OP_RETURN || p[4].r0 != p[3].r0) return 0;
    c->param = -1; c->number = p[3].arg;
    return 1;
}

/* A jump to an instruction, patched once the code is laid out. */
typedef struct { int instr_idx; uint32_t patch_pos; } JitJump;
#define JIT_PAST_LOOP(i) (-2 - (i))   /* as the target of a jump: instruction i itself, not what comes before a loop there; its own inverse */

/* The instruction that loads the function which the OP_CALL_VALUE at i calls, or NULL. */
static const Instruction *jit_callee_load(const Bytecode *bc, int i) {
    int j = i - 1;
    while (j >= 0 && !op_may_write(&bc->code[j], bc->code[i].r1)) j--;
    return j >= 0 && (bc->code[j].op == OP_MOVE || bc->code[j].op == OP_LOAD_VAR) ? &bc->code[j] : NULL;
}

#include "jit_loops.h"

/* Making the fast copies takes longer than a short loop runs. So the first
   code of a function only counts the rounds of its loops, and after this many
   it is compiled again, with the copies. */
#ifndef LOOP_HOT_ROUNDS   /* a build for testing may want them at once */
#define LOOP_HOT_ROUNDS 10000
#endif

/* Check the iterator's original text, even if its variable has since changed. */
static uint64_t jit_ascii_iterator(Value v) {
    if (GET_TYPE(v) != VAL_OBJECT || !(v & MASK_PAYLOAD) || GET_OBJ_TYPE(v) != OBJ_ITERATOR) return 0;
    Value text = ((Iterator *)(uintptr_t)(v & MASK_PAYLOAD))->iterable;
    return GET_TYPE(text) == VAL_STRING && (text & MASK_PAYLOAD) && GET_OBJ_TYPE(text) == OBJ_STRING &&
           glow_str_flat_ascii(text) != 0;
}

/* Notes the function that each call of a variable in bc calls now, for the
   fast copies. Only a guess: a copy checks it. */
static void jit_note_callees(Bytecode *bc, const Value *regs) {
    for (int i = 0; i < bc->count; i++) {
        Instruction *p = &bc->code[i];
        if (p->op != OP_CALL_VALUE || p->is_method) continue;
        const Instruction *from = jit_callee_load(bc, i);
        Value f = !from ? value_none() : from->op == OP_MOVE ? regs[from->r1] :
                  from->arg >= 0 && from->arg < glow_vm->globals.count ? glow_vm->globals.values[from->arg] : value_none();
        FuncEntry *fe = NULL;
        int named = 0;
        if (GET_TYPE(f) == VAL_OBJECT && (f & MASK_PAYLOAD)) {
            if (GET_OBJ_TYPE(f) == OBJ_CLOSURE && AS_CLOSURE(f)->body) {
                fe = AS_CLOSURE(f)->body->owner;
                if (fe && fe->body != AS_CLOSURE(f)->body) fe = NULL;   /* an earlier definition */
            } else if (GET_OBJ_TYPE(f) == OBJ_BOUND_METHOD) {
                BoundMethod *b = AS_BOUND_METHOD(f);
                named = b->instance == value_none() && !b->native_method;
                if (named) fe = b->method;
            }
        }
        p->cache[0].val = (intptr_t)fe;
        p->cache_next = (unsigned char)named;
    }
}

/* Compiled code calls this when the rounds are used up, and then goes on in
   the interpreter, which enters the new code at the end of the round. */
static void jit_loops_hot(Bytecode *bc, const Value *regs, Instruction *head) {
    bc->loop_rounds = LOOP_HOT_ROUNDS;
    if (bc->loops_hot) {   /* the old code was called again, by code that goes straight to it */
        if (!bc->jit_code && !bc->baseline_jit_code) jit_compile_baseline(bc);
        return;
    }
    void *code[] = { bc->jit_code, bc->baseline_jit_code, bc->osr_code };
    size_t size[] = { bc->jit_size, bc->baseline_jit_size, bc->osr_code_size };
    for (int k = 0; k < 3; k++) {
        struct OldCode *o = code[k] ? malloc(sizeof(*o)) : NULL;
        if (!o) continue;
        *o = (struct OldCode){ bc->old_code, code[k], size[k] };
        bc->old_code = o;
    }
    free(bc->baseline_jit_offsets); free(bc->osr_entries);
    bc->jit_code = bc->baseline_jit_code = bc->osr_code = NULL;   /* direct_entry stays: old code calls it unchecked */
    bc->baseline_jit_offsets = NULL; bc->osr_entries = NULL;
    bc->jit_tier = JIT_TIER_INTERP;
    bc->loops_hot = 1;
    if (head->op == OP_ITER_NEXT && !head->type && jit_ascii_iterator(regs[head->r1]))
        head->cache[0].val = VAL_STRING;
    jit_note_callees(bc, regs);
    bc->loop_floats = malloc((size_t)bc->local_count + 1);
    for (int r = 0; bc->loop_floats && r < bc->local_count; r++) bc->loop_floats[r] = IS_FLOAT_BITS(regs[r]) ? 1 : GET_TYPE(regs[r]) == VAL_STRING ? 2 : GET_TYPE(regs[r]) == VAL_DICT ? 3 : 0;
    bc->loop_iterations = GLOW_OSR_THRESHOLD;
}

/* Drops the loops that cannot get a fast copy from loops. Are there others,
   whose rounds the code must count? */
static int jit_counts_rounds(Bytecode *bc, const JitLoops *loops, const unsigned char *targets) {
    int some = 0;
    for (int i = 0; !bc->loops_hot && loops->end && i < bc->count; i++) {
        if (loops->end[i] && !loop_possible(bc, targets, i, loops->end[i])) loops->end[i] = 0;
        some |= loops->end[i];
    }
    if (some && !bc->loop_rounds) bc->loop_rounds = LOOP_HOT_ROUNDS;
    return some != 0;
}

static int jit_has_loop(const Bytecode *bc) {
    for (int k = 0; k < bc->count; k++) {
        OpCode op = bc->code[k].op;
        if ((op == OP_JUMP || op == OP_JUMP_IF_FALSE || op == OP_JUMP_IF_TRUE) && bc->code[k].arg <= k) return 1;
    }
    return 0;
}

/* Must the rounds of the function's loops still be counted? Only the code of
   the function itself can do that, not a version for some types of arguments. */
static int jit_waits_for_rounds(Bytecode *bc) {
    if (bc->loops_hot || !jit_has_loop(bc)) return 0;
    JitLoops loops = jit_find_loops(bc);
    unsigned char *targets = jit_jump_targets(bc);
    int waits = jit_counts_rounds(bc, &loops, targets);
    free(targets); jit_loops_free(&loops);
    return waits;
}
#endif

#if defined(__x86_64__) || defined(_M_X64)
static void emit_mov_rax_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xb8); jit_emit_u64(buf, imm);
}

static void emit_mov_rcx_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xb9); jit_emit_u64(buf, imm);
}

static void emit_mov_rdx_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xba); jit_emit_u64(buf, imm);
}

#ifndef GLOW_JIT_WIN64   /* System V argument registers */
static void emit_mov_rdi_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xbf); jit_emit_u64(buf, imm);
}

static void emit_mov_rsi_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xbe); jit_emit_u64(buf, imm);
}
#endif

static void emit_mov_r10_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xba); jit_emit_u64(buf, imm);
}

static void emit_mov_r11_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xbb); jit_emit_u64(buf, imm);
}

static void emit_mov_r8_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xb8); jit_emit_u64(buf, imm);
}

static void emit_mov_r9_imm64(JITBuffer *buf, uint64_t imm) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xb9); jit_emit_u64(buf, imm);
}

static void emit_load_cpu_regs(JITBuffer *buf) { (void)buf; }
static void emit_save_cpu_regs(JITBuffer *buf) { (void)buf; }

/* Set for the function being compiled when it has a loop: its prologue
   then pins constants that every int operation needs in callee-saved
   registers (r15 = the int tag, r14 = the 48-bit payload mask, rbx = the
   bool tag), so helper calls keep them. A function without a loop loads
   them where they are used instead: that is cheaper than the three loads
   on every call to, say, a small recursive function. */
static THREAD_LOCAL int x86_pins = 0;

static void emit_or_rax_int_tag(JITBuffer *buf) {
    if (x86_pins) {
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x09); jit_emit_byte(buf, 0xf8); // or rax, r15
    } else {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xba); jit_emit_u64(buf, MASK_NAN); // mov rdx, int tag
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x09); jit_emit_byte(buf, 0xd0);    // or rax, rdx
    }
}

static void emit_or_rax_bool_tag(JITBuffer *buf) {
    if (x86_pins) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x09); jit_emit_byte(buf, 0xd8); // or rax, rbx
    } else {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xba); jit_emit_u64(buf, MASK_NAN | ((uint64_t)VAL_BOOL << 48)); // mov rdx, bool tag
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x09); jit_emit_byte(buf, 0xd0);    // or rax, rdx
    }
}

/* Set for the code being compiled when it makes direct calls (to itself or
   to other compiled functions): its frame then keeps the thread's
   JitThreadState pointer in a slot at [rbp - JIT_STATE_SLOT], filled on
   entry. */
static THREAD_LOCAL int x86_direct = 0;
/* Where a self-call goes. The code being emitted gets its direct entry at
   its very end (x86_has_entry), so a self-call is emitted with its target
   blank and recorded in x86_self_calls for emit_direct_entry to fill in.
   x86_direct_cell, when set, is a memory cell holding the entry to call
   instead: baseline code calls through the function's cell, so that it
   moves to the optimizing tier's code once that exists. */
static THREAD_LOCAL int x86_has_entry = 0;
static THREAD_LOCAL void **x86_direct_cell = NULL;
#define X86_MAX_SELF_CALLS 64
static THREAD_LOCAL uint32_t x86_self_calls[X86_MAX_SELF_CALLS];
static THREAD_LOCAL int x86_self_call_count = 0;
#ifdef GLOW_JIT_WIN64
#define JIT_STATE_SLOT 64   /* above the shadow space and the 5th/6th argument slots */
#else
#define JIT_STATE_SLOT 48
#endif
/* The slots of JitLoops lie below the state slot: data at [rbp + this], count after it. */
static THREAD_LOCAL int x86_loop_slots = 0;
#define X86_LOOP_SLOT(k) ((uint8_t)(0x100 - JIT_STATE_SLOT - 16 * ((k) + 1)))
_Static_assert(JIT_STATE_SLOT + 16 * JIT_LOOP_SLOTS <= 128, "a slot's displacement is one byte");
/* The part of the prologue that saves registers and makes the frame; every
   entry into a function's code builds this same frame, so one epilogue
   serves them all. Only code with loops uses rbx, r14 and r15 (x86_pins);
   without them their room stays, so every slot keeps its place. */
#define X86_UNSAVED (x86_pins ? 0 : 24)
static void emit_frame_push(JITBuffer *buf) {
    jit_emit_byte(buf, 0x55); // push rbp
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xe5); // mov rbp, rsp
    if (x86_pins) jit_emit_byte(buf, 0x53); // push rbx
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x56); // push rsi
    jit_emit_byte(buf, 0x57); // push rdi
#endif
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x54); // push r12
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x55); // push r13
    if (x86_pins) {
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x56); // push r14
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x57); // push r15
    }
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xec); jit_emit_byte(buf, (uint8_t)(0x38 + 16 * x86_loop_slots + X86_UNSAVED)); // sub rsp, 56 (32 shadow space + two argument slots + the state slot, reserved once) and the loop slots
#else
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xec); jit_emit_byte(buf, (uint8_t)(0x08 + 16 * x86_loop_slots + X86_UNSAVED)); // sub rsp, 8 (keep 16-byte aligned; the state slot) and the loop slots
#endif
}

static void emit_pins(JITBuffer *buf) {
    if (!x86_pins) return;
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xbf); jit_emit_u64(buf, MASK_NAN);                             // mov r15, int tag
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xbe); jit_emit_u64(buf, MASK_PAYLOAD);                         // mov r14, payload mask
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xbb); jit_emit_u64(buf, MASK_NAN | ((uint64_t)VAL_BOOL << 48)); // mov rbx, bool tag
}

static void emit_call_rax(JITBuffer *buf);
static void emit_prologue(JITBuffer *buf) {
    emit_frame_push(buf);
#ifdef GLOW_JIT_WIN64
    // R12 = regs (from RCX)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xcc); // mov r12, rcx
    // R13 = pc_idx (from RDX)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd5); // mov r13, rdx
#else
    // R12 = regs (from RDI)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xfc); // mov r12, rdi
    // R13 = pc_idx (from RSI)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xf5); // mov r13, rsi
#endif
    if (x86_direct) {
        emit_mov_rax_imm64(buf, (uintptr_t)jit_thread_state);
        emit_call_rax(buf);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x45); jit_emit_byte(buf, (uint8_t)(0x100 - JIT_STATE_SLOT)); // mov [rbp - slot], rax
    }
    /* See x86_pins. Every entry into compiled code, OSR stubs included,
       comes through here or through emit_direct_entry. */
    emit_pins(buf);
    emit_load_cpu_regs(buf);
}

static void emit_mov_reg_rax(JITBuffer *buf, int reg);
static void emit_zero_registers(JITBuffer *buf, int start, int end) {
    if (start >= end) return;
    emit_mov_rax_imm64(buf, value_none());
    /* rep stosq is slow to start: on every call, recursive functions of 26,
       51 and 111 locals ran faster with plain stores (40%, 34%, 6%), one
       of 211 locals slower. */
    if (end - start <= 128) {
        int i = start;
        if (end - start >= 4) {   /* two at a time */
            jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x6e); jit_emit_byte(buf, 0xc0); // movq xmm0, rax
            jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x6c); jit_emit_byte(buf, 0xc0); // punpcklqdq xmm0, xmm0
            for (; i + 1 < end; i += 2) {
                jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x11); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, (uint32_t)(i * 8)); // movups [r12 + i*8], xmm0
            }
        }
        for (; i < end; i++) emit_mov_reg_rax(buf, i);
        return;
    }
    /* lea rdi, [r12 + start*8]; mov ecx, end-start; rep stosq. rdi and rcx
       are free here (rdi is saved by the prologue on Win64). */
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0xbc); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, (uint32_t)(start * 8));
    jit_emit_byte(buf, 0xb9); jit_emit_u32(buf, (uint32_t)(end - start));
    jit_emit_byte(buf, 0xf3); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xab);
}

static void emit_pop_frame(JITBuffer *buf) {
    emit_load_cpu_regs(buf);
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xc4); jit_emit_byte(buf, (uint8_t)(0x38 + 16 * x86_loop_slots + X86_UNSAVED)); // add rsp, 56 + the loop slots
#else
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xc4); jit_emit_byte(buf, (uint8_t)(0x08 + 16 * x86_loop_slots + X86_UNSAVED)); // add rsp, 8 + the loop slots
#endif
    if (x86_pins) {
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x5f); // pop r15
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x5e); // pop r14
    }
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x5d); // pop r13
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x5c); // pop r12
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x5f); // pop rdi
    jit_emit_byte(buf, 0x5e); // pop rsi
#endif
    if (x86_pins) jit_emit_byte(buf, 0x5b); // pop rbx
    jit_emit_byte(buf, 0x5d); // pop rbp
}

static void emit_epilogue(JITBuffer *buf) {
    emit_pop_frame(buf);
    jit_emit_byte(buf, 0xc3);
}

static void emit_call_rax(JITBuffer *buf) {
    emit_save_cpu_regs(buf);
    // Shadow space is pre-reserved in prologue on Win64, so just call directly
    jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0xd0); // call rax
    emit_load_cpu_regs(buf);
}

/* Leave compiled code and resume the interpreter at instruction `i`. All
   live state is already in the register file, so this is just a return of
   the deopt sentinel with the resume index stored through r13. */
static void emit_side_exit(JITBuffer *buf, int i) {
    emit_mov_rax_imm64(buf, (uint64_t)i);
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x45); jit_emit_byte(buf, 0x00); // mov [r13], eax
    emit_mov_rax_imm64(buf, VAL_DEOPT_SENTINEL);
    emit_epilogue(buf);
}

/* Code that rarely runs, such as side exits and the slow way of a call, goes
   behind the function, so that the usual way runs straight through. It is
   written in place and then taken out again: everything from `start` on. The
   n rel32 fields in `jumps` lead to it, and it goes on at `back` (0: it does
   not). Only code whose own jumps stay inside it can be moved. */
typedef struct { uint32_t len, njumps, back; } X86Cold;   /* then the jumps, then the code */
static void emit_cold(JITBuffer *buf, uint32_t start, const uint32_t *jumps, int n, uint32_t back) {
    X86Cold c = { (uint32_t)buf->size - start, (uint32_t)n, back };
    uint32_t need = (uint32_t)sizeof c + c.njumps * 4 + c.len;
    if (buf->ncold + need > buf->cold_cap) {
        uint32_t cap = (buf->ncold + need) * 2 + 2048;
        uint8_t *more = realloc(buf->cold, cap);
        if (!more) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
        buf->cold = more; buf->cold_cap = cap;
    }
    uint8_t *to = buf->cold + buf->ncold;
    memcpy(to, &c, sizeof c);
    memcpy(to + sizeof c, jumps, c.njumps * 4);
    memcpy(to + sizeof c + c.njumps * 4, buf->code + start, c.len);
    buf->ncold += need;
    buf->size = start;
}

/* Puts all of it behind the code. Returns 0 when there is no room. */
static int emit_cold_code(JITBuffer *buf) {
    for (uint32_t at = 0; at < buf->ncold; ) {
        X86Cold c;
        memcpy(&c, buf->cold + at, sizeof c);
        at += (uint32_t)sizeof c;
        if (buf->size + c.len + 64 >= buf->capacity) return 0;
        for (uint32_t k = 0; k < c.njumps; k++, at += 4) {
            uint32_t jump;
            memcpy(&jump, buf->cold + at, 4);
            uint32_t rel = (uint32_t)buf->size - (jump + 4);
            memcpy(buf->code + jump, &rel, 4);
        }
        memcpy(buf->code + buf->size, buf->cold + at, c.len);
        buf->size += c.len; at += c.len;
        if (c.back) { jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, c.back - ((uint32_t)buf->size + 4)); }
    }
    free(buf->cold); buf->cold = NULL;
    return buf->size + 64 < buf->capacity;
}

/* Leaves for the interpreter at instruction i when the flags say so:
   cc is JE or JNE. */
enum { JE = 0x84, JNE = 0x85 };
static void emit_side_exit_if(JITBuffer *buf, unsigned char cc, int i) {
    if (buf->nslow) {   /* inside code that is itself taken out */
        jit_emit_byte(buf, (uint8_t)((cc ^ 1) - 0x10));    // skip it
        uint32_t pos = buf->size; jit_emit_byte(buf, 0);
        emit_side_exit(buf, i);
        if (pos < buf->size) buf->code[pos] = (uint8_t)(buf->size - (pos + 1));
        return;
    }
    jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, cc);
    uint32_t at = buf->size; jit_emit_u32(buf, 0);
    emit_side_exit(buf, i);
    emit_cold(buf, at + 4, &at, 1, 0);
}

extern int jit_exception_pending(void);

/* After a call into the runtime: if it raised, exit to the interpreter at
   this instruction, which sees the pending exception and unwinds properly. */
static void emit_exception_check(JITBuffer *buf, int i) {
    emit_mov_rax_imm64(buf, (uintptr_t)jit_exception_pending);
    emit_call_rax(buf);
    jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc0);   // test eax, eax
    emit_side_exit_if(buf, JNE, i);
}

/* After a runtime call helper: the deopt sentinel means the helper declined
   the call without doing anything, so let the interpreter run this
   instruction. */
/* Exit to the interpreter at instruction i when rax holds `bits`. */
static void emit_deopt_if_rax_eq(JITBuffer *buf, uint64_t bits, int i) {
    emit_mov_rcx_imm64(buf, bits);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8); // cmp rax, rcx
    emit_side_exit_if(buf, JE, i);
}

static void emit_deopt_check(JITBuffer *buf, int i) {
    emit_deopt_if_rax_eq(buf, VAL_DEOPT_SENTINEL, i);
}

extern Value jit_call_helper_name(const char *name, int argc, Value *args, Instruction *pc);

/* At loop back-edges: hand the GIL to a waiting thread, if any. */
static void emit_gil_poll(JITBuffer *buf) {
    emit_mov_rax_imm64(buf, (uintptr_t)&glow_vm->gil.waiters);
    jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0x38); jit_emit_byte(buf, 0x00); // cmp dword [rax], 0
    jit_emit_byte(buf, 0x74);                                                     // je skip
    uint32_t pos = buf->size; jit_emit_byte(buf, 0);
    emit_mov_rax_imm64(buf, (uintptr_t)glow_gil_yield);
    emit_call_rax(buf);
    if (pos < buf->size) buf->code[pos] = (uint8_t)(buf->size - (pos + 1));
}

/* Code size budget: generous per-instruction bound plus room for OSR stubs. */
static size_t jit_buffer_size(const Bytecode *bc, const JitLoops *l) {
    size_t sz = (size_t)bc->count * 320 + 16384;
    /* An index operation has a path for lists, one for buffers and one for a
       buffer of the loop, which is looked at before it. */
    for (int k = 0; k < bc->count; k++) if (bc->code[k].op == OP_INDEX || bc->code[k].op == OP_STORE_INDEX) sz += 640; else if (bc->code[k].op == OP_GET_PROPERTY) sz += 192;   /* one for objects and one for dicts */
    sz += l->copy_room;
    return (sz + 65535) & ~(size_t)65535;
}

static void emit_mov_rax_reg(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}
static void emit_mov_reg_rax(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}
static void emit_mov_rcx_reg(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x8c); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}
static void emit_mov_rdx_reg(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x94); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}
#ifndef GLOW_JIT_WIN64
static void emit_mov_rdi_reg(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0xbc); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}
static void emit_mov_rsi_reg(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0xb4); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}
#endif
static void emit_mov_r8_reg(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}

/* ABI Abstraction Helpers for C Function Calls */
static void emit_mov_arg1_imm64(JITBuffer *buf, uint64_t imm) {
#ifdef GLOW_JIT_WIN64
    emit_mov_rcx_imm64(buf, imm);
#else
    emit_mov_rdi_imm64(buf, imm);
#endif
}
static void emit_mov_arg1_reg(JITBuffer *buf, int reg) {
#ifdef GLOW_JIT_WIN64
    emit_mov_rcx_reg(buf, reg);
#else
    emit_mov_rdi_reg(buf, reg);
#endif
}
static void emit_mov_arg1_r10(JITBuffer *buf) {
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd1); // mov rcx, r10
#else
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd7); // mov rdi, r10
#endif
}

static void emit_mov_arg2_imm64(JITBuffer *buf, uint64_t imm) {
#ifdef GLOW_JIT_WIN64
    emit_mov_rdx_imm64(buf, imm);
#else
    emit_mov_rsi_imm64(buf, imm);
#endif
}
static void emit_mov_arg2_reg(JITBuffer *buf, int reg) {
#ifdef GLOW_JIT_WIN64
    emit_mov_rdx_reg(buf, reg);
#else
    emit_mov_rsi_reg(buf, reg);
#endif
}
static void emit_mov_arg2_r10(JITBuffer *buf) {
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd2); // mov rdx, r10
#else
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd6); // mov rsi, r10
#endif
}

static void emit_mov_arg3_imm64(JITBuffer *buf, uint64_t imm) {
#ifdef GLOW_JIT_WIN64
    emit_mov_r8_imm64(buf, imm);
#else
    emit_mov_rdx_imm64(buf, imm);
#endif
}
static void emit_mov_arg3_reg(JITBuffer *buf, int reg) {
#ifdef GLOW_JIT_WIN64
    emit_mov_r8_reg(buf, reg);
#else
    emit_mov_rdx_reg(buf, reg);
#endif
}
static void emit_mov_arg3_r10(JITBuffer *buf) {
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd0); // mov r8, r10
#else
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd2); // mov rdx, r10
#endif
}

static void emit_mov_arg4_imm64(JITBuffer *buf, uint64_t imm) {
#ifdef GLOW_JIT_WIN64
    emit_mov_r9_imm64(buf, imm);
#else
    emit_mov_rcx_imm64(buf, imm);
#endif
}
static void emit_mov_arg4_r10(JITBuffer *buf) {
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd1); // mov r9, r10
#else
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd1); // mov rcx, r10
#endif
}

static void emit_mov_arg5_imm64(JITBuffer *buf, uint64_t imm) {
#ifdef GLOW_JIT_WIN64
    emit_mov_rax_imm64(buf, imm);
    // Shadow space is pre-reserved in prologue; arg5 goes to [rsp + 32]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x44); jit_emit_byte(buf, 0x24); jit_emit_byte(buf, 0x20); // mov [rsp + 32], rax
#else
    emit_mov_r8_imm64(buf, imm);
#endif
}
/* Self-recursion: jit_self_call_direct(fe, &R[r2], arg) always completes the call;
   it returns the deopt sentinel only when the call raised, and then the
   interpreter takes over at this instruction to unwind. */
static void emit_deopt_check(JITBuffer *buf, int i);
static void emit_self_call_slow(JITBuffer *buf, FuncEntry *fe, Instruction *pc, int i) {
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xe2);
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xc2); jit_emit_u32(buf, pc->r2 * 8);
    emit_mov_arg2_r10(buf);
    emit_mov_arg1_imm64(buf, (uintptr_t)fe);
    emit_mov_arg3_imm64(buf, (uint64_t)pc->arg);
    emit_mov_rax_imm64(buf, (uintptr_t)jit_self_call_direct);
    emit_call_rax(buf);
    emit_deopt_check(buf, i);
    emit_mov_reg_rax(buf, pc->r0);
}

static void emit_disp32(JITBuffer *buf, size_t off) { jit_emit_u32(buf, (uint32_t)off); }

/* The simple case of a call (jit_simple_case), before the call. Returns
   the position of the jump over the call, or 0 when there is none. */
static uint32_t emit_simple_case(JITBuffer *buf, const FuncEntry *fe, const Instruction *pc) {
    JitSimpleCase c;
    if (!jit_simple_case(pc, fe, &c)) return 0;
    uint32_t other[2];
    emit_mov_rax_reg(buf, pc->r2 + c.tested);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                           // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FF8 (int)
    other[0] = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);         // jne call
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc1);                           // mov rcx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xf9); jit_emit_u32(buf, (uint32_t)c.with << 16); // cmp rcx, with << 16
    int not_so = c.op == OP_LT_INT ? 0x8d : c.op == OP_GT_INT ? 0x8e : c.op == OP_LTE_INT ? 0x8f : c.op == OP_GTE_INT ? 0x8c : c.op == OP_NEQ ? 0x84 : 0x85;
    other[1] = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, (uint8_t)not_so); jit_emit_u32(buf, 0); // jump to the call
    if (c.param < 0) emit_mov_rax_imm64(buf, value_int(c.number));
    else if (c.param != c.tested) emit_mov_rax_reg(buf, pc->r2 + c.param);
    emit_mov_reg_rax(buf, pc->r0);
    uint32_t done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    for (int k = 0; k < 2; k++) *(uint32_t*)&buf->code[other[k] + 2] = buf->size - (other[k] + 6);
    return done;
}

/* Call what jit_method_helper names, with the arguments in place. */
static void emit_method_helper_call(JITBuffer *buf, const Instruction *pc) {
    const void *fn = jit_method_helper(pc);
    if (fn) emit_mov_rax_imm64(buf, (uintptr_t)fn);
    else {
        emit_mov_rax_reg(buf, pc->r1);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x30); // shr rax, 48
        jit_emit_byte(buf, 0x3d); jit_emit_u32(buf, 0x7ffe);                                                    // cmp eax, 0x7FFE (object)
        emit_mov_rax_imm64(buf, (uintptr_t)jit_call_method_helper);
        emit_mov_r10_imm64(buf, (uintptr_t)jit_call_builtin_method);
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x45); jit_emit_byte(buf, 0xc2); // cmovne rax, r10
    }
    emit_call_rax(buf);
}

/* A call that stays in compiled code. `self` is a function calling itself
   (OP_CALL_SELF_FAST); otherwise the callee is another function, known when
   this code is compiled, or a method (OP_CALL_METHOD): then the object must be
   of the class that the call site saw last; or a parent's method (the call of a
   JitSuper); or, with fe NULL, whatever function
   or closure the called value is (jit_calls_function). The steps are those of the helper that used to
   make the call (jit_self_call_direct or jit_call_helper), done inline: a
   fresh frame above vm_stack_top with the arguments copied in (a method runs
   where its arguments are, as in jit_call_method_helper), a call-stack entry, then a call to the callee's direct entry (emit_direct_entry).
   Afterwards the frame is dropped; if the callee left compiled code part-way,
   jit_direct_finish completes it in the interpreter.

   Whenever something is not as expected (a limit is near, the callee has
   no direct entry, it has been redefined since, or the object is of another
   class) the code jumps to the
   slow path, which the caller emits right after this returns and then hands
   to emit_slow_way: the helper call, which is also the one that raises
   errors. Returns where it starts, which is also where the fast way goes on.
   r11 = thread state, rdx = the vm_stack_top to go back to, r8 = the callee's
   entry, r10 = the new frame. */
static uint32_t emit_direct_call(JITBuffer *buf, FuncEntry *fe, Instruction *pc, Instruction *orig_pc, int i, int self) {
    Bytecode *body = fe ? fe->body : NULL;
    uint32_t simple = 0; int nslow = 0;
    int slack = self ? 4 : 16, method = pc->op == OP_CALL_METHOD, value = !fe;
    int args = value ? pc->arg : fe->param_count + (pc->op == OP_CALL_VALUE);   /* a parent's method has self as its first */
    if (method) {
        emit_mov_rax_reg(buf, pc->r1);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                           // mov rdx, rax
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfe); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FFE (object)
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16 (GCObject*)
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);    // jz slow
        jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_INSTANCE); // cmp byte [rax + type], OBJ_INSTANCE
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x80); emit_disp32(buf, offsetof(Instance, klass)); // mov rax, [rax + klass]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(Class, id)); jit_emit_u32(buf, (uint32_t)(uintptr_t)orig_pc->cache[0].key); // cmp qword [rax + id], the class
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
    }
    if (value) {   /* rdi = its function, rsi = the closure (0 for a function that is not one), rcx = its code */
        emit_mov_rax_reg(buf, pc->r1);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                           // mov rdx, rax
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfe); jit_emit_byte(buf, 0x7f);// cmp dx, 0x7FFE (object)
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16 (GCObject*)
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);    // jz slow
        jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_CLOSURE);// cmp byte [rax + type], OBJ_CLOSURE
        uint32_t other = buf->size; jit_emit_byte(buf, 0x75); jit_emit_byte(buf, 0x00);   // jne other
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x88); emit_disp32(buf, offsetof(Closure, body));// mov rcx, [rax + body]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc9);                           // test rcx, rcx
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);    // jz slow
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc6);                           // mov rsi, rax
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0xb9); emit_disp32(buf, offsetof(Bytecode, owner));// mov rdi, [rcx + owner]
        uint32_t have = buf->size; jit_emit_byte(buf, 0xeb); jit_emit_byte(buf, 0x00);   // jmp have
        buf->code[other + 1] = (uint8_t)(buf->size - (other + 2));
        jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_BOUND_METHOD);// cmp byte [rax + type], OBJ_BOUND_METHOD
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(BoundMethod, native_method)); jit_emit_byte(buf, 0x00);// cmp qword [rax + native_method], 0
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
        emit_mov_rcx_imm64(buf, value_none());
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0x88); emit_disp32(buf, offsetof(BoundMethod, instance));// cmp [rax + instance], rcx
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(BoundMethod, method));// mov rdi, [rax + method]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xff);                           // test rdi, rdi
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);    // jz slow
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x8f); emit_disp32(buf, offsetof(FuncEntry, body));// mov rcx, [rdi + body]
        jit_emit_byte(buf, 0x31); jit_emit_byte(buf, 0xf6);                                                     // xor esi, esi
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc9);                           // test rcx, rcx
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);    // jz slow
        buf->code[have + 1] = (uint8_t)(buf->size - (have + 2));
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x81); emit_disp32(buf, offsetof(Bytecode, direct_entry));// mov r8, [rcx + direct_entry]
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc0);                           // test r8, r8
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);    // jz slow (not compiled yet)
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0x8f); emit_disp32(buf, offsetof(FuncEntry, body));// cmp [rdi + body], rcx
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow (redefined)
        jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xbf); emit_disp32(buf, offsetof(FuncEntry, param_count)); jit_emit_u32(buf, (uint32_t)pc->arg);// cmp dword [rdi + param_count], the arguments
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
        jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xbf); emit_disp32(buf, offsetof(FuncEntry, rest_param)); jit_emit_byte(buf, 0x00);// cmp dword [rdi + rest_param], 0
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
    }
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x5d); jit_emit_byte(buf, (uint8_t)(0x100 - JIT_STATE_SLOT)); // mov r11, [rbp - slot]
    if (!self && !value) {
        emit_mov_r8_imm64(buf, (uintptr_t)&fe->body);
        emit_mov_rcx_imm64(buf, (uintptr_t)body);
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0x08);                           // cmp [r8], rcx
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow (redefined)
        simple = emit_simple_case(buf, fe, pc);
        emit_mov_r8_imm64(buf, (uintptr_t)&body->direct_entry);
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x00);                           // mov r8, [r8]
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc0);                           // test r8, r8
        buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);    // jz slow (not compiled yet)
    }
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x53); jit_emit_byte(buf, JTS_TOP);   // mov r10, [r11 + top]
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x12);                               // movsxd rdx, dword [r10]
    if (method) {
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xe0);                           // mov rax, r12
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x2b); jit_emit_byte(buf, 0x03);                           // sub rax, [r11] (vm_stack)
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x03); // sar rax, 3
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x05); jit_emit_u32(buf, (uint32_t)(pc->r2 + body->local_count + slack)); // add rax, frame's end
        jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd0);                                                     // cmp eax, edx
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0xc2);                           // cmovl eax, edx (the caller's frame may end later)
    } else if (value) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x81); emit_disp32(buf, offsetof(Bytecode, local_count));// movsxd rax, dword [rcx + local_count]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x44); jit_emit_byte(buf, 0x02); jit_emit_byte(buf, 0x10);// lea rax, [rdx + rax + 16]
    } else {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x82); jit_emit_u32(buf, (uint32_t)(body->local_count + slack)); // lea rax, [rdx + frame]
    }
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x88); jit_emit_u32(buf, 512);       // lea rcx, [rax + 512]
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x4b); jit_emit_byte(buf, method || value ? JTS_HALF : JTS_SIZE);  // cmp rcx, [r11 + size]
    buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x8d); jit_emit_u32(buf, 0);        // jge slow (VM stack nearly full)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, method || value ? JTS_MACHINE_EARLY : JTS_MACHINE); // cmp rsp, [r11 + machine_limit]
    buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x82); jit_emit_u32(buf, 0);        // jb slow (machine stack nearly full)
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x4b); jit_emit_byte(buf, JTS_FRAMES_LEN); // mov r9, [r11 + frames_len]
    /* There must be a caller entry to record the call site in, and room for
       one more: 1 <= length < GLOW_MAX_CALLS. */
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x09);                               // mov ecx, [r9]
    jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0xc9);                                                         // dec ecx
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xf9); jit_emit_u32(buf, GLOW_MAX_CALLS - 1);                  // cmp ecx, GLOW_MAX_CALLS - 1
    buf->slow[nslow++] = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x83); jit_emit_u32(buf, 0);        // jae slow

    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x02);                               // mov [r10], eax (vm_stack_top = frame end)
    if (method) {
        if (pc->arg < fe->param_count) emit_mov_rax_imm64(buf, value_none());
        for (int k = pc->arg; k < fe->param_count; k++) emit_mov_reg_rax(buf, pc->r2 + 1 + k);                  // arguments not given
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x94); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // lea r10, [r12 + r2*8]
    } else {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x0b);                           // mov rcx, [r11] (vm_stack)
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x14); jit_emit_byte(buf, 0xd1); // lea r10, [rcx + rdx*8]
        for (int k = 0; k < args; k++) {
            if (k < pc->arg) emit_mov_rax_reg(buf, pc->r2 + k);
            else emit_mov_rax_imm64(buf, value_none());                                                         // an argument not given
            jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x82); jit_emit_u32(buf, (uint32_t)(k * 8)); // mov [r10 + k*8], rax
        }
    }
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x01);                               // movsxd rax, dword [r9]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x04);     // shl rax, 4 (16 bytes a frame)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x03); jit_emit_byte(buf, 0x43); jit_emit_byte(buf, JTS_FRAMES); // add rax, [r11 + frames]
    if (!self) {
        emit_mov_rcx_imm64(buf, (uintptr_t)orig_pc);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xf8); // mov [rax - 8], rcx (the caller's entry: its call site)
    }
    if (value) { jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xf9); }   // mov rcx, rdi
    else emit_mov_rcx_imm64(buf, (uintptr_t)fe);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x08);                               // mov [rax], rcx (frame.fe)
    emit_mov_rcx_imm64(buf, self ? (uintptr_t)body->code : 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x08);     // mov [rax + 8], rcx (frame.pc)
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x01);                               // inc dword [r9]

    /* On Windows a called C function may write to the 32 bytes above its
       return address, and a tail call jumps into C with this return address.
       So nothing may be pushed here: rdx waits in rsi, and the closure or else
       r11 in rdi, which compiled code and C both keep there. */
#ifndef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x52);                                                                                   // push rdx
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x53);                                                         // push r11
#endif
    if (value) {   /* the closure it runs with (jit_enter); the caller's waits on the machine stack */
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x4b); jit_emit_byte(buf, JTS_CLOSURE);// mov r9, [r11 + closure]
#ifdef GLOW_JIT_WIN64
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x39); // mov rdi, [r9]
#else
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x31); jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x31);// push [r9], twice: rsp stays aligned
#endif
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x31);                           // mov [r9], rsi
    }
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd6); // mov rsi, rdx
    if (!value) { jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xdf); } // mov rdi, r11
#endif
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd0);                               // mov rax, r10 (callee's registers)
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd9);                               // mov rcx, r11 (thread state)
    if (!self) {
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0xd0);                           // call r8
    } else if (x86_direct_cell) {
        emit_mov_r8_imm64(buf, (uintptr_t)x86_direct_cell);
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x10);                           // call [r8]
    } else {
        jit_emit_byte(buf, 0xe8);                                                                               // call this code's direct entry
        x86_self_calls[x86_self_call_count++] = buf->size;
        jit_emit_u32(buf, 0);
    }
#ifdef GLOW_JIT_WIN64
    if (value) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xf9); // mov rcx, rdi (the caller's closure)
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x5c); jit_emit_byte(buf, 0x24); jit_emit_byte(buf, (uint8_t)(0x30 + 16 * x86_loop_slots)); // mov r11, [rsp + 48 + the loop slots] (the state slot)
    } else { jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xfb); } // mov r11, rdi
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xf2); // mov rdx, rsi
#else
    if (value) { jit_emit_byte(buf, 0x59); jit_emit_byte(buf, 0x59); }   // pop rcx, twice (the caller's closure)
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x5b);                                                         // pop r11
    jit_emit_byte(buf, 0x5a);                                                                                   // pop rdx
#endif
    if (value) {
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x43); jit_emit_byte(buf, JTS_CLOSURE);// mov r8, [r11 + closure]
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x08);                           // mov [r8], rcx
    }

    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x4b); jit_emit_byte(buf, JTS_FRAMES_LEN); // mov rcx, [r11 + frames_len]
    jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x09);                                                         // dec dword [rcx]
    emit_mov_rcx_imm64(buf, VAL_DEOPT_SENTINEL);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8);                               // cmp rax, rcx
    jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84);                                                         // je left
    uint32_t left = buf->size; jit_emit_u32(buf, 0);
    /* The callee left compiled code: jit_direct_finish(callee, frame, pc_idx, old_top). */
#ifdef GLOW_JIT_WIN64
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd1);                               // mov r9d, edx
    if (method) {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x94); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // lea rdx, [r12 + r2*8]
    } else {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x03);                           // mov rax, [r11] (vm_stack)
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x14); jit_emit_byte(buf, 0xd0); // lea rdx, [rax + rdx*8]
    }
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xe8);                               // mov r8, r13
#else
    jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd1);                                                         // mov ecx, edx
    if (method) {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0xb4); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // lea rsi, [r12 + r2*8]
    } else {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x33);                           // mov rsi, [r11] (vm_stack)
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x34); jit_emit_byte(buf, 0xd6); // lea rsi, [rsi + rdx*8]
    }
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xea);                               // mov rdx, r13
#endif
    if (value) {
        emit_mov_rax_reg(buf, pc->r1);
#ifdef GLOW_JIT_WIN64
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc1);                           // mov rcx, rax
#else
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc7);                           // mov rdi, rax
#endif
    } else emit_mov_arg1_imm64(buf, (uintptr_t)fe);
    emit_mov_rax_imm64(buf, (uintptr_t)jit_direct_finish);
    emit_call_rax(buf);
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x5d); jit_emit_byte(buf, (uint8_t)(0x100 - JIT_STATE_SLOT)); // mov r11, [rbp - slot]
    emit_cold(buf, left + 4, &left, 1, left + 4 + 6);   /* on after the next two instructions, 6 bytes */
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x4b); jit_emit_byte(buf, JTS_TOP);   // mov rcx, [r11 + top]
    jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x11);                                                         // mov [rcx], edx (vm_stack_top = new_base)
    /* The helpers differ here, and so does this: a self-call with an error
       pending leaves without storing a result; a call to another function
       stores it first. */
    if (!self) emit_mov_reg_rax(buf, pc->r0);
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x4b); jit_emit_byte(buf, JTS_EXC);   // mov rcx, [r11 + has_exception]
    jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0x00);                               // cmp dword [rcx], 0
    emit_side_exit_if(buf, JNE, i);
    if (self) emit_mov_reg_rax(buf, pc->r0);
    if (simple) *(uint32_t*)&buf->code[simple + 1] = buf->size - (simple + 5);
    buf->nslow = nslow;
    return buf->size;
}

/* The slow way of the call that emit_direct_call began is written: move it out. */
static void emit_slow_way(JITBuffer *buf, uint32_t start) {
    int n = buf->nslow;
    buf->nslow = 0;
    emit_cold(buf, start, buf->slow, n, start);
}

static void emit_self_call_direct(JITBuffer *buf, FuncEntry *fe, Instruction *pc, int i) {
    uint32_t simple = emit_simple_case(buf, fe, pc);
    if (!x86_direct || !x86_has_entry || !fe->body || fe->body->captures || x86_self_call_count >= X86_MAX_SELF_CALLS) {
        emit_self_call_slow(buf, fe, pc, i);
    } else {
        uint32_t done = emit_direct_call(buf, fe, pc, NULL, i, 1);
        emit_self_call_slow(buf, fe, pc, i);
        emit_slow_way(buf, done);
    }
    if (simple) *(uint32_t*)&buf->code[simple + 1] = buf->size - (simple + 5);
}

/* The direct call of a parent's method, returning what emit_direct_call does. */
static uint32_t emit_super_call(JITBuffer *buf, JitSuper *s, Instruction *orig_pc, int i) {
    gc_register_constant_root(s->parent);   /* so that its address is never another object's */
    emit_mov_rax_reg(buf, orig_pc->r2);
    emit_mov_rcx_imm64(buf, s->parent);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8);                           // cmp rax, rcx
    uint32_t slow = buf->size + 2; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);    // jne slow
    uint32_t done = emit_direct_call(buf, s->fe, &s->call, orig_pc, i, 0);
    buf->slow[buf->nslow++] = slow;
    return done;
}

/* The entry a direct call uses, placed after the function's code so that
   the ordinary entry is untouched: the same frame, with the registers
   pointer in rax and the thread state in rcx. r13 (where a side exit stores
   its resume index) is the caller's: the caller looks at it as soon as the
   call returns. Continues at `resume`, the code right after the ordinary
   prologue. Returns the entry's offset. */
static uint32_t emit_direct_entry(JITBuffer *buf, uint32_t resume) {
    uint32_t at = buf->size;
    emit_frame_push(buf);
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc4);                               // mov r12, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, (uint8_t)(0x100 - JIT_STATE_SLOT)); // mov [rbp - slot], rcx
    emit_pins(buf);
    jit_emit_byte(buf, 0xe9);
    jit_emit_u32(buf, (uint32_t)((int32_t)resume - (int32_t)(buf->size + 4)));
    for (int k = 0; k < x86_self_call_count; k++) {
        uint32_t p = x86_self_calls[k];
        if (p + 4 <= buf->size) *(uint32_t*)&buf->code[p] = (uint32_t)((int32_t)at - (int32_t)(p + 4));
    }
    return at;
}

typedef struct { uint32_t at[16]; int n; } JumpList;

static void jump_list_add(JumpList *l, uint32_t pos) { if (l->n < 16) l->at[l->n++] = pos; }

static void jump_list_patch(JITBuffer *buf, JumpList *l, uint32_t target) {
    for (int k = 0; k < l->n; k++)
        *(uint32_t*)(buf->code + l->at[k] + 2) = (uint32_t)(target - (l->at[k] + 6));
}

/* jcc rel32 (0F cc), recorded in l for patching. */
static void emit_jcc_to(JITBuffer *buf, unsigned char cc, JumpList *l) {
    jump_list_add(l, buf->size);
    jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, cc); jit_emit_u32(buf, 0);
}

static uint32_t emit_jmp_fwd(JITBuffer *buf) { uint32_t at = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0); return at; }
static void emit_jmp_here(JITBuffer *buf, uint32_t at) { *(uint32_t*)(buf->code + at + 1) = buf->size - (at + 5); }

/* jmp rel32 (e9), one byte shorter than the jcc that jump_list_patch expects. */
static void emit_jmp_to(JITBuffer *buf, JumpList *l) {
    jump_list_add(l, buf->size - 1);
    jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
}

static void emit_and_rax_payload(JITBuffer *buf);
static void emit_buffer_ptr(JITBuffer *buf, JumpList *fail);
static void emit_buffer_index(JITBuffer *buf, Instruction *pc, JumpList *fail, JumpList *done);
static void emit_loop_buffer_index(JITBuffer *buf, Instruction *pc, int slot, JumpList *fail, JumpList *done);
static void emit_deopt_check(JITBuffer *buf, int i);
static void emit_fast_index(JITBuffer *buf, Instruction *pc, int i, int loop_slot) {
    JumpList not_buffer = {0}, buffer_done = {0};
    if (loop_slot) emit_loop_buffer_index(buf, pc, loop_slot - 1, &not_buffer, &buffer_done);
    emit_mov_rax_reg(buf, pc->r1); // RAX = coll
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfc); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffc (VAL_LIST)
    uint32_t jne_list = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);

    emit_mov_rax_reg(buf, pc->r2); // RAX = idx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ff8 (VAL_INT)
    uint32_t jne_int = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);

    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc1); // mov rcx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf9); jit_emit_byte(buf, 0x10); // sar rcx, 16 (the whole 48-bit idx)
    emit_mov_rax_reg(buf, pc->r1); // reload coll into RAX
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16 (List*)

    jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, 0x24); // mov edx, [rax + 36] (size)
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd1); // cmp rcx, rdx (negative or >= size: slow path)
    uint32_t jae_bounds = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x83); jit_emit_u32(buf, 0);

    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, 0x30); // mov rdx, [rax + 48] (items)
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0xca); // mov rax, [rdx + rcx*8]
    emit_mov_reg_rax(buf, pc->r0);
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);

    /* Not a list: a buffer, or the fallback. */
    *(uint32_t*)&buf->code[jne_list + 2] = buf->size - (jne_list + 6);
    emit_buffer_index(buf, pc, &not_buffer, &buffer_done);

    // Fallback:
    uint32_t fb_pos = buf->size;
    jump_list_patch(buf, &not_buffer, fb_pos);
    *(uint32_t*)&buf->code[jne_int + 2] = fb_pos - (jne_int + 6);
    *(uint32_t*)&buf->code[jae_bounds + 2] = fb_pos - (jae_bounds + 6);

    emit_mov_arg1_reg(buf, pc->r1); emit_mov_arg2_reg(buf, pc->r2);
    emit_mov_rax_imm64(buf, (uintptr_t)glow_index_jit);
    emit_call_rax(buf);
    emit_deopt_check(buf, i);
    emit_mov_reg_rax(buf, pc->r0);

    uint32_t done_pos = buf->size;
    *(uint32_t*)&buf->code[jmp_done + 1] = done_pos - (jmp_done + 5);
    jump_list_patch(buf, &buffer_done, buf->size);
}

/* Offsets the inline list stores read (the write barrier's fields). */
#define JIT_OFF_GENERATION 11
#define JIT_OFF_REMEMBERED 12
#define JIT_OFF_DIRTY_FROM 56
_Static_assert(offsetof(GCObject, generation) == JIT_OFF_GENERATION, "GCObject.generation moved");
_Static_assert(offsetof(GCObject, in_remembered_set) == JIT_OFF_REMEMBERED, "GCObject.in_remembered_set moved");
_Static_assert(offsetof(List, dirty_from) == JIT_OFF_DIRTY_FROM, "List.dirty_from moved");
_Static_assert(offsetof(List, size) == 36 && offsetof(List, capacity) == 40 && offsetof(List, items) == 48, "List layout moved");
static void emit_fast_store_index(JITBuffer *buf, Instruction *pc, int i, int loop_slot) {
    JumpList not_buffer = {0}, buffer_done = {0};
    if (loop_slot) emit_loop_buffer_index(buf, pc, loop_slot - 1, &not_buffer, &buffer_done);
    emit_mov_rax_reg(buf, pc->r0); // RAX = coll
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfc); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffc (VAL_LIST)
    uint32_t jne_list = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);

    emit_mov_rax_reg(buf, pc->r1); // RAX = idx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ff8 (VAL_INT)
    uint32_t jne_int = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);

    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc1); // mov rcx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf9); jit_emit_byte(buf, 0x10); // sar rcx, 16 (the whole 48-bit idx)
    emit_mov_rax_reg(buf, pc->r0); // reload coll into RAX
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16 (List*)

    jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, 0x24); // mov edx, [rax + 36] (size)
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd1); // cmp rcx, rdx (negative or >= size: slow path)
    uint32_t jae_bounds = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x83); jit_emit_u32(buf, 0);

    /* Write barrier (see gc.c): a young list, or an old one already
       remembered from an index at or below i, takes the store here; any
       other old list goes to the helper, which remembers it. */
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, JIT_OFF_GENERATION); jit_emit_byte(buf, 0x00); // cmp byte [rax + generation], 0
    uint32_t je_young = buf->size; jit_emit_byte(buf, 0x74); jit_emit_byte(buf, 0x00);                                     // je young
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, JIT_OFF_REMEMBERED); jit_emit_byte(buf, 0x00); // cmp byte [rax + in_remembered_set], 0
    uint32_t je_not_rem = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);            // je slow
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, JIT_OFF_DIRTY_FROM);  // movsxd rdx, dword [rax + dirty_from]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd1);                                          // cmp rcx, rdx
    uint32_t jl_below = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x8c); jit_emit_u32(buf, 0);              // jl slow
    buf->code[je_young + 1] = (uint8_t)(buf->size - (je_young + 2));

    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, 0x30); // mov rdx, [rax + 48] (items)
    emit_mov_rax_reg(buf, pc->r2); // load val into RAX
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0xca); // mov [rdx + rcx*8], rax
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);

    /* Not a list: a buffer, or the fallback. */
    *(uint32_t*)&buf->code[jne_list + 2] = buf->size - (jne_list + 6);
    emit_buffer_index(buf, pc, &not_buffer, &buffer_done);

    // Fallback:
    uint32_t fb_pos = buf->size;
    jump_list_patch(buf, &not_buffer, fb_pos);
    *(uint32_t*)&buf->code[jne_int + 2] = fb_pos - (jne_int + 6);
    *(uint32_t*)&buf->code[jae_bounds + 2] = fb_pos - (jae_bounds + 6);
    *(uint32_t*)&buf->code[je_not_rem + 2] = fb_pos - (je_not_rem + 6);
    *(uint32_t*)&buf->code[jl_below + 2] = fb_pos - (jl_below + 6);

    emit_mov_arg1_reg(buf, pc->r0); emit_mov_arg2_reg(buf, pc->r1); emit_mov_arg3_reg(buf, pc->r2);
    emit_mov_rax_imm64(buf, (uintptr_t)glow_store_index_jit);
    emit_call_rax(buf);
    emit_deopt_check(buf, i);

    uint32_t done_pos = buf->size;
    *(uint32_t*)&buf->code[jmp_done + 1] = done_pos - (jmp_done + 5);
    jump_list_patch(buf, &buffer_done, buf->size);
}

/* list.push(v) / append / add with one argument: on a list, those names
   always mean the built-in append (lists have no user methods), which
   returns the list. While there is spare capacity the item is stored here;
   anything else (not a list, a full list that must grow) jumps to the
   ordinary method call the caller emits at the returned patch position. */
static uint32_t emit_list_append_fast(JITBuffer *buf, int list_reg, int val_reg, int result_reg) {
    emit_mov_rax_reg(buf, list_reg); // RAX = receiver
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfc); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffc (VAL_LIST)
    uint32_t jne_list = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16 (List*)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov r10, rax
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x4a); jit_emit_byte(buf, 0x24); // mov ecx, [r10 + 36] (size)
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x4a); jit_emit_byte(buf, 0x28); // cmp ecx, [r10 + 40] (capacity)
    uint32_t jae_full = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x83); jit_emit_u32(buf, 0);
    /* Write barrier: a young list, or an old one remembered from an index
       at or below its size, appends here; otherwise the method call does. */
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x7a); jit_emit_byte(buf, JIT_OFF_GENERATION); jit_emit_byte(buf, 0x00); // cmp byte [r10 + generation], 0
    uint32_t je_young = buf->size; jit_emit_byte(buf, 0x74); jit_emit_byte(buf, 0x00);                                   // je young
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x7a); jit_emit_byte(buf, JIT_OFF_REMEMBERED); jit_emit_byte(buf, 0x00); // cmp byte [r10 + in_remembered_set], 0
    uint32_t je_not_rem = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);          // je slow
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x4a); jit_emit_byte(buf, JIT_OFF_DIRTY_FROM); // cmp ecx, [r10 + dirty_from]
    uint32_t jl_below = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x8c); jit_emit_u32(buf, 0);            // jl slow
    buf->code[je_young + 1] = (uint8_t)(buf->size - (je_young + 2));
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x52); jit_emit_byte(buf, 0x30); // mov rdx, [r10 + 48] (items)
    emit_mov_rax_reg(buf, val_reg);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0xca); // mov [rdx + rcx*8], rax
    jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x42); jit_emit_byte(buf, 0x24); // inc dword [r10 + 36]
    if (result_reg >= 0) {   // push returns the list
        emit_mov_rax_reg(buf, list_reg);
        emit_mov_reg_rax(buf, result_reg);
    }
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    *(uint32_t*)&buf->code[jne_list + 2] = buf->size - (jne_list + 6);
    *(uint32_t*)&buf->code[jae_full + 2] = buf->size - (jae_full + 6);
    *(uint32_t*)&buf->code[je_not_rem + 2] = buf->size - (je_not_rem + 6);
    *(uint32_t*)&buf->code[jl_below + 2] = buf->size - (jl_below + 6);
    return jmp_done;
}

/* The next item of a for-each over a list, or the next key of a dict, in rax
   without a call. Anything else (another iterable, a removed key, the end) goes
   to jit_iter_next, which the caller calls next; the jump over that call is
   returned. With a second register, a step takes two items (OP_ITER_NEXT2),
   from the flat list of pairs: it goes there and rax holds the first. */
static uint32_t emit_iter_next_fast(JITBuffer *buf, int iter_reg, int second_reg) {
    int pair = second_reg >= 0;
    JumpList slow = {0};
    emit_mov_rax_reg(buf, iter_reg);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                               // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30);     // shr rdx, 48
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, 0x7ffe);                              // cmp edx, 0x7FFE (object)
    emit_jcc_to(buf, 0x85, &slow);                                                                              // jne slow
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10);     // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10);     // shr rax, 16
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_ITERATOR); // cmp byte [rax + type], OBJ_ITERATOR
    emit_jcc_to(buf, 0x85, &slow);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, (uint8_t)offsetof(Iterator, iterable)); // mov rdx, [rax + iterable]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd1);                               // mov rcx, rdx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe9); jit_emit_byte(buf, 0x30);     // shr rcx, 48
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe2); jit_emit_byte(buf, 0x10);     // shl rdx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x10);     // shr rdx, 16
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xf9); jit_emit_u32(buf, 0x7ffc);                              // cmp ecx, 0x7FFC (list)
    uint32_t jne_dict = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, (uint8_t)offsetof(Iterator, index)); // mov rcx, [rax + index]
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x52); jit_emit_byte(buf, (uint8_t)offsetof(List, size)); // movsxd r10, dword [rdx + size]
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd1);                               // cmp rcx, r10
    emit_jcc_to(buf, 0x8d, &slow);                                                                              // jge slow
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, (uint8_t)offsetof(Iterator, index)); jit_emit_byte(buf, pair ? 2 : 1); // add qword [rax + index], 1 or 2
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x52); jit_emit_byte(buf, (uint8_t)offsetof(List, items)); // mov rdx, [rdx + items]
    if (pair) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x44); jit_emit_byte(buf, 0xca); jit_emit_byte(buf, 0x08); // mov rax, [rdx + rcx*8 + 8]
        emit_mov_reg_rax(buf, second_reg);
    }
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0xca);     // mov rax, [rdx + rcx*8]
    uint32_t have_item = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    if (pair) {
        *(uint32_t*)&buf->code[jne_dict + 2] = buf->size - (jne_dict + 6);
        jump_list_patch(buf, &slow, buf->size);
        return have_item;
    }
    *(uint32_t*)&buf->code[jne_dict + 2] = buf->size - (jne_dict + 6);
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xf9); jit_emit_u32(buf, 0x7ffd);                              // cmp ecx, 0x7FFD (dict)
    emit_jcc_to(buf, 0x85, &slow);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, (uint8_t)offsetof(Iterator, index)); // mov rcx, [rax + index]
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x52); jit_emit_byte(buf, (uint8_t)offsetof(Dict, capacity)); // movsxd r10, dword [rdx + capacity]
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd1);                               // cmp rcx, r10
    emit_jcc_to(buf, 0x8d, &slow);                                                                              // jge slow
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x52); jit_emit_byte(buf, (uint8_t)offsetof(Dict, keys)); // mov rdx, [rdx + keys]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x14); jit_emit_byte(buf, 0xca);     // mov rdx, [rdx + rcx*8]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd1);                               // mov rcx, rdx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe9); jit_emit_byte(buf, 0x30);     // shr rcx, 48
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xf9); jit_emit_u32(buf, 0x7ffb);                              // cmp ecx, 0x7FFB (a key, not a gap)
    emit_jcc_to(buf, 0x85, &slow);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, (uint8_t)offsetof(Iterator, index)); // inc qword [rax + index]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd0);                               // mov rax, rdx
    uint32_t have_key = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    *(uint32_t*)&buf->code[have_item + 1] = have_key - (have_item + 5);
    jump_list_patch(buf, &slow, buf->size);
    return have_key;
}

/* len(xs) without a call, see jit_len_callee; a test that fails jumps
   to the ordinary call that the caller emits next, and *done is the jump over
   it. Returns 0 and emits nothing when the call is not such a len. */
static int emit_len_fast(JITBuffer *buf, Instruction *pc, int i, const unsigned char *targets, uint32_t *done) {
    Value fn = jit_len_callee(pc, i, targets);
    if (!fn) return 0;
    JumpList call = {0}, not_list = {0};
    emit_mov_rax_reg(buf, pc->r1);
    emit_mov_rcx_imm64(buf, (uint64_t)fn);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8); // cmp rax, rcx
    emit_jcc_to(buf, 0x85, &call); // jne
    emit_mov_rax_reg(buf, pc->r2);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfc); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffc (VAL_LIST)
    emit_jcc_to(buf, 0x85, &not_list); // jne
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16 (List*)
    jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, 0x24); // mov eax, [rax + 36] (size)
    uint32_t box = buf->size;
    emit_mov_rcx_imm64(buf, 0x7ff8000000000000ULL);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x09); jit_emit_byte(buf, 0xc8); // or rax, rcx (an int)
    emit_mov_reg_rax(buf, pc->r0);
    *done = emit_jmp_fwd(buf);
    jump_list_patch(buf, &not_list, buf->size);
    JumpList not_object = {0}, not_buffer = {0}, not_text = {0};
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfe); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffe (VAL_OBJECT)
    emit_jcc_to(buf, 0x85, &not_object); // jne
    emit_and_rax_payload(buf);
    emit_jcc_to(buf, 0x84, &call); // jz: an empty object value
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_BUFFER); // cmp byte [rax + type], OBJ_BUFFER
    emit_jcc_to(buf, 0x85, &not_buffer); // jne
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, offsetof(GlowBuffer, count)); // mov rax, [rax + count]
    jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, box - (buf->size + 4)); // jmp box
    jump_list_patch(buf, &not_buffer, buf->size);
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_SET); // cmp byte [rax + type], OBJ_SET
    emit_jcc_to(buf, 0x85, &call); // jne
    jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, (uint8_t)offsetof(GlowSet, size)); // mov eax, [rax + size]
    jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, box - (buf->size + 4)); // jmp box
    jump_list_patch(buf, &not_object, buf->size);
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfb); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffb (VAL_STRING)
    emit_jcc_to(buf, 0x85, &not_text); // jne
    emit_and_rax_payload(buf);
    emit_jcc_to(buf, 0x84, &call); // jz: the empty text without an object
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_STRING); // cmp byte [rax + type], OBJ_STRING
    emit_jcc_to(buf, 0x85, &call); // jne: joined pieces
    jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, (uint8_t)offsetof(GCString, nchars1)); // mov eax, [rax + nchars1]
    jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x01); // sub eax, 1
    emit_jcc_to(buf, 0x88, &call); // js: not counted yet, or with stray bytes
    jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, box - (buf->size + 4)); // jmp box
    jump_list_patch(buf, &not_text, buf->size);
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfd); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffd (VAL_DICT)
    emit_jcc_to(buf, 0x85, &call); // jne
    emit_and_rax_payload(buf);
    jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, (uint8_t)offsetof(Dict, size)); // mov eax, [rax + size]
    jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, box - (buf->size + 4)); // jmp box
    jump_list_patch(buf, &call, buf->size);
    return 1;
}

// ---- Inline fast path for integer arithmetic / comparison ----
// Load r1,r2 into rax,rcx and verify both are inline ints. Records the two
// "not an int" jump patch positions (caller fills them to its slow path).
// On success rax/rcx hold the sign-extended 64-bit integers.
static void emit_jit_int_load_and_check(JITBuffer *buf, int r1, int r2,
                                        uint32_t *jne_a, uint32_t *jne_b) {
    emit_mov_rax_reg(buf, r1);
    emit_mov_rcx_reg(buf, r2);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FF8 (INLINE_INT tag)
    *jne_a = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0); // jne slow
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xca); // mov rdx, rcx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FF8
    *jne_b = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0); // jne slow
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x10); // sar rax, 16 (sign-extend 48->64)
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf9); jit_emit_byte(buf, 0x10); // sar rcx, 16
}

/* Re-box the signed 64-bit integer in rax (already checked to fit in 48
   bits) as an inline int: keep the low 48 bits, then add the tag. ORing the
   tag onto the sign-extended value (as before) turned negative results into
   garbage values. Clobbers rdx. */
static void emit_and_rax_payload(JITBuffer *buf) {
    if (x86_pins) {
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x21); jit_emit_byte(buf, 0xf0); // and rax, r14 (payload mask)
    } else {
        emit_mov_rdx_imm64(buf, MASK_PAYLOAD);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x21); jit_emit_byte(buf, 0xd0); // and rax, rdx
    }
}
static void emit_box_int_rax(JITBuffer *buf) {
    emit_and_rax_payload(buf);
    emit_or_rax_int_tag(buf);
}

/* Load the boxed R[r1], R[r2] into rax, rcx and check both are inline
   ints, without unboxing them; anything else jumps to `slow`. A constant on
   the right (see jit_small_right) is not loaded. */
static void emit_int_tags_check(JITBuffer *buf, int r1, int r2, const Instruction *small_int, uint32_t *jne_a, uint32_t *jne_b) {
    emit_mov_rax_reg(buf, r1);
    if (!small_int) emit_mov_rcx_reg(buf, r2);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FF8
    *jne_a = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);
    if (small_int) { *jne_b = *jne_a; return; }
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xca); // mov rdx, rcx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FF8
    *jne_b = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);
}

static void emit_store_int(JITBuffer *buf, const Instruction *constant) {
    emit_mov_rax_imm64(buf, value_int(constant->arg));
    emit_mov_reg_rax(buf, constant->r0);
}

/* Move the boxed operands R[r1], R[r2] into the first two argument
   registers and call a two-argument runtime helper. Leaves the result in rax. */
static void emit_call_binop_helper(JITBuffer *buf, int r1, int r2, uintptr_t fn) {
    emit_mov_arg1_reg(buf, r1);
    emit_mov_arg2_reg(buf, r2);
    emit_mov_rax_imm64(buf, fn);
    emit_call_rax(buf);
}

/* ---- Inline float arithmetic ----
   Compiled + - * / on floats, matching the interpreter's numeric tower
   (num_add & co. in vm.c) exactly:
   - an operand is an inline int or a double; anything else (big ints,
     strings, ...) goes to the helper;
   - + - * use doubles only when an operand is a fractional double (a
     float holding a whole number takes the exact integer path), so they go
     to the helper when neither is; NaN, infinity and doubles too big for an
     int64 also go to the helper, which knows how to treat them;
   - / always divides doubles, except by zero, which the helper declines so
     the interpreter raises the error;
   - the result is boxed as num_from_double does: a whole number that fits
     in 48 bits becomes an int, NaN becomes CANON_NAN, the rest stay doubles.
   Uses rax, rdx, r10, r11 and xmm0-xmm2. */

/* roundsd (SSE4.1) truncates a double in one instruction; every x86-64 CPU
   from the last fifteen years has it, and without it the longer
   convert-and-compare sequences are used. GLOW_JIT_NO_SSE41 forces those,
   so both can be tested on one machine. The CPUID instruction is asked
   directly (leaf 1, ECX bit 19): __builtin_cpu_supports needs a runtime
   library that the Windows build does not link. */
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
static int jit_has_sse41 = 0;   /* set once by glow_jit_init */
static int jit_sse41(void) { return jit_has_sse41; }
static void jit_cpu_init(void) {
    unsigned int ecx = 0;
#if defined(_MSC_VER)
    int r[4];
    __cpuid(r, 1);
    ecx = (unsigned int)r[2];
#else
    unsigned int eax, ebx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) ecx = 0;
#endif
    jit_has_sse41 = ((ecx >> 19) & 1) && !getenv("GLOW_JIT_NO_SSE41");
}

/* Load R[r] into xmm<x> as a double. Non-numbers jump to fail. With
   check_frac, a double that does not convert to int64 (NaN, infinity,
   |d| >= 2^63) also jumps to fail, and r11 gets 1 if it has a fraction. */
static void emit_load_number_xmm(JITBuffer *buf, int r, int x, int check_frac, JumpList *fail) {
    emit_mov_rax_reg(buf, r);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FF8 (inline int)
    uint32_t jne_not_int = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x10); // sar rax, 16
    jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x57); jit_emit_byte(buf, (unsigned char)(0xc0 | (x << 3) | x)); // xorps xmmX, xmmX (cvtsi2sd keeps the upper half: a false dependency)
    jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2a); jit_emit_byte(buf, (unsigned char)(0xc0 | (x << 3))); // cvtsi2sd xmmX, rax
    uint32_t jmp_next = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    uint32_t not_int = buf->size;
    /* A boxed non-double has its top 13 bits equal to 0x7FF8's (IS_FLOAT_BITS). */
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xe2); jit_emit_u32(buf, 0xfff8); // and edx, 0xFFF8
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, 0x7ff8); // cmp edx, 0x7FF8
    emit_jcc_to(buf, 0x84, fail); // je fail
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x6e); jit_emit_byte(buf, (unsigned char)(0xc0 | (x << 3))); // movq xmmX, rax
    if (check_frac && jit_sse41()) {
        /* r11 |= "d is not an exact integer": it differs from its truncation
           (a fraction) or is NaN. An infinite or huge whole double sets
           nothing; if neither operand sets r11 the helper decides, and if
           the other one does, doubles are what the interpreter uses too. */
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x57); jit_emit_byte(buf, 0xd2); // xorps xmm2, xmm2 (roundsd keeps xmm2's upper half: a false dependency)
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x3a); jit_emit_byte(buf, 0x0b); jit_emit_byte(buf, (unsigned char)(0xd0 | x)); jit_emit_byte(buf, 0x03); // roundsd xmm2, xmmX, 3 (truncate)
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, (unsigned char)(0xc2 | (x << 3))); // ucomisd xmmX, xmm2
        /* Both flags are read before any `or`, which would overwrite PF. */
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x95); jit_emit_byte(buf, 0xc2); // setne dl
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x9a); jit_emit_byte(buf, 0xc6); // setp dh (NaN)
        jit_emit_byte(buf, 0x08); jit_emit_byte(buf, 0xf2); // or dl, dh
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x08); jit_emit_byte(buf, 0xd3); // or r11b, dl
    } else if (check_frac) {
        jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2c); jit_emit_byte(buf, (unsigned char)(0xd0 | x)); // cvttsd2si rdx, xmmX
        emit_mov_r10_imm64(buf, 0x8000000000000000ULL); // "integer indefinite": NaN, inf or out of range
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd2); // cmp rdx, r10
        emit_jcc_to(buf, 0x84, fail); // je fail
        jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2a); jit_emit_byte(buf, 0xd2); // cvtsi2sd xmm2, rdx
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, (unsigned char)(0xc2 | (x << 3))); // ucomisd xmmX, xmm2
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x95); jit_emit_byte(buf, 0xc2); // setne dl
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0xd2); // movzx edx, dl
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x09); jit_emit_byte(buf, 0xd3); // or r11, rdx
    }
    uint32_t next = buf->size;
    *(uint32_t*)(buf->code + jne_not_int + 2) = (uint32_t)(not_int - (jne_not_int + 6));
    *(uint32_t*)(buf->code + jmp_next + 1) = (uint32_t)(next - (jmp_next + 5));
}

_Static_assert(sizeof(BufferDtype) == 4 && offsetof(GlowBuffer, dtype) % 8 == 0 && offsetof(GlowBuffer, readonly) == offsetof(GlowBuffer, dtype) + 4,
               "compiled stores load dtype and readonly as one number");

static void emit_cmp_rax_reg(JITBuffer *buf, int reg) {
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, reg * 8);
}
/* rax = the GlowBuffer when rax holds a buffer value whose top 16 bits are in
   dx; anything else jumps to fail. */
static void emit_buffer_ptr(JITBuffer *buf, JumpList *fail) {
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfe); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7ffe (VAL_OBJECT)
    emit_jcc_to(buf, 0x85, fail); // jne
    emit_and_rax_payload(buf); // GCObject*
    emit_jcc_to(buf, 0x84, fail); // jz: an empty object value
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_BUFFER); // cmp byte [rax + type], OBJ_BUFFER
    emit_jcc_to(buf, 0x85, fail); // jne
}

/* rcx = R[r_idx] less the int tag: a whole number from 0 up is itself; every
   other value, and an int below 0, is 2^47 or more, so past the end of any
   buffer. */
static void emit_buffer_idx(JITBuffer *buf, int r_idx) {
    emit_mov_rcx_reg(buf, r_idx);
    if (x86_pins) {
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x29); jit_emit_byte(buf, 0xf9); // sub rcx, r15
    } else {
        emit_mov_rdx_imm64(buf, MASK_NAN);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x29); jit_emit_byte(buf, 0xd1); // sub rcx, rdx
    }
}

/* When R[r_coll] is a buffer and R[r_idx] an index inside it: rcx = the index,
   rax = the GlowBuffer and r10 = its numbers. Anything else (an index from
   the end too) jumps to fail. Expects rax = R[r_coll] and dx = its top 16 bits. */
static void emit_buffer_at(JITBuffer *buf, int r_idx, JumpList *fail) {
    emit_buffer_ptr(buf, fail);
    emit_buffer_idx(buf, r_idx);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, offsetof(GlowBuffer, count)); // cmp rcx, [rax + count]
    emit_jcc_to(buf, 0x83, fail); // jae
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, offsetof(GlowBuffer, data)); // mov r10, [rax + data]
}

/* Jumps to other unless the numbers at r10 are of type t and, for a put, may be
   changed: that compares dtype and readonly at once. */
static void emit_buffer_dtype_is(JITBuffer *buf, BufferDtype t, int put, JumpList *other) {
    if (put) jit_emit_byte(buf, 0x48);
    jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, offsetof(GlowBuffer, dtype)); jit_emit_byte(buf, (uint8_t)t); // cmp [rax + dtype], t
    emit_jcc_to(buf, 0x85, other); // jne
}

/* R[r0] = the number rcx of the numbers at r10, which are of type t, then a
   jump to done. */
static void emit_buffer_get(JITBuffer *buf, Instruction *pc, BufferDtype t, JumpList *fail, JumpList *done) {
    if (t == BUF_FLOAT32) {
        /* Without the sign, every NaN is above infinity; it has one stored form.
           The number is read once: a mapped file may change between two reads. */
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x8a); // mov eax, [r10 + rcx*4]
        jit_emit_byte(buf, 0x8d); jit_emit_byte(buf, 0x14); jit_emit_byte(buf, 0x00); // lea edx, [rax + rax]
        jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, 0xff000000u); // cmp edx, infinity * 2
        emit_jcc_to(buf, 0x87, fail); // ja
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x6e); jit_emit_byte(buf, 0xc0); // movd xmm0, eax
        jit_emit_byte(buf, 0xf3); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x5a); jit_emit_byte(buf, 0xc0); // cvtss2sd xmm0, xmm0
        jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x11); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r0 * 8); // movsd [R + r0*8], xmm0
        emit_jmp_to(buf, done);
        return;
    }
    if (t == BUF_INT32) {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x8a); // movsxd rax, dword [r10 + rcx*4]
    } else if (t == BUF_UINT8) {
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x0a); // movzx eax, byte [r10 + rcx]
    } else {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xbe); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x0a); // movsx rax, byte [r10 + rcx]
    }
    emit_box_int_rax(buf);
    emit_mov_reg_rax(buf, pc->r0);
    emit_jmp_to(buf, done);
}

/* The number rcx of the numbers at r10, which are of type t, = R[r2], then a
   jump to done. Nothing is stored before the value is known to fit, so fail
   can start over (and raise). */
static void emit_buffer_put(JITBuffer *buf, Instruction *pc, BufferDtype t, JumpList *fail, JumpList *done) {
    if (t == BUF_FLOAT32) {
        JumpList not_double = {0};
        /* The boxed non-doubles are the 2^51 values from the int tag up to the
           sign bit, so adding 2^51 overflows for them alone. */
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xb9); jit_emit_u64(buf, 1ULL << 51); // mov r9, 2^51
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x03); jit_emit_byte(buf, 0x8c); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // add r9, [R + r2*8]
        emit_jcc_to(buf, 0x80, &not_double); // jo
        jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x10); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // movsd xmm0, [R + r2*8]
        jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x5a); jit_emit_byte(buf, 0xc0); // cvtsd2ss xmm0, xmm0
        jit_emit_byte(buf, 0xf3); jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x11); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x8a); // movss [r10 + rcx*4], xmm0
        emit_jmp_to(buf, done);
        jump_list_patch(buf, &not_double, buf->size);
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc8); // mov rax, r9
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe9); jit_emit_byte(buf, 0x30); // shr r9, 48
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xf9); jit_emit_u32(buf, 0x8000); // cmp r9d, 0x8000 (the int tag, moved up by the addition)
        emit_jcc_to(buf, 0x85, fail); // jne
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x10); // sar rax, 16
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x57); jit_emit_byte(buf, 0xc0); // xorps xmm0, xmm0 (cvtsi2ss keeps the upper half: a false dependency)
        jit_emit_byte(buf, 0xf3); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2a); jit_emit_byte(buf, 0xc0); // cvtsi2ss xmm0, rax
        jit_emit_byte(buf, 0xf3); jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x11); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x8a); // movss [r10 + rcx*4], xmm0
        emit_jmp_to(buf, done);
        return;
    }
    /* A whole number fits when its low bits, boxed again, are the same value. */
    if (t == BUF_INT32) {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // movsxd rax, dword [R + r2*8]
    } else if (t == BUF_UINT8) {
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // movzx eax, byte [R + r2*8]
    } else {
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xbe); jit_emit_byte(buf, 0x84); jit_emit_byte(buf, 0x24); jit_emit_u32(buf, pc->r2 * 8); // movsx rax, byte [R + r2*8]
    }
    emit_box_int_rax(buf);
    emit_cmp_rax_reg(buf, pc->r2);
    emit_jcc_to(buf, 0x85, fail); // jne: not a whole number, or too big for the type
    if (t == BUF_INT32) {
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x8a); // mov [r10 + rcx*4], eax
    } else {
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x88); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x0a); // mov [r10 + rcx], al
    }
    emit_jmp_to(buf, done);
}

/* R[r1][R[r2]] or R[r0][R[r1]] = R[r2], with the buffer in rax, for the types
   compiled code handles, the one the interpreter last saw here (pc->type) first.
   Falls through for float16. */
static void emit_buffer_index(JITBuffer *buf, Instruction *pc, JumpList *fail, JumpList *done) {
    int put = pc->op == OP_STORE_INDEX;
    emit_buffer_at(buf, put ? pc->r1 : pc->r2, fail);
    BufferDtype order[4];
    memcpy(order, jit_dtypes, sizeof order);
    for (int k = 1; k < 4; k++) if (pc->type == 1 + order[k]) { order[k] = order[0]; order[0] = pc->type - 1; }
    for (int k = 0; k < 4; k++) {
        JumpList other = {0};
        emit_buffer_dtype_is(buf, order[k], put, &other);
        (put ? emit_buffer_put : emit_buffer_get)(buf, pc, order[k], fail, done);
        jump_list_patch(buf, &other, buf->size);
    }
}

/* The same for a buffer in a slot of JitLoops; falls through when the index is
   not below the slot's count. */
static void emit_loop_buffer_index(JITBuffer *buf, Instruction *pc, int slot, JumpList *fail, JumpList *done) {
    int put = pc->op == OP_STORE_INDEX;
    JumpList other = {0};
    emit_buffer_idx(buf, put ? pc->r1 : pc->r2);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, X86_LOOP_SLOT(slot) + 8); // cmp rcx, [slot + 8]
    emit_jcc_to(buf, 0x83, &other); // jae
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x55); jit_emit_byte(buf, X86_LOOP_SLOT(slot)); // mov r10, [slot]
    (put ? emit_buffer_put : emit_buffer_get)(buf, pc, pc->type - 1, fail, done);
    jump_list_patch(buf, &other, buf->size);
}

/* Before the loop at instruction head: fills its slots. */
static void emit_loop_fills(JITBuffer *buf, JitLoops *l, int head) {
    for (int k = 0; k < l->nfills; k++) if (l->fills[k].head == head) {
        JitLoopBuffer *f = &l->fills[k];
        JumpList none = {0};
        if (!l->fill_at[head]) l->fill_at[head] = buf->size;
        jit_emit_byte(buf, 0x31); jit_emit_byte(buf, 0xc9); // xor ecx, ecx
        emit_mov_rax_reg(buf, f->reg);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
        emit_buffer_ptr(buf, &none);
        emit_buffer_dtype_is(buf, f->type, f->put, &none);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, offsetof(GlowBuffer, count)); // mov rcx, [rax + count]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x40); jit_emit_byte(buf, offsetof(GlowBuffer, data)); // mov rax, [rax + data]
        jump_list_patch(buf, &none, buf->size);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x45); jit_emit_byte(buf, X86_LOOP_SLOT(f->slot)); // mov [slot], rax
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, X86_LOOP_SLOT(f->slot) + 8); // mov [slot + 8], rcx
    }
}

/* R[r1] op R[r2] in doubles, boxed into rax; jumps to fail when the
   helper has to decide. Falls through with the result in rax. */
static void emit_float_binop(JITBuffer *buf, int op, int r1, int r2, JumpList *fail) {
    int is_div = (op == OP_DIV);
    if (!is_div) { jit_emit_byte(buf, 0x45); jit_emit_byte(buf, 0x31); jit_emit_byte(buf, 0xdb); } // xor r11d, r11d
    emit_load_number_xmm(buf, r1, 0, !is_div, fail);
    emit_load_number_xmm(buf, r2, 1, !is_div, fail);
    if (is_div) {
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x57); jit_emit_byte(buf, 0xd2); // xorpd xmm2, xmm2
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, 0xca); // ucomisd xmm1, xmm2
        emit_jcc_to(buf, 0x84, fail); // je fail: zero (or NaN) divisor
    }
    unsigned char opc = op == OP_ADD ? 0x58 : op == OP_SUB ? 0x5c : op == OP_MUL ? 0x59 : 0x5e;
    jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, opc); jit_emit_byte(buf, 0xc1); // addsd/subsd/mulsd/divsd xmm0, xmm1

    JumpList as_float = {0}, is_nan = {0};
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, 0xc0); // ucomisd xmm0, xmm0
    emit_jcc_to(buf, 0x8a, &is_nan); // jp nan
    if (jit_sse41()) {
        /* Usually the result has a fraction: that is two instructions. A
           whole one becomes an int when it fits in 48 bits (infinity and
           huge values convert to 0x8000000000000000, which does not). */
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x57); jit_emit_byte(buf, 0xd2); // xorps xmm2, xmm2 (roundsd keeps xmm2's upper half: a false dependency)
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x3a); jit_emit_byte(buf, 0x0b); jit_emit_byte(buf, 0xd0); jit_emit_byte(buf, 0x03); // roundsd xmm2, xmm0, 3
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, 0xc2); // ucomisd xmm0, xmm2
        emit_jcc_to(buf, 0x85, &as_float); // jne: has a fraction
        jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2c); jit_emit_byte(buf, 0xc0); // cvttsd2si rax, xmm0
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2); // mov rdx, rax
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe2); jit_emit_byte(buf, 0x10); // shl rdx, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0x10); // sar rdx, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc2); // cmp rdx, rax
        emit_jcc_to(buf, 0x85, &as_float); // jne: outside 48 bits
    } else {
    jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2c); jit_emit_byte(buf, 0xc0); // cvttsd2si rax, xmm0
    emit_mov_rdx_imm64(buf, INT48_MAX);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0xc2); // cmp rax, rdx
    emit_jcc_to(buf, 0x8f, &as_float); // jg
    emit_mov_rdx_imm64(buf, INT48_MIN);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0xc2); // cmp rax, rdx
    emit_jcc_to(buf, 0x8c, &as_float); // jl
    jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2a); jit_emit_byte(buf, 0xd0); // cvtsi2sd xmm2, rax
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, 0xc2); // ucomisd xmm0, xmm2
    emit_jcc_to(buf, 0x85, &as_float); // jne: has a fraction
    }
    emit_box_int_rax(buf);
    uint32_t jmp_end1 = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    jump_list_patch(buf, &as_float, buf->size);
    if (!is_div) {
        /* Two whole operands follow exact integer rules. A result that fits
           in 48 bits was exact in doubles too; the helper does the others. */
        jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xdb); // test r11, r11
        emit_jcc_to(buf, 0x84, fail); // jz: no fractional operand
    }
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x7e); jit_emit_byte(buf, 0xc0); // movq rax, xmm0
    uint32_t jmp_end2 = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    jump_list_patch(buf, &is_nan, buf->size);
    emit_mov_rax_imm64(buf, CANON_NAN);
    uint32_t end = buf->size;
    *(uint32_t*)(buf->code + jmp_end1 + 1) = (uint32_t)(end - (jmp_end1 + 5));
    *(uint32_t*)(buf->code + jmp_end2 + 1) = (uint32_t)(end - (jmp_end2 + 5));
}

// Inline integer add/sub; promotes to a double (exact for the whole 48-bit
// range) when the result leaves the signed 48-bit range. Other operands try
// inline float arithmetic, then fall back to slow_fn (a jit_int_* helper).
static void emit_jit_int_arith(JITBuffer *buf, int is_sub, int r0, int r1, int r2, const Instruction *small_int, uintptr_t slow_fn, int i) {
    uint32_t jne_a, jne_b;
    /* Add the payloads shifted to the top of the register: (a<<16)+(b<<16)
       overflows 64 bits exactly when a+b leaves the 48-bit range, so the
       overflow flag is the range check, and shifting back gives the new
       payload, ready for the tag. */
    emit_int_tags_check(buf, r1, r2, small_int, &jne_a, &jne_b);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    if (small_int) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, is_sub ? 0x2d : 0x05); jit_emit_u32(buf, (uint32_t)small_int->arg << 16); // sub / add rax, small << 16
    } else if (is_sub) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x29); jit_emit_byte(buf, 0xc8); // sub rax, rcx
    } else {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x01); jit_emit_byte(buf, 0xc8); // add rax, rcx
    }
    uint32_t jo_over = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x80); jit_emit_u32(buf, 0); // jo promote
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16
    emit_or_rax_int_tag(buf);
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    /* Past 48 bits: the exact sum as a double (exact for the whole range). */
    uint32_t promote_pos = buf->size;
    if (small_int) emit_store_int(buf, small_int);
    emit_mov_rax_reg(buf, r1);
    emit_mov_rcx_reg(buf, r2);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x10); // sar rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf9); jit_emit_byte(buf, 0x10); // sar rcx, 16
    if (is_sub) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x29); jit_emit_byte(buf, 0xc8); // sub rax, rcx
    } else {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x01); jit_emit_byte(buf, 0xc8); // add rax, rcx
    }
    jit_emit_byte(buf, 0xf2); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2a); jit_emit_byte(buf, 0xc0); // cvtsi2sd xmm0, rax
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x7e); jit_emit_byte(buf, 0xc0); // movq rax, xmm0
    uint32_t jmp_done2 = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    uint32_t slow_pos = buf->size;
    if (small_int) emit_store_int(buf, small_int);
    JumpList helper = {0};
    emit_float_binop(buf, is_sub ? OP_SUB : OP_ADD, r1, r2, &helper);
    uint32_t jmp_done3 = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    jump_list_patch(buf, &helper, buf->size);
    emit_call_binop_helper(buf, r1, r2, slow_fn);
    emit_deopt_check(buf, i); /* the interpreter raises type errors */
    uint32_t done_pos = buf->size;
    emit_mov_reg_rax(buf, r0);
    *(uint32_t*)(buf->code + jne_a + 2) = (uint32_t)(slow_pos - (jne_a + 6));
    *(uint32_t*)(buf->code + jne_b + 2) = (uint32_t)(slow_pos - (jne_b + 6));
    *(uint32_t*)(buf->code + jo_over + 2) = (uint32_t)(promote_pos - (jo_over + 6));
    *(uint32_t*)(buf->code + jmp_done + 1) = (uint32_t)(done_pos - (jmp_done + 5));
    *(uint32_t*)(buf->code + jmp_done2 + 1) = (uint32_t)(done_pos - (jmp_done2 + 5));
    *(uint32_t*)(buf->code + jmp_done3 + 1) = (uint32_t)(done_pos - (jmp_done3 + 5));
}

/* Inline 48-bit integer multiply with overflow detection. Overflow and
   non-integer operands go through jit_int_mul (the interpreter's num_mul),
   which promotes exactly like the interpreter does. */
static void emit_jit_int_mul(JITBuffer *buf, int r0, int r1, int r2, int i) {
    uint32_t jne_a, jne_b;
    /* (a<<16) * b overflows 64 bits exactly when a*b leaves the 48-bit
       range; shifting back gives the new payload. */
    emit_int_tags_check(buf, r1, r2, NULL, &jne_a, &jne_b);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf9); jit_emit_byte(buf, 0x10); // sar rcx, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xaf); jit_emit_byte(buf, 0xc1); // imul rax, rcx
    uint32_t jo = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x80); jit_emit_u32(buf, 0); // jo slow
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16
    emit_or_rax_int_tag(buf);
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    uint32_t float_pos = buf->size;
    JumpList helper = {0};
    emit_float_binop(buf, OP_MUL, r1, r2, &helper);
    uint32_t jmp_done2 = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    uint32_t slow_pos = buf->size;
    jump_list_patch(buf, &helper, slow_pos);
    emit_call_binop_helper(buf, r1, r2, (uintptr_t)jit_int_mul);
    emit_deopt_check(buf, i);
    uint32_t done_pos = buf->size;
    emit_mov_reg_rax(buf, r0);
    *(uint32_t*)(buf->code + jmp_done2 + 1) = (uint32_t)(done_pos - (jmp_done2 + 5));
    *(uint32_t*)(buf->code + jne_a + 2) = (uint32_t)(float_pos - (jne_a + 6));
    *(uint32_t*)(buf->code + jne_b + 2) = (uint32_t)(float_pos - (jne_b + 6));
    *(uint32_t*)(buf->code + jo + 2) = (uint32_t)(slow_pos - (jo + 6));
    *(uint32_t*)(buf->code + jmp_done + 1) = (uint32_t)(done_pos - (jmp_done + 5));
}

extern Value jit_div_helper(Value a, Value b);

/* Inline integer modulo with the interpreter's floor rule (the result has
   the divisor's sign: -7 % 3 == 2). Other operands, and a zero divisor,
   go to the helper, which declines the latter so the interpreter raises. */
static void emit_jit_int_mod(JITBuffer *buf, int r0, int r1, int r2, int i) {
    uint32_t jne_a, jne_b;
    emit_jit_int_load_and_check(buf, r1, r2, &jne_a, &jne_b);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc9); // test rcx, rcx
    uint32_t jz_zero = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x99);                     // cqo
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xf7); jit_emit_byte(buf, 0xf9); // idiv rcx (remainder in rdx)
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xd2); // test rdx, rdx
    uint32_t jz_fixed = buf->size; jit_emit_byte(buf, 0x74); jit_emit_byte(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd0); // mov rax, rdx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x31); jit_emit_byte(buf, 0xc8); // xor rax, rcx
    uint32_t jns_fixed = buf->size; jit_emit_byte(buf, 0x79); jit_emit_byte(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x01); jit_emit_byte(buf, 0xca); // add rdx, rcx
    uint32_t fixed = buf->size;
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd0); // mov rax, rdx
    emit_box_int_rax(buf);
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    uint32_t slow = buf->size;
    emit_call_binop_helper(buf, r1, r2, (uintptr_t)jit_mod_helper);
    emit_deopt_check(buf, i);
    uint32_t done = buf->size;
    emit_mov_reg_rax(buf, r0);
    buf->code[jz_fixed + 1] = (uint8_t)(fixed - (jz_fixed + 2));
    buf->code[jns_fixed + 1] = (uint8_t)(fixed - (jns_fixed + 2));
    *(uint32_t*)(buf->code + jne_a + 2) = (uint32_t)(slow - (jne_a + 6));
    *(uint32_t*)(buf->code + jne_b + 2) = (uint32_t)(slow - (jne_b + 6));
    *(uint32_t*)(buf->code + jz_zero + 2) = (uint32_t)(slow - (jz_zero + 6));
    *(uint32_t*)(buf->code + jmp_done + 1) = (uint32_t)(done - (jmp_done + 5));
}

/* x % d for a constant d, without a divide (which costs most of a loop
   like `t + (i % 7) * (i % 13)`): the division by d becomes a multiply by a
   precomputed reciprocal, as C compilers do.

   The CONST_INT just before the % must have put d in its divisor register,
   with nothing jumping in between, and 2 <= d < 2^31. For an inline int n
   (|n| <= 2^47) add off, a multiple of d above 2^47, so n' = n + off is
   positive and below 2^63 and n' mod d == n mod d. With sh = floor(log2(d -
   1)) (so 2^sh < d) and m = ceil(2^(64+sh) / d), which fits 64 bits,
   q = (n' * m) >> (64 + sh) is exactly n' / d: the rounding error
   e = m*d - 2^(64+sh) is below d <= 2^(sh+1), and n' * e < 2^(64+sh) for
   every n' < 2^63. Then n' - q*d is in [0, d): the floor modulo, whose
   sign is the divisor's, as GlowLang's % is. */
/* ceil(2^(64+sh) / d) for 2 <= d < 2^31 and 2^sh < d, in 64-bit
   arithmetic only (a 128-bit division needs a runtime routine that the
   Windows build does not link). 2^64 = d*q + r with 0 <= r < d, so
   2^(64+sh) = d*(q << sh) + (r << sh), and r << sh < 2^61 divides
   directly. */
static uint64_t jit_mod_reciprocal(uint64_t d, int sh) {
    uint64_t q = UINT64_MAX / d, r = UINT64_MAX % d + 1;   /* 2^64 = d*q + r */
    if (r == d) { q++; r = 0; }
    uint64_t rs = r << sh;
    uint64_t m = (q << sh) + rs / d;
    return m + (rs % d != 0);
}

static int jit_mod_const_divisor(const Bytecode *bc, int i, const unsigned char *targets, int64_t *d_out) {
    if (i < 1 || !targets || targets[i]) return 0;
    const Instruction *c = &bc->code[i - 1], *p = &bc->code[i];
    if (c->op != OP_CONST_INT || c->r0 != p->r2 || p->r1 == p->r2) return 0;
    int64_t d = c->arg;
    if (d < 2 || d > 0x7fffffff) return 0;
    *d_out = d;
    return 1;
}

/* For the whole number n in rax: rcx = n' and rdx = q, as above. Returns off. */
static uint64_t emit_reciprocal(JITBuffer *buf, int64_t d) {
    int sh = 0;
    while (((uint64_t)1 << (sh + 1)) <= (uint64_t)(d - 1)) sh++;
    uint64_t m = jit_mod_reciprocal((uint64_t)d, sh);
    uint64_t off = (uint64_t)d * ((((uint64_t)1) << 47) / (uint64_t)d + 1);
    emit_mov_rdx_imm64(buf, off);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x01); jit_emit_byte(buf, 0xd0);                          // add rax, rdx (n')
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc1);                          // mov rcx, rax
    emit_mov_rdx_imm64(buf, m);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xf7); jit_emit_byte(buf, 0xe2);                          // mul rdx (rdx:rax = n' * m)
    if (sh) { jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, (uint8_t)sh); } // shr rdx, sh (q)
    return off;
}
/* rcx -= rdx * d */
static void emit_minus_multiple(JITBuffer *buf, int64_t d) {
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x69); jit_emit_byte(buf, 0xd2); jit_emit_u32(buf, (uint32_t)d); // imul rdx, rdx, d
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x29); jit_emit_byte(buf, 0xd1);                          // sub rcx, rdx (n' - q*d)
}

static void emit_jit_int_mod_const(JITBuffer *buf, int r0, int r1, int r2, int64_t d, int i) {
    emit_mov_rax_reg(buf, r1);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                          // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FF8
    uint32_t jne_slow = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x10); // sar rax, 16  (n)
    emit_reciprocal(buf, d);
    emit_minus_multiple(buf, d);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc8);                          // mov rax, rcx
    emit_box_int_rax(buf);
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    *(uint32_t*)(buf->code + jne_slow + 2) = (uint32_t)(buf->size - (jne_slow + 6));
    /* Not an inline int (a float, a big int, ...): the helper, as before. */
    emit_call_binop_helper(buf, r1, r2, (uintptr_t)jit_mod_helper);
    emit_deopt_check(buf, i);
    *(uint32_t*)(buf->code + jmp_done + 1) = (uint32_t)(buf->size - (jmp_done + 5));
    emit_mov_reg_rax(buf, r0);
}
#define EMIT_MOD(pc_, i_) do { \
        int64_t d_; \
        if (jit_mod_const_divisor(bc, (i_), targets, &d_)) emit_jit_int_mod_const(&buf, (pc_)->r0, (pc_)->r1, (pc_)->r2, d_, (i_)); \
        else emit_jit_int_mod(&buf, (pc_)->r0, (pc_)->r1, (pc_)->r2, (i_)); \
    } while (0)

/* Inline double division; the helper handles big ints and declines
   division by zero so the interpreter raises the error. */
static void emit_jit_div(JITBuffer *buf, int r0, int r1, int r2, int i) {
    JumpList helper = {0};
    emit_float_binop(buf, OP_DIV, r1, r2, &helper);
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    jump_list_patch(buf, &helper, buf->size);
    emit_call_binop_helper(buf, r1, r2, (uintptr_t)jit_div_helper);
    emit_deopt_check(buf, i);
    *(uint32_t*)(buf->code + jmp_done + 1) = (uint32_t)(buf->size - (jmp_done + 5));
    emit_mov_reg_rax(buf, r0);
}

static void emit_jcc_to_instr(JITBuffer *buf, unsigned char cc, int target, JitJump *jumps, int *njumps) {
    jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, cc);
    jumps[*njumps].instr_idx = target; jumps[*njumps].patch_pos = buf->size; (*njumps)++;
    jit_emit_u32(buf, 0);
}

/* Jump to `target` when R[reg] counts as true (sense 1) or false (sense 0).
   Without the bool tag, false is 0, true is 1 and any other value is above 1,
   so one compare settles a bool; the rest ask value_truthy. is_bool: the
   value can only be a bool (jit_tests_bool). */
static void emit_jump_if(JITBuffer *buf, int reg, int is_bool, int sense, int target, JitJump *jumps, int *njumps) {
    JumpList done = {0};
    emit_mov_rax_reg(buf, reg);
    if (is_bool) {
        jit_emit_byte(buf, 0xa8); jit_emit_byte(buf, 0x01);                                                 // test al, 1
        emit_jcc_to_instr(buf, sense ? 0x85 : 0x84, target, jumps, njumps);                               // jnz / jz target
        return;
    }
    emit_mov_rcx_imm64(buf, value_bool(0));
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x31); jit_emit_byte(buf, 0xc8);                          // xor rax, rcx
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0x01); // cmp rax, 1
    emit_jcc_to_instr(buf, sense ? 0x84 : 0x82, target, jumps, njumps);                                   // je / jb target
    emit_jcc_to(buf, sense ? 0x82 : 0x84, &done);                                                         // jb / je done
    emit_mov_arg1_reg(buf, reg);
    emit_mov_rax_imm64(buf, (uintptr_t)value_truthy);
    emit_call_rax(buf);
    jit_emit_byte(buf, 0xa8); jit_emit_byte(buf, 0x01);                                                     // test al, 1
    emit_jcc_to_instr(buf, sense ? 0x85 : 0x84, target, jumps, njumps);                                   // jnz / jz target
    jump_list_patch(buf, &done, buf->size);
}

// Inline comparisons of numbers; produces a bool value. Other types fall back
// to slow_fn, but with `bits` (see jit_bits_right) == and != with a bool or
// none on the right are done here too. With sense >= 0 it is fused with the
// following conditional jump (see jit_fusable_branch): it jumps to `target`
// when the comparison is true (sense 1) or false (sense 0), and produces no
// boolean at all.
static void emit_jit_int_cmp_ex(JITBuffer *buf, int op, int r0, int r1, int r2, const Instruction *small_int, uintptr_t slow_fn, int i,
                                int bits, int sense, int target, JitJump *jumps, int *njumps) {
    uint32_t jne_a, jne_b;
    /* Shifted payloads keep their signed order, so they compare as they are. */
    emit_int_tags_check(buf, r1, r2, small_int, &jne_a, &jne_b);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
    if (small_int) {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x3d); jit_emit_u32(buf, (uint32_t)small_int->arg << 16); // cmp rax, small << 16
    } else {
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe1); jit_emit_byte(buf, 0x10); // shl rcx, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8); // cmp rax, rcx
    }
    /* setcc / jcc condition codes for "true": l, g, le, ge, e */
    int neq = op == OP_NEQ, eq = op == OP_EQ_INT || neq;
    unsigned char cc_true = op == OP_LT_INT ? 0x0c : op == OP_GT_INT ? 0x0f : op == OP_LTE_INT ? 0x0e :
                            op == OP_GTE_INT ? 0x0d : neq ? 0x05 : 0x04;
    if (sense >= 0) {
        emit_jcc_to_instr(buf, (unsigned char)(0x80 | (sense ? cc_true : (cc_true ^ 1))), target, jumps, njumps);
    } else {
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, (unsigned char)(0x90 | cc_true)); jit_emit_byte(buf, 0xc1); // setcc cl
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0xc1); // movzx eax, cl
        emit_or_rax_bool_tag(buf);
    }
    uint32_t jmp_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    uint32_t slow_pos = buf->size;
    /* Ints and doubles compare as doubles: every 48-bit int converts
       exactly, so this matches value_cmp. NaN is unordered, which makes
       every comparison false, as in the interpreter. Anything else (big
       ints, bools, strings, ...) goes to the helper. */
    if (small_int) emit_store_int(buf, small_int);
    JumpList helper = {0};
    emit_load_number_xmm(buf, r1, 0, 0, &helper);
    emit_load_number_xmm(buf, r2, 1, 0, &helper);
    /* a < b is b > a and a <= b is b >= a: "above" conditions are false
       when the operands are unordered. */
    if (op == OP_LT_INT || op == OP_LTE_INT) {
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, 0xc8); // ucomisd xmm1, xmm0
    } else {
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x2e); jit_emit_byte(buf, 0xc1); // ucomisd xmm0, xmm1
    }
    /* "true" is ZF=1 and PF=0 for ==, "above" / "above or equal" otherwise;
       an unordered result (NaN) is false either way. */
    unsigned char fcc_true = (op == OP_LT_INT || op == OP_GT_INT) ? 0x07 : 0x03;   /* a / ae */
    if (sense < 0) {
        if (eq) {
            jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x94); jit_emit_byte(buf, 0xc0); // sete al
            jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x9b); jit_emit_byte(buf, 0xc1); // setnp cl
            jit_emit_byte(buf, 0x20); jit_emit_byte(buf, 0xc8);                         // and al, cl
            if (neq) { jit_emit_byte(buf, 0x34); jit_emit_byte(buf, 0x01); }            // xor al, 1
        } else {
            jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, (unsigned char)(0x90 | fcc_true)); jit_emit_byte(buf, 0xc0); // seta / setae al
        }
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0xc0); // movzx eax, al
        emit_or_rax_bool_tag(buf);
    } else if (eq) {
        if (sense != neq) {   /* jump when equal */
            jit_emit_byte(buf, 0x7a); jit_emit_byte(buf, 0x06);                       // jp +6 (unordered: not equal)
            emit_jcc_to_instr(buf, 0x84, target, jumps, njumps);                    // je target
        } else {
            emit_jcc_to_instr(buf, 0x8a, target, jumps, njumps);                    // jp target
            emit_jcc_to_instr(buf, 0x85, target, jumps, njumps);                    // jne target
        }
    } else {
        /* false is "below or equal" / "below", which unordered also sets */
        emit_jcc_to_instr(buf, (unsigned char)(0x80 | (sense ? fcc_true : (fcc_true ^ 1))), target, jumps, njumps);
    }
    uint32_t jmp_done2 = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    jump_list_patch(buf, &helper, buf->size);
    uint32_t done3 = 0;
    if (bits) {
        /* A bool or none equals only the same bits (see val_eq). */
        JumpList same_bits = {0}, call = {0};
        emit_mov_rcx_reg(buf, r2);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xca); // mov rdx, rcx
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
        jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xea); jit_emit_u32(buf, 0x7ffb); // sub edx, 0x7FFB (string)
        jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0x03); // cmp edx, 3 (string to object)
        emit_jcc_to(buf, 0x86, &call);                                              // jbe
        jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xff); // cmp edx, -1 (bool)
        emit_jcc_to(buf, 0x84, &same_bits);
        jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0x04); // cmp edx, 4 (none)
        emit_jcc_to(buf, 0x85, &call);
        jump_list_patch(buf, &same_bits, buf->size);
        emit_mov_rax_reg(buf, r1);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8); // cmp rax, rcx
        if (sense >= 0) {
            emit_jcc_to_instr(buf, (unsigned char)(0x80 | (sense ? cc_true : (cc_true ^ 1))), target, jumps, njumps);
        } else {
            jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, (unsigned char)(0x90 | cc_true)); jit_emit_byte(buf, 0xc0); // setcc al
            jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0xc0); // movzx eax, al
            emit_or_rax_bool_tag(buf);
        }
        done3 = emit_jmp_fwd(buf);
        jump_list_patch(buf, &call, buf->size);
    }
    emit_call_binop_helper(buf, r1, r2, slow_fn);
    emit_deopt_check(buf, i); /* incomparable operands: the interpreter raises */
    if (sense >= 0) {
        jit_emit_byte(buf, 0xa8); jit_emit_byte(buf, 0x01);                           // test al, 1
        emit_jcc_to_instr(buf, sense ? 0x85 : 0x84, target, jumps, njumps);         // jnz / jz target
    }
    *(uint32_t*)(buf->code + jmp_done2 + 1) = (uint32_t)(buf->size - (jmp_done2 + 5));
    if (bits) *(uint32_t*)(buf->code + done3 + 1) = (uint32_t)(buf->size - (done3 + 5));
    uint32_t done_pos = buf->size;
    if (sense < 0) emit_mov_reg_rax(buf, r0);
    *(uint32_t*)(buf->code + jne_a + 2) = (uint32_t)(slow_pos - (jne_a + 6));
    *(uint32_t*)(buf->code + jne_b + 2) = (uint32_t)(slow_pos - (jne_b + 6));
    *(uint32_t*)(buf->code + jmp_done + 1) = (uint32_t)(done_pos - (jmp_done + 5));
}

/* R[r1] == text, or != with neq, for a literal text (jit_text_right). Only
   another text can be equal. Its length and first eight bytes are compared
   here; slow_fn compares the rest, and texts that are not flat. sense and
   target are as in emit_jit_int_cmp_ex. */
static void emit_text_cmp(JITBuffer *buf, const GCString *text, int neq, int r0, int r1, int r2, uintptr_t slow_fn, int sense, int target,
                          JitJump *jumps, int *njumps) {
    JumpList equal = {0}, unequal = {0}, call = {0};
    emit_mov_rax_reg(buf, r1);
    emit_mov_rcx_imm64(buf, make_value(VAL_STRING, (uintptr_t)text));
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8);                               // cmp rax, rcx
    emit_jcc_to(buf, 0x84, &equal);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                               // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30);     // shr rdx, 48
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, 0x7ffb);                              // cmp edx, 0x7FFB (text)
    emit_jcc_to(buf, 0x85, &unequal);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10);     // shl rax, 16
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10);     // shr rax, 16
    emit_jcc_to(buf, 0x84, &call);                                                                              // jz: the empty text without an object
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_STRING); // cmp byte [rax + type], OBJ_STRING
    emit_jcc_to(buf, 0x85, &call);
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCString, size)); jit_emit_u32(buf, (uint32_t)text->size); // cmp dword [rax + size], size
    emit_jcc_to(buf, 0x85, &unequal);
    for (int k = 0; k < text->size && k < TEXT_CMP_INLINE; ) {
        int left = text->size - k, w = left >= 4 ? 4 : left >= 2 ? 2 : 1;
        if (w == 2) jit_emit_byte(buf, 0x66);
        jit_emit_byte(buf, w == 1 ? 0x80 : 0x81); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)(offsetof(GCString, chars) + k)); // cmp [rax + chars + k], the literal's bytes
        for (int b = 0; b < w; b++) jit_emit_byte(buf, (uint8_t)text->chars[k + b]);
        emit_jcc_to(buf, 0x85, &unequal);
        k += w;
    }
    if (text->size <= TEXT_CMP_INLINE) emit_jmp_to(buf, &equal);
    jump_list_patch(buf, &call, buf->size);
    emit_call_binop_helper(buf, r1, r2, slow_fn);
    if (sense >= 0) {
        jit_emit_byte(buf, 0xa8); jit_emit_byte(buf, 0x01);                                                     // test al, 1
        emit_jcc_to_instr(buf, sense ? 0x85 : 0x84, target, jumps, njumps);
    }
    uint32_t called = emit_jmp_fwd(buf);
    /* The answer that jumps comes first and the other one falls through. */
    int first_equal = sense >= 0 ? sense != neq : 1;
    jump_list_patch(buf, first_equal ? &equal : &unequal, buf->size);
    if (sense < 0) emit_mov_rax_imm64(buf, value_bool(!neq));
    uint32_t over = emit_jmp_fwd(buf);
    if (sense >= 0) { jumps[*njumps].instr_idx = target; jumps[*njumps].patch_pos = over + 1; (*njumps)++; }
    jump_list_patch(buf, first_equal ? &unequal : &equal, buf->size);
    if (sense < 0) { emit_mov_rax_imm64(buf, value_bool(neq)); emit_jmp_here(buf, over); }
    emit_jmp_here(buf, called);
    if (sense < 0) emit_mov_reg_rax(buf, r0);
}

/* R[r1] < text and the like, for a literal text. Where the first bytes differ
   they decide, and a literal of one byte leaves only the lengths after that.
   Otherwise slow_fn compares. An empty text reads as a zero byte, which is
   less than any literal's. */
static void emit_text_order(JITBuffer *buf, const GCString *text, int op, int r0, int r1, int r2, uintptr_t slow_fn, int i, int sense, int target,
                            JitJump *jumps, int *njumps) {
    JumpList call = {0}, decided = {0};
    unsigned char first = (unsigned char)text->chars[0];
    if (first) {
        emit_mov_rax_reg(buf, r1);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                           // mov rdx, rax
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
        jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, 0x7ffb);                          // cmp edx, 0x7FFB (text)
        emit_jcc_to(buf, 0x85, &call);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe0); jit_emit_byte(buf, 0x10); // shl rax, 16
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xe8); jit_emit_byte(buf, 0x10); // shr rax, 16
        emit_jcc_to(buf, 0x84, &call);
        jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_STRING); // cmp byte [rax + type], OBJ_STRING
        emit_jcc_to(buf, 0x85, &call);
        jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0x50); jit_emit_byte(buf, (uint8_t)offsetof(GCString, chars)); // movzx edx, byte [rax + chars]
        jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, first);                           // cmp edx, first
        if (text->size == 1) {
            emit_jcc_to(buf, 0x85, &decided);
            jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0x78); jit_emit_byte(buf, (uint8_t)offsetof(GCString, size)); jit_emit_byte(buf, 0x01); // cmp dword [rax + size], 1
        } else emit_jcc_to(buf, 0x84, &call);
        jump_list_patch(buf, &decided, buf->size);
        /* setcc / jcc condition codes: l, g, le, ge */
        unsigned char cc = op == OP_LT || op == OP_LT_INT ? 0x0c : op == OP_GT || op == OP_GT_INT ? 0x0f : op == OP_LTE || op == OP_LTE_INT ? 0x0e : 0x0d;
        if (sense >= 0) emit_jcc_to_instr(buf, (unsigned char)(0x80 | (sense ? cc : cc ^ 1)), target, jumps, njumps);
        else {
            jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, (unsigned char)(0x90 | cc)); jit_emit_byte(buf, 0xc0); // setcc al
            jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0xb6); jit_emit_byte(buf, 0xc0);                       // movzx eax, al
            emit_or_rax_bool_tag(buf);
        }
    }
    uint32_t done = first ? emit_jmp_fwd(buf) : 0;
    jump_list_patch(buf, &call, buf->size);
    emit_call_binop_helper(buf, r1, r2, slow_fn);
    emit_deopt_check(buf, i);   /* not a text: the interpreter raises */
    if (sense >= 0) {
        jit_emit_byte(buf, 0xa8); jit_emit_byte(buf, 0x01);                                                     // test al, 1
        emit_jcc_to_instr(buf, sense ? 0x85 : 0x84, target, jumps, njumps);
    }
    if (first) emit_jmp_here(buf, done);
    if (sense < 0) emit_mov_reg_rax(buf, r0);
}

/* R[r0] = R[r1] as a text. A text and a small int are taken as they are. */
static void emit_to_text(JITBuffer *buf, int r0, int r1, int i) {
    JumpList done = {0};
    emit_mov_rax_reg(buf, r1);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                           // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, 0x7ffb);                          // cmp edx, 0x7FFB (text)
    emit_jcc_to(buf, 0x84, &done);
    jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_u32(buf, 0x7ff8);                          // cmp edx, 0x7FF8 (int)
    emit_jcc_to(buf, 0x84, &done);
    emit_mov_arg1_reg(buf, r1);
    emit_mov_rax_imm64(buf, (uintptr_t)jit_to_text);
    emit_call_rax(buf);
    emit_deopt_check(buf, i);
    jump_list_patch(buf, &done, buf->size);
    emit_mov_reg_rax(buf, r0);
}
static void emit_join_text(JITBuffer *buf, const Instruction *pc, int i) {
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xe2);                               // mov r10, r12
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xc2); jit_emit_u32(buf, pc->r1 * 8); // add r10, r1*8
    emit_mov_arg1_r10(buf);
    emit_mov_arg2_imm64(buf, (uint64_t)pc->arg);
    emit_mov_rax_imm64(buf, (uintptr_t)jit_join_text);
    emit_call_rax(buf);
    emit_deopt_check(buf, i);
    emit_mov_reg_rax(buf, pc->r0);
}

/* In the x86 compile loops: the comparison at i, fused with the jump at
   i + 1 when jit_fusable_branch allows it (the jump is then done, so the
   loop moves past it). Uses the loop's buf, pc, i, offsets, jumps,
   jump_count, targets and cmp_fn. */
#define EMIT_CMP_MAYBE_FUSED(cmp_op) do { \
        int sense_ = jit_fusable_branch(bc, i, targets), bits_ = jit_bits_right(bc, i); \
        const GCString *text_ = jit_text_right(bc, i, targets); \
        if (text_) { \
            int target_ = sense_ >= 0 ? bc->code[i + 1].arg : 0; \
            if (jit_is_equality(pc->op)) emit_text_cmp(&buf, text_, pc->op == OP_NEQ, pc->r0, pc->r1, pc->r2, cmp_fn, sense_, target_, jumps, &jump_count); \
            else emit_text_order(&buf, text_, pc->op, pc->r0, pc->r1, pc->r2, cmp_fn, i, sense_, target_, jumps, &jump_count); \
            if (sense_ >= 0) { i++; offsets[i] = buf.size; } \
        } else if (sense_ >= 0) { \
            emit_jit_int_cmp_ex(&buf, (cmp_op), pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), cmp_fn, i, bits_, sense_, bc->code[i + 1].arg, jumps, &jump_count); \
            i++; \
            offsets[i] = buf.size; \
        } else { \
            emit_jit_int_cmp(&buf, (cmp_op), pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), cmp_fn, i, bits_); \
        } \
    } while (0)

static void emit_jit_int_cmp(JITBuffer *buf, int op, int r0, int r1, int r2, const Instruction *small_int, uintptr_t slow_fn, int i, int bits) {
    emit_jit_int_cmp_ex(buf, op, r0, r1, r2, small_int, slow_fn, i, bits, -1, 0, NULL, NULL);
}

/* R[r0] = R[r1].name. Fast path in machine code for an instance whose
   field sits where this instruction found it last time: cache[0] of the
   instruction holds that entry number + 1 and the interned key, both
   written by glow_get_property. The entry still holding that exact key
   means it is that field (keys are unique), so the check needs no class
   or layout of its own. A miss, a non-instance, or a field holding a bound
   method (which glow_get_property may rebind) goes to the helper.
   Where a dict has been, it is looked at first: cache[1] has the entry of
   that name (see dict_get_named).
   Uses rax, rcx, rdx, r10, r11. */
static void emit_get_property(JITBuffer *buf, Instruction *pc, Instruction *orig_pc, int i) {
    JumpList slow = {0};
    uint32_t dict_done = 0;
    emit_mov_rax_reg(buf, pc->r1);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                          // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    emit_mov_r11_imm64(buf, MASK_PAYLOAD);
    if (orig_pc->cache[1].val > 0) {
        jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfd); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FFD (dict)
        uint32_t other = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);                             // jne other
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x21); jit_emit_byte(buf, 0xd8);                          // and rax, r11
        emit_mov_r10_imm64(buf, (uintptr_t)&orig_pc->cache[1]);
        jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x8a); emit_disp32(buf, offsetof(CacheEntry, val)); // mov rcx, [r10+val]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xe9); jit_emit_byte(buf, 0x01); // sub rcx, 1
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x90); emit_disp32(buf, offsetof(Dict, capacity)); // movsxd rdx, dword [rax+capacity]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd1);                          // cmp rcx, rdx
        emit_jcc_to(buf, 0x83, &slow);                                                                          // jae: past the end
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x90); emit_disp32(buf, offsetof(Dict, keys)); // mov rdx, [rax+keys]
        emit_mov_r10_imm64(buf, make_value(VAL_STRING, (uintptr_t)orig_pc->cache[1].key));
        jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0x14); jit_emit_byte(buf, 0xca); // cmp [rdx+rcx*8], r10
        emit_jcc_to(buf, 0x85, &slow);
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x90); emit_disp32(buf, offsetof(Dict, values)); // mov rdx, [rax+values]
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0xca); // mov rax, [rdx+rcx*8]
        dict_done = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
        *(uint32_t*)(buf->code + other + 2) = (uint32_t)(buf->size - (other + 6));
    }
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfe); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FFE (object)
    emit_jcc_to(buf, 0x85, &slow);
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x21); jit_emit_byte(buf, 0xd8);                          // and rax, r11
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc0);                          // test rax, rax
    emit_jcc_to(buf, 0x84, &slow);
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_INSTANCE); // cmp byte [rax+type], OBJ_INSTANCE
    emit_jcc_to(buf, 0x85, &slow);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x80); emit_disp32(buf, offsetof(Instance, properties)); // mov rax, [rax+properties]
    emit_mov_r10_imm64(buf, (uintptr_t)&orig_pc->cache[0]);
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x8a); emit_disp32(buf, offsetof(CacheEntry, val)); // mov rcx, [r10+val]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xe9); jit_emit_byte(buf, 0x01); // sub rcx, 1
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x90); emit_disp32(buf, offsetof(Dict, capacity)); // movsxd rdx, dword [rax+capacity]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xd1);                          // cmp rcx, rdx
    emit_jcc_to(buf, 0x83, &slow);                                                                          // jae: no entry cached (-1) or past the end
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x90); emit_disp32(buf, offsetof(Dict, keys)); // mov rdx, [rax+keys]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x14); jit_emit_byte(buf, 0xca); // mov rdx, [rdx+rcx*8]
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xd2);                          // mov r10, rdx  (r10 reloaded below)
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr r10, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfb); jit_emit_byte(buf, 0x7f); // cmp r10w, 0x7FFB (string)
    emit_jcc_to(buf, 0x85, &slow);
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x21); jit_emit_byte(buf, 0xda);                          // and rdx, r11
    emit_mov_r10_imm64(buf, (uintptr_t)&orig_pc->cache[0]);
    jit_emit_byte(buf, 0x49); jit_emit_byte(buf, 0x3b); jit_emit_byte(buf, 0x92); emit_disp32(buf, offsetof(CacheEntry, key)); // cmp rdx, [r10+key]
    emit_jcc_to(buf, 0x85, &slow);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x90); emit_disp32(buf, offsetof(Dict, values)); // mov rdx, [rax+values]
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0xca); // mov rax, [rdx+rcx*8]
    /* A bound method in a field takes the helper (it may rebind it). */
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                          // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfe); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FFE
    uint32_t not_obj = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x85); jit_emit_u32(buf, 0);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                          // mov rdx, rax
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x21); jit_emit_byte(buf, 0xda);                          // and rdx, r11
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xd2);                          // test rdx, rdx
    uint32_t null_obj = buf->size; jit_emit_byte(buf, 0x0f); jit_emit_byte(buf, 0x84); jit_emit_u32(buf, 0);
    jit_emit_byte(buf, 0x80); jit_emit_byte(buf, 0xba); emit_disp32(buf, offsetof(GCObject, type)); jit_emit_byte(buf, OBJ_BOUND_METHOD); // cmp byte [rdx+type], OBJ_BOUND_METHOD
    emit_jcc_to(buf, 0x84, &slow);
    uint32_t fast_done = buf->size;
    *(uint32_t*)(buf->code + not_obj + 2) = (uint32_t)(fast_done - (not_obj + 6));
    *(uint32_t*)(buf->code + null_obj + 2) = (uint32_t)(fast_done - (null_obj + 6));
    uint32_t jmp_store = buf->size; jit_emit_byte(buf, 0xe9); jit_emit_u32(buf, 0);
    jump_list_patch(buf, &slow, buf->size);
    emit_mov_arg1_reg(buf, pc->r1);
    emit_mov_arg2_imm64(buf, (uintptr_t)pc->ptr);
    emit_mov_arg3_imm64(buf, (uintptr_t)orig_pc);
    emit_mov_rax_imm64(buf, (uintptr_t)jit_get_property_helper);
    emit_call_rax(buf);
    emit_deopt_check(buf, i);
    *(uint32_t*)(buf->code + jmp_store + 1) = (uint32_t)(buf->size - (jmp_store + 5));
    if (dict_done) *(uint32_t*)(buf->code + dict_done + 1) = (uint32_t)(buf->size - (dict_done + 5));
    emit_mov_reg_rax(buf, pc->r0);
}

/* R[r0] = R[r1]["key"] with a literal key. In a dict the key is found as
   dict_find_text finds it, but by address: a key that is the same text in
   another object is left to glow_index_key_jit, which puts the shared string in
   its place. Uses rax, rcx, rdx and r8 to r11. */
static void emit_index_key(JITBuffer *buf, Instruction *pc, int i) {
    ConstKey c = jit_const_key_of(pc);
    JumpList slow = {0}, absent = {0};
    emit_mov_rax_reg(buf, pc->r1);
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x89); jit_emit_byte(buf, 0xc2);                          // mov rdx, rax
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x30); // shr rdx, 48
    jit_emit_byte(buf, 0x66); jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xfa); jit_emit_byte(buf, 0xfd); jit_emit_byte(buf, 0x7f); // cmp dx, 0x7FFD (dict)
    emit_jcc_to(buf, 0x85, &slow);                                                                          // jne
    emit_and_rax_payload(buf);
    jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xb8); emit_disp32(buf, offsetof(Dict, capacity)); jit_emit_byte(buf, 0); // cmp dword [rax+capacity], 0
    emit_jcc_to(buf, 0x84, &slow);                                                                          // je: it has no index yet
    emit_mov_r10_imm64(buf, c.key);
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x98); emit_disp32(buf, offsetof(Dict, index)); // mov r11, [rax+index]
    jit_emit_byte(buf, 0x4c); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x88); emit_disp32(buf, offsetof(Dict, keys));  // mov r9, [rax+keys]
    jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x90); emit_disp32(buf, offsetof(Dict, index_cap));        // mov edx, [rax+index_cap]
    jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xea); jit_emit_byte(buf, 0x01);                          // sub edx, 1
    jit_emit_byte(buf, 0xb9); jit_emit_u32(buf, c.hash);                                                    // mov ecx, hash
    uint32_t look = buf->size;
    jit_emit_byte(buf, 0x21); jit_emit_byte(buf, 0xd1);                                                    // and ecx, edx
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x63); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0x8b); // movsxd r8, dword [r11+rcx*4]
    jit_emit_byte(buf, 0x4d); jit_emit_byte(buf, 0x85); jit_emit_byte(buf, 0xc0);                          // test r8, r8
    emit_jcc_to(buf, 0x88, &absent);                                                                        // js: empty or removed
    jit_emit_byte(buf, 0x4f); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0x14); jit_emit_byte(buf, 0xc1); // cmp [r9+r8*8], r10
    jit_emit_byte(buf, 0x74); jit_emit_byte(buf, 5);                                                        // je found
    jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xc1); jit_emit_byte(buf, 0x01);                          // add ecx, 1
    jit_emit_byte(buf, 0xeb); jit_emit_byte(buf, (uint8_t)(look - (buf->size + 1)));                        // jmp look
    jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x80); emit_disp32(buf, offsetof(Dict, values)); // found: mov rax, [rax+values]
    jit_emit_byte(buf, 0x4a); jit_emit_byte(buf, 0x8b); jit_emit_byte(buf, 0x04); jit_emit_byte(buf, 0xc0); // mov rax, [rax+r8*8]
    if (!c.none) {   /* none in the entry: the method */
        emit_mov_rcx_imm64(buf, value_none());
        jit_emit_byte(buf, 0x48); jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xc8);                      // cmp rax, rcx
        emit_jcc_to(buf, 0x84, &slow);
    }
    uint32_t done = emit_jmp_fwd(buf), gives_none = 0;
    if (c.none) {
        /* Nothing in the first place looked at: the dict does not have it. */
        jump_list_patch(buf, &absent, buf->size);
        jit_emit_byte(buf, 0x81); jit_emit_byte(buf, 0xe2); jit_emit_u32(buf, c.hash);                     // and edx, hash
        jit_emit_byte(buf, 0x39); jit_emit_byte(buf, 0xca);                                                // cmp edx, ecx
        emit_jcc_to(buf, 0x85, &slow);
        jit_emit_byte(buf, 0x41); jit_emit_byte(buf, 0x83); jit_emit_byte(buf, 0xf8); jit_emit_byte(buf, 0xff); // cmp r8d, DICT_EMPTY
        emit_jcc_to(buf, 0x85, &slow);
        emit_mov_rax_imm64(buf, value_none());
        gives_none = emit_jmp_fwd(buf);
    } else jump_list_patch(buf, &absent, buf->size);
    jump_list_patch(buf, &slow, buf->size);
    emit_mov_arg1_reg(buf, pc->r1); emit_mov_arg2_reg(buf, pc->r2);
    emit_mov_rax_imm64(buf, (uintptr_t)glow_index_key_jit);
    emit_call_rax(buf);
    emit_deopt_check(buf, i);
    emit_jmp_here(buf, done);
    if (gives_none) emit_jmp_here(buf, gives_none);
    emit_mov_reg_rax(buf, pc->r0);
}

#include "jit_loops_x64.h"

/* Before the jump at i back to a loop's start. */
static void emit_round_end(JITBuffer *buf, Bytecode *bc, const JitLoops *loops, int i) {
    emit_gil_poll(buf);
    if (bc->loops_hot || !loops->end || !loops->end[bc->code[i].arg]) return;
    emit_mov_rax_imm64(buf, (uintptr_t)&bc->loop_rounds);
    jit_emit_byte(buf, 0xff); jit_emit_byte(buf, 0x08);   // dec dword [rax]
    jit_emit_byte(buf, 0x75);                             // jnz skip
    uint32_t pos = buf->size; jit_emit_byte(buf, 0);
    emit_mov_arg1_imm64(buf, (uintptr_t)bc);
    lc_mov(buf, ARG2, 12);                                // R
    emit_mov_arg3_imm64(buf, (uintptr_t)&bc->code[bc->code[i].arg]);
    emit_mov_rax_imm64(buf, (uintptr_t)jit_loops_hot);
    emit_call_rax(buf);
    emit_side_exit(buf, i);
    if (pos < buf->size) buf->code[pos] = (uint8_t)(buf->size - (pos + 1));
}

 void jit_compile_ext(Bytecode *bc, FuncEntry *fe, TypeSignature current_sig) {
    (void)current_sig;
    if (!fe) fe = bc->owner;
    if (bc->jit_code || bc->jit_failed) return;
    if (jit_keep_baseline(bc, fe)) return;

    if (jit_tail_calls_rest(bc)) { jit_debug_skipped(bc, fe, "tail call to a ...rest function", OP_TAIL_CALL); bc->jit_failed = 1; return; }
    for (int i = 0; i < bc->count; i++) {
        Instruction *pc = &bc->code[i];
        switch (pc->op) {
            case OP_CONST_INT: case OP_CONST_FLOAT: case OP_CONST_BOOL:
            case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET:
            case OP_MOVE: case OP_NOP:
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_GET_PROPERTY: case OP_SET_PROPERTY: case OP_JUMP:
            case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: case OP_RETURN:
            case OP_CALL: case OP_CALL_VALUE: case OP_CALL_SELF_FAST: case OP_CALL_METHOD:
            case OP_INDEX: case OP_STORE_INDEX:
            case OP_TAIL_CALL:
            case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
            case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            case OP_LOAD_LOCAL: case OP_STORE_LOCAL:
            case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
            case OP_MOD: case OP_POW: case OP_NEG: case OP_CONST_STRING: case OP_CHECK_TYPE:
            case OP_LIST_LITERAL: case OP_DICT_LITERAL: case OP_ITER_START: case OP_ITER_INDEX: case OP_ITER_NEXT:
            case OP_NOT: case OP_IN: case OP_SLICE: case OP_SKIP: case OP_STOP: case OP_ITER_NEXT2:
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_FLOORDIV: case OP_BITNOT:
            case OP_SHOW: case OP_THROW: case OP_APPEND: case OP_LAMBDA: case OP_CHECK_UNPACK: case OP_TO_TEXT: case OP_JOIN_TEXT:
                break;
            default: jit_debug_skipped(bc, fe, "unsupported", pc->op); bc->jit_failed = 1; return;
        }
    }

    /* Recursive functions that also call other functions or store into
       lists used to be kept out of compiled code: the self-call path once
       reused the caller's register window. jit_self_call_direct now gives
       every call a fresh frame above vm_stack_top (as the interpreter's
       DO_CALL does), so they compile like any other function
       (tests/regress_jit_recursive_calls.glow). */

    JitLoops loops = jit_find_loops(bc);
    size_t size = jit_buffer_size(bc, &loops);
    uint8_t *code = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) { bc->jit_failed = 1; jit_loops_free(&loops); return; }
    JITBuffer buf = {code, 0, size, 0};

    // Prologue
    x86_loop_slots = loops.nslots;
    x86_pins = jit_has_loop(bc);
    x86_direct = jit_wants_state(bc, fe, 0);
    x86_self_call_count = 0;
    int has_entry = x86_has_entry = fe && fe->body;
    unsigned char *targets = jit_jump_targets(bc);
    x86_direct_cell = jit_counts_rounds(bc, &loops, targets) && has_entry && bc == fe->body ? &bc->direct_entry : NULL;   /* better code may follow */
    emit_prologue(&buf);
    uint32_t direct_resume = buf.size;
    int vars, temps;
    jit_variables(bc, fe, &vars, &temps);
    emit_zero_registers(&buf, temps, bc->local_count);
    uint32_t body_start = buf.size;   /* where a self tail call starts again */
    emit_zero_registers(&buf, vars, temps);

    uint32_t *offsets = calloc(bc->count + 1, sizeof(uint32_t));
    JitJump *jumps = calloc((size_t)bc->count * 7 + 4 + loops.extra_jumps, sizeof(*jumps)); /* a fused compare-and-branch adds up to five, its fast copy three */
    int jump_count = 0;

    for (int i = 0; i < bc->count; i++) {
        emit_loop_fills(&buf, &loops, i);
        if (bc->loops_hot) emit_loop_copy(&buf, bc, fe && fe->body ? fe->body : bc, &loops, targets, i, jumps, &jump_count);
        offsets[i] = buf.size;
        Instruction *pc = &bc->code[i];
        Instruction *orig_pc = (fe && fe->body) ? &fe->body->code[i] : pc;
        switch (pc->op) {
            case OP_CONST_INT: if (!jit_const_unstored(bc, i, targets)) emit_store_int(&buf, pc); break;
            case OP_CONST_FLOAT: emit_mov_rax_imm64(&buf, *(uint64_t*)pc->ptr); emit_mov_reg_rax(&buf, pc->r0); break;
            case OP_CONST_BOOL: emit_mov_rax_imm64(&buf, value_bool(pc->arg)); emit_mov_reg_rax(&buf, pc->r0); break;
            case OP_LOAD_VAR: {
                if (bc->captures) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)orig_pc);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_load_captured);
                    emit_call_rax(&buf);
                    emit_deopt_check(&buf, i);
                    emit_mov_reg_rax(&buf, pc->r0);
                    break;
                }
                emit_mov_rcx_imm64(&buf, (uintptr_t)&glow_vm->globals.values);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x8b); jit_emit_byte(&buf, 0x09);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x8b); jit_emit_byte(&buf, 0x81);
                jit_emit_u32(&buf, pc->arg * 8);
                /* A global never declared anywhere reads as none here; the
                   interpreter raises "name is not defined" for it. Declared
                   stays declared, so declared globals need no check. */
                if (!global_slot_declared(pc->arg)) emit_deopt_if_rax_eq(&buf, value_none(), i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_STORE_VAR:
            case OP_STORE_LET: {
                if (bc->captures && pc->op == OP_STORE_VAR) {
                    emit_mov_arg2_reg(&buf, pc->r0);
                    emit_mov_arg1_imm64(&buf, (uintptr_t)orig_pc);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_store_captured);
                    emit_call_rax(&buf);
                    break;
                }
                emit_mov_rax_reg(&buf, pc->r0);
                emit_mov_rcx_imm64(&buf, (uintptr_t)&glow_vm->globals.values);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x8b); jit_emit_byte(&buf, 0x09);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0x81);
                jit_emit_u32(&buf, pc->arg * 8);
                break;
            }
            case OP_MOVE: emit_mov_rax_reg(&buf, pc->r1); emit_mov_reg_rax(&buf, pc->r0); break;
            case OP_NOP: break;
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV: {
                /* Integer fast paths with the interpreter's own helpers as the
                   slow path, so every type combination behaves identically. */
                if (pc->op == OP_ADD || pc->op == OP_SUB) {
                    emit_jit_int_arith(&buf, (pc->op == OP_SUB ? 1 : 0), pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), (pc->op == OP_SUB ? (uintptr_t)jit_int_sub : (uintptr_t)jit_int_add), i);
                } else if (pc->op == OP_MUL) {
                    emit_jit_int_mul(&buf, pc->r0, pc->r1, pc->r2, i);
                } else {
                    /* The helper declines division by zero so the interpreter
                       raises the error. */
                    emit_jit_div(&buf, pc->r0, pc->r1, pc->r2, i);
                }
                break;
            }
            case OP_GET_PROPERTY: emit_get_property(&buf, pc, orig_pc, i); break;
            case OP_SET_PROPERTY: {
                emit_mov_arg1_reg(&buf, pc->r0);
                emit_mov_arg2_imm64(&buf, (uintptr_t)pc->ptr);
                emit_mov_arg3_reg(&buf, pc->r1);
                emit_mov_arg4_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_set_property_helper);
                emit_call_rax(&buf);
                break;
            }
            case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ: {
                uintptr_t cmp_fn =
                    pc->op == OP_LT   ? (uintptr_t)jit_val_lt  :
                    pc->op == OP_GT   ? (uintptr_t)jit_val_gt  :
                    pc->op == OP_LTE  ? (uintptr_t)jit_val_lte :
                    pc->op == OP_GTE  ? (uintptr_t)jit_val_gte :
                    pc->op == OP_EQ   ? (uintptr_t)jit_val_eq  : (uintptr_t)jit_val_neq;
                EMIT_CMP_MAYBE_FUSED(pc->op == OP_LT ? OP_LT_INT : pc->op == OP_GT ? OP_GT_INT : pc->op == OP_LTE ? OP_LTE_INT :
                                     pc->op == OP_GTE ? OP_GTE_INT : pc->op == OP_EQ ? OP_EQ_INT : OP_NEQ);
                break;
            }
            /* not, in and slices call the interpreter's own routines; skip
               and stop are jumps (a stop outside any loop ends the code, which
               the interpreter does). Without these a loop containing one left
               compiled code on every pass. */
            case OP_NOT:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)glow_not);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_IN:
                emit_call_binop_helper(&buf, pc->r1, pc->r2, (uintptr_t)glow_in);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_SLICE:
                emit_mov_arg1_reg(&buf, pc->r1); emit_mov_arg2_reg(&buf, pc->r2); emit_mov_arg3_reg(&buf, pc->r2 + 1);
                emit_mov_rax_imm64(&buf, (uintptr_t)glow_slice);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_SKIP: case OP_STOP:
                if (pc->arg >= 0) { if (pc->arg <= i) emit_round_end(&buf, bc, &loops, i); jit_emit_byte(&buf, 0xe9); jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++; }
                else if (pc->op == OP_STOP) emit_side_exit(&buf, i);
                break;
            case OP_JUMP: { if (pc->arg <= i) emit_round_end(&buf, bc, &loops, i); jit_emit_byte(&buf, 0xe9); jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++; break; }
            case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
                if (pc->arg <= i) emit_round_end(&buf, bc, &loops, i);
                emit_jump_if(&buf, pc->r0, jit_tests_bool(bc, i, targets), pc->op == OP_JUMP_IF_TRUE, pc->arg, jumps, &jump_count);
                break;
             case OP_CALL_SELF_FAST: {
                 if (fe) emit_self_call_direct(&buf, fe, pc, i);
                 else emit_side_exit(&buf, i);
                 break;
             }
             case OP_CALL:
             case OP_CALL_VALUE: {
                /* Always go through the runtime helpers: they set up a fresh
                   frame above vm_stack_top and finish deopts in the
                   interpreter. (An inline-cache jump straight into the
                   callee's compiled code used to reuse the caller's register
                   window and passed the callee's register 0 as its deopt-pc
                   out-parameter.) */
                FuncEntry *target_fe = (pc->op == OP_CALL) ? func_get((const char*)pc->ptr) : NULL;
                uint32_t len_done;
                int len_fast = emit_len_fast(&buf, pc, i, targets, &len_done);
                int direct_fast = x86_direct && (jit_direct_target(pc, target_fe) || jit_calls_function(bc, i));
                JitSuper super;
                int super_fast = !direct_fast && x86_direct && jit_super_target(bc, i, &super);
                uint32_t direct_done = super_fast ? emit_super_call(&buf, &super, orig_pc, i) : direct_fast ? emit_direct_call(&buf, target_fe, pc, orig_pc, i, 0) : 0;
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r2 * 8); // add r10, r2*8
                emit_mov_arg4_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_arg3_r10(&buf);
                emit_mov_arg2_imm64(&buf, (uint64_t)pc->arg);
                if (jit_calls_nested(bc, pc, target_fe)) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)pc->ptr);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_nested_helper);
                } else if (target_fe) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)target_fe);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper);
                } else if (pc->op == OP_CALL) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)pc->ptr);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper_name);
                } else {
                    emit_mov_arg1_reg(&buf, pc->r1);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper_val);
                }
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                emit_exception_check(&buf, i);
                if (direct_fast || super_fast) emit_slow_way(&buf, direct_done);
                if (len_fast) emit_jmp_here(&buf, len_done);
                break;
            }
            case OP_CALL_METHOD: {
                int ap = jit_is_list_append(pc);
                uint32_t ap_done = ap ? emit_list_append_fast(&buf, pc->r1, APPEND_VALUE(pc), pc->r0) : 0;
                FuncEntry *method = x86_direct ? jit_method_target(orig_pc) : NULL;
                uint32_t direct_done = method ? emit_direct_call(&buf, method, pc, orig_pc, i, 0) : 0;
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_arg2_imm64(&buf, (uintptr_t)pc->ptr);
                emit_mov_arg3_imm64(&buf, (uint64_t)pc->arg);
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12 (R base)
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r2 * 8); // add r10, pc->r2 * 8
                emit_mov_arg4_r10(&buf);
                emit_mov_arg5_imm64(&buf, (uintptr_t)orig_pc);
                emit_method_helper_call(&buf, orig_pc);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                emit_exception_check(&buf, i);
                if (method) emit_slow_way(&buf, direct_done);
                if (ap) emit_jmp_here(&buf, ap_done);
                break;
            }
            case OP_TAIL_CALL: {
                FuncEntry *target_fe = (pc->ptr) ? func_get((const char*)pc->ptr) : NULL;
                if (target_fe && target_fe == fe) {
                    for (int k = 0; k < pc->arg && k < fe->param_count; k++) {
                        emit_mov_rax_reg(&buf, pc->r2 + k);
                        emit_mov_reg_rax(&buf, k);
                    }
                    emit_zero_registers(&buf, pc->arg, fe->param_count);   /* arguments not given */
                    jit_emit_byte(&buf, 0xe9);
                    jumps[jump_count].instr_idx = -1; // Special index for body_start
                    jumps[jump_count].patch_pos = buf.size;
                    jit_emit_u32(&buf, 0);
                    jump_count++;
                } else {
                    jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // r10 = R
                    jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r2 * 8); // r10 points to args
                    emit_mov_arg4_imm64(&buf, (uintptr_t)orig_pc);
                    emit_mov_arg3_r10(&buf);
                    emit_mov_arg2_imm64(&buf, (uint64_t)pc->arg);
                    if (jit_calls_nested(bc, pc, target_fe)) {
                        emit_mov_arg1_imm64(&buf, (uintptr_t)pc->ptr);
                        emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_nested_helper);
                    } else if (target_fe) {
                        emit_mov_arg1_imm64(&buf, (uintptr_t)target_fe);
                        emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper);
                    } else {
                        emit_mov_arg1_reg(&buf, pc->r1);
                        emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper_val);
                    }
                    emit_pop_frame(&buf);
                    jit_emit_byte(&buf, 0xff); jit_emit_byte(&buf, 0xe0); // jmp rax
                }
                break;
            }
            case OP_INDEX: {
                if (jit_const_key(pc, i, targets, pc->r2)) emit_index_key(&buf, pc, i);
                else emit_fast_index(&buf, pc, i, loops.nslots ? loops.slot[i] : 0);
                break;
            }
            case OP_STORE_INDEX: {
                int literal_key = jit_const_key(pc, i, targets, pc->r1);
                if (literal_key) {
                    emit_mov_arg1_reg(&buf, pc->r0); emit_mov_arg2_reg(&buf, pc->r1); emit_mov_arg3_reg(&buf, pc->r2);
                    emit_mov_rax_imm64(&buf, (uintptr_t)glow_store_index_key_jit);
                    emit_call_rax(&buf);
                    emit_deopt_check(&buf, i);
                } else emit_fast_store_index(&buf, pc, i, loops.nslots ? loops.slot[i] : 0);
                break;
            }
            case OP_LOAD_LOCAL: {
                emit_mov_rax_reg(&buf, pc->arg);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_STORE_LOCAL: {
                emit_mov_rax_reg(&buf, pc->r0);
                emit_mov_reg_rax(&buf, pc->arg);
                break;
            }
            case OP_ADD_INT: {
                emit_jit_int_arith(&buf, 0, pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), (uintptr_t)jit_int_add, i);
                break;
            }
            case OP_SUB_INT: {
                emit_jit_int_arith(&buf, 1, pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), (uintptr_t)jit_int_sub, i);
                break;
            }
            case OP_MUL_INT: {
                emit_jit_int_mul(&buf, pc->r0, pc->r1, pc->r2, i);
                break;
            }
            case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT: {
                uintptr_t cmp_fn =
                    pc->op == OP_LT_INT ? (uintptr_t)jit_int_lt :
                    pc->op == OP_GT_INT ? (uintptr_t)jit_int_gt :
                    pc->op == OP_LTE_INT ? (uintptr_t)jit_int_lte :
                    pc->op == OP_GTE_INT ? (uintptr_t)jit_int_gte : (uintptr_t)jit_int_eq;
                EMIT_CMP_MAYBE_FUSED(pc->op);
                break;
            }
            case OP_MOD: EMIT_MOD(pc, i); break;
            case OP_POW:
                emit_call_binop_helper(&buf, pc->r1, pc->r2, (uintptr_t)jit_pow_helper);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_FLOORDIV:
                emit_call_binop_helper(&buf, pc->r1, pc->r2, jit_bitop_fn(pc->op));
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_CHECK_UNPACK:
                emit_mov_arg1_reg(&buf, pc->r0);
                emit_mov_arg2_imm64(&buf, (uint64_t)pc->arg);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_check_unpack);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                break;
            case OP_BITNOT:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_bitnot_helper);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_NEG:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_neg_helper);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_CHECK_TYPE:   /* a mismatch: the interpreter raises */
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_type_check_helper((GlowType)pc->arg));
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_CONST_STRING:
                /* A literal's string is created once and kept for good, so
                   its value goes straight into the code. */
                emit_mov_rax_imm64(&buf, (uint64_t)jit_const_string((const char*)pc->ptr));
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_SHOW:
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r0 * 8); // add r10, r0*8
                emit_mov_arg1_r10(&buf);
                emit_mov_arg2_imm64(&buf, (uint64_t)(pc->arg < 0 ? 0 : pc->arg));
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_show);
                emit_call_rax(&buf);
                emit_exception_check(&buf, i);
                break;
            /* Rare: the interpreter raises it, with its try tables. */
            case OP_THROW: emit_side_exit(&buf, i); break;
            case OP_LIST_LITERAL: case OP_DICT_LITERAL:
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r1 * 8); // add r10, r1*8
                emit_mov_arg1_r10(&buf);
                emit_mov_arg2_imm64(&buf, (uint64_t)(pc->arg < 0 ? 0 : pc->arg));
                emit_mov_rax_imm64(&buf, pc->op == OP_LIST_LITERAL ? (uintptr_t)jit_list_literal : (uintptr_t)jit_dict_literal);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_TO_TEXT: emit_to_text(&buf, pc->r0, pc->r1, i); break;
            case OP_JOIN_TEXT: emit_join_text(&buf, pc, i); break;
            case OP_LAMBDA:
                emit_mov_arg1_imm64(&buf, (uintptr_t)orig_pc);
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                emit_mov_arg2_r10(&buf);
                emit_mov_arg3_imm64(&buf, (uint64_t)bc->captures);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_make_closure);
                emit_call_rax(&buf);
                emit_exception_check(&buf, i);
                break;
            case OP_APPEND: {
                uint32_t done = emit_list_append_fast(&buf, pc->r0, pc->r1, -1);
                emit_mov_arg1_reg(&buf, pc->r0);
                emit_mov_arg2_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_append);
                emit_call_rax(&buf);
                emit_exception_check(&buf, i);
                emit_jmp_here(&buf, done);
                break;
            }
            case OP_ITER_START:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_start);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_ITER_NEXT: {
                uint32_t have = pc->type == ITER_NUMBERED ? 0 : emit_iter_next_fast(&buf, pc->r1, -1);
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_arg2_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_next);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);   /* a generator raised an error */
                emit_mov_rcx_imm64(&buf, JIT_ITER_DONE);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x39); jit_emit_byte(&buf, 0xc8); // cmp rax, rcx
                jit_emit_byte(&buf, 0x0f); jit_emit_byte(&buf, 0x84);                          // je: the loop is over
                jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++;
                if (pc->type != ITER_NUMBERED) emit_jmp_here(&buf, have);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_ITER_INDEX:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_index);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_ITER_NEXT2: {
                uint32_t have = emit_iter_next_fast(&buf, pc->r1, pc->r2);
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_arg2_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_next);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);   /* a generator raised an error */
                emit_mov_rcx_imm64(&buf, JIT_ITER_DONE);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x39); jit_emit_byte(&buf, 0xc8); // cmp rax, rcx
                jit_emit_byte(&buf, 0x0f); jit_emit_byte(&buf, 0x84);                          // je: the pairs are used up
                jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++;
                emit_mov_reg_rax(&buf, pc->r2);
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_index);
                emit_call_rax(&buf);
                emit_jmp_here(&buf, have);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_RETURN: {
                emit_mov_rax_reg(&buf, pc->r0);
                emit_epilogue(&buf);
                break;
            }
            default: bc->jit_failed = 1; munmap(code, size); free(buf.cold); free(offsets); free(jumps); free(targets); jit_loops_free(&loops); return;
        }
    }
    offsets[bc->count] = buf.size;
    uint32_t my_direct_at = has_entry ? emit_direct_entry(&buf, direct_resume) : 0;
    if (!emit_cold_code(&buf)) { bc->jit_failed = 1; munmap(code, size); free(buf.cold); free(offsets); free(jumps); free(targets); jit_loops_free(&loops); return; }
    for (int i = 0; i < jump_count; i++) {
        uint32_t patch_pos = jumps[i].patch_pos;
        int to = jumps[i].instr_idx;
        uint32_t target_offset = to == -1 ? body_start : to < 0 ? offsets[JIT_PAST_LOOP(to)] : jit_jump_to(&loops, offsets, to, patch_pos);
        int32_t rel = (int32_t)target_offset - (int32_t)(patch_pos + 4);
        memcpy(code + patch_pos, &rel, 4);
    }
    mprotect(code, size, PROT_READ | PROT_EXEC);
    bc->jit_code = code; bc->jit_size = size;
    /* The function's general code is where direct calls go. A
       type-specialized copy (jit_compile_specialized) runs any arguments
       correctly too, so it serves until there is general code. */
    if (has_entry && (bc == fe->body || !fe->body->direct_entry)) fe->body->direct_entry = code + my_direct_at;
    jit_debug_compiled(bc, fe, "optimizing", code, buf.size);
    free(offsets); free(jumps); free(targets); jit_loops_free(&loops);
}

void jit_compile(Bytecode *bc) { jit_compile_ext(bc, NULL, 0); }

void func_maybe_tier_up(FuncEntry *fe) {
    if (!fe || !fe->body) return;
    fe->exec_count++;

    // Tier 1: Baseline JIT after 10 executions
    if (fe->body->jit_tier == JIT_TIER_INTERP && !fe->body->baseline_jit_code && !fe->body->jit_failed) {
        if (fe->exec_count > 10) {
            jit_compile_baseline(fe->body);
        }
    }

    // Tier 2: Optimizing JIT after 50 executions
    if (fe->body->jit_tier == JIT_TIER_BASELINE && !fe->body->jit_code && !fe->body->jit_failed) {
        if (fe->exec_count > 50) {
            jit_compile(fe->body);
        }
    }
}

void jit_maybe_tier_up(Bytecode *bc) {
    if (!bc || bc->jit_tier >= JIT_TIER_OPTIMIZING || bc->jit_failed) return;
    bc->exec_count++;

    // Tier 1: Baseline JIT after 10 executions
    if (bc->jit_tier == JIT_TIER_INTERP && !bc->baseline_jit_code) {
        if (bc->exec_count > 10) {
            jit_compile_baseline(bc);
        }
    } else if (bc->jit_tier == JIT_TIER_BASELINE && !bc->jit_code) {
        if (bc->exec_count > 50) {
            jit_compile(bc);
        }
    }
}

// ================================================================
// BASELINE JIT (Tier 1) - Fast compilation, minimal optimization
// ================================================================

static void jit_baseline_emit_prologue(JITBuffer *buf) {
    emit_prologue(buf);
}

static void jit_baseline_emit_epilogue(JITBuffer *buf) {
    emit_epilogue(buf);
}

/* osr_mode compiles the whole bytecode for entry at loop headers only:
   opcodes the JIT cannot translate (and self/tail calls, whose fast paths
   assume function entry) become side exits to the interpreter instead of
   failing the compile, so any hot loop can run natively up to such an op. */
static void jit_compile_baseline_impl(Bytecode *bc, FuncEntry *fe, int osr_mode) {
    if (!fe) fe = bc->owner;
    if (osr_mode) {
        if (bc->osr_entries || bc->osr_failed) return;
    } else if (bc->baseline_jit_code || bc->jit_failed) return;

    if (jit_tail_calls_rest(bc)) { jit_debug_skipped(bc, fe, "tail call to a ...rest function", OP_TAIL_CALL); bc->jit_failed = 1; return; }
    for (int i = 0; !osr_mode && i < bc->count; i++) {
        Instruction *pc = &bc->code[i];
        switch (pc->op) {
            case OP_CONST_INT: case OP_CONST_FLOAT: case OP_CONST_BOOL:
            case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET:
            case OP_MOVE: case OP_NOP:
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_GET_PROPERTY: case OP_SET_PROPERTY: case OP_JUMP:
            case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: case OP_RETURN:
            case OP_CALL: case OP_CALL_VALUE: case OP_CALL_SELF_FAST: case OP_CALL_METHOD:
            case OP_INDEX: case OP_STORE_INDEX:
            case OP_TAIL_CALL:
            case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
            case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            case OP_LOAD_LOCAL: case OP_STORE_LOCAL:
            case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
            case OP_MOD: case OP_POW: case OP_NEG: case OP_CONST_STRING: case OP_CHECK_TYPE:
            case OP_LIST_LITERAL: case OP_DICT_LITERAL: case OP_ITER_START: case OP_ITER_INDEX: case OP_ITER_NEXT:
            case OP_NOT: case OP_IN: case OP_SLICE: case OP_SKIP: case OP_STOP: case OP_ITER_NEXT2:
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_FLOORDIV: case OP_BITNOT:
            case OP_SHOW: case OP_THROW: case OP_APPEND: case OP_LAMBDA: case OP_CHECK_UNPACK: case OP_TO_TEXT: case OP_JOIN_TEXT:
                break;
            default: jit_debug_skipped(bc, fe, "unsupported", pc->op); bc->jit_failed = 1; return;
        }
    }


    JitLoops loops = jit_find_loops(bc);
    size_t size = jit_buffer_size(bc, &loops);
    uint8_t *code = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) { if (osr_mode) bc->osr_failed = 1; else bc->jit_failed = 1; jit_loops_free(&loops); return; }
    JITBuffer buf = {code, 0, size, 0};

    x86_loop_slots = loops.nslots;
    x86_pins = jit_has_loop(bc);
    x86_direct = jit_wants_state(bc, fe, osr_mode);
    int has_entry = x86_has_entry = !osr_mode && fe && fe->body;
    x86_direct_cell = (has_entry && bc == fe->body) ? &bc->direct_entry : NULL;
    unsigned char *targets = jit_jump_targets(bc);
    jit_counts_rounds(bc, &loops, targets);
    x86_self_call_count = 0;
    jit_baseline_emit_prologue(&buf);
    uint32_t direct_resume = buf.size;
    int vars, temps;
    jit_variables(bc, fe, &vars, &temps);
    if (!osr_mode) emit_zero_registers(&buf, temps, bc->local_count);
    uint32_t body_start = buf.size;   /* where a self tail call starts again */
    if (!osr_mode) emit_zero_registers(&buf, vars, temps);

    uint32_t *offsets = calloc(bc->count + 1, sizeof(uint32_t));
    JitJump *jumps = calloc((size_t)bc->count * 7 + 4 + loops.extra_jumps, sizeof(*jumps)); /* a fused compare-and-branch adds up to five, its fast copy three */
    int jump_count = 0;

    for (int i = 0; i < bc->count; i++) {
        emit_loop_fills(&buf, &loops, i);
        if (bc->loops_hot) emit_loop_copy(&buf, bc, fe && fe->body ? fe->body : bc, &loops, targets, i, jumps, &jump_count);
        offsets[i] = buf.size;
        Instruction *pc = &bc->code[i];
        Instruction *orig_pc = (fe && fe->body) ? &fe->body->code[i] : pc;
        switch (pc->op) {
            case OP_CONST_INT: if (!jit_const_unstored(bc, i, targets)) emit_store_int(&buf, pc); break;
            case OP_CONST_FLOAT: emit_mov_rax_imm64(&buf, *(uint64_t*)pc->ptr); emit_mov_reg_rax(&buf, pc->r0); break;
            case OP_CONST_BOOL: emit_mov_rax_imm64(&buf, value_bool(pc->arg)); emit_mov_reg_rax(&buf, pc->r0); break;
            case OP_LOAD_VAR: {
                if (bc->captures) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)orig_pc);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_load_captured);
                    emit_call_rax(&buf);
                    emit_deopt_check(&buf, i);
                    emit_mov_reg_rax(&buf, pc->r0);
                    break;
                }
                emit_mov_rcx_imm64(&buf, (uintptr_t)&glow_vm->globals.values);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x8b); jit_emit_byte(&buf, 0x09);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x8b); jit_emit_byte(&buf, 0x81);
                jit_emit_u32(&buf, pc->arg * 8);
                /* A global never declared anywhere reads as none here; the
                   interpreter raises "name is not defined" for it. Declared
                   stays declared, so declared globals need no check. */
                if (!global_slot_declared(pc->arg)) emit_deopt_if_rax_eq(&buf, value_none(), i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_STORE_VAR:
            case OP_STORE_LET: {
                if (bc->captures && pc->op == OP_STORE_VAR) {
                    emit_mov_arg2_reg(&buf, pc->r0);
                    emit_mov_arg1_imm64(&buf, (uintptr_t)orig_pc);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_store_captured);
                    emit_call_rax(&buf);
                    break;
                }
                emit_mov_rax_reg(&buf, pc->r0);
                emit_mov_rcx_imm64(&buf, (uintptr_t)&glow_vm->globals.values);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x8b); jit_emit_byte(&buf, 0x09);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0x81);
                jit_emit_u32(&buf, pc->arg * 8);
                break;
            }
            case OP_MOVE: emit_mov_rax_reg(&buf, pc->r1); emit_mov_reg_rax(&buf, pc->r0); break;
            case OP_NOP: break;
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV: {
                /* Integer fast paths with the interpreter's own helpers as the
                   slow path, so every type combination behaves identically. */
                if (pc->op == OP_ADD || pc->op == OP_SUB) {
                    emit_jit_int_arith(&buf, (pc->op == OP_SUB ? 1 : 0), pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), (pc->op == OP_SUB ? (uintptr_t)jit_int_sub : (uintptr_t)jit_int_add), i);
                } else if (pc->op == OP_MUL) {
                    emit_jit_int_mul(&buf, pc->r0, pc->r1, pc->r2, i);
                } else {
                    /* The helper declines division by zero so the interpreter
                       raises the error. */
                    emit_jit_div(&buf, pc->r0, pc->r1, pc->r2, i);
                }
                break;
            }
            case OP_GET_PROPERTY: emit_get_property(&buf, pc, orig_pc, i); break;
            case OP_SET_PROPERTY: {
                emit_mov_arg1_reg(&buf, pc->r0);
                emit_mov_arg2_imm64(&buf, (uintptr_t)pc->ptr);
                emit_mov_arg3_reg(&buf, pc->r1);
                emit_mov_arg4_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_set_property_helper);
                emit_call_rax(&buf);
                break;
            }
            case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ: {
                uintptr_t cmp_fn =
                    pc->op == OP_LT   ? (uintptr_t)jit_val_lt  :
                    pc->op == OP_GT   ? (uintptr_t)jit_val_gt  :
                    pc->op == OP_LTE  ? (uintptr_t)jit_val_lte :
                    pc->op == OP_GTE  ? (uintptr_t)jit_val_gte :
                    pc->op == OP_EQ   ? (uintptr_t)jit_val_eq  : (uintptr_t)jit_val_neq;
                EMIT_CMP_MAYBE_FUSED(pc->op == OP_LT ? OP_LT_INT : pc->op == OP_GT ? OP_GT_INT : pc->op == OP_LTE ? OP_LTE_INT :
                                     pc->op == OP_GTE ? OP_GTE_INT : pc->op == OP_EQ ? OP_EQ_INT : OP_NEQ);
                break;
            }
            /* not, in and slices call the interpreter's own routines; skip
               and stop are jumps (a stop outside any loop ends the code, which
               the interpreter does). Without these a loop containing one left
               compiled code on every pass. */
            case OP_NOT:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)glow_not);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_IN:
                emit_call_binop_helper(&buf, pc->r1, pc->r2, (uintptr_t)glow_in);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_SLICE:
                emit_mov_arg1_reg(&buf, pc->r1); emit_mov_arg2_reg(&buf, pc->r2); emit_mov_arg3_reg(&buf, pc->r2 + 1);
                emit_mov_rax_imm64(&buf, (uintptr_t)glow_slice);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_SKIP: case OP_STOP:
                if (pc->arg >= 0) { if (pc->arg <= i) emit_round_end(&buf, bc, &loops, i); jit_emit_byte(&buf, 0xe9); jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++; }
                else if (pc->op == OP_STOP) emit_side_exit(&buf, i);
                break;
            case OP_JUMP: { if (pc->arg <= i) emit_round_end(&buf, bc, &loops, i); jit_emit_byte(&buf, 0xe9); jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++; break; }
            case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
                if (pc->arg <= i) emit_round_end(&buf, bc, &loops, i);
                emit_jump_if(&buf, pc->r0, jit_tests_bool(bc, i, targets), pc->op == OP_JUMP_IF_TRUE, pc->arg, jumps, &jump_count);
                break;
             case OP_CALL_SELF_FAST: {
                 if (fe && !osr_mode) emit_self_call_direct(&buf, fe, pc, i);
                 else emit_side_exit(&buf, i);
                 break;
             }
             case OP_CALL:
             case OP_CALL_VALUE: {
                /* Always go through the runtime helpers: they set up a fresh
                   frame above vm_stack_top and finish deopts in the
                   interpreter. (An inline-cache jump straight into the
                   callee's compiled code used to reuse the caller's register
                   window and passed the callee's register 0 as its deopt-pc
                   out-parameter.) */
                FuncEntry *target_fe = (pc->op == OP_CALL) ? func_get((const char*)pc->ptr) : NULL;
                uint32_t len_done;
                int len_fast = emit_len_fast(&buf, pc, i, targets, &len_done);
                int direct_fast = x86_direct && (jit_direct_target(pc, target_fe) || jit_calls_function(bc, i));
                JitSuper super;
                int super_fast = !direct_fast && x86_direct && jit_super_target(bc, i, &super);
                uint32_t direct_done = super_fast ? emit_super_call(&buf, &super, orig_pc, i) : direct_fast ? emit_direct_call(&buf, target_fe, pc, orig_pc, i, 0) : 0;
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r2 * 8); // add r10, r2*8
                emit_mov_arg4_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_arg3_r10(&buf);
                emit_mov_arg2_imm64(&buf, (uint64_t)pc->arg);
                if (jit_calls_nested(bc, pc, target_fe)) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)pc->ptr);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_nested_helper);
                } else if (target_fe) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)target_fe);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper);
                } else if (pc->op == OP_CALL) {
                    emit_mov_arg1_imm64(&buf, (uintptr_t)pc->ptr);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper_name);
                } else {
                    emit_mov_arg1_reg(&buf, pc->r1);
                    emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper_val);
                }
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                emit_exception_check(&buf, i);
                if (direct_fast || super_fast) emit_slow_way(&buf, direct_done);
                if (len_fast) emit_jmp_here(&buf, len_done);
                break;
            }
            case OP_CALL_METHOD: {
                int ap = jit_is_list_append(pc);
                uint32_t ap_done = ap ? emit_list_append_fast(&buf, pc->r1, APPEND_VALUE(pc), pc->r0) : 0;
                FuncEntry *method = x86_direct ? jit_method_target(orig_pc) : NULL;
                uint32_t direct_done = method ? emit_direct_call(&buf, method, pc, orig_pc, i, 0) : 0;
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_arg2_imm64(&buf, (uintptr_t)pc->ptr);
                emit_mov_arg3_imm64(&buf, (uint64_t)pc->arg);
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2);
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r2 * 8);
                emit_mov_arg4_r10(&buf);
                emit_mov_arg5_imm64(&buf, (uintptr_t)orig_pc);
                emit_method_helper_call(&buf, orig_pc);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                emit_exception_check(&buf, i);
                if (method) emit_slow_way(&buf, direct_done);
                if (ap) emit_jmp_here(&buf, ap_done);
                break;
            }
            case OP_TAIL_CALL: {
                if (osr_mode) { emit_side_exit(&buf, i); break; }
                FuncEntry *target_fe = (pc->ptr) ? func_get((const char*)pc->ptr) : NULL;
                if (target_fe && target_fe == fe) {
                    for (int k = 0; k < pc->arg && k < fe->param_count; k++) {
                        emit_mov_rax_reg(&buf, pc->r2 + k);
                        emit_mov_reg_rax(&buf, k);
                    }
                    emit_zero_registers(&buf, pc->arg, fe->param_count);   /* arguments not given */
                    jit_emit_byte(&buf, 0xe9);
                    jumps[jump_count].instr_idx = -1;
                    jumps[jump_count].patch_pos = buf.size;
                    jit_emit_u32(&buf, 0);
                    jump_count++;
                } else {
                    jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2);
                    jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r2 * 8);
                    emit_mov_arg4_imm64(&buf, (uintptr_t)orig_pc);
                    emit_mov_arg3_r10(&buf);
                    emit_mov_arg2_imm64(&buf, (uint64_t)pc->arg);
                    if (jit_calls_nested(bc, pc, target_fe)) {
                        emit_mov_arg1_imm64(&buf, (uintptr_t)pc->ptr);
                        emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_nested_helper);
                    } else if (target_fe) {
                        emit_mov_arg1_imm64(&buf, (uintptr_t)target_fe);
                        emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper);
                    } else {
                        emit_mov_arg1_reg(&buf, pc->r1);
                        emit_mov_rax_imm64(&buf, (uintptr_t)jit_call_helper_val);
                    }
                    emit_pop_frame(&buf);
                    jit_emit_byte(&buf, 0xff); jit_emit_byte(&buf, 0xe0);
                }
                break;
            }
            case OP_INDEX: {
                if (jit_const_key(pc, i, targets, pc->r2)) emit_index_key(&buf, pc, i);
                else emit_fast_index(&buf, pc, i, loops.nslots ? loops.slot[i] : 0);
                break;
            }
            case OP_STORE_INDEX: {
                int literal_key = jit_const_key(pc, i, targets, pc->r1);
                if (literal_key) {
                    emit_mov_arg1_reg(&buf, pc->r0); emit_mov_arg2_reg(&buf, pc->r1); emit_mov_arg3_reg(&buf, pc->r2);
                    emit_mov_rax_imm64(&buf, (uintptr_t)glow_store_index_key_jit);
                    emit_call_rax(&buf);
                    emit_deopt_check(&buf, i);
                } else emit_fast_store_index(&buf, pc, i, loops.nslots ? loops.slot[i] : 0);
                break;
            }
            case OP_LOAD_LOCAL: {
                emit_mov_rax_reg(&buf, pc->arg);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_STORE_LOCAL: {
                emit_mov_rax_reg(&buf, pc->r0);
                emit_mov_reg_rax(&buf, pc->arg);
                break;
            }
            case OP_ADD_INT: {
                emit_jit_int_arith(&buf, 0, pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), (uintptr_t)jit_int_add, i);
                break;
            }
            case OP_SUB_INT: {
                emit_jit_int_arith(&buf, 1, pc->r0, pc->r1, pc->r2, jit_small_right(bc, i, targets), (uintptr_t)jit_int_sub, i);
                break;
            }
            case OP_MUL_INT: {
                emit_jit_int_mul(&buf, pc->r0, pc->r1, pc->r2, i);
                break;
            }
            case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT: {
                uintptr_t cmp_fn =
                    pc->op == OP_LT_INT ? (uintptr_t)jit_int_lt :
                    pc->op == OP_GT_INT ? (uintptr_t)jit_int_gt :
                    pc->op == OP_LTE_INT ? (uintptr_t)jit_int_lte :
                    pc->op == OP_GTE_INT ? (uintptr_t)jit_int_gte : (uintptr_t)jit_int_eq;
                EMIT_CMP_MAYBE_FUSED(pc->op);
                break;
            }
            case OP_MOD: EMIT_MOD(pc, i); break;
            case OP_POW:
                emit_call_binop_helper(&buf, pc->r1, pc->r2, (uintptr_t)jit_pow_helper);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_FLOORDIV:
                emit_call_binop_helper(&buf, pc->r1, pc->r2, jit_bitop_fn(pc->op));
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_CHECK_UNPACK:
                emit_mov_arg1_reg(&buf, pc->r0);
                emit_mov_arg2_imm64(&buf, (uint64_t)pc->arg);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_check_unpack);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                break;
            case OP_BITNOT:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_bitnot_helper);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_NEG:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_neg_helper);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_CHECK_TYPE:   /* a mismatch: the interpreter raises */
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_type_check_helper((GlowType)pc->arg));
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_CONST_STRING:
                /* A literal's string is created once and kept for good, so
                   its value goes straight into the code. */
                emit_mov_rax_imm64(&buf, (uint64_t)jit_const_string((const char*)pc->ptr));
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_SHOW:
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r0 * 8); // add r10, r0*8
                emit_mov_arg1_r10(&buf);
                emit_mov_arg2_imm64(&buf, (uint64_t)(pc->arg < 0 ? 0 : pc->arg));
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_show);
                emit_call_rax(&buf);
                emit_exception_check(&buf, i);
                break;
            /* Rare: the interpreter raises it, with its try tables. */
            case OP_THROW: emit_side_exit(&buf, i); break;
            case OP_LIST_LITERAL: case OP_DICT_LITERAL:
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                jit_emit_byte(&buf, 0x49); jit_emit_byte(&buf, 0x81); jit_emit_byte(&buf, 0xc2); jit_emit_u32(&buf, pc->r1 * 8); // add r10, r1*8
                emit_mov_arg1_r10(&buf);
                emit_mov_arg2_imm64(&buf, (uint64_t)(pc->arg < 0 ? 0 : pc->arg));
                emit_mov_rax_imm64(&buf, pc->op == OP_LIST_LITERAL ? (uintptr_t)jit_list_literal : (uintptr_t)jit_dict_literal);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_TO_TEXT: emit_to_text(&buf, pc->r0, pc->r1, i); break;
            case OP_JOIN_TEXT: emit_join_text(&buf, pc, i); break;
            case OP_LAMBDA:
                emit_mov_arg1_imm64(&buf, (uintptr_t)orig_pc);
                jit_emit_byte(&buf, 0x4d); jit_emit_byte(&buf, 0x89); jit_emit_byte(&buf, 0xe2); // mov r10, r12
                emit_mov_arg2_r10(&buf);
                emit_mov_arg3_imm64(&buf, (uint64_t)bc->captures);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_make_closure);
                emit_call_rax(&buf);
                emit_exception_check(&buf, i);
                break;
            case OP_APPEND: {
                uint32_t done = emit_list_append_fast(&buf, pc->r0, pc->r1, -1);
                emit_mov_arg1_reg(&buf, pc->r0);
                emit_mov_arg2_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_append);
                emit_call_rax(&buf);
                emit_exception_check(&buf, i);
                emit_jmp_here(&buf, done);
                break;
            }
            case OP_ITER_START:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_start);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_ITER_NEXT: {
                uint32_t have = pc->type == ITER_NUMBERED ? 0 : emit_iter_next_fast(&buf, pc->r1, -1);
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_arg2_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_next);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);   /* a generator raised an error */
                emit_mov_rcx_imm64(&buf, JIT_ITER_DONE);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x39); jit_emit_byte(&buf, 0xc8); // cmp rax, rcx
                jit_emit_byte(&buf, 0x0f); jit_emit_byte(&buf, 0x84);                          // je: the loop is over
                jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++;
                if (pc->type != ITER_NUMBERED) emit_jmp_here(&buf, have);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_ITER_INDEX:
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_index);
                emit_call_rax(&buf);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            case OP_ITER_NEXT2: {
                uint32_t have = emit_iter_next_fast(&buf, pc->r1, pc->r2);
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_arg2_imm64(&buf, (uintptr_t)orig_pc);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_next);
                emit_call_rax(&buf);
                emit_deopt_check(&buf, i);   /* a generator raised an error */
                emit_mov_rcx_imm64(&buf, JIT_ITER_DONE);
                jit_emit_byte(&buf, 0x48); jit_emit_byte(&buf, 0x39); jit_emit_byte(&buf, 0xc8); // cmp rax, rcx
                jit_emit_byte(&buf, 0x0f); jit_emit_byte(&buf, 0x84);                          // je: the pairs are used up
                jumps[jump_count].instr_idx = pc->arg; jumps[jump_count].patch_pos = buf.size; jit_emit_u32(&buf, 0); jump_count++;
                emit_mov_reg_rax(&buf, pc->r2);
                emit_mov_arg1_reg(&buf, pc->r1);
                emit_mov_rax_imm64(&buf, (uintptr_t)jit_iter_index);
                emit_call_rax(&buf);
                emit_jmp_here(&buf, have);
                emit_mov_reg_rax(&buf, pc->r0);
                break;
            }
            case OP_RETURN: {
                emit_mov_rax_reg(&buf, pc->r0);
                jit_baseline_emit_epilogue(&buf);
                break;
            }
            default:
                if (osr_mode) { emit_side_exit(&buf, i); break; }
                bc->jit_failed = 1; munmap(code, size); free(buf.cold); free(offsets); free(jumps); free(targets); jit_loops_free(&loops); return;
        }
    }
    offsets[bc->count] = buf.size;

    /* OSR entry stubs: a fresh frame (prologue) that jumps straight into the
       body at each loop header, skipping local initialisation. */
    uint32_t *osr_offsets = NULL;
    if (osr_mode) {
        osr_offsets = calloc((size_t)bc->count, sizeof(uint32_t));
        for (int i = 0; i < bc->count; i++) {
            Instruction *pc = &bc->code[i];
            if ((pc->op == OP_JUMP || pc->op == OP_JUMP_IF_FALSE || pc->op == OP_JUMP_IF_TRUE) &&
                pc->arg >= 0 && pc->arg <= i && !osr_offsets[pc->arg]) {
                osr_offsets[pc->arg] = (uint32_t)buf.size;
                jit_baseline_emit_prologue(&buf);
                jit_emit_byte(&buf, 0xe9);
                int32_t rel = (int32_t)jit_jump_to(&loops, offsets, pc->arg, 0) - (int32_t)(buf.size + 4);
                jit_emit_u32(&buf, (uint32_t)rel);
            }
        }
    }

    uint32_t baseline_direct_at = has_entry ? emit_direct_entry(&buf, direct_resume) : 0;
    if (!emit_cold_code(&buf)) {
        /* Ran out of code space: the emitter drops bytes once full, so the
           buffer cannot be trusted. Give up on this function. */
        if (osr_mode) bc->osr_failed = 1; else bc->jit_failed = 1;
        munmap(code, size); free(buf.cold); free(offsets); free(jumps); free(targets); jit_loops_free(&loops); free(osr_offsets);
        return;
    }
    for (int i = 0; i < jump_count; i++) {
        uint32_t patch_pos = jumps[i].patch_pos;
        int to = jumps[i].instr_idx;
        uint32_t target_offset = to == -1 ? body_start : to < 0 ? offsets[JIT_PAST_LOOP(to)] : jit_jump_to(&loops, offsets, to, patch_pos);
        int32_t rel = (int32_t)target_offset - (int32_t)(patch_pos + 4);
        memcpy(code + patch_pos, &rel, 4);
    }
    mprotect(code, size, PROT_READ | PROT_EXEC);
    if (osr_mode) {
        void **entries = calloc((size_t)bc->count, sizeof(void*));
        for (int i = 0; i < bc->count; i++) if (osr_offsets[i]) entries[i] = code + osr_offsets[i];
        free(osr_offsets);
        free(offsets);
        bc->osr_code = code; bc->osr_code_size = size;
        bc->osr_entries = entries;
        jit_debug_compiled(bc, fe, "osr", code, buf.size);
    } else {
        bc->baseline_jit_code = code; bc->baseline_jit_size = size; bc->baseline_jit_offsets = offsets; bc->jit_tier = JIT_TIER_BASELINE;
        bc->jit_inputs = jit_code_inputs(bc);
        if (has_entry && bc == fe->body && !bc->jit_code) bc->direct_entry = code + baseline_direct_at;
        jit_debug_compiled(bc, fe, "baseline", code, buf.size);
    }
    free(jumps); free(targets); jit_loops_free(&loops);
}

void jit_compile_baseline_ext(Bytecode *bc, FuncEntry *fe, TypeSignature current_sig) {
    (void)current_sig;
    jit_compile_baseline_impl(bc, fe, 0);
}

void jit_compile_osr(Bytecode *bc) {
    jit_compile_baseline_impl(bc, NULL, 1);
}

void jit_compile_baseline(Bytecode *bc) { jit_compile_baseline_ext(bc, NULL, 0); }

static void propagate_types(Instruction *code, int count, int param_count, TypeSignature sig, FuncEntry *fe) {
    /* One entry per register the code uses. This was a fixed 256-entry
       array on the stack, so a function with more registers than that (a
       long one with many locals and branches) wrote past it. */
    int nregs = 32;
    for (int i = 0; i < count; i++) {
        if (code[i].r0 >= nregs) nregs = code[i].r0 + 1;
        if (code[i].r1 >= nregs) nregs = code[i].r1 + 1;
        if (code[i].r2 >= nregs) nregs = code[i].r2 + 1;
    }
    unsigned char *reg_types = calloc((size_t)nregs, 1);
    if (!reg_types) return;
    int start_reg = (fe && fe->name && strchr(fe->name, ':')) ? 1 : 0;
    for (int i = 0; i < param_count && (start_reg + i) < 16; i++) reg_types[start_reg + i] = (sig >> (i * 4)) & 0xF;
    for (int i = 0; i < count; i++) {
        Instruction *pc = &code[i];
        switch (pc->op) {
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
                if (reg_types[pc->r1] == 1 && reg_types[pc->r2] == 1) { pc->type = 1; reg_types[pc->r0] = 1; }
                else if ((reg_types[pc->r1] == 1 || reg_types[pc->r1] == 2) && (reg_types[pc->r2] == 1 || reg_types[pc->r2] == 2)) { pc->type = 2; reg_types[pc->r0] = 2; }
                break;
            case OP_CONST_INT: reg_types[pc->r0] = 1; pc->type = 1; break;
            case OP_CONST_FLOAT: reg_types[pc->r0] = 2; pc->type = 2; break;
            case OP_MOVE: reg_types[pc->r0] = reg_types[pc->r1]; break;
            case OP_CALL: {
                FuncEntry *target_fe = func_get((const char*)pc->ptr);
                if (target_fe && target_fe == fe && sig == 1) reg_types[pc->r0] = 1;
                else reg_types[pc->r0] = 0;
                break;
            }
            case OP_CALL_SELF_FAST:
                reg_types[pc->r0] = (sig == 1) ? 1 : 0;
                break;
            default: break;
        }
    }
    free(reg_types);
}

void jit_compile_specialized(FuncEntry *fe, TypeSignature sig) {
    if (!fe || !fe->body || jit_waits_for_rounds(fe->body)) return;
    Bytecode *sbc = calloc(1, sizeof(Bytecode));
    sbc->count = fe->body->count;
    sbc->code = malloc(sizeof(Instruction) * sbc->count);
    memcpy(sbc->code, fe->body->code, sizeof(Instruction) * sbc->count);
    for (int i=0; i<sbc->count; i++) sbc->code[i].trace = NULL;
    sbc->local_count = fe->body->local_count;
    sbc->captures = fe->body->captures;
    sbc->loops_hot = 1;   /* it goes away: nothing can count for it */
    sbc->loop_floats = fe->body->loop_floats;
    propagate_types(sbc->code, sbc->count, fe->param_count, sig, fe);
    jit_compile_ext(sbc, fe, sig);
    if (sbc->jit_code) func_add_specialization(fe, sig, sbc->jit_code, sbc->jit_size);
    else func_add_specialization(fe, sig, (void*)1, 0);
    free(sbc->code); free(sbc);
}

#elif defined(__aarch64__) || defined(_M_ARM64)
/* ================================================================
 * ARM64 (AArch64) backend
 *
 * The same compiled-code protocol as the x86-64 backend above: compiled code
 * is `Value fn(Value *R, int *pc_idx)`. x19 holds R (the register file) and
 * x20 holds pc_idx for the whole function. Every live value stays in R, so
 * leaving compiled code anywhere (a "side exit") is: store the instruction
 * index through x20 and return VAL_DEOPT_SENTINEL; the interpreter resumes
 * at that instruction. Anything beyond moves, integer/float arithmetic,
 * comparisons and jumps calls the same C helpers as the x86 backend.
 *
 * Registers: x0-x7 arguments/scratch, x9-x11 scratch, x16 holds call
 * targets, x17 large offsets, d0-d2 floats. x18 is never touched (Apple and
 * Windows reserve it). The frame saves x29/x30 and x19/x20 (32 bytes, so sp
 * stays 16-byte aligned for calls).
 *
 * Code memory: Linux maps RW, then RX with the instruction cache flushed.
 * macOS needs MAP_JIT memory, writable only while the thread has turned
 * off write protection (pthread_jit_write_protect_np).
 * ================================================================ */
#include "jit_a64.h"
#if defined(__APPLE__)
#include <pthread.h>
#include <libkern/OSCacheControl.h>
#endif

extern Value jit_div_helper(Value a, Value b);
extern Value jit_call_helper_name(const char *name, int argc, Value *args, Instruction *pc);
extern int jit_exception_pending(void);

#define A64_REGS 19   /* x19: Value *R */
#define A64_PCIDX 20  /* x20: int *pc_idx */
#define A64_STATE 21  /* x21, x22: only in code that makes direct calls (a64_direct_call) */
#define A64_OLD_TOP 22

static uint8_t *a64_code_alloc(size_t size) {
#if defined(__APPLE__)
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return NULL;
    pthread_jit_write_protect_np(0);
    return p;
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

static void a64_code_finish(uint8_t *code, size_t size) {
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code, size);
#elif defined(_WIN32)
    mprotect(code, size, PROT_READ | PROT_EXEC);   /* also flushes the icache */
#else
    mprotect(code, size, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char*)code, (char*)code + size);
#endif
}

static void a64_code_discard(uint8_t *code, size_t size) {
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
#endif
    munmap(code, size);
}

typedef JITBuffer A64;

static void a64_emit(A64 *a, uint32_t ins) { jit_emit_u32(a, ins); }
static uint32_t a64_here(A64 *a) { return (uint32_t)a->size; }

/* Point the branch emitted at `at` to `target` (both byte offsets). */
static void a64_link(A64 *a, uint32_t at, uint32_t target) {
    if (at + 4 > a->size) { a->broken = 1; return; }
    if (!a64_patch_branch((uint32_t*)(a->code + at), at, target)) a->broken = 1;
}
static void a64_link_here(A64 *a, uint32_t at) { a64_link(a, at, a64_here(a)); }

typedef struct { uint32_t at[24]; int n; } A64Jumps;
static void a64_jumps_add(A64Jumps *j, uint32_t at) { if (j->n < 24) j->at[j->n++] = at; }
static void a64_jumps_link_here(A64 *a, A64Jumps *j) { for (int k = 0; k < j->n; k++) a64_link_here(a, j->at[k]); }

/* Branch placeholders, patched later with a64_link. */
static uint32_t a64_b_fwd(A64 *a) { uint32_t at = a64_here(a); a64_emit(a, a64_b(0)); return at; }
static uint32_t a64_bcond_fwd(A64 *a, int cond) { uint32_t at = a64_here(a); a64_emit(a, a64_b_cond(cond, 0)); return at; }

static void a64_mov_imm(A64 *a, int rd, uint64_t v) {
    int first = 1;
    for (int hw = 0; hw < 4; hw++) {
        uint16_t part = (uint16_t)(v >> (hw * 16));
        if (part == 0 && !(first && hw == 3)) continue;
        a64_emit(a, first ? a64_movz(rd, part, hw) : a64_movk(rd, part, hw));
        first = 0;
    }
    if (first) a64_emit(a, a64_movz(rd, 0, 0));
}

/* rd = R[reg] / R[reg] = rt / rd = &R[reg] */
static void a64_load_reg(A64 *a, int rd, int reg) {
    uint32_t off = (uint32_t)reg * 8;
    if (off < 32768) a64_emit(a, a64_ldr(rd, A64_REGS, off));
    else { a64_mov_imm(a, 17, off); a64_emit(a, a64_ldr_reg(rd, A64_REGS, 17)); }
}
static void a64_store_reg(A64 *a, int rt, int reg) {
    uint32_t off = (uint32_t)reg * 8;
    if (off < 32768) a64_emit(a, a64_str(rt, A64_REGS, off));
    else { a64_mov_imm(a, 17, off); a64_emit(a, a64_str_reg(rt, A64_REGS, 17)); }
}
static void a64_addr_reg(A64 *a, int rd, int reg) {
    uint32_t off = (uint32_t)reg * 8;
    if (off < 4096) a64_emit(a, a64_add_imm(rd, A64_REGS, off));
    else { a64_mov_imm(a, 17, off); a64_emit(a, a64_add(rd, A64_REGS, 17)); }
}

static void a64_call(A64 *a, const void *fn) {
    a64_mov_imm(a, 16, (uintptr_t)fn);
    a64_emit(a, a64_blr(16));
}

/* As emit_list_append_fast. */
static uint32_t a64_list_append_fast(A64 *a, int list_reg, int val_reg, int result_reg) {
    A64Jumps slow = {{0}, 0};
    a64_load_reg(a, 0, list_reg);
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    a64_emit(a, a64_movz_w(10, 0x7FFC));   /* a list */
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ubfx(9, 0, 0, 48));
    a64_emit(a, a64_ldr_w(10, 9, offsetof(List, size)));
    a64_emit(a, a64_ldr_w(11, 9, offsetof(List, capacity)));
    a64_emit(a, a64_cmp(10, 11));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_HS));   /* it must grow */
    a64_emit(a, a64_ldrb(11, 9, offsetof(GCObject, generation)));
    uint32_t young = a64_here(a); a64_emit(a, a64_cbz(11, 0));
    a64_emit(a, a64_ldrb(11, 9, offsetof(GCObject, in_remembered_set)));
    a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(11, 0));
    a64_emit(a, a64_ldr_w(11, 9, offsetof(List, dirty_from)));
    a64_emit(a, a64_cmp(10, 11));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_LT));
    a64_link_here(a, young);
    a64_load_reg(a, 12, val_reg);
    a64_emit(a, a64_ldr(11, 9, offsetof(List, items)));
    a64_emit(a, a64_lsl_imm(13, 10, 3));
    a64_emit(a, a64_str_reg(12, 11, 13));
    a64_emit(a, a64_add_imm(10, 10, 1));
    a64_emit(a, a64_str_w(10, 9, offsetof(List, size)));
    if (result_reg >= 0) a64_store_reg(a, 0, result_reg);
    uint32_t done = a64_b_fwd(a);
    a64_jumps_link_here(a, &slow);
    return done;
}

/* As emit_iter_next_fast: the item is in x0. */
static uint32_t a64_iter_next_fast(A64 *a, int iter_reg, int second_reg) {
    int pair = second_reg >= 0;
    A64Jumps slow = {{0}, 0};
    a64_load_reg(a, 0, iter_reg);
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    a64_emit(a, a64_movz_w(10, 0x7FFE));   /* an object */
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ubfx(9, 0, 0, 48));
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, type)));
    a64_emit(a, a64_cmp_imm(10, OBJ_ITERATOR));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ldr(11, 9, offsetof(Iterator, iterable)));
    a64_emit(a, a64_lsr_imm(12, 11, 48));
    a64_emit(a, a64_ubfx(11, 11, 0, 48));
    a64_emit(a, a64_movz_w(10, 0x7FFC));   /* a list */
    a64_emit(a, a64_cmp(12, 10));
    uint32_t not_list = a64_bcond_fwd(a, A64_NE);
    a64_emit(a, a64_ldr(10, 9, offsetof(Iterator, index)));
    a64_emit(a, a64_ldr_w(12, 11, offsetof(List, size)));
    a64_emit(a, a64_cmp(10, 12));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_GE));
    a64_emit(a, a64_ldr(11, 11, offsetof(List, items)));
    a64_emit(a, a64_lsl_imm(12, 10, 3));
    a64_emit(a, a64_ldr_reg(0, 11, 12));
    if (pair) {
        a64_emit(a, a64_add(11, 11, 12));
        a64_emit(a, a64_ldr(12, 11, 8));
        a64_store_reg(a, 12, second_reg);
    }
    a64_emit(a, a64_add_imm(10, 10, pair ? 2 : 1));
    a64_emit(a, a64_str(10, 9, offsetof(Iterator, index)));
    uint32_t have_item = a64_b_fwd(a);
    a64_link_here(a, not_list);
    if (pair) {
        a64_jumps_link_here(a, &slow);
        return have_item;
    }
    a64_emit(a, a64_movz_w(10, 0x7FFD));   /* a dict */
    a64_emit(a, a64_cmp(12, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ldr(10, 9, offsetof(Iterator, index)));
    a64_emit(a, a64_ldr_w(12, 11, offsetof(Dict, capacity)));
    a64_emit(a, a64_cmp(10, 12));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_GE));
    a64_emit(a, a64_ldr(11, 11, offsetof(Dict, keys)));
    a64_emit(a, a64_lsl_imm(12, 10, 3));
    a64_emit(a, a64_ldr_reg(0, 11, 12));
    a64_emit(a, a64_lsr_imm(12, 0, 48));
    a64_emit(a, a64_movz_w(13, 0x7FFB));   /* a key, not a gap */
    a64_emit(a, a64_cmp(12, 13));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_add_imm(10, 10, 1));
    a64_emit(a, a64_str(10, 9, offsetof(Iterator, index)));
    a64_link_here(a, have_item);
    uint32_t have = a64_b_fwd(a);
    a64_jumps_link_here(a, &slow);
    return have;
}

/* As emit_method_helper_call. */
static void a64_method_helper_call(A64 *a, const Instruction *pc) {
    const void *fn = jit_method_helper(pc);
    if (fn) { a64_call(a, fn); return; }
    a64_load_reg(a, 9, pc->r1);
    a64_emit(a, a64_lsr_imm(9, 9, 48));
    a64_emit(a, a64_movz_w(10, 0x7FFE));   /* an object */
    a64_emit(a, a64_cmp(9, 10));
    a64_mov_imm(a, 16, (uintptr_t)jit_call_method_helper);
    a64_mov_imm(a, 11, (uintptr_t)jit_call_builtin_method);
    a64_emit(a, a64_csel(16, 16, 11, A64_EQ));
    a64_emit(a, a64_blr(16));
}

/* As x86_direct and x86_direct_cell. The entry for direct calls lies before
   the body, at a64_direct_at. */
static THREAD_LOCAL int a64_direct = 0;
static THREAD_LOCAL void **a64_direct_cell = NULL;
static THREAD_LOCAL uint32_t a64_direct_at = 0;
/* The slots of JitLoops lie above the saved registers: data at [sp + this], count after it. */
static THREAD_LOCAL int a64_loop_slots = 0;
#define A64_LOOP_SLOT(k) (32 + 16 * (a64_direct + (k)))
static void a64_push_frame(A64 *a) {
    a64_emit(a, a64_stp_pre(29, 30, A64_SP, -A64_LOOP_SLOT(a64_loop_slots)));
    a64_emit(a, a64_mov_from_sp(29));
    a64_emit(a, a64_stp(19, 20, A64_SP, 16));
    if (a64_direct) a64_emit(a, a64_stp(A64_STATE, A64_OLD_TOP, A64_SP, 32));
}
static void a64_prologue(A64 *a) {
    a64_push_frame(a);
    a64_emit(a, a64_mov_reg(A64_REGS, 0));
    a64_emit(a, a64_mov_reg(A64_PCIDX, 1));
    if (!a64_direct) return;
    a64_call(a, (const void*)jit_thread_state);
    a64_emit(a, a64_mov_reg(A64_STATE, 0));
}
/* Restores the caller's registers; x0-x16 are left as they are. */
static void a64_pop_frame(A64 *a) {
    if (a64_direct) a64_emit(a, a64_ldp(A64_STATE, A64_OLD_TOP, A64_SP, 32));
    a64_emit(a, a64_ldp(19, 20, A64_SP, 16));
    a64_emit(a, a64_ldp_post(29, 30, A64_SP, A64_LOOP_SLOT(a64_loop_slots)));
}
static void a64_epilogue(A64 *a) { a64_pop_frame(a); a64_emit(a, a64_ret()); }

static void a64_side_exit(A64 *a, int i) {
    a64_mov_imm(a, 9, (uint32_t)i);
    a64_emit(a, a64_str_w(9, A64_PCIDX, 0));
    a64_mov_imm(a, 0, VAL_DEOPT_SENTINEL);
    a64_epilogue(a);
}

/* Leave for the interpreter at instruction i when x0 == bits. */
static void a64_deopt_if_x0_eq(A64 *a, uint64_t bits, int i) {
    a64_mov_imm(a, 9, bits);
    a64_emit(a, a64_cmp(0, 9));
    uint32_t skip = a64_bcond_fwd(a, A64_NE);
    a64_side_exit(a, i);
    a64_link_here(a, skip);
}
static void a64_deopt_check(A64 *a, int i) { a64_deopt_if_x0_eq(a, VAL_DEOPT_SENTINEL, i); }

static void a64_exception_check(A64 *a, int i) {
    a64_call(a, (const void*)jit_exception_pending);
    uint32_t skip = a64_here(a);
    a64_emit(a, a64_cbz_w(0, 0));
    a64_side_exit(a, i);
    a64_link_here(a, skip);
}

/* At loop back-edges: hand the GIL to a waiting thread, if any. */
static void a64_gil_poll(A64 *a) {
    a64_mov_imm(a, 9, (uintptr_t)&glow_vm->gil.waiters);
    a64_emit(a, a64_ldr_w(9, 9, 0));
    uint32_t skip = a64_here(a);
    a64_emit(a, a64_cbz_w(9, 0));
    a64_call(a, (const void*)glow_gil_yield);
    a64_link_here(a, skip);
}

static void a64_zero_registers(A64 *a, int start, int end) {
    if (start >= end) return;
    a64_mov_imm(a, 0, value_none());
    for (int i = start; i < end; i++) a64_store_reg(a, 0, i);
}

/* rd = the frame that a direct call puts at the old vm_stack_top. */
static void a64_frame_at_old_top(A64 *a, int rd) {
    a64_emit(a, a64_ldr(14, A64_STATE, JTS_STACK));
    a64_emit(a, a64_lsl_imm(rd, A64_OLD_TOP, 3));
    a64_emit(a, a64_add(rd, 14, rd));
}

/* x0 = R[r1], x1 = R[r2], both checked to be inline ints and sign-extended
   to 64 bits; other values branch to a jump in `fail`. */
static void a64_load_ints(A64 *a, int r1, int r2, A64Jumps *fail) {
    a64_load_reg(a, 0, r1);
    a64_load_reg(a, 1, r2);
    a64_emit(a, a64_movz_w(10, 0x7FF8));
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(fail, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_lsr_imm(9, 1, 48));
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(fail, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_sbfx(0, 0, 0, 48));
    a64_emit(a, a64_sbfx(1, 1, 0, 48));
}

/* x0 (a 64-bit integer known to fit 48 bits) -> inline int value. */
static void a64_box_int(A64 *a) {
    a64_emit(a, a64_movk(0, 0x7FF8, 3));
}

/* Call a two-argument helper on R[r1], R[r2]; result in x0. */
static void a64_call_binop(A64 *a, int r1, int r2, const void *fn) {
    a64_load_reg(a, 0, r1);
    a64_load_reg(a, 1, r2);
    a64_call(a, fn);
}

/* Load R[r] into d<x> as a double; non-numbers jump to fail. With
   check_frac, x11 |= 1 when the double is not exactly an int64 (it has a
   fraction, or is NaN, infinite or too big). */
static void a64_load_number(A64 *a, int r, int x, int check_frac, A64Jumps *fail) {
    a64_load_reg(a, 0, r);
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    a64_emit(a, a64_movz_w(10, 0x7FF8));
    a64_emit(a, a64_cmp(9, 10));
    uint32_t not_int = a64_bcond_fwd(a, A64_NE);
    a64_emit(a, a64_sbfx(0, 0, 0, 48));
    a64_emit(a, a64_scvtf(x, 0));
    uint32_t next = a64_b_fwd(a);
    a64_link_here(a, not_int);
    /* A boxed non-double has its top 13 bits equal to 0x7FF8's (IS_FLOAT_BITS). */
    a64_emit(a, a64_lsr_imm(9, 0, 51));
    a64_emit(a, a64_cmp_imm(9, 0xFFF));
    a64_jumps_add(fail, a64_bcond_fwd(a, A64_EQ));
    a64_emit(a, a64_fmov_d_x(x, 0));
    if (check_frac) {
        /* fcvtzs saturates and turns NaN into 0, so a value survives the
           round trip only if it is exactly an int64. */
        a64_emit(a, a64_fcvtzs(9, x));
        a64_emit(a, a64_scvtf(2, 9));
        a64_emit(a, a64_fcmp(x, 2));
        a64_emit(a, a64_cset(9, A64_NE));
        a64_emit(a, a64_orr(11, 11, 9));
    }
    a64_link_here(a, next);
}

/* R[r1] op R[r2] in doubles, boxed into x0 as num_from_double does; jumps
   to fail when the helper has to decide (see emit_float_binop above for
   the rules, which are the interpreter's). */
static void a64_float_binop(A64 *a, int op, int r1, int r2, A64Jumps *fail) {
    int is_div = (op == OP_DIV);
    if (!is_div) a64_emit(a, a64_movz(11, 0, 0));
    a64_load_number(a, r1, 0, !is_div, fail);
    a64_load_number(a, r2, 1, !is_div, fail);
    if (is_div) {
        a64_emit(a, a64_fcmp_zero(1));
        a64_jumps_add(fail, a64_bcond_fwd(a, A64_EQ));   /* division by zero */
    }
    a64_emit(a, op == OP_ADD ? a64_fadd(0, 0, 1) : op == OP_SUB ? a64_fsub(0, 0, 1) :
                op == OP_MUL ? a64_fmul(0, 0, 1) : a64_fdiv(0, 0, 1));
    a64_emit(a, a64_fcmp(0, 0));
    uint32_t nan = a64_bcond_fwd(a, A64_VS);
    a64_emit(a, a64_fcvtzs(0, 0));
    a64_emit(a, a64_sbfx(9, 0, 0, 48));
    a64_emit(a, a64_cmp(9, 0));
    uint32_t as_float1 = a64_bcond_fwd(a, A64_NE);         /* outside 48 bits */
    a64_emit(a, a64_scvtf(2, 0));
    a64_emit(a, a64_fcmp(0, 2));
    uint32_t as_float2 = a64_bcond_fwd(a, A64_NE);         /* has a fraction */
    a64_box_int(a);
    uint32_t end1 = a64_b_fwd(a);
    a64_link_here(a, as_float1);
    a64_link_here(a, as_float2);
    if (!is_div) {   /* whole operands and a big result: see emit_float_binop */
        a64_jumps_add(fail, a64_here(a));
        a64_emit(a, a64_cbz(11, 0));
    }
    a64_emit(a, a64_fmov_x_d(0, 0));
    uint32_t end2 = a64_b_fwd(a);
    a64_link_here(a, nan);
    a64_mov_imm(a, 0, CANON_NAN);
    a64_link_here(a, end1);
    a64_link_here(a, end2);
}

/* + and - : inline int (promoting to a double past 48 bits, as the x86
   backend does), then inline float, then the helper. */
static void a64_int_arith(A64 *a, int is_sub, int r0, int r1, int r2, const void *slow_fn, int i) {
    A64Jumps not_ints = {0}, helper = {0};
    a64_load_ints(a, r1, r2, &not_ints);
    a64_emit(a, is_sub ? a64_sub(0, 0, 1) : a64_add(0, 0, 1));
    a64_emit(a, a64_sbfx(9, 0, 0, 48));
    a64_emit(a, a64_cmp(9, 0));
    uint32_t promote = a64_bcond_fwd(a, A64_NE);
    a64_box_int(a);
    uint32_t done1 = a64_b_fwd(a);
    a64_link_here(a, promote);
    a64_emit(a, a64_scvtf(0, 0));
    a64_emit(a, a64_fmov_x_d(0, 0));
    uint32_t done2 = a64_b_fwd(a);
    a64_jumps_link_here(a, &not_ints);
    a64_float_binop(a, is_sub ? OP_SUB : OP_ADD, r1, r2, &helper);
    uint32_t done3 = a64_b_fwd(a);
    a64_jumps_link_here(a, &helper);
    a64_call_binop(a, r1, r2, slow_fn);
    a64_deopt_check(a, i);   /* the interpreter raises type errors */
    a64_link_here(a, done1); a64_link_here(a, done2); a64_link_here(a, done3);
    a64_store_reg(a, 0, r0);
}

/* * : inline int with exact overflow detection; overflow goes to the
   helper, which promotes exactly like the interpreter. */
static void a64_int_mul(A64 *a, int r0, int r1, int r2, int i) {
    A64Jumps not_ints = {0}, helper = {0};
    a64_load_ints(a, r1, r2, &not_ints);
    a64_emit(a, a64_mul(9, 0, 1));
    a64_emit(a, a64_smulh(10, 0, 1));
    a64_emit(a, a64_asr_imm(11, 9, 63));
    a64_emit(a, a64_cmp(10, 11));
    a64_jumps_add(&helper, a64_bcond_fwd(a, A64_NE));      /* 64-bit overflow */
    a64_emit(a, a64_sbfx(11, 9, 0, 48));
    a64_emit(a, a64_cmp(11, 9));
    a64_jumps_add(&helper, a64_bcond_fwd(a, A64_NE));      /* past 48 bits */
    a64_emit(a, a64_mov_reg(0, 9));
    a64_box_int(a);
    uint32_t done1 = a64_b_fwd(a);
    a64_jumps_link_here(a, &not_ints);
    a64_float_binop(a, OP_MUL, r1, r2, &helper);
    uint32_t done2 = a64_b_fwd(a);
    a64_jumps_link_here(a, &helper);
    a64_call_binop(a, r1, r2, (const void*)jit_int_mul);
    a64_deopt_check(a, i);
    a64_link_here(a, done1); a64_link_here(a, done2);
    a64_store_reg(a, 0, r0);
}

static void a64_div(A64 *a, int r0, int r1, int r2, int i) {
    A64Jumps helper = {0};
    a64_float_binop(a, OP_DIV, r1, r2, &helper);
    uint32_t done = a64_b_fwd(a);
    a64_jumps_link_here(a, &helper);
    a64_call_binop(a, r1, r2, (const void*)jit_div_helper);
    a64_deopt_check(a, i);   /* declined: division by zero */
    a64_link_here(a, done);
    a64_store_reg(a, 0, r0);
}

/* % with the interpreter's floor rule (the result has the divisor's sign);
   other operands and a zero divisor go to the helper. */
static void a64_int_mod(A64 *a, int r0, int r1, int r2, int i) {
    A64Jumps slow = {0};
    a64_load_ints(a, r1, r2, &slow);
    uint32_t zero = a64_here(a);
    a64_emit(a, a64_cbz(1, 0));
    a64_jumps_add(&slow, zero);
    a64_emit(a, a64_sdiv(9, 0, 1));
    a64_emit(a, a64_msub(2, 9, 1, 0));      /* x2 = x0 - (x0 / x1) * x1 */
    uint32_t exact = a64_here(a);
    a64_emit(a, a64_cbz(2, 0));
    a64_emit(a, a64_eor(9, 2, 1));
    uint32_t same_sign = a64_here(a);
    a64_emit(a, a64_tbz(9, 63, 0));
    a64_emit(a, a64_add(2, 2, 1));
    a64_link_here(a, exact);
    a64_link_here(a, same_sign);
    a64_emit(a, a64_mov_reg(0, 2));
    a64_box_int(a);
    uint32_t done = a64_b_fwd(a);
    a64_jumps_link_here(a, &slow);
    a64_call_binop(a, r1, r2, (const void*)jit_mod_helper);
    a64_deopt_check(a, i);   /* declined: modulo by zero */
    a64_link_here(a, done);
    a64_store_reg(a, 0, r0);
}

/* x9 = the List in x0, else a jump to fail with x0 kept. Uses x10. Without
   the tag's ones, a value with that tag has no bit left above the pointer. */
static void a64_list_ptr(A64 *a, A64Jumps *fail) {
    _Static_assert(VAL_LIST == 4 && VAL_OBJECT == 6, "0x7FFC and 0x7FFE: ones from bit 50 or 49 to 62");
    a64_emit(a, a64_eor_ones(9, 0, 50, 13));
    a64_emit(a, a64_lsr_imm(10, 9, 48));
    a64_jumps_add(fail, a64_here(a));
    a64_emit(a, a64_cbnz(10, 0));
}

/* x9 = the GlowBuffer in x0, else a jump to fail with x0 kept. Uses x10. */
static void a64_buffer_ptr(A64 *a, A64Jumps *fail) {
    a64_emit(a, a64_eor_ones(9, 0, 49, 14));
    a64_emit(a, a64_lsr_imm(10, 9, 48));
    a64_emit(a, a64_cmp_imm(10, 0));
    a64_emit(a, a64_ccmp_imm(9, 0, 4, A64_EQ));
    a64_jumps_add(fail, a64_bcond_fwd(a, A64_EQ));   /* another tag, or NULL */
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, type)));
    a64_emit(a, a64_cmp_imm(10, OBJ_BUFFER));
    a64_jumps_add(fail, a64_bcond_fwd(a, A64_NE));
}
/* x1 = the index in R[r_idx] when it is below the count in x10, else a jump to
   fail: without the int tag, only an int from 0 up is below any count. */
static void a64_index_below(A64 *a, int r_idx, A64Jumps *fail) {
    a64_load_reg(a, 1, r_idx);
    a64_emit(a, a64_eor_ones(1, 1, 51, 12));
    a64_emit(a, a64_cmp(1, 10));
    a64_jumps_add(fail, a64_bcond_fwd(a, A64_HS));
}

/* x0 = x0[R[r_idx]] for a list; x0 stays when it is not one. */
static void a64_list_get(A64 *a, int r_idx, A64Jumps *not_list, A64Jumps *fail) {
    a64_list_ptr(a, not_list);
    a64_emit(a, a64_ldr_w(10, 9, offsetof(List, size)));
    a64_index_below(a, r_idx, fail);
    a64_emit(a, a64_ldr(2, 9, offsetof(List, items)));
    a64_emit(a, a64_ldr_elem(0, 2, 1));
}

/* x0[R[r_idx]] = R[r_val] for a list, with the write barrier of
   emit_fast_store_index: a young list, or an old one already remembered from
   an index at or below this one; any other old list goes to the helper. */
static void a64_list_put(A64 *a, int r_idx, int r_val, A64Jumps *not_list, A64Jumps *fail) {
    a64_list_ptr(a, not_list);
    a64_emit(a, a64_ldr_w(10, 9, offsetof(List, size)));
    a64_index_below(a, r_idx, fail);
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, generation)));
    uint32_t young = a64_here(a);
    a64_emit(a, a64_cbz(10, 0));
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, in_remembered_set)));
    a64_jumps_add(fail, a64_here(a));
    a64_emit(a, a64_cbz(10, 0));
    a64_emit(a, a64_ldr_w(10, 9, offsetof(List, dirty_from)));
    a64_emit(a, a64_sbfx(10, 10, 0, 32));
    a64_emit(a, a64_cmp(1, 10));
    a64_jumps_add(fail, a64_bcond_fwd(a, A64_LT));
    a64_link_here(a, young);
    a64_emit(a, a64_ldr(2, 9, offsetof(List, items)));
    a64_load_reg(a, 3, r_val);
    a64_emit(a, a64_str_elem(3, 2, 1));
}

/* The ARM64 twin of emit_len_fast. */
static int a64_len_fast(A64 *a, Instruction *pc, int i, const unsigned char *targets, uint32_t *done) {
    Value fn = jit_len_callee(pc, i, targets);
    if (!fn) return 0;
    A64Jumps call = {0}, not_list = {0};
    a64_load_reg(a, 0, pc->r1);
    a64_mov_imm(a, 9, (uint64_t)fn);
    a64_emit(a, a64_cmp(0, 9));
    a64_jumps_add(&call, a64_bcond_fwd(a, A64_NE));
    a64_load_reg(a, 0, pc->r2);
    a64_list_ptr(a, &not_list);
    a64_emit(a, a64_ldr_w(0, 9, offsetof(List, size)));
    uint32_t have_size = a64_b_fwd(a);
    a64_jumps_link_here(a, &not_list);
    /* x10 = the tag of x0 xor that of a list (a64_list_ptr). */
    a64_emit(a, a64_ubfx(9, 0, 0, 48));
    a64_emit(a, a64_cmp_imm(10, VAL_OBJECT ^ VAL_LIST));
    uint32_t not_object = a64_bcond_fwd(a, A64_NE);
    a64_jumps_add(&call, a64_here(a));
    a64_emit(a, a64_cbz(9, 0));            /* an empty object value */
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, type)));
    a64_emit(a, a64_cmp_imm(10, OBJ_BUFFER));
    uint32_t not_buffer = a64_bcond_fwd(a, A64_NE);
    a64_emit(a, a64_ldr(0, 9, offsetof(GlowBuffer, count)));
    uint32_t have_count = a64_b_fwd(a);
    a64_link_here(a, not_buffer);
    a64_emit(a, a64_cmp_imm(10, OBJ_SET));
    a64_jumps_add(&call, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ldr_w(0, 9, offsetof(GlowSet, size)));
    uint32_t have_items = a64_b_fwd(a);
    a64_link_here(a, not_object);
    a64_emit(a, a64_cmp_imm(10, VAL_STRING ^ VAL_LIST));
    uint32_t not_text = a64_bcond_fwd(a, A64_NE);
    a64_jumps_add(&call, a64_here(a));
    a64_emit(a, a64_cbz(9, 0));            /* the empty text without an object */
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, type)));
    a64_emit(a, a64_cmp_imm(10, OBJ_STRING));
    a64_jumps_add(&call, a64_bcond_fwd(a, A64_NE));   /* joined pieces */
    a64_emit(a, a64_ldr_w(10, 9, offsetof(GCString, nchars1)));
    a64_emit(a, a64_sub_imm(0, 10, 1));
    a64_jumps_add(&call, a64_here(a));
    a64_emit(a, a64_tbnz(0, 31, 0));       /* not counted yet, or with stray bytes */
    uint32_t have_chars = a64_b_fwd(a);
    a64_link_here(a, not_text);
    a64_emit(a, a64_cmp_imm(10, VAL_DICT ^ VAL_LIST));
    a64_jumps_add(&call, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ldr_w(0, 9, offsetof(Dict, size)));
    a64_link_here(a, have_size);
    a64_link_here(a, have_count);
    a64_link_here(a, have_items);
    a64_link_here(a, have_chars);
    a64_box_int(a);
    a64_store_reg(a, 0, pc->r0);
    *done = a64_b_fwd(a);
    a64_jumps_link_here(a, &call);
    return 1;
}

/* x12 = the type of the buffer at x9 and, for a put, readonly in the upper half:
   then x12 is a type only when the buffer may be changed. */
static void a64_buffer_dtype(A64 *a, int put) {
    a64_emit(a, put ? a64_ldr(12, 9, offsetof(GlowBuffer, dtype)) : a64_ldr_w(12, 9, offsetof(GlowBuffer, dtype)));
}

/* The ARM64 twin of emit_buffer_at: x1 = the index, x2 = the numbers and
   x12 = a64_buffer_dtype when x0 is a buffer, or a jump to fail. Uses x9 and
   x10. */
static void a64_buffer_at(A64 *a, int r_idx, int put, A64Jumps *fail) {
    a64_buffer_ptr(a, fail);
    a64_emit(a, a64_ldr(10, 9, offsetof(GlowBuffer, count)));
    a64_index_below(a, r_idx, fail);
    a64_buffer_dtype(a, put);
    a64_emit(a, a64_ldr(2, 9, offsetof(GlowBuffer, data)));
}
/* The jump taken when the numbers are not of type t. */
static uint32_t a64_buffer_dtype_not(A64 *a, BufferDtype t) {
    a64_emit(a, a64_cmp_imm(12, t));
    return a64_bcond_fwd(a, A64_NE);
}

/* x0 = the number x1 of the numbers at x2, of type t. */
static void a64_buffer_load(A64 *a, BufferDtype t) {
    if (t == BUF_FLOAT32) {
        a64_emit(a, a64_ldr_s_reg(0, 2, 1));
        a64_emit(a, a64_fcvt_d_s(0, 0));
        a64_emit(a, a64_fmov_x_d(0, 0));
        /* NaN has one stored form. A branch and not a conditional select,
           which would make every number wait for the compare. */
        a64_emit(a, a64_fcmp(0, 0));
        uint32_t number = a64_bcond_fwd(a, A64_VC);
        a64_emit(a, a64_movz(0, CANON_NAN >> 48, 3));
        a64_link_here(a, number);
        return;
    }
    a64_emit(a, t == BUF_INT32 ? a64_ldrsw_reg(0, 2, 1) : t == BUF_UINT8 ? a64_ldrb_reg(0, 2, 1) : a64_ldrsb_reg(0, 2, 1));
    a64_box_int(a);
}

/* x0 = the low bits of x3 that a whole number type t holds, boxed: x3 itself
   when it is a whole number that fits. */
static void a64_buffer_low_bits(A64 *a, BufferDtype t) {
    a64_emit(a, t == BUF_INT32 ? a64_sbfx(0, 3, 0, 32) : t == BUF_UINT8 ? a64_ubfx(0, 3, 0, 8) : a64_sbfx(0, 3, 0, 8));
    a64_box_int(a);
}

/* Stores x3, which fits a whole number type t, as the number x1 at x2; or any
   double or whole number as a float32, else a jump to fail. As on x86, adding
   2^51 overflows for a boxed non-double alone. */
static void a64_buffer_store(A64 *a, BufferDtype t, A64Jumps *fail) {
    if (t != BUF_FLOAT32) { a64_emit(a, t == BUF_INT32 ? a64_str_w_reg(3, 2, 1) : a64_strb_reg(3, 2, 1)); return; }
    a64_emit(a, a64_movz(10, 8, 3));
    a64_emit(a, a64_cmn(3, 10));
    uint32_t not_double = a64_bcond_fwd(a, A64_VS);
    a64_emit(a, a64_fmov_d_x(0, 3));
    a64_emit(a, a64_fcvt_s_d(0, 0));
    uint32_t store = a64_b_fwd(a);
    a64_link_here(a, not_double);
    a64_emit(a, a64_eor_ones(9, 3, 51, 12));
    a64_emit(a, a64_lsr_imm(10, 9, 48));
    a64_jumps_add(fail, a64_here(a));
    a64_emit(a, a64_cbnz(10, 0));                    /* not an int */
    a64_emit(a, a64_sbfx(9, 3, 0, 48));
    a64_emit(a, a64_scvtf_s(0, 9));
    a64_link_here(a, store);
    a64_emit(a, a64_str_s_reg(0, 2, 1));
}

/* a64_buffer_at, the type and, for a put of a whole number, its range in one
   branch: other is taken when any of them is not as expected. */
static void a64_buffer_seen(A64 *a, BufferDtype t, int put, int r_idx, int r_val, A64Jumps *other) {
    a64_buffer_ptr(a, other);
    a64_emit(a, a64_ldr(10, 9, offsetof(GlowBuffer, count)));
    a64_buffer_dtype(a, put);
    a64_emit(a, a64_ldr(2, 9, offsetof(GlowBuffer, data)));
    a64_load_reg(a, 1, r_idx);
    a64_emit(a, a64_eor_ones(1, 1, 51, 12));
    if (put) a64_load_reg(a, 3, r_val);
    a64_emit(a, a64_cmp(1, 10));
    a64_emit(a, a64_ccmp_imm(12, t, 0, A64_LO));
    if (put && t != BUF_FLOAT32) {
        a64_buffer_low_bits(a, t);
        a64_emit(a, a64_ccmp(0, 3, 0, A64_EQ));
    }
    a64_jumps_add(other, a64_bcond_fwd(a, A64_NE));
}

/* The index and, for a put of a whole number, its range in one branch, for a
   buffer in a slot of JitLoops: other is taken when they do not fit. */
static void a64_loop_buffer(A64 *a, BufferDtype t, int slot, int put, int r_idx, int r_val, A64Jumps *other) {
    a64_emit(a, a64_ldp(2, 10, A64_SP, A64_LOOP_SLOT(slot)));
    if (!put || t == BUF_FLOAT32) {
        a64_index_below(a, r_idx, other);
        if (put) a64_load_reg(a, 3, r_val);
        return;
    }
    a64_load_reg(a, 1, r_idx);
    a64_emit(a, a64_eor_ones(1, 1, 51, 12));
    a64_load_reg(a, 3, r_val);
    a64_buffer_low_bits(a, t);
    a64_emit(a, a64_cmp(1, 10));
    a64_emit(a, a64_ccmp(0, 3, 0, A64_LO));
    a64_jumps_add(other, a64_bcond_fwd(a, A64_NE));
}

/* The ARM64 twin of emit_loop_fills. */
static void a64_loop_fills(A64 *a, JitLoops *l, int head) {
    for (int k = 0; k < l->nfills; k++) if (l->fills[k].head == head) {
        JitLoopBuffer *f = &l->fills[k];
        A64Jumps none = {0};
        if (!l->fill_at[head]) l->fill_at[head] = a64_here(a);
        a64_load_reg(a, 0, f->reg);
        a64_emit(a, a64_movz(11, 0, 0));
        a64_buffer_ptr(a, &none);
        a64_buffer_dtype(a, f->put);
        a64_jumps_add(&none, a64_buffer_dtype_not(a, f->type));
        a64_emit(a, a64_ldr(11, 9, offsetof(GlowBuffer, count)));
        a64_emit(a, a64_ldr(2, 9, offsetof(GlowBuffer, data)));
        a64_jumps_link_here(a, &none);
        a64_emit(a, a64_stp(2, 11, A64_SP, A64_LOOP_SLOT(f->slot)));
    }
}

/* x0 = R[r1][R[r2]], or R[r0][R[r1]] = R[r2], for a list or a buffer, then a
   jump to done; helper does the rest. The type of buffer the interpreter last
   saw here (pc->type) comes first. */
static void a64_index(A64 *a, Instruction *pc, int loop_slot, A64Jumps *helper, A64Jumps *done) {
    int put = pc->op == OP_STORE_INDEX, r_coll = put ? pc->r0 : pc->r1, r_idx = put ? pc->r1 : pc->r2;
    A64Jumps not_seen = {0}, not_list = {0};
    for (int k = 0; k < 4; k++) if (pc->type == 1 + jit_dtypes[k]) {
        if (loop_slot) a64_loop_buffer(a, jit_dtypes[k], loop_slot - 1, put, r_idx, pc->r2, &not_seen);
        else {
            a64_load_reg(a, 0, r_coll);
            a64_buffer_seen(a, jit_dtypes[k], put, r_idx, pc->r2, &not_seen);
        }
        if (put) a64_buffer_store(a, jit_dtypes[k], helper);
        else a64_buffer_load(a, jit_dtypes[k]);
        a64_jumps_add(done, a64_b_fwd(a));
    }
    a64_jumps_link_here(a, &not_seen);
    a64_load_reg(a, 0, r_coll);
    if (put) a64_list_put(a, r_idx, pc->r2, &not_list, helper);
    else a64_list_get(a, r_idx, &not_list, helper);
    a64_jumps_add(done, a64_b_fwd(a));
    a64_jumps_link_here(a, &not_list);
    a64_buffer_at(a, r_idx, put, helper);
    if (put) a64_load_reg(a, 3, pc->r2);
    for (int k = 0; k < 4; k++) {
        BufferDtype t = jit_dtypes[k];
        uint32_t other = a64_buffer_dtype_not(a, t);
        if (put && t != BUF_FLOAT32) {
            a64_buffer_low_bits(a, t);
            a64_emit(a, a64_cmp(0, 3));
            a64_jumps_add(helper, a64_bcond_fwd(a, A64_NE));
        }
        if (put) a64_buffer_store(a, t, helper);
        else a64_buffer_load(a, t);
        a64_jumps_add(done, a64_b_fwd(a));
        a64_link_here(a, other);
    }
    a64_jumps_link_here(a, helper);
}

/* x0 = R[r1]["key"] with a literal key, as emit_index_key. Uses x0 and x9 to
   x15. */
static void a64_index_key(A64 *a, Instruction *pc, int i) {
    ConstKey c = jit_const_key_of(pc);
    A64Jumps slow = {0};
    a64_load_reg(a, 0, pc->r1);
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    a64_emit(a, a64_movz_w(10, 0x7FFD));
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));              /* not a dict */
    a64_emit(a, a64_ubfx(9, 0, 0, 48));
    a64_emit(a, a64_ldr_w(10, 9, (uint32_t)offsetof(Dict, capacity)));
    a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(10, 0));   /* it has no index yet */
    a64_mov_imm(a, 15, c.key);
    a64_mov_imm(a, 14, c.hash);
    a64_emit(a, a64_ldr_w(12, 9, (uint32_t)offsetof(Dict, index_cap)));
    a64_emit(a, a64_sub_imm(12, 12, 1));
    a64_emit(a, a64_and(14, 14, 12));                            /* x14 = the first place */
    a64_emit(a, a64_add_imm(11, 14, 0));
    a64_emit(a, a64_ldr(13, 9, (uint32_t)offsetof(Dict, index)));
    uint32_t look = a64_here(a);
    a64_emit(a, a64_add(10, 11, 11));
    a64_emit(a, a64_add(10, 10, 10));
    a64_emit(a, a64_add(10, 10, 13));
    a64_emit(a, a64_ldr_w(10, 10, 0));                           /* x10 = the entry */
    uint32_t absent = a64_here(a); a64_emit(a, a64_tbnz(10, 31, 0));   /* empty or removed */
    a64_emit(a, a64_ldr(0, 9, (uint32_t)offsetof(Dict, keys)));
    a64_emit(a, a64_ldr_elem(0, 0, 10));
    a64_emit(a, a64_cmp(0, 15));
    uint32_t found = a64_bcond_fwd(a, A64_EQ);
    a64_emit(a, a64_add_imm(11, 11, 1));
    a64_emit(a, a64_and(11, 11, 12));
    a64_link(a, a64_b_fwd(a), look);
    a64_link_here(a, found);
    a64_emit(a, a64_ldr(0, 9, (uint32_t)offsetof(Dict, values)));
    a64_emit(a, a64_ldr_elem(0, 0, 10));
    if (!c.none) {   /* none in the entry: the method */
        a64_mov_imm(a, 10, value_none());
        a64_emit(a, a64_cmp(0, 10));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_EQ));
    }
    uint32_t done = a64_b_fwd(a), gives_none = 0;
    a64_link_here(a, absent);
    if (c.none) {
        a64_emit(a, a64_cmp(11, 14));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_add_imm(10, 10, 1));                     /* DICT_EMPTY + 1: the low 32 bits are 0 */
        a64_emit(a, a64_ubfx(10, 10, 0, 32));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbnz(10, 0));
        a64_mov_imm(a, 0, value_none());
        gives_none = a64_b_fwd(a);
    }
    a64_jumps_link_here(a, &slow);
    a64_load_reg(a, 0, pc->r1);
    a64_load_reg(a, 1, pc->r2);
    a64_call(a, (const void*)glow_index_key_jit);
    a64_deopt_check(a, i);
    a64_link_here(a, done);
    if (gives_none) a64_link_here(a, gives_none);
}

/* R[r0] = R[r1].name with the same cached fast path as the x86
   emit_get_property (see there for why the key check is enough). Uses
   x0 and x9-x15. */
static void a64_get_property(A64 *a, Instruction *pc, Instruction *orig_pc, int i) {
    A64Jumps slow = {0};
    uint32_t dict_done = 0;
    a64_load_reg(a, 0, pc->r1);
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    if (orig_pc->cache[1].val > 0) {   /* a dict has been here */
        a64_emit(a, a64_movz_w(10, 0x7FFD));
        a64_emit(a, a64_cmp(9, 10));
        uint32_t other = a64_bcond_fwd(a, A64_NE);
        a64_emit(a, a64_ubfx(13, 0, 0, 48));
        a64_mov_imm(a, 12, (uintptr_t)&orig_pc->cache[1]);
        a64_emit(a, a64_ldr(11, 12, (uint32_t)offsetof(CacheEntry, val)));
        a64_emit(a, a64_sub_imm(11, 11, 1));
        a64_emit(a, a64_ldr_w(10, 13, (uint32_t)offsetof(Dict, capacity)));
        a64_emit(a, a64_cmp(11, 10));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_HS));          /* past the end */
        a64_emit(a, a64_lsl_imm(14, 11, 3));
        a64_emit(a, a64_ldr(10, 13, (uint32_t)offsetof(Dict, keys)));
        a64_emit(a, a64_ldr_reg(10, 10, 14));
        a64_mov_imm(a, 15, make_value(VAL_STRING, (uintptr_t)orig_pc->cache[1].key));
        a64_emit(a, a64_cmp(10, 15));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));          /* another key */
        a64_emit(a, a64_ldr(10, 13, (uint32_t)offsetof(Dict, values)));
        a64_emit(a, a64_ldr_reg(0, 10, 14));
        dict_done = a64_b_fwd(a);
        a64_link_here(a, other);
    }
    a64_emit(a, a64_movz_w(10, 0x7FFE));
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));              /* not an object */
    a64_emit(a, a64_ubfx(9, 0, 0, 48));
    a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(9, 0));
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, type)));
    a64_emit(a, a64_cmp_imm(10, OBJ_INSTANCE));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ldr(9, 9, (uint32_t)offsetof(Instance, properties)));
    a64_mov_imm(a, 12, (uintptr_t)&orig_pc->cache[0]);
    a64_emit(a, a64_ldr(11, 12, (uint32_t)offsetof(CacheEntry, val)));
    a64_emit(a, a64_sub_imm(11, 11, 1));
    a64_emit(a, a64_ldr_w(10, 9, (uint32_t)offsetof(Dict, capacity)));
    a64_emit(a, a64_cmp(11, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_HS));              /* nothing cached, or past the end */
    a64_emit(a, a64_add(14, 11, 11));                            /* x14 = entry * 8 */
    a64_emit(a, a64_add(14, 14, 14));
    a64_emit(a, a64_add(14, 14, 14));
    a64_emit(a, a64_ldr(10, 9, (uint32_t)offsetof(Dict, keys)));
    a64_emit(a, a64_ldr_reg(10, 10, 14));
    a64_emit(a, a64_lsr_imm(13, 10, 48));
    a64_emit(a, a64_movz_w(15, 0x7FFB));
    a64_emit(a, a64_cmp(13, 15));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));              /* not a string key */
    a64_emit(a, a64_ubfx(10, 10, 0, 48));
    a64_emit(a, a64_ldr(13, 12, (uint32_t)offsetof(CacheEntry, key)));
    a64_emit(a, a64_cmp(10, 13));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));              /* another field */
    a64_emit(a, a64_ldr(10, 9, (uint32_t)offsetof(Dict, values)));
    a64_emit(a, a64_ldr_reg(0, 10, 14));
    /* A bound method in a field takes the helper (it may rebind it). */
    a64_emit(a, a64_lsr_imm(13, 0, 48));
    a64_emit(a, a64_movz_w(15, 0x7FFE));
    a64_emit(a, a64_cmp(13, 15));
    uint32_t not_obj = a64_bcond_fwd(a, A64_NE);
    a64_emit(a, a64_ubfx(13, 0, 0, 48));
    uint32_t null_obj = a64_here(a); a64_emit(a, a64_cbz(13, 0));
    a64_emit(a, a64_ldrb(15, 13, offsetof(GCObject, type)));
    a64_emit(a, a64_cmp_imm(15, OBJ_BOUND_METHOD));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_EQ));
    a64_link_here(a, not_obj);
    a64_link_here(a, null_obj);
    uint32_t done = a64_b_fwd(a);
    a64_jumps_link_here(a, &slow);
    a64_load_reg(a, 0, pc->r1);
    a64_mov_imm(a, 1, (uintptr_t)pc->ptr);
    a64_mov_imm(a, 2, (uintptr_t)orig_pc);
    a64_call(a, (const void*)jit_get_property_helper);
    a64_deopt_check(a, i);
    a64_link_here(a, done);
    if (dict_done) a64_link_here(a, dict_done);
    a64_store_reg(a, 0, pc->r0);
}

/* Branch to instruction `target` when `cond` holds: b.cond only reaches
   1MB, so skip an unconditional b (which reaches the whole buffer). */
static void a64_branch_to_instr_if(A64 *a, int cond, int target, JitJump *jumps, int *njumps) {
    a64_emit(a, a64_b_cond(cond ^ 1, 8));
    jumps[*njumps].instr_idx = target; jumps[*njumps].patch_pos = a64_b_fwd(a); (*njumps)++;
}

/* As the x86 emit_simple_case. */
static uint32_t a64_simple_case(A64 *a, const FuncEntry *fe, const Instruction *pc) {
    JitSimpleCase c;
    if (!jit_simple_case(pc, fe, &c)) return 0;
    a64_load_reg(a, 0, pc->r2 + c.tested);
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    a64_emit(a, a64_movz_w(10, 0x7FF8));   /* an int */
    a64_emit(a, a64_cmp(9, 10));
    uint32_t not_int = a64_bcond_fwd(a, A64_NE);
    a64_emit(a, a64_sbfx(9, 0, 0, 48));
    a64_mov_imm(a, 10, (uint64_t)(int64_t)c.with);
    a64_emit(a, a64_cmp(9, 10));
    int cond = c.op == OP_LT_INT ? A64_LT : c.op == OP_GT_INT ? A64_GT : c.op == OP_LTE_INT ? A64_LE : c.op == OP_GTE_INT ? A64_GE : c.op == OP_NEQ ? A64_NE : A64_EQ;
    uint32_t other = a64_bcond_fwd(a, cond ^ 1);
    if (c.param < 0) a64_mov_imm(a, 0, value_int(c.number));
    else if (c.param != c.tested) a64_load_reg(a, 0, pc->r2 + c.param);
    a64_store_reg(a, 0, pc->r0);
    uint32_t done = a64_b_fwd(a);
    a64_link_here(a, not_int);
    a64_link_here(a, other);
    return done;
}

/* The ARM64 emit_direct_call: the same steps and the same slow path, which the
   caller emits right after this. x21 is the thread state in every function
   that makes direct calls, so a callee takes it over as it is; x22 is the
   vm_stack_top to go back to, x12 the callee's entry, x0 the new frame. */
static uint32_t a64_direct_call(A64 *a, FuncEntry *fe, Instruction *pc, Instruction *orig_pc, int i, int self) {
    Bytecode *body = fe ? fe->body : NULL;
    A64Jumps slow = {{0}, 0};
    uint32_t simple = 0;
    int method = pc->op == OP_CALL_METHOD, value = !fe, frame = (value ? 0 : body->local_count) + (self ? 4 : 16);
    int args = value ? pc->arg : fe->param_count + (pc->op == OP_CALL_VALUE);   /* a parent's method has self as its first */
    if (value) {   /* x5 = its function, x6 = the closure (0 for a function that is not one), x7 = its code */
        a64_load_reg(a, 0, pc->r1);
        a64_emit(a, a64_lsr_imm(9, 0, 48));
        a64_emit(a, a64_movz_w(10, 0x7FFE));   /* an object */
        a64_emit(a, a64_cmp(9, 10));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ubfx(0, 0, 0, 48));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(0, 0));
        a64_emit(a, a64_ldrb(9, 0, offsetof(GCObject, type)));
        a64_emit(a, a64_cmp_imm(9, OBJ_CLOSURE));
        uint32_t other = a64_bcond_fwd(a, A64_NE);
        a64_emit(a, a64_ldr(7, 0, offsetof(Closure, body)));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(7, 0));
        a64_emit(a, a64_mov_reg(6, 0));
        a64_emit(a, a64_ldr(5, 7, offsetof(Bytecode, owner)));
        uint32_t have = a64_b_fwd(a);
        a64_link_here(a, other);
        a64_emit(a, a64_cmp_imm(9, OBJ_BOUND_METHOD));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ldr(9, 0, offsetof(BoundMethod, native_method)));
        a64_emit(a, a64_cmp_imm(9, 0));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ldr(9, 0, offsetof(BoundMethod, instance)));
        a64_mov_imm(a, 10, value_none());
        a64_emit(a, a64_cmp(9, 10));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ldr(5, 0, offsetof(BoundMethod, method)));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(5, 0));
        a64_emit(a, a64_ldr(7, 5, offsetof(FuncEntry, body)));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(7, 0));
        a64_mov_imm(a, 6, 0);
        a64_link_here(a, have);
        a64_emit(a, a64_ldr(12, 7, offsetof(Bytecode, direct_entry)));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(12, 0));   /* not compiled yet */
        a64_emit(a, a64_ldr(9, 5, offsetof(FuncEntry, body)));
        a64_emit(a, a64_cmp(9, 7));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));   /* redefined */
        a64_emit(a, a64_ldr_w(9, 5, offsetof(FuncEntry, param_count)));
        a64_emit(a, a64_cmp_imm(9, (uint32_t)pc->arg));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ldr_w(9, 5, offsetof(FuncEntry, rest_param)));
        a64_emit(a, a64_cmp_imm(9, 0));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ldr_w(7, 7, offsetof(Bytecode, local_count)));
    }
    if (method) {
        a64_load_reg(a, 0, pc->r1);
        a64_emit(a, a64_lsr_imm(9, 0, 48));
        a64_emit(a, a64_movz_w(10, 0x7FFE));   /* an object */
        a64_emit(a, a64_cmp(9, 10));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ubfx(0, 0, 0, 48));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(0, 0));
        a64_emit(a, a64_ldrb(9, 0, offsetof(GCObject, type)));
        a64_emit(a, a64_cmp_imm(9, OBJ_INSTANCE));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ldr(9, 0, offsetof(Instance, klass)));
        a64_emit(a, a64_ldr(9, 9, offsetof(Class, id)));
        a64_mov_imm(a, 10, (uintptr_t)orig_pc->cache[0].key);
        a64_emit(a, a64_cmp(9, 10));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));
    }
    if (!self && !value) {
        a64_mov_imm(a, 9, (uintptr_t)&fe->body);
        a64_emit(a, a64_ldr(9, 9, 0));
        a64_mov_imm(a, 10, (uintptr_t)body);
        a64_emit(a, a64_cmp(9, 10));
        a64_jumps_add(&slow, a64_bcond_fwd(a, A64_NE));   /* redefined */
        simple = a64_simple_case(a, fe, pc);
        a64_mov_imm(a, 12, (uintptr_t)&body->direct_entry);
        a64_emit(a, a64_ldr(12, 12, 0));
        a64_jumps_add(&slow, a64_here(a)); a64_emit(a, a64_cbz(12, 0));   /* not compiled yet */
    }
    a64_emit(a, a64_ldr(11, A64_STATE, JTS_TOP));
    a64_emit(a, a64_ldr_w(A64_OLD_TOP, 11, 0));
    a64_mov_imm(a, 13, (uint64_t)(method ? pc->r2 + frame : frame));
    if (method) {   /* it runs where its arguments are; the caller's frame may end later */
        a64_emit(a, a64_ldr(14, A64_STATE, JTS_STACK));
        a64_emit(a, a64_sub(14, A64_REGS, 14));
        a64_emit(a, a64_asr_imm(14, 14, 3));
        a64_emit(a, a64_add(13, 13, 14));
        a64_emit(a, a64_cmp(13, A64_OLD_TOP));
        a64_emit(a, a64_csel(13, 13, A64_OLD_TOP, A64_GE));
    } else a64_emit(a, a64_add(13, 13, A64_OLD_TOP));
    if (value) a64_emit(a, a64_add(13, 13, 7));
    a64_emit(a, a64_add_imm(14, 13, 512));
    a64_emit(a, a64_ldr(10, A64_STATE, method || value ? JTS_HALF : JTS_SIZE));
    a64_emit(a, a64_cmp(14, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_GE));   /* VM stack nearly full */
    a64_emit(a, a64_mov_from_sp(9));
    a64_emit(a, a64_ldr(10, A64_STATE, method || value ? JTS_MACHINE_EARLY : JTS_MACHINE));
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_LO));   /* machine stack nearly full */
    a64_emit(a, a64_ldr(15, A64_STATE, JTS_FRAMES_LEN));
    a64_emit(a, a64_ldr_w(9, 15, 0));
    a64_emit(a, a64_sub_imm(10, 9, 1));
    a64_mov_imm(a, 14, GLOW_MAX_CALLS - 1);
    a64_emit(a, a64_cmp(10, 14));
    a64_jumps_add(&slow, a64_bcond_fwd(a, A64_HS));   /* 1 <= length < GLOW_MAX_CALLS */

    a64_emit(a, a64_str_w(13, 11, 0));   /* vm_stack_top = the frame's end */
    if (method) {
        a64_zero_registers(a, pc->r2 + 1 + pc->arg, pc->r2 + 1 + fe->param_count);   /* arguments not given */
        a64_addr_reg(a, 0, pc->r2);
    } else {
        a64_frame_at_old_top(a, 0);
        for (int k = 0; k < args; k++) {
            if (k < pc->arg) a64_load_reg(a, 10, pc->r2 + k);
            else a64_mov_imm(a, 10, value_none());   /* an argument not given */
            a64_emit(a, a64_str(10, 0, (uint32_t)k * 8));
        }
    }
    a64_emit(a, a64_ldr(10, A64_STATE, JTS_FRAMES));
    a64_emit(a, a64_lsl_imm(14, 9, 4));   /* 16 bytes a frame */
    a64_emit(a, a64_add(10, 10, 14));
    if (!self) {
        a64_mov_imm(a, 14, (uintptr_t)orig_pc);   /* the caller's entry: its call site */
        a64_emit(a, a64_stp(14, A64_XZR, 10, -8));
    }
    if (value) {
        a64_emit(a, a64_mov_reg(13, 5));
    } else a64_mov_imm(a, 13, (uintptr_t)fe);
    a64_mov_imm(a, 14, self ? (uintptr_t)body->code : 0);
    a64_emit(a, a64_stp(13, 14, 10, 0));   /* frame.fe, frame.pc */
    a64_emit(a, a64_add_imm(9, 9, 1));
    a64_emit(a, a64_str_w(9, 15, 0));

    if (value) {   /* the closure it runs with (jit_enter); the caller's waits on the machine stack */
        a64_emit(a, a64_ldr(9, A64_STATE, JTS_CLOSURE));
        a64_emit(a, a64_ldr(10, 9, 0));
        a64_emit(a, a64_str(6, 9, 0));
        a64_emit(a, a64_stp_pre(10, A64_XZR, A64_SP, -16));
    }
    if (!self) a64_emit(a, a64_blr(12));
    else if (a64_direct_cell) {
        a64_mov_imm(a, 12, (uintptr_t)a64_direct_cell);
        a64_emit(a, a64_ldr(12, 12, 0));
        a64_emit(a, a64_blr(12));
    } else a64_emit(a, a64_bl((int32_t)a64_direct_at - (int32_t)a64_here(a)));
    if (value) {
        a64_emit(a, a64_ldp_post(10, 11, A64_SP, 16));
        a64_emit(a, a64_ldr(9, A64_STATE, JTS_CLOSURE));
        a64_emit(a, a64_str(10, 9, 0));
    }

    a64_emit(a, a64_ldr(15, A64_STATE, JTS_FRAMES_LEN));
    a64_emit(a, a64_ldr_w(9, 15, 0));
    a64_emit(a, a64_sub_imm(9, 9, 1));
    a64_emit(a, a64_str_w(9, 15, 0));
    a64_mov_imm(a, 9, VAL_DEOPT_SENTINEL);
    a64_emit(a, a64_cmp(0, 9));
    uint32_t fine = a64_bcond_fwd(a, A64_NE);
    /* The callee left compiled code: the interpreter completes it. */
    if (method) a64_addr_reg(a, 1, pc->r2); else a64_frame_at_old_top(a, 1);
    if (value) a64_load_reg(a, 0, pc->r1); else a64_mov_imm(a, 0, (uintptr_t)fe);
    a64_emit(a, a64_mov_reg(2, A64_PCIDX));
    a64_emit(a, a64_mov_reg(3, A64_OLD_TOP));
    a64_call(a, (const void*)jit_direct_finish);
    uint32_t finished = a64_b_fwd(a);
    a64_link_here(a, fine);
    a64_emit(a, a64_ldr(9, A64_STATE, JTS_TOP));
    a64_emit(a, a64_str_w(A64_OLD_TOP, 9, 0));
    a64_link_here(a, finished);
    /* As on x86-64, only a self-call leaves with an error pending before it stores a result. */
    if (!self) a64_store_reg(a, 0, pc->r0);
    a64_emit(a, a64_ldr(9, A64_STATE, JTS_EXC));
    a64_emit(a, a64_ldr_w(9, 9, 0));
    uint32_t no_error = a64_here(a); a64_emit(a, a64_cbz_w(9, 0));
    a64_side_exit(a, i);
    a64_link_here(a, no_error);
    if (self) a64_store_reg(a, 0, pc->r0);
    if (simple) a64_link_here(a, simple);
    uint32_t done = a64_b_fwd(a);
    a64_jumps_link_here(a, &slow);
    return done;
}

/* The direct call of a parent's method (emit_super_call). */
static uint32_t a64_super_call(A64 *a, JitSuper *s, Instruction *orig_pc, int i) {
    gc_register_constant_root(s->parent);   /* so that its address is never another object's */
    a64_load_reg(a, 9, orig_pc->r2);
    a64_mov_imm(a, 10, s->parent);
    a64_emit(a, a64_cmp(9, 10));
    uint32_t slow = a64_bcond_fwd(a, A64_NE);
    uint32_t done = a64_direct_call(a, s->fe, &s->call, orig_pc, i, 0);
    a64_link_here(a, slow);
    return done;
}

/* As the x86 emit_jit_int_cmp_ex: with sense >= 0 the comparison is fused
   with the conditional jump after it (see jit_fusable_branch). Inverting
   an A64 condition flips its low bit; for the float conditions below the
   inverse also holds when the result is unordered, so NaN is "false". */
static void a64_int_cmp_ex(A64 *a, int op, int r0, int r1, int r2, const void *slow_fn, int i,
                           int bits, int sense, int target, JitJump *jumps, int *njumps) {
    A64Jumps slow = {0};
    a64_load_ints(a, r1, r2, &slow);
    a64_emit(a, a64_cmp(0, 1));
    int cond = op == OP_LT_INT ? A64_LT : op == OP_GT_INT ? A64_GT :
               op == OP_LTE_INT ? A64_LE : op == OP_GTE_INT ? A64_GE : op == OP_NEQ ? A64_NE : A64_EQ;
    if (sense >= 0) {
        a64_branch_to_instr_if(a, sense ? cond : (cond ^ 1), target, jumps, njumps);
    } else {
        a64_emit(a, a64_cset(2, cond));
        a64_mov_imm(a, 0, value_bool(0));
        a64_emit(a, a64_orr(0, 0, 2));
    }
    uint32_t done = a64_b_fwd(a);
    a64_jumps_link_here(a, &slow);
    /* Ints and doubles compare as doubles (exact for 48-bit ints). After
       fcmp an unordered (NaN) result sets NZCV to 0011, which makes MI, LS,
       GT, GE and EQ all false and NE true, as the interpreter's comparisons
       are. */
    A64Jumps helper = {0};
    a64_load_number(a, r1, 0, 0, &helper);
    a64_load_number(a, r2, 1, 0, &helper);
    a64_emit(a, a64_fcmp(0, 1));
    int fcond = op == OP_LT_INT ? A64_MI : op == OP_GT_INT ? A64_GT :
                op == OP_LTE_INT ? A64_LS : op == OP_GTE_INT ? A64_GE : op == OP_NEQ ? A64_NE : A64_EQ;
    if (sense >= 0) {
        a64_branch_to_instr_if(a, sense ? fcond : (fcond ^ 1), target, jumps, njumps);
    } else {
        a64_emit(a, a64_cset(2, fcond));
        a64_mov_imm(a, 0, value_bool(0));
        a64_emit(a, a64_orr(0, 0, 2));
    }
    uint32_t done2 = a64_b_fwd(a), done3 = 0;
    a64_jumps_link_here(a, &helper);
    if (bits) {
        /* A bool or none equals only the same bits (see val_eq). */
        a64_load_reg(a, 0, r1);
        a64_load_reg(a, 1, r2);
        a64_emit(a, a64_lsr_imm(9, 1, 48));
        a64_emit(a, a64_movz_w(10, 0x7FFA));   /* VAL_BOOL */
        a64_emit(a, a64_cmp(9, 10));
        uint32_t is_bool = a64_bcond_fwd(a, A64_EQ);
        a64_emit(a, a64_movz_w(10, 0x7FFF));   /* VAL_NONE */
        a64_emit(a, a64_cmp(9, 10));
        uint32_t call = a64_bcond_fwd(a, A64_NE);
        a64_link_here(a, is_bool);
        a64_emit(a, a64_cmp(0, 1));
        if (sense >= 0) {
            a64_branch_to_instr_if(a, sense ? cond : (cond ^ 1), target, jumps, njumps);
        } else {
            a64_emit(a, a64_cset(2, cond));
            a64_mov_imm(a, 0, value_bool(0));
            a64_emit(a, a64_orr(0, 0, 2));
        }
        done3 = a64_b_fwd(a);
        a64_link_here(a, call);
    }
    a64_call_binop(a, r1, r2, slow_fn);
    a64_deopt_check(a, i);   /* incomparable operands: the interpreter raises */
    if (sense >= 0) {
        /* the helper's boolean: its low bit decides */
        a64_emit(a, sense ? a64_tbz(0, 0, 8) : a64_tbnz(0, 0, 8));
        jumps[*njumps].instr_idx = target; jumps[*njumps].patch_pos = a64_b_fwd(a); (*njumps)++;
    }
    a64_link_here(a, done);
    a64_link_here(a, done2);
    if (bits) a64_link_here(a, done3);
    if (sense < 0) a64_store_reg(a, 0, r0);
}

static void a64_int_cmp(A64 *a, int op, int r0, int r1, int r2, const void *slow_fn, int i, int bits) {
    a64_int_cmp_ex(a, op, r0, r1, r2, slow_fn, i, bits, -1, 0, NULL, NULL);
}

/* As emit_text_cmp. */
static void a64_text_cmp(A64 *a, const GCString *text, int neq, int r0, int r1, int r2, const void *slow_fn, int sense, int target,
                         JitJump *jumps, int *njumps) {
    A64Jumps equal = {{0}, 0}, unequal = {{0}, 0}, call = {{0}, 0};
    a64_load_reg(a, 0, r1);
    a64_mov_imm(a, 1, make_value(VAL_STRING, (uintptr_t)text));
    a64_emit(a, a64_cmp(0, 1));
    a64_jumps_add(&equal, a64_bcond_fwd(a, A64_EQ));
    a64_emit(a, a64_lsr_imm(9, 0, 48));
    a64_emit(a, a64_movz_w(10, 0x7FFB));   /* a text */
    a64_emit(a, a64_cmp(9, 10));
    a64_jumps_add(&unequal, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ubfx(9, 0, 0, 48));
    a64_emit(a, a64_cmp_imm(9, 0));
    a64_jumps_add(&call, a64_bcond_fwd(a, A64_EQ));   /* the empty text without an object */
    a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, type)));
    a64_emit(a, a64_cmp_imm(10, OBJ_STRING));
    a64_jumps_add(&call, a64_bcond_fwd(a, A64_NE));
    a64_emit(a, a64_ldr_w(10, 9, offsetof(GCString, size)));
    a64_mov_imm(a, 11, (uint64_t)text->size);
    a64_emit(a, a64_cmp(10, 11));
    a64_jumps_add(&unequal, a64_bcond_fwd(a, A64_NE));
    for (int k = 0; k < text->size && k < TEXT_CMP_INLINE; ) {
        int w = text->size - k >= 4 ? 4 : 1;
        uint32_t bytes = (unsigned char)text->chars[k];
        if (w == 4) memcpy(&bytes, text->chars + k, 4);
        a64_emit(a, w == 4 ? a64_ldr_w(10, 9, offsetof(GCString, chars) + k) : a64_ldrb(10, 9, offsetof(GCString, chars) + k));
        a64_mov_imm(a, 11, bytes);
        a64_emit(a, a64_cmp(10, 11));
        a64_jumps_add(&unequal, a64_bcond_fwd(a, A64_NE));
        k += w;
    }
    if (text->size <= TEXT_CMP_INLINE) a64_jumps_add(&equal, a64_b_fwd(a));
    a64_jumps_link_here(a, &call);
    a64_call_binop(a, r1, r2, slow_fn);
    if (sense >= 0) {
        a64_emit(a, sense ? a64_tbz(0, 0, 8) : a64_tbnz(0, 0, 8));
        jumps[*njumps].instr_idx = target; jumps[*njumps].patch_pos = a64_b_fwd(a); (*njumps)++;
    }
    uint32_t called = a64_b_fwd(a);
    int first_equal = sense >= 0 ? sense != neq : 1;
    a64_jumps_link_here(a, first_equal ? &equal : &unequal);
    if (sense < 0) a64_mov_imm(a, 0, value_bool(!neq));
    uint32_t over = a64_b_fwd(a);
    if (sense >= 0) { jumps[*njumps].instr_idx = target; jumps[*njumps].patch_pos = over; (*njumps)++; }
    a64_jumps_link_here(a, first_equal ? &unequal : &equal);
    if (sense < 0) { a64_mov_imm(a, 0, value_bool(neq)); a64_link_here(a, over); }
    a64_link_here(a, called);
    if (sense < 0) a64_store_reg(a, 0, r0);
}

/* As emit_text_order. */
static void a64_text_order(A64 *a, const GCString *text, int op, int r0, int r1, int r2, const void *slow_fn, int i, int sense, int target,
                           JitJump *jumps, int *njumps) {
    A64Jumps call = {{0}, 0};
    unsigned char first = (unsigned char)text->chars[0];
    uint32_t done = 0;
    if (first) {
        a64_load_reg(a, 0, r1);
        a64_emit(a, a64_lsr_imm(9, 0, 48));
        a64_emit(a, a64_movz_w(10, 0x7FFB));   /* a text */
        a64_emit(a, a64_cmp(9, 10));
        a64_jumps_add(&call, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ubfx(9, 0, 0, 48));
        a64_emit(a, a64_cmp_imm(9, 0));
        a64_jumps_add(&call, a64_bcond_fwd(a, A64_EQ));
        a64_emit(a, a64_ldrb(10, 9, offsetof(GCObject, type)));
        a64_emit(a, a64_cmp_imm(10, OBJ_STRING));
        a64_jumps_add(&call, a64_bcond_fwd(a, A64_NE));
        a64_emit(a, a64_ldrb(10, 9, offsetof(GCString, chars)));
        a64_emit(a, a64_cmp_imm(10, first));
        if (text->size == 1) {
            uint32_t decided = a64_bcond_fwd(a, A64_NE);
            a64_emit(a, a64_ldr_w(10, 9, offsetof(GCString, size)));
            a64_emit(a, a64_cmp_imm(10, 1));
            a64_link_here(a, decided);
        } else a64_jumps_add(&call, a64_bcond_fwd(a, A64_EQ));
        int cond = op == OP_LT || op == OP_LT_INT ? A64_LT : op == OP_GT || op == OP_GT_INT ? A64_GT : op == OP_LTE || op == OP_LTE_INT ? A64_LE : A64_GE;
        if (sense >= 0) a64_branch_to_instr_if(a, sense ? cond : (cond ^ 1), target, jumps, njumps);
        else {
            a64_emit(a, a64_cset(2, cond));
            a64_mov_imm(a, 0, value_bool(0));
            a64_emit(a, a64_orr(0, 0, 2));
        }
        done = a64_b_fwd(a);
    }
    a64_jumps_link_here(a, &call);
    a64_call_binop(a, r1, r2, slow_fn);
    a64_deopt_check(a, i);   /* not a text: the interpreter raises */
    if (sense >= 0) {
        a64_emit(a, sense ? a64_tbz(0, 0, 8) : a64_tbnz(0, 0, 8));
        jumps[*njumps].instr_idx = target; jumps[*njumps].patch_pos = a64_b_fwd(a); (*njumps)++;
    }
    if (first) a64_link_here(a, done);
    if (sense < 0) a64_store_reg(a, 0, r0);
}

/* The x86 EMIT_CMP_MAYBE_FUSED for a64_compile's loop (A, bc, pc, i, fn,
   offsets, jumps, njumps, targets). */
#define A64_CMP_MAYBE_FUSED(cmp_op) do { \
        int sense_ = jit_fusable_branch(bc, i, targets), bits_ = jit_bits_right(bc, i); \
        const GCString *text_ = jit_text_right(bc, i, targets); \
        if (text_) { \
            int target_ = sense_ >= 0 ? bc->code[i + 1].arg : 0; \
            if (jit_is_equality(pc->op)) a64_text_cmp(A, text_, pc->op == OP_NEQ, pc->r0, pc->r1, pc->r2, fn, sense_, target_, jumps, &njumps); \
            else a64_text_order(A, text_, pc->op, pc->r0, pc->r1, pc->r2, fn, i, sense_, target_, jumps, &njumps); \
            if (sense_ >= 0) { i++; offsets[i] = a64_here(A); } \
        } else if (sense_ >= 0) { \
            a64_int_cmp_ex(A, (cmp_op), pc->r0, pc->r1, pc->r2, fn, i, bits_, sense_, bc->code[i + 1].arg, jumps, &njumps); \
            i++; \
            offsets[i] = a64_here(A); \
        } else { \
            a64_int_cmp(A, (cmp_op), pc->r0, pc->r1, pc->r2, fn, i, bits_); \
        } \
    } while (0)

static int a64_supported(OpCode op) {
    switch (op) {
        case OP_CONST_INT: case OP_CONST_FLOAT: case OP_CONST_BOOL:
        case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET:
        case OP_MOVE: case OP_NOP:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
        case OP_GET_PROPERTY: case OP_SET_PROPERTY: case OP_JUMP:
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: case OP_RETURN:
        case OP_CALL: case OP_CALL_VALUE: case OP_CALL_SELF_FAST: case OP_CALL_METHOD:
        case OP_INDEX: case OP_STORE_INDEX:
        case OP_TAIL_CALL:
        case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
        case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
        case OP_LOAD_LOCAL: case OP_STORE_LOCAL:
        case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
        case OP_MOD: case OP_POW: case OP_NEG: case OP_CONST_STRING: case OP_CHECK_TYPE:
        case OP_LIST_LITERAL: case OP_DICT_LITERAL: case OP_ITER_START: case OP_ITER_INDEX: case OP_ITER_NEXT:
        case OP_NOT: case OP_IN: case OP_SLICE: case OP_SKIP: case OP_STOP: case OP_ITER_NEXT2:
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_FLOORDIV: case OP_BITNOT:
        case OP_SHOW: case OP_THROW: case OP_APPEND: case OP_LAMBDA: case OP_CHECK_UNPACK: case OP_TO_TEXT: case OP_JOIN_TEXT:
            return 1;
        default:
            return 0;
    }
}

#include "jit_loops_a64.h"

/* Before the jump at i back to a loop's start: the ARM64 twin of emit_round_end. */
static void a64_round_end(A64 *a, Bytecode *bc, const JitLoops *loops, int i) {
    a64_gil_poll(a);
    if (bc->loops_hot || !loops->end || !loops->end[bc->code[i].arg]) return;
    a64_mov_imm(a, 9, (uintptr_t)&bc->loop_rounds);
    a64_emit(a, a64_ldr_w(10, 9, 0));
    a64_emit(a, a64_sub_imm(10, 10, 1));
    a64_emit(a, a64_str_w(10, 9, 0));
    uint32_t skip = a64_here(a);
    a64_emit(a, a64_cbnz(10, 0));
    a64_mov_imm(a, 0, (uintptr_t)bc);
    a64_emit(a, a64_mov_reg(1, 19));   /* R */
    a64_mov_imm(a, 2, (uintptr_t)&bc->code[bc->code[i].arg]);
    a64_call(a, (const void*)jit_loops_hot);
    a64_side_exit(a, i);
    a64_link_here(a, skip);
}

enum { A64_BASELINE, A64_OPTIMIZING, A64_OSR };

/* Compile bc. The tiers produce the same code here (as on x86, where the
   optimizing tier's emitters do not use the type information either); the
   mode only decides which fields receive it. OSR compiles the whole body
   with entry stubs at loop headers, and turns what it cannot translate
   into side exits instead of failing. */
static void a64_compile(Bytecode *bc, FuncEntry *fe, int mode) {
    if (!fe) fe = bc->owner;
    int osr = (mode == A64_OSR);
    if (osr) { if (bc->osr_entries || bc->osr_failed) return; }
    else if (mode == A64_BASELINE) { if (bc->baseline_jit_code || bc->jit_failed) return; }
    else if (bc->jit_code || bc->jit_failed || jit_keep_baseline(bc, fe)) return;

    if (!osr) {
        if (jit_tail_calls_rest(bc)) { jit_debug_skipped(bc, fe, "tail call to a ...rest function", OP_TAIL_CALL); bc->jit_failed = 1; return; }
        for (int i = 0; i < bc->count; i++) {
            OpCode op = bc->code[i].op;
            if (!a64_supported(op)) { jit_debug_skipped(bc, fe, "unsupported", op); bc->jit_failed = 1; return; }
        }
        /* Recursive functions that call others compile too: see the note
           in jit_compile_ext. */
    }

    JitLoops loops = jit_find_loops(bc);
    size_t size = (size_t)bc->count * 640 + 16384;
    size += loops.copy_room;
    size = (size + 65535) & ~(size_t)65535;
    uint8_t *code = a64_code_alloc(size);
    if (!code) { if (osr) bc->osr_failed = 1; else bc->jit_failed = 1; jit_loops_free(&loops); return; }
    A64 a = {code, 0, size, 0};
    A64 *A = &a;

    unsigned char *targets = jit_jump_targets(bc);
    int counts = jit_counts_rounds(bc, &loops, targets);
    int has_entry = !osr && fe && fe->body;
    a64_loop_slots = loops.nslots;
    a64_direct = jit_wants_state(bc, fe, osr);
    /* Better code may follow: then a call of itself goes through the function's cell. */
    a64_direct_cell = has_entry && bc == fe->body && (mode == A64_BASELINE || counts) ? &bc->direct_entry : NULL;
    a64_prologue(A);
    if (has_entry) {   /* a direct call has the registers in x0; x20 stays the caller's, which looks at it after the call */
        uint32_t skip = a64_b_fwd(A);
        a64_direct_at = a64_here(A);
        a64_push_frame(A);
        a64_emit(A, a64_mov_reg(A64_REGS, 0));
        a64_link_here(A, skip);
    }
    int vars, temps;
    jit_variables(bc, fe, &vars, &temps);
    if (!osr) a64_zero_registers(A, temps, bc->local_count);
    uint32_t body_start = a64_here(A);   /* where a self tail call starts again */
    if (!osr) a64_zero_registers(A, vars, temps);

    uint32_t *offsets = calloc((size_t)bc->count + 1, sizeof(uint32_t));
    JitJump *jumps = calloc((size_t)bc->count * 7 + 4 + loops.extra_jumps, sizeof(*jumps)); /* a fused compare-and-branch adds up to four, its fast copy three */
    int njumps = 0;

    for (int i = 0; i < bc->count; i++) {
        a64_loop_fills(A, &loops, i);
        if (bc->loops_hot) emit_loop_copy(A, bc, fe && fe->body ? fe->body : bc, &loops, targets, i, jumps, &njumps);
        offsets[i] = a64_here(A);
        Instruction *pc = &bc->code[i];
        Instruction *orig_pc = (fe && fe->body) ? &fe->body->code[i] : pc;
        switch (pc->op) {
            case OP_CONST_INT: a64_mov_imm(A, 0, value_int(pc->arg)); a64_store_reg(A, 0, pc->r0); break;
            case OP_CONST_FLOAT: a64_mov_imm(A, 0, *(uint64_t*)pc->ptr); a64_store_reg(A, 0, pc->r0); break;
            case OP_CONST_BOOL: a64_mov_imm(A, 0, value_bool(pc->arg)); a64_store_reg(A, 0, pc->r0); break;
            case OP_LOAD_VAR: {
                if (bc->captures) {
                    a64_mov_imm(A, 0, (uintptr_t)orig_pc);
                    a64_call(A, (const void*)jit_load_captured);
                    a64_deopt_check(A, i);
                    a64_store_reg(A, 0, pc->r0);
                    break;
                }
                a64_mov_imm(A, 9, (uintptr_t)&glow_vm->globals.values);
                a64_emit(A, a64_ldr(9, 9, 0));
                a64_mov_imm(A, 10, (uint64_t)pc->arg * 8);
                a64_emit(A, a64_ldr_reg(0, 9, 10));
                /* An undeclared global reads as none; the interpreter raises
                   "name is not defined" for it (see the x86 backend). */
                if (!global_slot_declared(pc->arg)) a64_deopt_if_x0_eq(A, value_none(), i);
                a64_store_reg(A, 0, pc->r0);
                break;
            }
            case OP_STORE_VAR: case OP_STORE_LET: {
                if (bc->captures && pc->op == OP_STORE_VAR) {
                    a64_load_reg(A, 1, pc->r0);
                    a64_mov_imm(A, 0, (uintptr_t)orig_pc);
                    a64_call(A, (const void*)jit_store_captured);
                    break;
                }
                a64_load_reg(A, 0, pc->r0);
                a64_mov_imm(A, 9, (uintptr_t)&glow_vm->globals.values);
                a64_emit(A, a64_ldr(9, 9, 0));
                a64_mov_imm(A, 10, (uint64_t)pc->arg * 8);
                a64_emit(A, a64_str_reg(0, 9, 10));
                break;
            }
            case OP_MOVE: a64_load_reg(A, 0, pc->r1); a64_store_reg(A, 0, pc->r0); break;
            case OP_NOP: break;
            case OP_LOAD_LOCAL: a64_load_reg(A, 0, pc->arg); a64_store_reg(A, 0, pc->r0); break;
            case OP_STORE_LOCAL: a64_load_reg(A, 0, pc->r0); a64_store_reg(A, 0, pc->arg); break;
            case OP_ADD: case OP_ADD_INT:
                a64_int_arith(A, 0, pc->r0, pc->r1, pc->r2, (const void*)jit_int_add, i); break;
            case OP_SUB: case OP_SUB_INT:
                a64_int_arith(A, 1, pc->r0, pc->r1, pc->r2, (const void*)jit_int_sub, i); break;
            case OP_MUL: case OP_MUL_INT:
                a64_int_mul(A, pc->r0, pc->r1, pc->r2, i); break;
            case OP_DIV:
                a64_div(A, pc->r0, pc->r1, pc->r2, i); break;
            case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ: {
                const void *fn = pc->op == OP_LT ? (const void*)jit_val_lt : pc->op == OP_GT ? (const void*)jit_val_gt :
                                 pc->op == OP_LTE ? (const void*)jit_val_lte : pc->op == OP_GTE ? (const void*)jit_val_gte :
                                 pc->op == OP_EQ ? (const void*)jit_val_eq : (const void*)jit_val_neq;
                int int_op = pc->op == OP_LT ? OP_LT_INT : pc->op == OP_GT ? OP_GT_INT :
                             pc->op == OP_LTE ? OP_LTE_INT : pc->op == OP_GTE ? OP_GTE_INT :
                             pc->op == OP_EQ ? OP_EQ_INT : OP_NEQ;
                A64_CMP_MAYBE_FUSED(int_op);
                break;
            }
            case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT: {
                const void *fn = pc->op == OP_LT_INT ? (const void*)jit_int_lt : pc->op == OP_GT_INT ? (const void*)jit_int_gt :
                                 pc->op == OP_LTE_INT ? (const void*)jit_int_lte : pc->op == OP_GTE_INT ? (const void*)jit_int_gte :
                                 (const void*)jit_int_eq;
                A64_CMP_MAYBE_FUSED(pc->op);
                break;
            }
            case OP_NOT:
                a64_load_reg(A, 0, pc->r1);
                a64_call(A, (const void*)glow_not);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_IN:
                a64_call_binop(A, pc->r1, pc->r2, (const void*)glow_in);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_SLICE:
                a64_load_reg(A, 0, pc->r1); a64_load_reg(A, 1, pc->r2); a64_load_reg(A, 2, pc->r2 + 1);
                a64_call(A, (const void*)glow_slice);
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_SKIP: case OP_STOP:
                if (pc->arg >= 0) { if (pc->arg <= i) a64_round_end(A, bc, &loops, i); jumps[njumps].instr_idx = pc->arg; jumps[njumps].patch_pos = a64_b_fwd(A); njumps++; }
                else if (pc->op == OP_STOP) a64_side_exit(A, i);
                break;
            case OP_JUMP:
                if (pc->arg <= i) a64_round_end(A, bc, &loops, i);
                jumps[njumps].instr_idx = pc->arg; jumps[njumps].patch_pos = a64_b_fwd(A); njumps++;
                break;
            case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: {
                /* As the x86 emit_jump_if. Skip the jump when the condition
                   does not hold. */
                if (pc->arg <= i) a64_round_end(A, bc, &loops, i);
                a64_load_reg(A, 0, pc->r0);
                if (!jit_tests_bool(bc, i, targets)) {
                    a64_emit(A, a64_lsr_imm(9, 0, 48));
                    a64_emit(A, a64_movz_w(10, 0x7FFA));   /* VAL_BOOL */
                    a64_emit(A, a64_cmp(9, 10));
                    uint32_t is_bool = a64_bcond_fwd(A, A64_EQ);
                    a64_call(A, (const void*)value_truthy);
                    a64_link_here(A, is_bool);
                }
                a64_emit(A, pc->op == OP_JUMP_IF_FALSE ? a64_tbnz(0, 0, 8) : a64_tbz(0, 0, 8));
                jumps[njumps].instr_idx = pc->arg; jumps[njumps].patch_pos = a64_b_fwd(A); njumps++;
                break;
            }
            case OP_GET_PROPERTY:
                a64_get_property(A, pc, orig_pc, i);
                break;
            case OP_SET_PROPERTY:
                a64_load_reg(A, 0, pc->r0);
                a64_mov_imm(A, 1, (uintptr_t)pc->ptr);
                a64_load_reg(A, 2, pc->r1);
                a64_mov_imm(A, 3, (uintptr_t)orig_pc);
                a64_call(A, (const void*)jit_set_property_helper);
                break;
            case OP_CALL_SELF_FAST:
                if (fe && !osr) {
                    uint32_t simple = a64_simple_case(A, fe, pc);
                    int direct = has_entry && !fe->body->captures;
                    uint32_t done = direct ? a64_direct_call(A, fe, pc, NULL, i, 1) : 0;
                    a64_mov_imm(A, 0, (uintptr_t)fe);
                    a64_addr_reg(A, 1, pc->r2);
                    a64_mov_imm(A, 2, (uint64_t)pc->arg);
                    a64_call(A, (const void*)jit_self_call_direct);
                    a64_deopt_check(A, i);
                    a64_store_reg(A, 0, pc->r0);
                    if (direct) a64_link_here(A, done);
                    if (simple) a64_link_here(A, simple);
                } else {
                    a64_side_exit(A, i);
                }
                break;
            case OP_CALL: case OP_CALL_VALUE: {
                FuncEntry *target_fe = (pc->op == OP_CALL) ? func_get((const char*)pc->ptr) : NULL;
                uint32_t len_done;
                int len_fast = a64_len_fast(A, pc, i, targets, &len_done);
                int direct = a64_direct && (jit_direct_target(pc, target_fe) || jit_calls_function(bc, i));
                JitSuper super;
                int super_fast = !direct && a64_direct && jit_super_target(bc, i, &super);
                uint32_t direct_done = super_fast ? a64_super_call(A, &super, orig_pc, i) : direct ? a64_direct_call(A, target_fe, pc, orig_pc, i, 0) : 0;
                a64_addr_reg(A, 2, pc->r2);
                a64_mov_imm(A, 3, (uintptr_t)orig_pc);
                a64_mov_imm(A, 1, (uint64_t)pc->arg);
                if (jit_calls_nested(bc, pc, target_fe)) { a64_mov_imm(A, 0, (uintptr_t)pc->ptr); a64_call(A, (const void*)jit_call_nested_helper); }
                else if (target_fe) { a64_mov_imm(A, 0, (uintptr_t)target_fe); a64_call(A, (const void*)jit_call_helper); }
                else if (pc->op == OP_CALL) { a64_mov_imm(A, 0, (uintptr_t)pc->ptr); a64_call(A, (const void*)jit_call_helper_name); }
                else { a64_load_reg(A, 0, pc->r1); a64_call(A, (const void*)jit_call_helper_val); }
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                a64_exception_check(A, i);
                if (len_fast) a64_link_here(A, len_done);
                if (direct || super_fast) a64_link_here(A, direct_done);
                break;
            }
            case OP_CALL_METHOD: {
                int ap = jit_is_list_append(pc);
                uint32_t ap_done = ap ? a64_list_append_fast(A, pc->r1, APPEND_VALUE(pc), pc->r0) : 0;
                FuncEntry *method = a64_direct ? jit_method_target(orig_pc) : NULL;
                uint32_t direct_done = method ? a64_direct_call(A, method, pc, orig_pc, i, 0) : 0;
                a64_load_reg(A, 0, pc->r1);
                a64_mov_imm(A, 1, (uintptr_t)pc->ptr);
                a64_mov_imm(A, 2, (uint64_t)pc->arg);
                a64_addr_reg(A, 3, pc->r2);
                a64_mov_imm(A, 4, (uintptr_t)orig_pc);
                a64_method_helper_call(A, orig_pc);
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                a64_exception_check(A, i);
                if (method) a64_link_here(A, direct_done);
                if (ap) a64_link_here(A, ap_done);
                break;
            }
            case OP_TAIL_CALL: {
                if (osr) { a64_side_exit(A, i); break; }
                FuncEntry *target_fe = pc->ptr ? func_get((const char*)pc->ptr) : NULL;
                if (target_fe && target_fe == fe) {
                    for (int k = 0; k < pc->arg && k < fe->param_count; k++) {
                        a64_load_reg(A, 0, pc->r2 + k);
                        a64_store_reg(A, 0, k);
                    }
                    a64_zero_registers(A, pc->arg, fe->param_count);   /* arguments not given */
                    jumps[njumps].instr_idx = -1; jumps[njumps].patch_pos = a64_b_fwd(A); njumps++;
                } else {
                    a64_addr_reg(A, 2, pc->r2);
                    a64_mov_imm(A, 3, (uintptr_t)orig_pc);
                    a64_mov_imm(A, 1, (uint64_t)pc->arg);
                    if (jit_calls_nested(bc, pc, target_fe)) { a64_mov_imm(A, 0, (uintptr_t)pc->ptr); a64_mov_imm(A, 16, (uintptr_t)jit_call_nested_helper); }
                    else if (target_fe) { a64_mov_imm(A, 0, (uintptr_t)target_fe); a64_mov_imm(A, 16, (uintptr_t)jit_call_helper); }
                    else { a64_load_reg(A, 0, pc->r1); a64_mov_imm(A, 16, (uintptr_t)jit_call_helper_val); }
                    a64_pop_frame(A);
                    a64_emit(A, a64_br(16));
                }
                break;
            }
            case OP_INDEX: {
                int literal_key = jit_const_key(pc, i, targets, pc->r2);
                if (literal_key) a64_index_key(A, pc, i);
                else {
                    A64Jumps helper = {0}, done = {0};
                    a64_index(A, pc, loops.nslots ? loops.slot[i] : 0, &helper, &done);
                    a64_call_binop(A, pc->r1, pc->r2, (const void*)glow_index_jit);
                    a64_deopt_check(A, i);
                    a64_jumps_link_here(A, &done);
                }
                a64_store_reg(A, 0, pc->r0);
                break;
            }
            case OP_STORE_INDEX: {
                int literal_key = jit_const_key(pc, i, targets, pc->r1);
                A64Jumps helper = {0}, done = {0};
                if (!literal_key) a64_index(A, pc, loops.nslots ? loops.slot[i] : 0, &helper, &done);
                a64_load_reg(A, 0, pc->r0);
                a64_load_reg(A, 1, pc->r1);
                a64_load_reg(A, 2, pc->r2);
                if (literal_key) a64_call(A, (const void*)glow_store_index_key_jit);
                else a64_call(A, (const void*)glow_store_index_jit);
                a64_deopt_check(A, i);
                a64_jumps_link_here(A, &done);
                break;
            }
            case OP_MOD: a64_int_mod(A, pc->r0, pc->r1, pc->r2, i); break;
            case OP_POW:
                a64_call_binop(A, pc->r1, pc->r2, (const void*)jit_pow_helper);
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_FLOORDIV:
                a64_call_binop(A, pc->r1, pc->r2, (const void*)jit_bitop_fn(pc->op));
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_CHECK_UNPACK:
                a64_load_reg(A, 0, pc->r0);
                a64_mov_imm(A, 1, (uint64_t)pc->arg);
                a64_call(A, (const void*)jit_check_unpack);
                a64_deopt_check(A, i);
                break;
            case OP_BITNOT:
                a64_load_reg(A, 0, pc->r1);
                a64_call(A, (const void*)jit_bitnot_helper);
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_NEG:
                a64_load_reg(A, 0, pc->r1);
                a64_call(A, (const void*)jit_neg_helper);
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_CHECK_TYPE:   /* a mismatch: the interpreter raises */
                a64_load_reg(A, 0, pc->r1);
                a64_call(A, (const void*)jit_type_check_helper((GlowType)pc->arg));
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_CONST_STRING:
                a64_mov_imm(A, 0, (uint64_t)jit_const_string((const char*)pc->ptr));
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_SHOW:
                a64_addr_reg(A, 0, pc->r0);
                a64_mov_imm(A, 1, (uint64_t)(pc->arg < 0 ? 0 : pc->arg));
                a64_call(A, (const void*)jit_show);
                a64_exception_check(A, i);
                break;
            case OP_THROW: a64_side_exit(A, i); break;
            case OP_LIST_LITERAL: case OP_DICT_LITERAL:
                a64_addr_reg(A, 0, pc->r1);
                a64_mov_imm(A, 1, (uint64_t)(pc->arg < 0 ? 0 : pc->arg));
                a64_call(A, pc->op == OP_LIST_LITERAL ? (const void*)jit_list_literal : (const void*)jit_dict_literal);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_TO_TEXT: {   /* a text and a small int are taken as they are */
                a64_load_reg(A, 0, pc->r1);
                a64_emit(A, a64_lsr_imm(9, 0, 48));
                a64_emit(A, a64_movz_w(10, 0x7FFB));
                a64_emit(A, a64_cmp(9, 10));
                uint32_t text = a64_bcond_fwd(A, A64_EQ);
                a64_emit(A, a64_movz_w(10, 0x7FF8));
                a64_emit(A, a64_cmp(9, 10));
                uint32_t whole = a64_bcond_fwd(A, A64_EQ);
                a64_call(A, (const void*)jit_to_text);
                a64_deopt_check(A, i);
                a64_link_here(A, text);
                a64_link_here(A, whole);
                a64_store_reg(A, 0, pc->r0);
                break;
            }
            case OP_JOIN_TEXT:
                a64_addr_reg(A, 0, pc->r1);
                a64_mov_imm(A, 1, (uint64_t)pc->arg);
                a64_call(A, (const void*)jit_join_text);
                a64_deopt_check(A, i);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_LAMBDA:
                a64_mov_imm(A, 0, (uintptr_t)orig_pc);
                a64_addr_reg(A, 1, 0);
                a64_mov_imm(A, 2, (uint64_t)bc->captures);
                a64_call(A, (const void*)jit_make_closure);
                a64_exception_check(A, i);
                break;
            case OP_APPEND: {
                uint32_t done = a64_list_append_fast(A, pc->r0, pc->r1, -1);
                a64_load_reg(A, 0, pc->r0);
                a64_load_reg(A, 1, pc->r1);
                a64_call(A, (const void*)jit_append);
                a64_exception_check(A, i);
                a64_link_here(A, done);
                break;
            }
            case OP_ITER_START:
                a64_load_reg(A, 0, pc->r1);
                a64_call(A, (const void*)jit_iter_start);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_ITER_NEXT: {
                uint32_t have = pc->type == ITER_NUMBERED ? 0 : a64_iter_next_fast(A, pc->r1, -1);
                a64_load_reg(A, 0, pc->r1);
                a64_mov_imm(A, 1, (uintptr_t)orig_pc);
                a64_call(A, (const void*)jit_iter_next);
                a64_deopt_check(A, i);   /* a generator raised an error */
                a64_mov_imm(A, 9, JIT_ITER_DONE);
                a64_emit(A, a64_cmp(0, 9));
                a64_emit(A, a64_b_cond(A64_NE, 8));   /* not over: skip the exit */
                jumps[njumps].instr_idx = pc->arg; jumps[njumps].patch_pos = a64_b_fwd(A); njumps++;
                if (pc->type != ITER_NUMBERED) a64_link_here(A, have);
                a64_store_reg(A, 0, pc->r0);
                break;
            }
            case OP_ITER_INDEX:
                a64_load_reg(A, 0, pc->r1);
                a64_call(A, (const void*)jit_iter_index);
                a64_store_reg(A, 0, pc->r0);
                break;
            case OP_ITER_NEXT2: {
                uint32_t have = a64_iter_next_fast(A, pc->r1, pc->r2);
                a64_load_reg(A, 0, pc->r1);
                a64_mov_imm(A, 1, (uintptr_t)orig_pc);
                a64_call(A, (const void*)jit_iter_next);
                a64_deopt_check(A, i);   /* a generator raised an error */
                a64_mov_imm(A, 9, JIT_ITER_DONE);
                a64_emit(A, a64_cmp(0, 9));
                a64_emit(A, a64_b_cond(A64_NE, 8));   /* not over: skip the exit */
                jumps[njumps].instr_idx = pc->arg; jumps[njumps].patch_pos = a64_b_fwd(A); njumps++;
                a64_store_reg(A, 0, pc->r2);
                a64_load_reg(A, 0, pc->r1);
                a64_call(A, (const void*)jit_iter_index);
                a64_link_here(A, have);
                a64_store_reg(A, 0, pc->r0);
                break;
            }
            case OP_RETURN:
                a64_load_reg(A, 0, pc->r0);
                a64_epilogue(A);
                break;
            default:
                if (osr) { a64_side_exit(A, i); break; }
                bc->jit_failed = 1;
                a64_code_discard(code, size); free(offsets); free(jumps); free(targets); jit_loops_free(&loops);
                return;
        }
    }
    offsets[bc->count] = a64_here(A);

    uint32_t *osr_offsets = NULL;
    if (osr) {
        osr_offsets = calloc((size_t)bc->count, sizeof(uint32_t));
        for (int i = 0; i < bc->count; i++) {
            Instruction *pc = &bc->code[i];
            if ((pc->op == OP_JUMP || pc->op == OP_JUMP_IF_FALSE || pc->op == OP_JUMP_IF_TRUE) &&
                pc->arg >= 0 && pc->arg <= i && !osr_offsets[pc->arg]) {
                osr_offsets[pc->arg] = a64_here(A);
                a64_prologue(A);
                a64_link(A, a64_b_fwd(A), jit_jump_to(&loops, offsets, pc->arg, 0));
            }
        }
    }

    for (int k = 0; k < njumps; k++) {
        int to = jumps[k].instr_idx;
        a64_link(A, jumps[k].patch_pos, to == -1 ? body_start : to < 0 ? offsets[JIT_PAST_LOOP(to)] : jit_jump_to(&loops, offsets, to, jumps[k].patch_pos));
    }

    if (a.broken || a.size + 64 >= a.capacity) {
        /* A branch did not reach, or the buffer filled up (the emitter drops
           words once full): the code cannot be trusted. */
        if (osr) bc->osr_failed = 1; else bc->jit_failed = 1;
        a64_code_discard(code, size); free(offsets); free(jumps); free(targets); jit_loops_free(&loops); free(osr_offsets);
        return;
    }
    a64_code_finish(code, size);
    jit_debug_compiled(bc, fe, osr ? "osr" : mode == A64_BASELINE ? "baseline" : "optimizing", code, a.size);
    free(jumps); free(targets); jit_loops_free(&loops);
    if (osr) {
        void **entries = calloc((size_t)bc->count, sizeof(void*));
        for (int i = 0; i < bc->count; i++) if (osr_offsets[i]) entries[i] = code + osr_offsets[i];
        free(osr_offsets); free(offsets);
        bc->osr_code = code; bc->osr_code_size = size; bc->osr_entries = entries;
    } else if (mode == A64_BASELINE) {
        bc->baseline_jit_code = code; bc->baseline_jit_size = size; bc->baseline_jit_offsets = offsets;
        bc->jit_tier = JIT_TIER_BASELINE;
        bc->jit_inputs = jit_code_inputs(bc);
        if (has_entry && bc == fe->body && !bc->jit_code) bc->direct_entry = code + a64_direct_at;
    } else {
        bc->jit_code = code; bc->jit_size = size;
        if (has_entry && (bc == fe->body || !fe->body->direct_entry)) fe->body->direct_entry = code + a64_direct_at;
        free(offsets);
    }
}

void jit_compile_ext(Bytecode *bc, FuncEntry *fe, TypeSignature current_sig) { (void)current_sig; a64_compile(bc, fe, A64_OPTIMIZING); }
void jit_compile(Bytecode *bc) { jit_compile_ext(bc, NULL, 0); }
void jit_compile_baseline_ext(Bytecode *bc, FuncEntry *fe, TypeSignature current_sig) { (void)current_sig; a64_compile(bc, fe, A64_BASELINE); }
void jit_compile_baseline(Bytecode *bc) { jit_compile_baseline_ext(bc, NULL, 0); }
void jit_compile_osr(Bytecode *bc) { a64_compile(bc, NULL, A64_OSR); }

void jit_compile_specialized(FuncEntry *fe, TypeSignature sig) {
    if (!fe || !fe->body || jit_waits_for_rounds(fe->body)) return;
    Bytecode *sbc = calloc(1, sizeof(Bytecode));
    sbc->count = fe->body->count;
    sbc->code = malloc(sizeof(Instruction) * sbc->count);
    memcpy(sbc->code, fe->body->code, sizeof(Instruction) * sbc->count);
    for (int i = 0; i < sbc->count; i++) sbc->code[i].trace = NULL;
    sbc->local_count = fe->body->local_count;
    sbc->captures = fe->body->captures;
    sbc->loops_hot = 1;   /* it goes away: nothing can count for it */
    sbc->loop_floats = fe->body->loop_floats;
    jit_compile_ext(sbc, fe, sig);
    if (sbc->jit_code) func_add_specialization(fe, sig, sbc->jit_code, sbc->jit_size);
    else func_add_specialization(fe, sig, (void*)1, 0);
    free(sbc->code); free(sbc);
}

void func_maybe_tier_up(FuncEntry *fe) {
    if (!fe || !fe->body) return;
    fe->exec_count++;
    if (fe->body->jit_tier == JIT_TIER_INTERP && !fe->body->baseline_jit_code && !fe->body->jit_failed && fe->exec_count > 10)
        jit_compile_baseline(fe->body);
    if (fe->body->jit_tier == JIT_TIER_BASELINE && !fe->body->jit_code && !fe->body->jit_failed && fe->exec_count > 50)
        jit_compile(fe->body);
}

void jit_maybe_tier_up(Bytecode *bc) {
    if (!bc || bc->jit_tier >= JIT_TIER_OPTIMIZING || bc->jit_failed) return;
    bc->exec_count++;
    if (bc->jit_tier == JIT_TIER_INTERP && !bc->baseline_jit_code) {
        if (bc->exec_count > 10) jit_compile_baseline(bc);
    } else if (bc->jit_tier == JIT_TIER_BASELINE && !bc->jit_code) {
        if (bc->exec_count > 50) jit_compile(bc);
    }
}
#else
void jit_compile_ext(Bytecode *bc, FuncEntry *fe, TypeSignature current_sig) { if (bc) bc->jit_failed = 1; }
void jit_compile(Bytecode *bc) { if (bc) bc->jit_failed = 1; }
void jit_compile_specialized(FuncEntry *fe, TypeSignature sig) { if (fe) func_add_specialization(fe, sig, (void*)1, 0); }

void jit_compile_baseline_ext(Bytecode *bc, FuncEntry *fe, TypeSignature current_sig) { if (bc) bc->jit_failed = 1; }
void jit_compile_baseline(Bytecode *bc) { if (bc) bc->jit_failed = 1; }
void jit_compile_osr(Bytecode *bc) { if (bc) bc->osr_failed = 1; }
void jit_maybe_tier_up(Bytecode *bc) { (void)bc; }
void func_maybe_tier_up(FuncEntry *fe) { (void)fe; }
#endif

/* What the JIT reads from the CPU and the environment, once at startup,
   before any other thread compiles. */
void glow_jit_init(void) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
    jit_dump_dir = getenv("GLOW_JIT_DUMP");
#endif
#if defined(__x86_64__) || defined(_M_X64)
    jit_cpu_init();
#endif
}
