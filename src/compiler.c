#include "glowlang.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#ifndef _WIN32
#include <sys/mman.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define munmap(addr, size) VirtualFree(addr, 0, MEM_RELEASE)
#endif

#define MAX_LOOP_DEPTH 64
typedef struct {
    int start_pc;
    int end_patches[256];
    int end_patch_count;
    int skip_patches[256];
    int skip_patch_count;
} LoopScope;

static THREAD_LOCAL LoopScope loop_stack[MAX_LOOP_DEPTH];
static THREAD_LOCAL int loop_stack_ptr = 0;

int global_lambda_count = 0;
static int compiling_line = 0;

Bytecode *compiling_bc = NULL;
Class *last_compiling_class = NULL;
Trait *last_compiling_trait = NULL;
static const char *compiling_class_name = NULL;
/* For `super`: the parent of the class being compiled, and of the class
   whose method body is being compiled (NULL outside a method). */
static const char *compiling_parent_name = NULL;
static const char *method_parent_name = NULL;
static int in_method_body = 0;
static const char *compiling_trait_name = NULL;

Node* node_new(NodeType t) { Node *n = arena_alloc(sizeof(Node)); memset(n, 0, sizeof(Node)); n->type = t; n->line = line_num; return n; }
/* Build an integer literal Value via the numeric tower: inline 48-bit int ->
   double (exact to 2^53) -> heap big-int (exact beyond 2^53). */
/* A big-int literal lives in the syntax tree, which the collector does not
   scan, from parsing until the compiled code uses it, so it becomes a
   permanent root as soon as it is made. (Rooting it only at compile time
   let a collection during parsing free it.) */
static Value rooted_bigint(BigInt *b) {
    Value v = value_bigint(b);
    gc_register_constant_root(v);
    return v;
}
static inline Value int_literal_value(int64_t v) {
    if (fits_int48(v)) return value_int(v);
    if (v >= -INT53_MAX && v <= INT53_MAX) return value_float((double)v);
    return rooted_bigint(bigint_from_int64(v));
}
Node* newIntNode(int64_t v) { Node *n = node_new(NODE_INT_LIT); n->value = int_literal_value(v); return n; }
Node* newIntNodeStr(const char *s) {
    errno = 0;
    char *end;
    long long v = strtoll(s, &end, 10);
    /* Exact when the literal fits an int64 and is parsed without overflow. */
    if (errno == 0 && *end == '\0') return newIntNode((int64_t)v);
    /* Otherwise (literal beyond 2^63) keep it exact as a heap big-int. */
    BigInt *b = bigint_from_string(s);
    Node *n = node_new(NODE_INT_LIT);
    n->value = rooted_bigint(b);
    return n;
}
Node* newFloatNode(double v) { Node *n = node_new(NODE_FLOAT_LIT); n->value = value_float(v); return n; }
Node* newBoolNode(int v) { Node *n = node_new(NODE_BOOL_LIT); n->value = value_bool(v); return n; }
Node* newStringNode(const char *s) { Node *n = node_new(NODE_STRING_LIT); n->name = s; return n; }
Node* newVarNode(const char *s) { Node *n = node_new(NODE_VAR); n->name = s; return n; }
Node* newAssignNode(const char *s, Node *e) { Node *n = node_new(NODE_ASSIGN); n->name = s; n->left = e; return n; }
Node* newBinOp(NodeType t, Node *l, Node *r) { Node *n = node_new(t); n->left = l; n->right = r; return n; }
/* A pair loop binds a key and value for dicts, an index and item otherwise. */
Node* newPairLoopNode(const char *a, const char *b, Node *coll, Node *body) {
    static int pair_count = 0;
    char buf[48];
    snprintf(buf, sizeof(buf), "__pair_%d", pair_count);
    const char *pv = intern_string(buf);
    snprintf(buf, sizeof(buf), "__pair_%d_b", pair_count++);
    const char *pv2 = intern_string(buf);
    Node **args = malloc(sizeof(Node*));
    args[0] = coll;
    /* Keep the two results separate from names assigned in the body. */
    Node *loop = node_new(NODE_FOR_EACH);
    loop->name = pv;
    loop->second_name = pv2;
    loop->left = newCallExprNode(newVarNode(intern_string("__pairs_flat")), args, 1);
    loop->right = newSeqNode(newAssignNode(a, newVarNode(pv)), newSeqNode(newAssignNode(b, newVarNode(pv2)), body));
    return loop;
}
Node* newSeqNode(Node *l, Node *r) { if(!l) return r; if(!r) return l; Node *n = node_new(NODE_SEQ); n->left = l; n->right = r; return n; }
Node* newFuncNode(const char *n, int pc, char **ps, Node *b) { Node *nd = node_new(NODE_FUNC_DEF); nd->name = n; nd->func_param_count = pc; nd->func_params = ps; nd->left = b; return nd; }
Node* newReturnNode(Node *e) { Node *n = node_new(NODE_RETURN); n->left = e; return n; }
Node* newIfNode(Node *c, Node *t, Node *e) { Node *n = node_new(NODE_IF); n->left = c; n->right = t; n->third = e; return n; }
Node* newWhileNode(Node *c, Node *b) { Node *n = node_new(NODE_WHILE); n->left = c; n->right = b; return n; }
Node* newUntilNode(Node *c, Node *b) { Node *n = node_new(NODE_UNTIL); n->left = c; n->right = b; return n; }
Node* newRepeatNode(Node *c, Node *b) { Node *n = node_new(NODE_REPEAT); n->left = c; n->right = b; return n; }
Node* newCompoundAssignNode(NodeType t, const char *s, Node *e) { Node *n = node_new(t); n->name = s; n->left = e; return n; }
Node* newShowNode(Node **is, int c) { Node *n = node_new(NODE_SHOW); n->print_items = is; n->print_count = c; return n; }
Node* newWriteNode(Node **is, int c) { Node *n = node_new(NODE_WRITE); n->print_items = is; n->print_count = c; return n; }
Node* newExprStmtNode(Node *e) { Node *n = node_new(NODE_EXPR_STMT); n->left = e; return n; }
Node* newCallExprNode(Node *e, Node **as, int c) {
    Node *n = node_new(NODE_CALL_EXPR);
    n->left = e;
    n->call_args = as;
    n->call_arg_count = c;
    return n;
}
#if 0
static Node* newIndexAssignNode(Node *c, Node *i, Node *v) { Node *n = node_new(NODE_INDEX_ASSIGN); n->left = c; n->right = i; n->third = v; return n; }
#endif



void visualize_stack(int base_reg, int local_count) {
    printf("   Stack: [");
    for (int i = 0; i < local_count; i++) {
        Value v = vm_stack[base_reg + i];
        if (i > 0) printf(", ");
        if (v == 0) printf("nil");
        else if (IS_FLOAT_BITS(v)) printf("%g", AS_FLOAT(v));
        else {
            uint64_t type = ((v) & MASK_TYPE) >> 48;
            if (type == VAL_INT) printf("%lld", (long long)AS_INT(v));
            else if (type == VAL_BOOL) printf(AS_BOOL(v) ? "true" : "false");
            else if (type == VAL_STRING) {
                const char *s = AS_STRING(v);
                if (strlen(s) > 10) printf("\"%.7s...\"", s);
                else printf("\"%s\"", s);
            } else printf("<obj>");
        }
    }
    printf("]\n");
}

/* Highest register count the function being compiled has used. Temporaries
   are released with reg_restore, so next_free_reg at the end of a body can be
   lower than what some instruction needed; the frame size must cover the peak. */
static int reg_peak = 0;
static inline void note_reg_peak(void) { if (next_free_reg > reg_peak) reg_peak = next_free_reg; }
int compiler_reg_peak(void) { note_reg_peak(); return reg_peak; }
void compiler_set_reg_peak(int peak) { reg_peak = peak; }

/* Frees bc's compiled code and lets the JIT start over on it. */
static void bc_drop_jit(Bytecode *bc) {
    if (bc->jit_code) munmap(bc->jit_code, bc->jit_size);
    if (bc->baseline_jit_code) munmap(bc->baseline_jit_code, bc->baseline_jit_size);
    if (bc->osr_code) munmap(bc->osr_code, bc->osr_code_size);
    while (bc->old_code) {
        struct OldCode *o = bc->old_code;
        bc->old_code = o->next;
        munmap(o->code, o->size);
        free(o);
    }
    free(bc->jit_offsets);
    free(bc->baseline_jit_offsets);
    free(bc->osr_entries);
    free(bc->loop_misses);
    free(bc->loop_floats);
    bc->jit_code = bc->baseline_jit_code = bc->osr_code = bc->direct_entry = NULL;
    bc->jit_size = bc->baseline_jit_size = bc->osr_code_size = 0;
    bc->jit_offsets = bc->baseline_jit_offsets = NULL;
    bc->osr_entries = NULL;
    bc->loop_misses = NULL;
    bc->loop_floats = NULL;
    bc->jit_tier = JIT_TIER_INTERP;
    bc->exec_count = bc->loop_iterations = 0;
    bc->loops_hot = 0;
}

int bc_emit(Bytecode *bc, OpCode op, int arg, intptr_t ptr) {
    note_reg_peak();
    /* Compiled code has tables sized for the instructions it was made from,
       and pointers into them that the realloc below can move. The REPL and
       glow_embed_eval add each new chunk to the main body, which may have
       been compiled while an earlier chunk ran. */
    if (bc->jit_code || bc->baseline_jit_code || bc->osr_code) bc_drop_jit(bc);
    if (bc->count >= bc->capacity) { bc->capacity *= 2; bc->code = glow_must(realloc(bc->code, sizeof(Instruction)*bc->capacity)); }
    int idx = bc->count;
    bc->code[idx].op = op;
    bc->code[idx].original_op = op;
    bc->code[idx].arg = arg;
    bc->code[idx].ptr = ptr;
    for (int i=0; i<4; i++) {
        bc->code[idx].cache[i].key = (void*)-1;
        bc->code[idx].cache[i].val = 0;
    }
    bc->code[idx].cache_next = 0;
    bc->code[idx].exec_count = 0;
    bc->code[idx].r0 = 0;
    bc->code[idx].r1 = 0;
    bc->code[idx].r2 = 0;
    bc->code[idx].type = 0;
    bc->code[idx].is_stack_alloc = 0;
    bc->code[idx].is_method = 0;
    bc->code[idx].line = compiling_line;
    bc->code[idx].file = compiling_file;
    bc->code[idx].trace = NULL;
    bc->count++;
    return idx;
}

static int bc_emit_reg(Bytecode *bc, OpCode op, int r0, int r1, int r2) {
    if (r0 < 0 || r1 < 0 || r2 < 0) {
        // fprintf(stderr, "Warning: Emitting register < 0 (r0=%d, r1=%d, r2=%d) for op %d\n", r0, r1, r2, op);
    }
    int idx = bc_emit(bc, op, 0, 0);
    bc->code[idx].r0 = (unsigned short)r0;
    bc->code[idx].r1 = (unsigned short)r1;
    bc->code[idx].r2 = (unsigned short)r2;
    return idx;
}
void bc_free(Bytecode *bc) {
    if (!bc) return;
    if (bc->code) free(bc->code);
    if (bc->exception_table) free(bc->exception_table);
    free(bc->captured_names);
    bc_drop_jit(bc);
    free(bc);
}

static void specs_free(Specialization *specs, int count) {
    for (int i = 0; i < count; i++)
        if (specs[i].jit_code && specs[i].jit_code != (void*)1) munmap(specs[i].jit_code, specs[i].jit_size);
    free(specs);
}

typedef struct RetiredCode {
    struct RetiredCode *next;
    Bytecode *body;
    Specialization *specs;
    int spec_count;
} RetiredCode;

/* Before a name is defined again (in the REPL, glow_embed_eval, or a module
   loaded at run time): a thread started earlier may still be running the old
   body or its specializations, so they are kept until the entry goes. */
static void func_retire_code(FuncEntry *fe) {
    if (!fe->body && !fe->specs) return;
    RetiredCode *r = malloc(sizeof(RetiredCode));
    r->next = fe->retired;
    r->body = fe->body;
    r->specs = fe->specs;
    r->spec_count = fe->spec_count;
    fe->retired = r;
    fe->body = NULL;
    fe->specs = NULL;
    fe->spec_count = 0;
    fe->spec_capacity = 0;
}

void func_entry_cleanup(FuncEntry *fe) {
    if (!fe) return;
    while (fe->retired) {
        RetiredCode *r = fe->retired;
        fe->retired = r->next;
        bc_free(r->body);
        if (r->specs) specs_free(r->specs, r->spec_count);
        free(r);
    }
    // fe->params is arena-allocated and will be reclaimed by arena_free_all(), do not free it.
    fe->params = NULL;
    if (fe->local_names) {
        free(fe->local_names);
        fe->local_names = NULL;
    }
    if (fe->local_regs) {
        free(fe->local_regs);
        fe->local_regs = NULL;
    }
    free(fe->local_types);
    fe->local_types = NULL;
    if (fe->body) {
        bc_free(fe->body);
        fe->body = NULL;
    }
    if (fe->specs) {
        specs_free(fe->specs, fe->spec_count);
        fe->specs = NULL;
    }
    fe->used = 0;
}


Bytecode* bc_new(FuncEntry *owner) {
    Bytecode *bc = glow_must(calloc(1, sizeof(Bytecode)));
    bc->capacity = 32;   /* most functions are small, and a program can have thousands */
    bc->code = glow_must(calloc(bc->capacity, sizeof(Instruction)));
    bc->owner = owner;
    bc->perms = glow_compiling_perms;
    bc->exception_table = NULL;
    bc->exception_count = 0;
    bc->preserved_locals = owner ? owner->param_count : 0;
    return bc;
}

static void bc_add_handler(Bytecode *bc, int start, int end, int handler, int exc_reg) {
    bc->exception_table = glow_must(realloc(bc->exception_table, sizeof(ExceptionEntry) * (bc->exception_count + 1)));
    bc->exception_table[bc->exception_count].start_pc = start;
    bc->exception_table[bc->exception_count].end_pc = end;
    bc->exception_table[bc->exception_count].handler_pc = handler;
    bc->exception_table[bc->exception_count].exc_reg = exc_reg;
    bc->exception_count++;
}

/* ---- code nested too deeply ----
   The compiler goes into expressions and eif chains by recursion. When the
   machine stack is nearly used up it stops there and remembers the line;
   glow_compile_failed then reports it, and the program does not run. */
static int too_deep_line = 0;
static const char *const too_deep_text = "this expression or eif chain is too long or nested too deeply; split it into smaller steps";
static int too_deep(const Node *n) {
    if (glow_stack_pointer() >= (char*)glow_thread_ctx.compile_limit) return 0;
    if (!too_deep_line) too_deep_line = n->line > 0 ? n->line : 1;
    return 1;
}
/* A function of the REPL stays defined: a call of it raises the error too. */
static void emit_too_deep(void) {
    int r = next_free_reg++;
    compiling_bc->code[bc_emit(compiling_bc, OP_CONST_STRING, 0, (intptr_t)intern_string(too_deep_text))].r0 = r;
    compiling_bc->code[bc_emit(compiling_bc, OP_THROW, 0, 0)].r0 = r;
}
int glow_compile_failed(void) {
    if (!too_deep_line) return 0;
    int saved = line_num;
    line_num = too_deep_line;
    too_deep_line = 0;
    yyerror(too_deep_text);
    line_num = saved;
    return 1;
}

/* ---- try / catch / finally ----
   Every try (with or without finally) is a context on this stack while
   its body (and, with finally, its catch body) compiles. A `return`, `stop`
   or `skip` that leaves contexts runs their finally blocks first, innermost
   first, as inline copies. An inline copy of context k's finally must not be
   protected by context k (or any inner one): an error in a finally block
   leaves its own try. Those spans are recorded as exclusions, and each
   context's protected range is cut around them.

   Errors from a native call are noticed when the next instruction starts,
   so each boundary between protected and unprotected code gets a NOP: the
   error of the instruction before it is noticed at the NOP. */
#define MAX_TRY_DEPTH 64
#define MAX_TRY_EXCL 256
typedef struct {
    Node *fin;          /* finally body, or NULL */
    int loop_depth;     /* loop_stack_ptr when the try began */
    int nexcl;
    int excl_start[MAX_TRY_EXCL], excl_end[MAX_TRY_EXCL];
} TryCtx;
static TryCtx try_stack[MAX_TRY_DEPTH];
static int try_depth = 0;

static void compile_stmt(Node *n);

static void try_push(Node *fin) {
    if (try_depth >= MAX_TRY_DEPTH) { fprintf(stderr, "try blocks nested too deeply\n"); exit(1); }
    TryCtx *c = &try_stack[try_depth++];
    c->fin = fin; c->loop_depth = loop_stack_ptr; c->nexcl = 0;
}

static void try_exclude(TryCtx *c, int from, int to) {
    if (c->nexcl >= MAX_TRY_EXCL) { fprintf(stderr, "too many early exits from one try block\n"); exit(1); }
    c->excl_start[c->nexcl] = from; c->excl_end[c->nexcl] = to; c->nexcl++;
}

/* Protects [start, end) minus c's exclusions with the handler. */
static void try_add_ranges(TryCtx *c, int start, int end, int handler, int exc_reg) {
    int from = start;
    for (int i = 0; i < c->nexcl; i++) {
        int a = c->excl_start[i], b = c->excl_end[i];
        if (b <= from || a >= end) continue;
        if (a > from) bc_add_handler(compiling_bc, from, a, handler, exc_reg);
        if (b > from) from = b;
    }
    if (from < end) bc_add_handler(compiling_bc, from, end, handler, exc_reg);
}

/* Runs the finally blocks of contexts try_depth-1 down to `to` (inline),
   for a jump that leaves them. */
static void try_unwind(int to) {
    if (to >= try_depth) return;
    int saved_depth = try_depth;
    int marks[MAX_TRY_DEPTH];
    for (int k = saved_depth - 1; k >= to; k--) {
        marks[k] = bc_emit(compiling_bc, OP_NOP, 0, 0);
        if (try_stack[k].fin) {
            /* The block runs outside contexts k and inner ones. A try inside
               it reuses slot k, so keep context k's record. */
            TryCtx saved = try_stack[k];
            try_depth = k;
            compile_stmt(try_stack[k].fin);
            try_stack[k] = saved;
        }
    }
    try_depth = saved_depth;
    int after = bc_emit(compiling_bc, OP_NOP, 0, 0);
    for (int k = saved_depth - 1; k >= to; k--) try_exclude(&try_stack[k], marks[k] + 1, after + 1);
}

/* The lowest context a stop/skip of the innermost loop leaves. */
static int try_loop_floor(void) {
    int k = try_depth;
    while (k > 0 && try_stack[k - 1].loop_depth == loop_stack_ptr && loop_stack_ptr > 0) k--;
    return k;
}

/* Each local gets the next free register (not its index): temporaries are
   allocated above every existing local, so a local declared mid-function
   must not land on a register an enclosing loop is still using for its
   iterator. reg_floor keeps pool restores from handing local registers back
   out as temporaries. */
static void func_add_local(FuncEntry *fe, const char *name) {
    if (!fe || !name) return;
    for (int i=0; i<fe->local_count; i++) if (strcmp(fe->local_names[i], name) == 0) return;
    if (fe->local_count >= fe->local_capacity) {
        fe->local_capacity = (fe->local_capacity == 0) ? 8 : fe->local_capacity * 2;
        fe->local_names = glow_must(realloc(fe->local_names, sizeof(char*) * fe->local_capacity));
        fe->local_regs = glow_must(realloc(fe->local_regs, sizeof(int) * fe->local_capacity));
        fe->local_types = glow_must(realloc(fe->local_types, fe->local_capacity));
    }
    if (next_free_reg < fe->reg_floor) next_free_reg = fe->reg_floor;
    int reg = next_free_reg++;
    fe->local_names[fe->local_count] = (char*)name;
    fe->local_regs[fe->local_count] = reg;
    fe->local_types[fe->local_count] = 0;
    fe->local_count++;
    if (reg + 1 > fe->reg_floor) fe->reg_floor = reg + 1;
}
FuncEntry *compiling_func = NULL;

/* Functions enclosing the one being compiled (innermost last; NULL for a
   method, which captures nothing). Assigning to one of their variables from a
   closure updates the closure's captured copy rather than making a new local,
   so `count = count + 1` in a returned lambda counts up across calls. */
static FuncEntry *outer_funcs[64];
static int outer_func_count = 0;
static void push_outer(FuncEntry *f) { if (outer_func_count < 64) outer_funcs[outer_func_count] = f; outer_func_count++; }
static void pop_outer(void) { if (outer_func_count > 0) outer_func_count--; }
static int is_outer_local(const char *name) {
    int top = outer_func_count < 64 ? outer_func_count : 64;
    for (int k = top - 1; k >= 0; k--) {
        FuncEntry *o = outer_funcs[k];
        if (!o) return 0;   /* a method boundary: nothing further out is captured */
        for (int i = 0; i < o->local_count; i++)
            if (strcmp(o->local_names[i], name) == 0) return 1;
    }
    return 0;
}

static int get_local_reg(const char *name) {
    if (!compiling_func) return -1;
    for (int i=0; i<compiling_func->local_count; i++) {
        if (strcmp(compiling_func->local_names[i], name) == 0) return compiling_func->local_regs[i];
    }
    return -1;
}

/* Return a temporary-register pool position, never below the locals. */
static int reg_restore(int base) {
    note_reg_peak();
    if (compiling_func && base < compiling_func->reg_floor) return compiling_func->reg_floor;
    return base;
}

/* A list or dict written out in the program puts this many of its values in
   registers; the rest are added one at a time. Register numbers have 16 bits. */
#define MAX_LITERAL_REGS 256

static void analyze_escapes(Bytecode *bc) {
    if (!bc) return;
    unsigned char *escapes = calloc(bc->local_count + 256, 1);

    // Pass 1: Identify all registers that escape directly
    for (int i = 0; i < bc->count; i++) {
        Instruction *pc = &bc->code[i];
        switch (pc->op) {
            case OP_RETURN: escapes[pc->r0] = 1; break;
            case OP_STORE_VAR: escapes[pc->r0] = 1; break;
            case OP_CALL:
            case OP_CALL_VALUE:
            case OP_SPAWN: {
                for (int j = 0; j < pc->arg; j++) escapes[pc->r2 + j] = 1;
                escapes[pc->r1] = 1; // Callee also escapes if it's an object
                break;
            }
            case OP_SET_PROPERTY: escapes[pc->r1] = 1; break;
            case OP_CHECK_UNPACK: escapes[pc->r0] = 1; break;   /* its items get names */
            case OP_STORE_INDEX: escapes[pc->r2] = 1; break;
            case OP_LIST_PUSH: escapes[pc->r1] = 1; break;
            case OP_LAMBDA: {
                // Heuristic: objects captured by lambda escape
                for (int j = 0; j < bc->local_count; j++) escapes[j] = 1;
                break;
            }
            case OP_YIELD:
                /* A paused generator keeps all its registers after this
                   activation returns: nothing may live in its stack arena. */
                for (int j = 0; j < bc->local_count; j++) escapes[j] = 1;
                escapes[pc->r0] = 1;
                break;
            default: break;
        }
    }

    // Pass 1.5: Backward propagation of escapes (run multiple iterations to handle dependencies)
    for (int iter = 0; iter < 10; iter++) {
        for (int i = bc->count - 1; i >= 0; i--) {
            Instruction *pc = &bc->code[i];
            switch (pc->op) {
                case OP_MOVE:
                    if (escapes[pc->r0]) escapes[pc->r1] = 1;
                    break;
                case OP_LIST_LITERAL:
                    if (escapes[pc->r0]) {
                        for (int j = 0; j < pc->arg; j++) {
                            escapes[pc->r1 + j] = 1;
                        }
                    }
                    break;
                case OP_DICT_LITERAL:
                    if (escapes[pc->r0]) {
                        for (int j = 0; j < 2 * pc->arg; j++) {
                            escapes[pc->r1 + j] = 1;
                        }
                    }
                    break;
                case OP_STORE_INDEX:
                    // If the collection object escapes, then the value stored inside it also escapes.
                    if (escapes[pc->r0]) escapes[pc->r2] = 1;
                    break;
                case OP_SET_PROPERTY:
                    // If the object escapes, the value assigned to its property escapes.
                    if (escapes[pc->r0]) escapes[pc->r1] = 1;
                    break;
                case OP_LIST_PUSH:
                    // If the list escapes, the pushed item escapes.
                    if (escapes[pc->r0]) escapes[pc->r1] = 1;
                    break;
                default:
                    break;
            }
        }
    }

    // Pass 2: Mark non-escaping allocations
    for (int i = 0; i < bc->count; i++) {
        Instruction *pc = &bc->code[i];
        if (pc->op == OP_LIST_LITERAL || pc->op == OP_DICT_LITERAL || pc->op == OP_LAMBDA) {
            if (!escapes[pc->r0]) pc->is_stack_alloc = 1;
        }
    }
    free(escapes);
}

static int compile_walked(Node *expr, int pair, unsigned char *counts);
static int compile_expr(Node *n, int target_reg);

#if 0
static bool try_inline(FuncEntry *fe, int target_reg, int arg_count, int base_arg_reg) {
    if (!fe || !fe->body || fe->body->count > 20 || fe->body->count == 0) return false;

    // Safety check: recursion and complex ops
    for (int i = 0; i < fe->body->count; i++) {
        Instruction *pc = &fe->body->code[i];
        if (pc->op == OP_CALL || pc->op == OP_CALL_VALUE) {
             if (pc->op == OP_CALL && strcmp((const char*)pc->ptr, fe->name) == 0) return false;
        }
        if (pc->op == OP_SPAWN || pc->op == OP_TRY_START || pc->op == OP_LAMBDA) return false;
    }

    int caller_base = base_arg_reg;
    int needed_regs = caller_base + fe->body->local_count;
    if (needed_regs > next_free_reg) next_free_reg = needed_regs;

    // Splice bytecode with register remapping
    for (int i = 0; i < fe->body->count; i++) {
        Instruction pc = fe->body->code[i];
        if (pc.op == OP_RETURN) {
            bc_emit_reg(compiling_bc, OP_MOVE, target_reg, caller_base + pc.r0, 0);
            continue;
        }

        int idx = bc_emit(compiling_bc, pc.op, pc.arg, pc.ptr);
        compiling_bc->code[idx].r0 = caller_base + pc.r0;
        compiling_bc->code[idx].r1 = caller_base + pc.r1;
        compiling_bc->code[idx].r2 = caller_base + pc.r2;
        // Copy PIC cache
        for(int c=0; c<4; c++) compiling_bc->code[idx].cache[c] = pc.cache[c];
    }

    return true;
}
#endif

/* Python-style function scope: every name a function body assigns is a local
   for the whole body, including where it is read before the assignment (in a
   loop, an earlier statement sees the previous iteration's value). Declaring
   them up front also gives every local its register before any temporary is
   allocated, so a temporary from earlier in a loop can never share a register
   with a local declared later. Nested function, lambda, class and `whenever`
   bodies are scopes of their own and are not entered. */
/* Can only running GlowLang code change the value of this expression? True for
   variables, their fields, len() and operators on them. False for any other
   call, which may read the clock or a file, and for x[i], as x may be a
   buffer whose memory C code or another process writes. */
static int reads_only_variables(Node *n) {
    if (!n) return 1;
    switch (n->type) {
        case NODE_INT_LIT: case NODE_FLOAT_LIT: case NODE_BOOL_LIT: case NODE_STRING_LIT: case NODE_VAR:
            return 1;
        case NODE_ADD: case NODE_SUB: case NODE_MUL: case NODE_DIV: case NODE_MOD: case NODE_FLOORDIV: case NODE_NEG:
        case NODE_LT: case NODE_GT: case NODE_LTE: case NODE_GTE: case NODE_EQ: case NODE_NEQ:
        case NODE_AND: case NODE_OR: case NODE_NOT: case NODE_NULLISH:
            return reads_only_variables(n->left) && reads_only_variables(n->right);
        case NODE_INDEX:
            return n->name && reads_only_variables(n->left);
        case NODE_CALL_EXPR:
            return n->left && n->left->type == NODE_VAR && strcmp(n->left->name, "len") == 0 &&
                   n->call_arg_count == 1 && reads_only_variables(n->call_args[0]);
        default:
            return 0;
    }
}

/* Does this function body contain `yield`? Functions, lambdas and classes
   written inside it do not count: they are bodies of their own. */
static int contains_yield(Node *n) {
    while (n) {
        if (n->type == NODE_SEQ) {
            /* Statement chains lean left: walk down them in a loop. */
            if (contains_yield(n->right)) return 1;
            n = n->left;
            continue;
        }
        switch (n->type) {
            case NODE_YIELD: return 1;
            case NODE_FUNC_DEF: case NODE_LAMBDA: case NODE_CLASS: case NODE_TRAIT: case NODE_WHENEVER:
                return 0;
            default: break;
        }
        if (contains_yield(n->right) || contains_yield(n->third) ||
            contains_yield(n->comp_expr) || contains_yield(n->comp_filter)) return 1;
        for (int i = 0; i < n->element_count; i++) if (contains_yield(n->elements[i])) return 1;
        for (int i = 0; i < n->call_arg_count; i++) if (contains_yield(n->call_args[i])) return 1;
        n = n->left;
    }
    return 0;
}

/* A function whose body contains `yield` is a generator function: calling
   it runs nothing yet and returns a generator. Its body becomes
       return __glow_gen_new("name", <hidden lambda with the old body>, params...)
   The hidden lambda (generator = 1) takes the same parameters and sees the
   same variables (self too, in a method); glow_gen_resume runs it a piece at
   a time. Every way of calling a function keeps working unchanged, because
   the generator function itself is an ordinary one. */
static Node *make_generator(Node *f, const char *label) {
    static int gen_count = 0;
    char buf[48];
    snprintf(buf, sizeof buf, "gen_body_%d", gen_count++);
    Node *inner = newFuncNode(intern_string(buf), f->func_param_count, f->func_params, f->left);
    inner->type = NODE_LAMBDA;
    inner->generator = 1;
    inner->line = f->line;
    int n = f->func_param_count;
    Node **args = arena_alloc(sizeof(Node*) * (size_t)(n + 2));
    args[0] = newStringNode(label);
    args[0]->line = f->line;
    args[1] = inner;
    for (int i = 0; i < n; i++) { args[2 + i] = newVarNode(f->func_params[i]); args[2 + i]->line = f->line; }
    Node *call = node_new(NODE_CALL);
    call->name = intern_string("__glow_gen_new");
    call->call_args = args; call->call_arg_count = n + 2; call->line = f->line;
    Node *ret = newReturnNode(call);
    ret->line = f->line;
    return ret;
}

/* A function defined inside another is registered as "<outer>/<name>": under
   its bare name it replaced any top-level function of that name, and a
   nested function named like its own enclosing one replaced that one while
   it was still being compiled. */
static const char *nested_func_name(FuncEntry *outer, const char *name) {
    char buf[512];
    snprintf(buf, sizeof buf, "%s/%s", outer->name, name);
    return intern_string(buf);
}

/* The function `name` means where it is not a local: the nested function of
   the innermost enclosing function that has a local of that name, or the
   top-level one. A name the program assigns to stays a variable (see
   collect_assigned). */
static const char *scoped_func_name(const char *name) {
    if (glow_name_reassigned(name)) return name;
    int top = outer_func_count < 64 ? outer_func_count : 64;
    for (int k = top - 1; k >= 0; k--) {
        FuncEntry *o = outer_funcs[k];
        if (!o) break;
        for (int i = 0; i < o->local_count; i++) {
            if (strcmp(o->local_names[i], name) != 0) continue;
            char buf[512];
            snprintf(buf, sizeof buf, "%s/%s", o->name, name);
            return func_get(buf) ? intern_string(buf) : name;
        }
    }
    return name;
}

static void hoist_locals(FuncEntry *fe, Node *n) {
    if (!n) return;
    if (n->type == NODE_SEQ) {
        /* Statement chains lean left: loop down them (see NODE_SEQ in
           compile_stmt), keeping the statements' order. */
        int cap = 64, cnt = 0;
        Node **rights = malloc(sizeof(Node*) * cap);
        Node *cur = n;
        while (cur && cur->type == NODE_SEQ) {
            if (cnt == cap) { cap *= 2; rights = glow_must(realloc(rights, sizeof(Node*) * cap)); }
            rights[cnt++] = cur->right;
            cur = cur->left;
        }
        hoist_locals(fe, cur);
        while (cnt > 0) hoist_locals(fe, rights[--cnt]);
        free(rights);
        return;
    }
    switch (n->type) {
        case NODE_FUNC_DEF:
            /* A nested function is a closure held in a local of this name.
               Its entry exists before any code that names it is compiled. */
            if (n->name && get_local_reg(n->name) == -1) func_add_local(fe, n->name);
            if (n->name) func_table_add(nested_func_name(fe, n->name));
            func_add_local(fe, "");   /* the number of this run (see OP_LAMBDA) */
            return;
        case NODE_LAMBDA: case NODE_CLASS: case NODE_TRAIT: case NODE_WHENEVER:
            return;
        case NODE_LET:
            if (n->name && get_local_reg(n->name) == -1) func_add_local(fe, n->name);
            break;
        case NODE_ASSIGN: case NODE_COMPOUND_ADD: case NODE_COMPOUND_SUB: case NODE_COMPOUND_MUL:
        case NODE_COMPOUND_DIV: case NODE_COMPOUND_MOD: case NODE_FOR_EACH: case NODE_FOR_RANGE:
        case NODE_TRY_CATCH:
            if (n->name && get_local_reg(n->name) == -1 && !global_is_declared(n->name) && !is_outer_local(n->name)) func_add_local(fe, n->name);
            if (n->type == NODE_FOR_EACH && n->second_name && get_local_reg(n->second_name) == -1) func_add_local(fe, n->second_name);
            break;
        case NODE_LIST_COMP:
            if (n->comp_var && get_local_reg(n->comp_var) == -1) func_add_local(fe, n->comp_var);
            break;
        default: break;
    }
    hoist_locals(fe, n->left); hoist_locals(fe, n->right); hoist_locals(fe, n->third);
    hoist_locals(fe, n->comp_expr); hoist_locals(fe, n->comp_filter);
    for (int i = 0; i < n->element_count; i++) hoist_locals(fe, n->elements[i]);
    for (int i = 0; i < n->print_count; i++) hoist_locals(fe, n->print_items[i]);
    for (int i = 0; i < n->dict_count; i++) { hoist_locals(fe, n->dict_keys[i]); hoist_locals(fe, n->dict_values[i]); }
    for (int i = 0; i < n->call_arg_count; i++) hoist_locals(fe, n->call_args[i]);
    for (int i = 0; i < n->fstring_part_count; i++) hoist_locals(fe, n->fstring_parts[i]);
}

/* Parse the expression inside an f-string's braces with the language's own
   parser (wrapped as an assignment), so any expression works there. */
extern Node *root;
int yyparse(void);
/* While parsing an f-string's {expression}, a syntax error is not
   reported here: the f-string raises a clear error when it runs instead. */
int quiet_parse = 0;
/* Set by a syntax error found at the end of the input: the REPL then
   reads another line instead of reporting it (see glow_repl_parse). */
static int error_at_eof = 0;

/* Falling off the end of a function returns none. (It used to return
   register 0: the first parameter, self, or the first local.) */
static int compile_expr(Node *n, int target_reg);
/* The declared return type of the function being compiled (0 for none),
   and what a failed check calls it ("fib: the return value"). */
static GlowType compiling_return_type = 0;
static const char *compiling_return_what = NULL;

static void emit_type_check(int reg, GlowType t, const char *what) {
    int idx = bc_emit(compiling_bc, OP_CHECK_TYPE, t, (intptr_t)what);
    compiling_bc->code[idx].r0 = reg;
    compiling_bc->code[idx].r1 = reg;
}

/* Where the declared type of local name is kept in fe (NULL when name is
   not one of fe's locals). */
static unsigned char *local_type_of(FuncEntry *fe, const char *name) {
    for (int i = 0; fe && i < fe->local_count; i++)
        if (strcmp(fe->local_names[i], name) == 0) return &fe->local_types[i];
    return NULL;
}

/* The declared type of variable name (0 for none): a local of the function
   being compiled, else a local of an enclosing function that a closure
   assigns, else a global. */
static GlowType name_type(const char *name) {
    unsigned char *t = local_type_of(compiling_func, name);
    if (t) return *t;
    if (compiling_func) {
        int top = outer_func_count < 64 ? outer_func_count : 64;
        for (int k = top - 1; k >= 0 && outer_funcs[k]; k--)
            if ((t = local_type_of(outer_funcs[k], name))) return *t;
    }
    return global_declared_type(global_find_slot(name));
}

/* Store register src in variable name: a local's register, or the global
   slot with op (OP_STORE_VAR, or OP_STORE_LET for a let). A variable with a
   declared type is checked first, on a copy, so a failed check leaves the
   variable as it was and a float check does not turn src into a float. */
static void emit_store_name(const char *name, int src, OpCode op) {
    GlowType t = name_type(name);
    if (t) {
        int tmp = next_free_reg++;
        bc_emit_reg(compiling_bc, OP_MOVE, tmp, src, 0);
        emit_type_check(tmp, t, name);
        src = tmp;
    }
    int dst = get_local_reg(name);
    if (dst != -1) {
        if (dst != src) bc_emit_reg(compiling_bc, OP_MOVE, dst, src, 0);
        return;
    }
    int idx = bc_emit(compiling_bc, op, global_get_slot(name), 0);
    compiling_bc->code[idx].r0 = (unsigned short)src;
}

/* Sets the return type for the body of function n (named name in errors);
   the caller puts back what *saved_type and *saved_what get. */
static void enter_return_type(const Node *n, const char *name, GlowType *saved_type, const char **saved_what) {
    *saved_type = compiling_return_type; *saved_what = compiling_return_what;
    compiling_return_type = n->decl_type;
    compiling_return_what = NULL;
    if (n->decl_type) {
        char what[256];
        snprintf(what, sizeof what, "%s: the return value", name);
        compiling_return_what = intern_string(what);
    }
}

/* A top-level function the embedding host gave a C body starts with
   OP_C_BODY. Each parameter's type takes 2 bits of arg, hence at most 15;
   a function that does not fit keeps only its GlowLang body. */
static int c_body_type(GlowType t) { return t == GT_INT || t == GT_FLOAT || t == GT_BOOL; }
static void emit_c_body(const Node *n, const char *name) {
    GlowCBody fn = glow_compiling_module ? NULL : glow_c_body_find(name);
    if (!fn || n->has_rest || n->func_param_count > 15 || !c_body_type(n->decl_type)) return;
    unsigned types = 0;
    for (int i = 0; i < n->func_param_count; i++) {
        GlowType t = n->param_types ? n->param_types[i] : 0;
        /* Zero marks a buffer. The generated wrapper checks its dtype. */
        if (is_buffer_type(t)) continue;
        if (!c_body_type(t)) return;
        types |= (unsigned)t << (2 * i);
    }
    int idx = bc_emit(compiling_bc, OP_C_BODY, (int)types, (intptr_t)fn);
    compiling_bc->code[idx].r1 = (unsigned short)n->func_param_count;
    compiling_bc->code[idx].r2 = (unsigned short)n->decl_type;
}

static void emit_return(int r) {
    if (compiling_return_type) emit_type_check(r, compiling_return_type, compiling_return_what);
    int idx = bc_emit(compiling_bc, OP_RETURN, 0, 0);
    compiling_bc->code[idx].r0 = r;
}

static void emit_implicit_return(void) {
    int r = next_free_reg++;
    compile_expr(newVarNode(intern_string("none")), r);
    emit_return(r);
}

static Node *parse_fstring_expr(const char *src) {
    size_t n = strlen(src);
    char *code = malloc(n + 32);
    snprintf(code, n + 32, "__fexpr = (%s)\n", src);
    Node *saved_root = root;
    int saved_line = line_num;
    YY_BUFFER_STATE old = get_current_buffer();
    YY_BUFFER_STATE b = yy_scan_string(code);
    root = NULL;
    quiet_parse = 1;
    int rc = yyparse();
    quiet_parse = 0;
    yy_delete_buffer(b);
    if (old) yy_switch_to_buffer(old);
    Node *r = root;
    root = saved_root;
    line_num = saved_line;
    free(code);
    if (rc != 0) return NULL;
    while (r && r->type == NODE_SEQ) r = r->left ? r->left : r->right;
    return (r && r->type == NODE_ASSIGN) ? r->left : NULL;
}

/* Parse a piece of GlowLang the compiler writes itself (an enum's class),
   as parse_fstring_expr does. Returns its statements, or NULL. */
static Node *parse_snippet(const char *code) {
    Node *saved_root = root;
    int saved_line = line_num;
    YY_BUFFER_STATE old = get_current_buffer();
    YY_BUFFER_STATE b = yy_scan_string(code);
    root = NULL;
    quiet_parse = 1;
    int rc = yyparse();
    quiet_parse = 0;
    yy_delete_buffer(b);
    if (old) yy_switch_to_buffer(old);
    Node *r = root;
    root = saved_root;
    line_num = saved_line;
    return rc == 0 ? r : NULL;
}

/* @d1 @d2 ... func m(...) inside class C. decorate (glowlang.y) has renamed
   the method "@m"; here it becomes
       __mdeco_K_0 = d1                     (the decorators, top to bottom)
       __mdeco_K_1 = d2
       func @m(...): ...                    (the method, under a hidden name)
       func m(...args, **opts):             (what obj.m(...) runs)
           return __mdeco_K(self, ...args, **opts)
       __mdeco_K = __mdeco_K_0(__mdeco_K_1(<C's @m as a function of self, ...>))
   so, as in Python, each decorator gets a plain function whose first argument
   is the object, and calls of m (from outside, through self, through super)
   go through what the decorators returned. The function handed to them calls
   C's own @m (found from C upward), so a subclass that decorates its own m
   does not change what C's version runs. Its name, "@C.m", shows as C.m. */
/* when args is none: args = []   when opts is none: opts = {} */
static Node *rest_defaults(const char *args, const char *opts) {
    Node *seq = NULL;
    for (int i = 0; i < 2; i++) {
        const char *p = i ? opts : args;
        Node *missing = newBinOp(NODE_EQ, newVarNode(p), newVarNode(intern_string("none")));
        Node *d = node_new(i ? NODE_DICT_LITERAL : NODE_LIST_LITERAL);
        seq = newSeqNode(seq, newIfNode(missing, newAssignNode(p, d), NULL));
    }
    return seq;
}
static Node *forward_call(Node *callee, const char *kinds, Node *first, int line) {
    int n = first ? 5 : 4, a = 0;
    Node **args = arena_alloc(sizeof(Node*) * (size_t)n);
    args[a++] = callee;
    args[a++] = newStringNode(intern_string(kinds));
    if (first) args[a++] = first;
    args[a++] = newVarNode(intern_string("__args"));
    args[a++] = newVarNode(intern_string("__opts"));
    Node *c = node_new(NODE_CALL);
    c->name = intern_string("__glow_callv");
    c->call_args = args; c->call_arg_count = n; c->line = line;
    return c;
}
static Node *lower_method_decorators(Node *n) {
    static int mdeco_count = 0;
    int k = mdeco_count++, line = n->line, count = n->call_arg_count;
    Node *f = n->third;
    const char *cls = compiling_class_name ? compiling_class_name : compiling_trait_name, *name = n->name;
    char buf[300];
    Node *seq = NULL;
    const char **tmp = arena_alloc(sizeof(char*) * (size_t)count);
    for (int i = 0; i < count; i++) {
        snprintf(buf, sizeof buf, "__mdeco_%d_%d", k, i);
        tmp[i] = intern_string(buf);
        Node *a = newAssignNode(tmp[i], n->call_args[i]);
        a->line = n->call_args[i]->line;
        seq = newSeqNode(seq, a);
    }
    seq = newSeqNode(seq, f);
    snprintf(buf, sizeof buf, "__mdeco_%d", k);
    const char *holder = intern_string(buf);

    /* func m(...__args, **__opts): return __mdeco_K(self, ...__args, **__opts) */
    char **sp = arena_alloc(sizeof(char*) * 2);
    sp[0] = (char*)intern_string("__args"); sp[1] = (char*)intern_string("__opts");
    Node *sbody = newSeqNode(rest_defaults(sp[0], sp[1]),
        newReturnNode(forward_call(newVarNode(holder), "psd", newVarNode(intern_string("self")), line)));
    Node *stub = newFuncNode(name, 2, sp, sbody);
    stub->has_rest = REST_LIST | REST_KW;
    stub->line = line;
    seq = newSeqNode(seq, stub);

    /* lambda(__self, ...__args, **__opts): C's @m bound to __self, called */
    char **lp = arena_alloc(sizeof(char*) * 3);
    lp[0] = (char*)intern_string("__self"); lp[1] = sp[0]; lp[2] = sp[1];
    Node **ba = arena_alloc(sizeof(Node*) * 3);
    ba[0] = newVarNode(cls);
    ba[1] = newStringNode(f->name);
    ba[2] = newVarNode(lp[0]);
    Node *bind = node_new(NODE_CALL);
    bind->name = intern_string("__glow_super_bind");
    bind->call_args = ba; bind->call_arg_count = 3; bind->line = line;
    Node *lbody = newSeqNode(rest_defaults(lp[1], lp[2]), newReturnNode(forward_call(bind, "sd", NULL, line)));
    snprintf(buf, sizeof buf, "@%.140s.%.140s", cls, name);
    Node *lam = newFuncNode(intern_string(buf), 3, lp, lbody);
    lam->type = NODE_LAMBDA;
    lam->has_rest = REST_LIST | REST_KW;
    lam->line = line;

    Node *v = lam;
    for (int i = count - 1; i >= 0; i--) {
        Node **args = arena_alloc(sizeof(Node*));
        args[0] = v;
        Node *callee = newVarNode(tmp[i]);
        callee->line = n->call_args[i]->line;
        v = newCallExprNode(callee, args, 1);
        v->line = n->call_args[i]->line;
    }
    Node *set = newAssignNode(holder, v);
    set->line = line;
    return newSeqNode(seq, set);
}

/* ---- name = value calls worked out when compiling ----
   f(1, scale = 3) is __glow_callv(f, "pk", 1, "scale", 3) (see call_node in
   glowlang.y), which matches names to parameters on every call. When f is a
   function defined once in the program being compiled, with no ...rest or
   **opts, never assigned to, and the call has no ...spread or **dict, the
   match is made here instead and the call becomes the plain f(1, none, 3):
   a parameter left out gets none, so its default applies, as it would at
   run time. Anything the match finds wrong (a name f does not have, a value
   given twice, too many arguments) is left to __glow_callv to report.

   Guard: the plain call is right only while f is that definition. Another
   definition of f compiled later (an import, a later REPL line) replaces the
   function, so each resolved definition has a flag variable, true while it
   is the current one, and the call compiles to
       f(1, none, 3) when <flag> otherwise __glow_callv(f, "pk", 1, "scale", 3)
   Compiling any definition of a name sets the flags of the name's resolved
   definitions (true for that one, false for the others).

   Constructors and methods too:
   - C(x = 1), when class C is defined once, with its own init (no ...rest
     or **opts), and C is never assigned to: matched to init's parameters.
     Its entry is named "class C"; compiling any class C sets the flags.
   - o.m(x = 1), when exactly one method named m exists in the program (in
     one class or trait; subclasses inherit it), no method m was compiled
     before (an earlier REPL line, a module), nothing can hold another m
     instead: no field is assigned that name (o.m = ..., {"m": ...}) and no
     built-in module has it. Then whatever o.m finds is that method, and the
     call becomes the plain o.m(...). Its entry is named ".m"; compiling any
     method m sets the flags. */
typedef struct NamedDef { const char *name; Node *def; const char *flag; } NamedDef;
typedef struct { const char *name; Node *def; int count; } DefSeen;
static DefSeen *defs_seen = NULL;
static int defs_seen_count = 0, defs_seen_cap = 0;
static int *defs_index = NULL;   /* 2 * defs_seen_cap slots by name: a place in defs_seen plus 1, or 0 */
static Node *named_slow_call = NULL;   /* the call being compiled as the fallback */

static void set_global_bool(const char *name, int v) {
    int slot = global_get_slot(name);
    glow_vm->globals.values[slot] = value_bool(v);
}
/* Method names compiled so far in this interpreter (see collect_named_defs). */
static int method_compiled_before(const char *m) {
    GlowCompiled *c = &glow_vm->compiled;
    for (int i = 0; i < c->method_count; i++) if (strcmp(c->methods[i], m) == 0) return 1;
    return 0;
}
static void note_method_compiled(const char *m) {
    if (!m || method_compiled_before(m)) return;
    GlowCompiled *c = &glow_vm->compiled;
    if (c->method_count == c->method_cap) {
        c->method_cap = c->method_cap ? c->method_cap * 2 : 64;
        c->methods = glow_must(realloc(c->methods, sizeof(char*) * (size_t)c->method_cap));
    }
    c->methods[c->method_count++] = m;
}
static const char *keyed(const char *prefix, const char *name) {
    char buf[300];
    snprintf(buf, sizeof buf, "%s%.250s", prefix, name);
    return intern_string(buf);
}
/* The init written directly in class c's body; NULL when there is none,
   when it is decorated (its parameters are then the forwarding ones), or
   when the class uses a trait (whose init may replace it). */
static Node *class_own_init(Node *c) {
    Node *n = c->left, *init = NULL;
    while (n) {
        Node *s = n->type == NODE_SEQ ? n->right : n;
        if (s && s->type == NODE_USE_TRAIT) return NULL;
        if (s && s->type == NODE_FUNC_DEF && s->name && strcmp(s->name, "init") == 0) init = s;
        if (s && s->type == NODE_DECORATED && s->name && strcmp(s->name, "init") == 0) return NULL;
        n = n->type == NODE_SEQ ? n->left : NULL;
    }
    return init;
}
static unsigned name_hash(const char *s) {
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}
/* The slot of defs_index for name: 0 in it when name was not seen. */
static int *def_slot(const char *name) {
    unsigned mask = (unsigned)defs_seen_cap * 2 - 1, i = name_hash(name) & mask;
    while (defs_index[i] && strcmp(defs_seen[defs_index[i] - 1].name, name) != 0) i = (i + 1) & mask;
    return &defs_index[i];
}
static void def_seen(const char *name, Node *def) {
    if (defs_seen_count == defs_seen_cap) {
        defs_seen_cap = defs_seen_cap ? defs_seen_cap * 2 : 64;
        defs_seen = glow_must(realloc(defs_seen, sizeof(DefSeen) * (size_t)defs_seen_cap));
        free(defs_index);
        defs_index = glow_must(calloc((size_t)defs_seen_cap * 2, sizeof(int)));
        for (int i = 0; i < defs_seen_count; i++) *def_slot(defs_seen[i].name) = i + 1;
    }
    int *slot = def_slot(name);
    if (*slot) { defs_seen[*slot - 1].count++; return; }
    defs_seen[defs_seen_count++] = (DefSeen){ name, def, 1 };
    *slot = defs_seen_count;
}
/* Every definition that makes a function by its plain name: not methods
   (written directly in a class or trait), but nested functions too. */
static void collect_defs(Node *n, int in_class) {
    while (n && !too_deep(n)) {
        if (n->type == NODE_SEQ) {
            collect_defs(n->right, in_class);
            n = n->left;
            continue;
        }
        if (n->type == NODE_FUNC_DEF && !in_class && n->name) def_seen(n->name, n);
        if (n->type == NODE_FUNC_DEF && in_class && n->name) def_seen(keyed(".", n->name), n);
        /* A decorated method m: its forwarding method takes anything. */
        if (n->type == NODE_DECORATED && in_class && n->name) { def_seen(keyed(".", n->name), NULL); def_seen(keyed(".", n->name), NULL); }
        if (n->type == NODE_CLASS && n->name) def_seen(keyed("class ", n->name), class_own_init(n));
        /* Names something other than a method may answer to. */
        if ((n->type == NODE_INDEX_ASSIGN || n->type == NODE_COMPOUND_INDEX) && n->name) def_seen(keyed("field ", n->name), NULL);
        if (n->type == NODE_DICT_LITERAL)
            for (int i = 0; i < n->dict_count; i++)
                if (n->dict_keys[i] && n->dict_keys[i]->type == NODE_STRING_LIT && n->dict_keys[i]->name)
                    def_seen(keyed("field ", n->dict_keys[i]->name), NULL);
        if (n->type == NODE_FUNC_DEF || n->type == NODE_LAMBDA) in_class = 0;
        if (n->type == NODE_CLASS || n->type == NODE_TRAIT) in_class = 1;
        collect_defs(n->right, in_class); collect_defs(n->third, in_class);
        collect_defs(n->comp_expr, in_class); collect_defs(n->comp_filter, in_class);
        for (int i = 0; i < n->element_count; i++) collect_defs(n->elements[i], in_class);
        for (int i = 0; i < n->print_count; i++) collect_defs(n->print_items[i], in_class);
        for (int i = 0; i < n->dict_count; i++) { collect_defs(n->dict_keys[i], in_class); collect_defs(n->dict_values[i], in_class); }
        for (int i = 0; i < n->call_arg_count; i++) collect_defs(n->call_args[i], in_class);
        for (int i = 0; i < n->fstring_part_count; i++) collect_defs(n->fstring_parts[i], in_class);
        n = n->left;
    }
}
static void named_def_compiled(const char *name, Node *def);
static void collect_named_defs(Node *program) {
    GlowCompiled *c = &glow_vm->compiled;
    defs_seen_count = 0;
    if (defs_index) memset(defs_index, 0, sizeof(int) * (size_t)defs_seen_cap * 2);
    collect_defs(program, 0);
    /* A field or dict key named m here (a module, a later REPL line) may now
       answer to o.m: the earlier programs' calls of a method m stop using
       the plain call. */
    for (int i = 0; i < defs_seen_count; i++)
        if (strncmp(defs_seen[i].name, "field ", 6) == 0) named_def_compiled(keyed(".", defs_seen[i].name + 6), NULL);
    c->unit_start = c->def_count;
    for (int i = 0; i < defs_seen_count; i++) {
        DefSeen *s = &defs_seen[i];
        if (s->count != 1 || !s->def || s->def->has_rest || s->name[0] == '@') continue;
        if (strncmp(s->name, "field ", 6) == 0) continue;
        if (s->name[0] == '.') {
            const char *m = s->name + 1;
            if (m[0] == '@' || method_compiled_before(m) || *def_slot(keyed("field ", m))) continue;
        } else if (strncmp(s->name, "class ", 6) == 0) {
            if (glow_name_reassigned(s->name + 6)) continue;
        } else if (glow_name_reassigned(s->name)) continue;
        if (c->def_count == c->def_cap) {
            c->def_cap = c->def_cap ? c->def_cap * 2 : 64;
            c->defs = glow_must(realloc(c->defs, sizeof(NamedDef) * (size_t)c->def_cap));
        }
        char buf[300];
        snprintf(buf, sizeof buf, "__named:%.200s:%d", s->name, c->def_count);
        NamedDef *d = &c->defs[c->def_count++];
        d->name = s->name; d->def = s->def; d->flag = intern_string(buf);
        set_global_bool(d->flag, 1);
    }
}
/* A definition of `name` is being compiled: it replaces the function. */
static void named_def_compiled(const char *name, Node *def) {
    GlowCompiled *c = &glow_vm->compiled;
    for (int i = 0; i < c->def_count; i++)
        if (strcmp(c->defs[i].name, name) == 0) set_global_bool(c->defs[i].flag, c->defs[i].def == def);
}
static int holds_code(Node *n) {
    while (n) {
        if (n->type == NODE_LAMBDA || n->type == NODE_FUNC_DEF || n->type == NODE_YIELD) return 1;
        if (holds_code(n->right) || holds_code(n->third) || holds_code(n->comp_expr) || holds_code(n->comp_filter)) return 1;
        for (int i = 0; i < n->element_count; i++) if (holds_code(n->elements[i])) return 1;
        for (int i = 0; i < n->dict_count; i++) if (holds_code(n->dict_keys[i]) || holds_code(n->dict_values[i])) return 1;
        for (int i = 0; i < n->call_arg_count; i++) if (holds_code(n->call_args[i])) return 1;
        for (int i = 0; i < n->fstring_part_count; i++) if (holds_code(n->fstring_parts[i])) return 1;
        n = n->left;
    }
    return 0;
}
/* Are all items of this list literal numbers, texts, true or false? */
static int all_constant(const Node *list) {
    for (int i = 0; i < list->element_count; i++) {
        const Node *item = list->elements[i];
        if (item->type == NODE_NEG && (item->left->type == NODE_INT_LIT || item->left->type == NODE_FLOAT_LIT)) continue;
        if (item->type != NODE_INT_LIT && item->type != NODE_FLOAT_LIT && item->type != NODE_BOOL_LIT && item->type != NODE_STRING_LIT) return 0;
    }
    return 1;
}
static int simple_value(Node *n) {
    return n->type == NODE_INT_LIT || n->type == NODE_FLOAT_LIT || n->type == NODE_BOOL_LIT ||
           n->type == NODE_STRING_LIT || n->type == NODE_VAR;
}
/* The plain call for __glow_callv node n, or NULL to leave it as it is.
   *flag gets the guard's variable. */
static Node *resolve_named_call(Node *n, const char **flag) {
    if (n->call_arg_count < 2) return NULL;
    Node *callee = n->call_args[0], *kn = n->call_args[1];
    if (!callee || !kn || kn->type != NODE_STRING_LIT || !kn->name) return NULL;
    const char *key = NULL;
    int is_method = 0;
    if (callee->type == NODE_VAR && callee->name) {
        const char *name = callee->name;
        if (get_local_reg(name) != -1 || is_outer_local(name) || glow_name_reassigned(name)) return NULL;
        key = name;
    } else if (callee->type == NODE_INDEX && callee->name && callee->left && !callee->right) {
        /* o.m(...): not super.m (see __glow_super_bind), and not a member of
           a built-in module (fs.remove, os.exit). */
        if (callee->left->type == NODE_VAR && callee->left->name && strcmp(callee->left->name, "super") == 0) return NULL;
        /* A list's sort, a string's split...: they take no name = value
           arguments, and o may be a list or a string. */
        if (glow_is_builtin_method_name(callee->name)) return NULL;
        for (int g = 0; g < glow_vm->globals.count; g++) {
            Value gv = glow_vm->globals.values[g];
            if (GET_TYPE(gv) == VAL_DICT && dict_get_idx(AS_DICT(gv), callee->name) >= 0) return NULL;
        }
        key = keyed(".", callee->name);
        is_method = 1;
    } else return NULL;
    NamedDef *d = NULL;
    GlowCompiled *c = &glow_vm->compiled;
    for (int i = c->unit_start; i < c->def_count; i++)
        if (strcmp(c->defs[i].name, key) == 0) { d = &c->defs[i]; break; }
    if (!d && !is_method) {
        const char *ck = keyed("class ", key);
        for (int i = c->unit_start; i < c->def_count; i++)
            if (strcmp(c->defs[i].name, ck) == 0) { d = &c->defs[i]; break; }
    }
    if (!d) return NULL;
    int pc = d->def->func_param_count;
    char **ps = d->def->func_params;
    if (pc > 250 || (pc > 0 && !ps)) return NULL;
    Node *slot[256] = { 0 };
    int top = 0, used = 0, last = -1, in_order = 1, simple = 1, a = 2;
    for (const char *c = kn->name; *c; c++) {
        if (*c == 'p') {
            if (a >= n->call_arg_count || top >= pc) return NULL;
            Node *v = n->call_args[a++];
            if (holds_code(v)) return NULL;
            slot[top++] = v;
            if (top > used) used = top;
            continue;
        }
        if (*c != 'k' || a + 1 >= n->call_arg_count) return NULL;   /* ...spread, **dict */
        Node *nm = n->call_args[a], *v = n->call_args[a + 1];
        a += 2;
        if (!nm || nm->type != NODE_STRING_LIT || !nm->name || holds_code(v)) return NULL;
        int idx = -1;
        for (int j = 0; j < pc; j++) if (ps[j] && strcmp(ps[j], nm->name) == 0) { idx = j; break; }
        if (idx < 0 || slot[idx]) return NULL;
        slot[idx] = v;
        if (idx < last) in_order = 0;
        last = idx;
        if (!simple_value(v)) simple = 0;
        if (idx + 1 > used) used = idx + 1;
    }
    if (a != n->call_arg_count) return NULL;
    /* The values run in the order written: reordering them is only safe when
       the names already follow the parameters, or the values are plain. */
    if (!in_order && !simple) return NULL;
    Node **args = arena_alloc(sizeof(Node*) * (size_t)(used ? used : 1));
    for (int i = 0; i < used; i++) args[i] = slot[i] ? slot[i] : newVarNode(intern_string("none"));
    Node *cv = callee;
    if (!is_method) {
        cv = newVarNode(callee->name);
        cv->line = callee->line ? callee->line : n->line;
    }
    Node *call = newCallExprNode(cv, args, used);
    call->line = n->line;
    *flag = d->flag;
    return call;
}

static void compile_stmt(Node *n) {
    if (!n) return;
    compiling_line = n->line;
    if (too_deep(n)) { emit_too_deep(); return; }
    int binds_name = n->name && (n->type == NODE_LET || n->type == NODE_ASSIGN ||
        n->type == NODE_COMPOUND_ADD || n->type == NODE_COMPOUND_SUB || n->type == NODE_COMPOUND_MUL ||
        n->type == NODE_COMPOUND_DIV || n->type == NODE_COMPOUND_MOD ||
        n->type == NODE_FOR_EACH || n->type == NODE_FOR_RANGE);
    if (compiling_func && n->name) {
        if (n->type == NODE_LET) {
            if (get_local_reg(n->name) == -1) {
                func_add_local(compiling_func, n->name);
            }
        } else if (binds_name) {
            /* Inside a function, assigning a name that is not already a
               declared global creates a local (like Python). Before this used
               global_get_slot(), which creates the slot it looks up, so every
               such assignment silently wrote a global: recursive functions
               clobbered each other's variables and threads raced on them. */
            if (get_local_reg(n->name) == -1 && !global_is_declared(n->name) && !is_outer_local(n->name)) {
                func_add_local(compiling_func, n->name);
            }
        }
    } else if (binds_name) {
        global_mark_declared(global_get_slot(n->name));
    }

    switch (n->type) {
        case NODE_SEQ: {
            /* A body of N statements is a chain of N-1 SEQ nodes leaning
               left. Recursing down it used a C stack frame per statement, so
               a script of about 1,750 lines overflowed the stack and
               crashed; walk it with a loop instead. */
            int cap = 64, cnt = 0;
            Node **rights = malloc(sizeof(Node*) * cap);
            Node *cur = n;
            while (cur && cur->type == NODE_SEQ) {
                if (cnt == cap) { cap *= 2; rights = glow_must(realloc(rights, sizeof(Node*) * cap)); }
                rights[cnt++] = cur->right;
                cur = cur->left;
            }
            compile_stmt(cur);
            while (cnt > 0) compile_stmt(rights[--cnt]);
            free(rights);
            break;
        }
        case NODE_ASSIGN: {
            int src = compile_expr(n->left, -1);
            if (src == -1) src = 0; // Fallback for invalid expression
            emit_store_name(n->name, src, OP_STORE_VAR);
            break;
        }
        case NODE_COMPOUND_ADD:
        case NODE_COMPOUND_SUB:
        case NODE_COMPOUND_MUL:
        case NODE_COMPOUND_DIV:
        case NODE_COMPOUND_MOD: {
            OpCode op;
            switch(n->type) {
                case NODE_COMPOUND_ADD: op = OP_ADD; break;
                case NODE_COMPOUND_SUB: op = OP_SUB; break;
                case NODE_COMPOUND_MUL: op = OP_MUL; break;
                case NODE_COMPOUND_DIV: op = OP_DIV; break;
                case NODE_COMPOUND_MOD: op = OP_MOD; break;
                default: op = OP_ADD; break;
            }
            int src = compile_expr(n->left, -1);
            if (src == -1) src = 0;
            int dst = get_local_reg(n->name);
            if (dst != -1 && !name_type(n->name)) {
                bc_emit_reg(compiling_bc, op, dst, dst, src);
            } else {
                int val_reg = dst;
                if (dst == -1) {
                    val_reg = next_free_reg++;
                    int idx = bc_emit(compiling_bc, OP_LOAD_VAR, global_get_slot(n->name), 0);
                    compiling_bc->code[idx].r0 = val_reg;
                }
                int res_reg = next_free_reg++;
                bc_emit_reg(compiling_bc, op, res_reg, val_reg, src);
                emit_store_name(n->name, res_reg, OP_STORE_VAR);
            }
            break;
        }
        case NODE_LET: {
            if (compiling_func) {
                if (get_local_reg(n->name) == -1) {
                    func_add_local(compiling_func, n->name);
                }
            }
            int src = compile_expr(n->left, -1);
            if (src == -1) src = 0;
            /* A let declares the variable's type (none without one) from
               here on in the source. */
            unsigned char *t = local_type_of(compiling_func, n->name);
            if (t) *t = (unsigned char)n->decl_type;
            else global_declare_type(global_get_slot(n->name), n->decl_type);
            emit_store_name(n->name, src, OP_STORE_LET);
            break;
        }
        case NODE_IF: {
            int cond = compile_expr(n->left, -1);
            int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
            compiling_bc->code[jf].r0 = cond;
            compile_stmt(n->right);
            int j = bc_emit(compiling_bc, OP_JUMP, 0, 0);
            compiling_bc->code[jf].arg = compiling_bc->count;
            if (n->third) compile_stmt(n->third);
            compiling_bc->code[j].arg = compiling_bc->count;
            break;
        }
        case NODE_WHILE: {
            int start = compiling_bc->count;

            if (loop_stack_ptr >= MAX_LOOP_DEPTH) { fprintf(stderr, "Loop nesting too deep\n"); exit(1); }
            LoopScope *loop = &loop_stack[loop_stack_ptr++];
            loop->start_pc = start;
            loop->end_patch_count = 0;
            loop->skip_patch_count = 0;

            int cond = compile_expr(n->left, -1);
            int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
            compiling_bc->code[jf].r0 = cond;
            compile_stmt(n->right);
            bc_emit(compiling_bc, OP_JUMP, start, 0);
            compiling_bc->code[jf].arg = compiling_bc->count;

            // Backpatch breaks
            for (int i = 0; i < loop->end_patch_count; i++) {
                compiling_bc->code[loop->end_patches[i]].arg = compiling_bc->count;
            }
            // Backpatch skips to start of loop condition check
            for (int i = 0; i < loop->skip_patch_count; i++) {
                compiling_bc->code[loop->skip_patches[i]].arg = start;
            }
            loop_stack_ptr--;
            break;
        }
        case NODE_UNTIL: {
            int start = compiling_bc->count;

            if (loop_stack_ptr >= MAX_LOOP_DEPTH) { fprintf(stderr, "Loop nesting too deep\n"); exit(1); }
            LoopScope *loop = &loop_stack[loop_stack_ptr++];
            loop->start_pc = start;
            loop->end_patch_count = 0;
            loop->skip_patch_count = 0;

            int cond = compile_expr(n->left, -1);
            int jt = bc_emit(compiling_bc, OP_JUMP_IF_TRUE, 0, 0);
            compiling_bc->code[jt].r0 = cond;
            compile_stmt(n->right);
            bc_emit(compiling_bc, OP_JUMP, start, 0);
            compiling_bc->code[jt].arg = compiling_bc->count;

            // Backpatch breaks
            for (int i = 0; i < loop->end_patch_count; i++) {
                compiling_bc->code[loop->end_patches[i]].arg = compiling_bc->count;
            }
            // Backpatch skips to start of loop condition check
            for (int i = 0; i < loop->skip_patch_count; i++) {
                compiling_bc->code[loop->skip_patches[i]].arg = start;
            }
            loop_stack_ptr--;
            break;
        }
        case NODE_REPEAT: {
            int do_unroll = 0;
            int unroll_limit = 0;
            if (n->left && n->left->type == NODE_INT_LIT) {
                unroll_limit = (int)AS_INT(n->left->value);
                if (unroll_limit > 0 && unroll_limit <= 16) {
                    do_unroll = 1;
                }
            }

            if (do_unroll) {
                if (loop_stack_ptr >= MAX_LOOP_DEPTH) { fprintf(stderr, "Loop nesting too deep\n"); exit(1); }
                LoopScope *loop = &loop_stack[loop_stack_ptr++];
                loop->start_pc = -1; // skip jumps handled per-iteration
                loop->end_patch_count = 0;
                loop->skip_patch_count = 0;

                /* Each copy reuses the same temporary registers, as an
                   iteration of a real loop does; fresh ones per copy kept
                   every copy's values alive until the function returned. */
                int base = next_free_reg;
                for (int i=0; i<unroll_limit; i++) {
                    next_free_reg = reg_restore(base);
                    compile_stmt(n->right);
                    // Next iteration starts here; patch all skips in this iteration
                    for (int s=0; s<loop->skip_patch_count; s++) {
                        compiling_bc->code[loop->skip_patches[s]].arg = compiling_bc->count;
                    }
                    loop->skip_patch_count = 0; // reset for next iteration
                }

                // End of loop; patch all breaks
                for (int i = 0; i < loop->end_patch_count; i++) {
                    compiling_bc->code[loop->end_patches[i]].arg = compiling_bc->count;
                }
                loop_stack_ptr--;
            } else {
                int limit_reg = compile_expr(n->left, -1);
                int counter_reg = next_free_reg++;
                int idx = bc_emit(compiling_bc, OP_CONST_INT, 0, 0);
                compiling_bc->code[idx].r0 = counter_reg;

                int loop_start = compiling_bc->count;

                if (loop_stack_ptr >= MAX_LOOP_DEPTH) { fprintf(stderr, "Loop nesting too deep\n"); exit(1); }
                LoopScope *loop = &loop_stack[loop_stack_ptr++];
                loop->start_pc = -1; // skip jumps to loop increment
                loop->end_patch_count = 0;
                loop->skip_patch_count = 0;

                int cond_reg = next_free_reg++;
                bc_emit_reg(compiling_bc, OP_LT, cond_reg, counter_reg, limit_reg);
                int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
                compiling_bc->code[jf].r0 = cond_reg;

                compile_stmt(n->right);

                // Increment phase PC
                int incr_start = compiling_bc->count;
                for (int i = 0; i < loop->skip_patch_count; i++) {
                    compiling_bc->code[loop->skip_patches[i]].arg = incr_start;
                }

                int one_reg = next_free_reg++;
                idx = bc_emit(compiling_bc, OP_CONST_INT, 1, 0);
                compiling_bc->code[idx].r0 = one_reg;
                bc_emit_reg(compiling_bc, OP_ADD, counter_reg, counter_reg, one_reg);

                bc_emit(compiling_bc, OP_JUMP, loop_start, 0);
                compiling_bc->code[jf].arg = compiling_bc->count;

                // Backpatch breaks
                for (int i = 0; i < loop->end_patch_count; i++) {
                    compiling_bc->code[loop->end_patches[i]].arg = compiling_bc->count;
                }
                loop_stack_ptr--;
            }
            break;
        }
        case NODE_FOR_RANGE: {
            if (compiling_func && get_local_reg(n->name) == -1) {
                func_add_local(compiling_func, n->name);
            }
            int var_reg = get_local_reg(n->name);

            int do_unroll = 0;
            int start_lit = 0, end_lit = 0;
            if (n->left && n->left->type == NODE_INT_LIT && n->right && n->right->type == NODE_INT_LIT) {
                start_lit = (int)AS_INT(n->left->value);
                end_lit = (int)AS_INT(n->right->value);
                if (end_lit >= start_lit && (end_lit - start_lit + 1) <= 16) {
                    do_unroll = 1;
                }
            }

            if (do_unroll) {
                if (loop_stack_ptr >= MAX_LOOP_DEPTH) { fprintf(stderr, "Loop nesting too deep\n"); exit(1); }
                LoopScope *loop = &loop_stack[loop_stack_ptr++];
                loop->start_pc = -1;
                loop->end_patch_count = 0;
                loop->skip_patch_count = 0;

                int base = next_free_reg;   /* reused by every copy: see NODE_REPEAT */
                for (int i = start_lit; i <= end_lit; i++) {
                    next_free_reg = reg_restore(base);
                    int i_val = bc_emit(compiling_bc, OP_CONST_INT, i, 0);
                    int val_reg = next_free_reg++;
                    compiling_bc->code[i_val].r0 = val_reg;

                    emit_store_name(n->name, val_reg, OP_STORE_VAR);

                    compile_stmt(n->third);

                    for (int s = 0; s < loop->skip_patch_count; s++) {
                        compiling_bc->code[loop->skip_patches[s]].arg = compiling_bc->count;
                    }
                    loop->skip_patch_count = 0;
                }

                for (int i = 0; i < loop->end_patch_count; i++) {
                    compiling_bc->code[loop->end_patches[i]].arg = compiling_bc->count;
                }
                loop_stack_ptr--;
            } else {
                int start_val = compile_expr(n->left, -1);
                int end_val = compile_expr(n->right, -1);
                /* Only the start is checked: adding 1 keeps its type. */
                emit_store_name(n->name, start_val, OP_STORE_VAR);
                int loop_start = compiling_bc->count;

                if (loop_stack_ptr >= MAX_LOOP_DEPTH) { fprintf(stderr, "Loop nesting too deep\n"); exit(1); }
                LoopScope *loop = &loop_stack[loop_stack_ptr++];
                loop->start_pc = -1; // skip jumps to loop increment
                loop->end_patch_count = 0;
                loop->skip_patch_count = 0;

                int i_reg = var_reg != -1 ? var_reg : next_free_reg++;
                if (var_reg == -1) {
                    int slot = global_get_slot(n->name);
                    int idx = bc_emit(compiling_bc, OP_LOAD_VAR, slot, 0);
                    compiling_bc->code[idx].r0 = i_reg;
                }
                int cond_reg = next_free_reg++;
                bc_emit_reg(compiling_bc, OP_LTE, cond_reg, i_reg, end_val);
                int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
                compiling_bc->code[jf].r0 = cond_reg;
                compile_stmt(n->third);

                // Increment phase PC
                int incr_start = compiling_bc->count;
                for (int i = 0; i < loop->skip_patch_count; i++) {
                    compiling_bc->code[loop->skip_patches[i]].arg = incr_start;
                }

                if (var_reg == -1) {
                    int slot = global_get_slot(n->name);
                    int idx = bc_emit(compiling_bc, OP_LOAD_VAR, slot, 0);
                    compiling_bc->code[idx].r0 = i_reg;
                }
                int one_reg = next_free_reg++;
                int idx = bc_emit(compiling_bc, OP_CONST_INT, 1, 0);
                compiling_bc->code[idx].r0 = one_reg;
                bc_emit_reg(compiling_bc, OP_ADD, i_reg, i_reg, one_reg);
                if (var_reg == -1) {
                    int slot = global_get_slot(n->name);
                    int idx2 = bc_emit(compiling_bc, OP_STORE_VAR, slot, 0);
                    compiling_bc->code[idx2].r0 = i_reg;
                }
                bc_emit(compiling_bc, OP_JUMP, loop_start, 0);
                compiling_bc->code[jf].arg = compiling_bc->count;

                // Backpatch breaks
                for (int i = 0; i < loop->end_patch_count; i++) {
                    compiling_bc->code[loop->end_patches[i]].arg = compiling_bc->count;
                }
                loop_stack_ptr--;
            }
            break;
        }
        case NODE_FOR_EACH: {
            unsigned char counts;
            int coll_reg = compile_walked(n->left, n->second_name != NULL, &counts);

            // 1. Ensure loop variable is local and get its register
            if (compiling_func && get_local_reg(n->name) == -1) {
                func_add_local(compiling_func, n->name);
                next_free_reg++;
            }
            int var_reg = get_local_reg(n->name);
            /* `for each a, b in x`: a second loop variable. */
            int var2_reg = -1;
            if (n->second_name) {
                if (compiling_func && get_local_reg(n->second_name) == -1) {
                    func_add_local(compiling_func, n->second_name);
                    next_free_reg++;
                }
                var2_reg = get_local_reg(n->second_name);
            }

            // 2. Allocate internal iterator state register
            int iter_reg = next_free_reg++;

            bc_emit_reg(compiling_bc, OP_ITER_START, iter_reg, coll_reg, 0);
            int loop_start = compiling_bc->count;

            if (loop_stack_ptr >= MAX_LOOP_DEPTH) { fprintf(stderr, "Loop nesting too deep\n"); exit(1); }
            LoopScope *loop = &loop_stack[loop_stack_ptr++];
            loop->start_pc = loop_start;
            loop->end_patch_count = 0;
            loop->skip_patch_count = 0;

            // 3. Directly load the next value into the loop variable's register
            /* A global or typed variable gets each item through a register
               of its own. */
            int val_reg = var_reg != -1 && !name_type(n->name) ? var_reg : next_free_reg++;
            int val2_reg = !n->second_name ? 0 : var2_reg != -1 && !name_type(n->second_name) ? var2_reg : next_free_reg++;
            int jf_idx;
            if (counts == ITER_NUMBERED) {
                jf_idx = bc_emit_reg(compiling_bc, OP_ITER_NEXT, val2_reg, iter_reg, 0);
                bc_emit_reg(compiling_bc, OP_ITER_INDEX, val_reg, iter_reg, 0);
            } else {
                jf_idx = bc_emit_reg(compiling_bc, n->second_name ? OP_ITER_NEXT2 : OP_ITER_NEXT, val_reg, iter_reg, val2_reg);
            }
            compiling_bc->code[jf_idx].type = n->second_name ? ITER_NUMBERED : counts;

            if (val_reg != var_reg) emit_store_name(n->name, val_reg, OP_STORE_VAR);
            if (n->second_name && val2_reg != var2_reg) emit_store_name(n->second_name, val2_reg, OP_STORE_VAR);

            compile_stmt(n->right);
            bc_emit(compiling_bc, OP_JUMP, loop_start, 0);
            compiling_bc->code[jf_idx].arg = compiling_bc->count;

            // Backpatch breaks
            for (int i = 0; i < loop->end_patch_count; i++) {
                compiling_bc->code[loop->end_patches[i]].arg = compiling_bc->count;
            }
            // Backpatch skips to loop iteration head
            for (int i = 0; i < loop->skip_patch_count; i++) {
                compiling_bc->code[loop->skip_patches[i]].arg = loop_start;
            }
            loop_stack_ptr--;
            break;
        }
        case NODE_DECORATED: {
            /* A method of a class or a trait (a trait's methods, the
               forwarding one included, are copied into each class that
               uses it; the decorators run once, when the trait is made). */
            if ((last_compiling_class && compiling_class_name) || (last_compiling_trait && compiling_trait_name)) {
                compile_stmt(lower_method_decorators(n));
                break;
            }
            compile_stmt(n->left);
            break;
        }
        case NODE_YIELD: {
            /* Outside a generator's body (a yield at the top of a program)
               OP_YIELD raises when it runs. */
            int r = compile_expr(n->left ? n->left : newVarNode(intern_string("none")), -1);
            int idx = bc_emit(compiling_bc, OP_YIELD, 0, 0);
            compiling_bc->code[idx].r0 = r;
            break;
        }
        case NODE_RETURN: {
            int r = compile_expr(n->left, -1);
            try_unwind(0);
            emit_return(r);
            break;
        }
        case NODE_CHECK_TYPE: {
            /* A typed parameter, checked after its default is applied; it
               keeps its type for later assignments. */
            int r = get_local_reg(n->name);
            if (r >= 0) emit_type_check(r, n->decl_type, n->second_name);
            unsigned char *t = local_type_of(compiling_func, n->name);
            if (t) *t = (unsigned char)n->decl_type;
            break;
        }
        case NODE_FUNC_DEF: {
            /* Only functions written directly in a class/trait body are
               methods; a function nested inside a method body is an ordinary
               function (it used to become Class::name with a `self` slot, so
               calling or spawning it by name found nothing). */
            int is_method = (last_compiling_class || last_compiling_trait) ? 1 : 0;
            const char *func_name = n->name;
            if (compiling_class_name) {
                char buf[512];
                snprintf(buf, sizeof(buf), "%s::%s", compiling_class_name, n->name);
                func_name = intern_string(buf);
            } else if (compiling_trait_name) {
                char buf[512];
                snprintf(buf, sizeof(buf), "%s::%s", compiling_trait_name, n->name);
                func_name = intern_string(buf);
            } else if (compiling_func && !is_method) {
                func_name = nested_func_name(compiling_func, n->name);
            }
            FuncEntry *fe = func_table_add(func_name);
            fe->nested = compiling_func && !is_method ? n->name : NULL;
            if (!is_method) named_def_compiled(func_name, n);
            else if (n->name) {
                named_def_compiled(keyed(".", n->name), n);
                note_method_compiled(intern_string(n->name));
            }
            func_retire_code(fe);
            if (fe->local_names) free(fe->local_names);
            if (fe->local_regs) free(fe->local_regs);
            free(fe->local_types);
            fe->local_names = NULL; fe->local_regs = NULL; fe->local_types = NULL;
            fe->local_count = 0; fe->local_capacity = 0; fe->reg_floor = 0;

            int is_generator = contains_yield(n->left);
            if (is_generator) n->left = make_generator(n, func_name);
            fe->param_count = n->func_param_count; fe->params = n->func_params; fe->body = bc_new(fe);
            fe->rest_param = n->has_rest;
            Bytecode *p = compiling_bc; compiling_bc = fe->body;
            FuncEntry *pf = compiling_func; compiling_func = fe;
            fe->body->captures = pf && !is_method;
            push_outer(is_method ? NULL : pf);
            int old_free = next_free_reg;
            next_free_reg = 0; /* self and parameters occupy registers 0..n-1 */

            if (is_method) {
                func_add_local(fe, "self");
            }
            for (int i=0; i<fe->param_count; i++) {
                func_add_local(fe, n->func_params[i]);
            }
            fe->body->preserved_locals = fe->local_count;
            hoist_locals(fe, n->left);

            next_free_reg = fe->local_count;
            int saved_peak = reg_peak; reg_peak = next_free_reg;
            const char *saved_class_name = compiling_class_name, *saved_trait_name = compiling_trait_name;
            Class *saved_class = last_compiling_class; Trait *saved_trait = last_compiling_trait;
            compiling_class_name = NULL; compiling_trait_name = NULL;
            last_compiling_class = NULL; last_compiling_trait = NULL;
            const char *saved_method_parent = method_parent_name;
            int saved_in_method = in_method_body;
            int saved_try_depth = try_depth;
            try_depth = 0;   /* a return here does not run the caller's finally */
            /* Only a class method's own body may use super; a function nested
               in it is an ordinary function without self. */
            in_method_body = is_method && saved_class != NULL;
            method_parent_name = in_method_body ? compiling_parent_name : NULL;
            GlowType saved_return_type; const char *saved_return_what;
            enter_return_type(n, n->name, &saved_return_type, &saved_return_what);
            if (!is_method && !pf && !is_generator) emit_c_body(n, func_name);
            compile_stmt(n->left);
            method_parent_name = saved_method_parent;
            in_method_body = saved_in_method;
            try_depth = saved_try_depth;
            compiling_class_name = saved_class_name; compiling_trait_name = saved_trait_name;
            last_compiling_class = saved_class; last_compiling_trait = saved_trait;
            emit_implicit_return();
            compiling_return_type = saved_return_type; compiling_return_what = saved_return_what;
            note_reg_peak();
            fe->body->local_count = reg_peak > fe->reg_floor ? reg_peak : fe->reg_floor;
            optimize_bytecode(compiling_bc);
            analyze_escapes(compiling_bc);
            compiling_bc = p; compiling_func = pf; next_free_reg = old_free; reg_peak = saved_peak;
            pop_outer();
            if (is_method || !pf) bc_emit(compiling_bc, is_method ? OP_METHOD_DEF : OP_FUNC_DEF, 0, (intptr_t)func_name);
            /* A function defined inside another function is a closure, like a
               lambda: it sees the enclosing function's variables as they are
               when the definition runs, and the enclosing code calls it
               through the local of the same name. */
            if (pf && !is_method) {
                int lreg = get_local_reg(n->name);
                if (lreg != -1) {
                    int li = bc_emit(compiling_bc, OP_LAMBDA, 0, (intptr_t)func_name);
                    compiling_bc->code[li].r0 = lreg;
                    int run = get_local_reg("");
                    if (run == -1) fe->nested = NULL;   /* in a block hoist_locals does not enter */
                    else compiling_bc->code[li].r1 = run;
                    fe->nested_at = li;
                    compiling_bc->code[li].cache[0].key = pf;
                }
            }
            break;
        }
        case NODE_SHOW: {
            int start_reg = next_free_reg;
            next_free_reg += n->print_count;
            for (int i=0; i<n->print_count; i++) {
                compile_expr(n->print_items[i], start_reg + i);
            }
            int idx = bc_emit(compiling_bc, OP_SHOW, n->print_count, 0);
            compiling_bc->code[idx].r0 = start_reg;
            break;
        }
        case NODE_WRITE: {
            int start_reg = next_free_reg;
            next_free_reg += n->print_count;
            for (int i=0; i<n->print_count; i++) {
                compile_expr(n->print_items[i], start_reg + i);
            }
            int idx = bc_emit(compiling_bc, OP_WRITE, n->print_count, 0);
            compiling_bc->code[idx].r0 = start_reg;
            break;
        }
        case NODE_EXPR_STMT: compile_expr(n->left, -1); break;
        case NODE_STOP: {
            try_unwind(try_loop_floor());
            int idx = bc_emit(compiling_bc, OP_STOP, -1, 0);
            if (loop_stack_ptr > 0) {
                LoopScope *loop = &loop_stack[loop_stack_ptr - 1];
                if (loop->end_patch_count < 256) {
                    loop->end_patches[loop->end_patch_count++] = idx;
                } else {
                    fprintf(stderr, "Too many breaks in loop\n");
                    exit(1);
                }
            }
            break;
        }
        case NODE_SKIP: {
            try_unwind(try_loop_floor());
            int idx = bc_emit(compiling_bc, OP_SKIP, -1, 0);   /* -1 until patched: 0 is a real target */
            if (loop_stack_ptr > 0) {
                LoopScope *loop = &loop_stack[loop_stack_ptr - 1];
                if (loop->skip_patch_count < 256) {
                    loop->skip_patches[loop->skip_patch_count++] = idx;
                } else {
                    fprintf(stderr, "Too many continues in loop\n");
                    exit(1);
                }
            }
            break;
        }
        case NODE_CLASS: {
            if (n->name) named_def_compiled(keyed("class ", n->name), class_own_init(n));
            const char *old_class = compiling_class_name;
            const char *old_parent = compiling_parent_name;
            compiling_class_name = n->name;
            compiling_parent_name = n->parent_name;
            Class *pc = last_compiling_class; last_compiling_class = (Class*)1;
            int parent_reg = -1;
            if (n->parent_name) {
                parent_reg = next_free_reg++;
                int slot = global_get_slot(n->parent_name);
                int idx = bc_emit(compiling_bc, OP_LOAD_VAR, slot, 0);
                compiling_bc->code[idx].r0 = parent_reg;
            }
            int class_idx = bc_emit(compiling_bc, OP_CLASS_DEF, n->parent_name ? 1 : 0, (intptr_t)n->name);
            /* OP_CLASS_DEF reads the parent from r1. It used to be left at 0,
               so `extends` took whatever register 0 held: usually no parent at
               all, and a crash when it held some other object. */
            if (parent_reg >= 0) compiling_bc->code[class_idx].r1 = parent_reg;
            compile_stmt(n->left);
            last_compiling_class = pc;
            compiling_class_name = old_class;
            compiling_parent_name = old_parent;
            break;
        }
        case NODE_TRAIT: {
            const char *old_trait = compiling_trait_name;
            compiling_trait_name = n->name;
            Trait *pt = last_compiling_trait; last_compiling_trait = (Trait*)1;
            bc_emit(compiling_bc, OP_TRAIT_DEF, 0, (intptr_t)n->name);
            compile_stmt(n->left);
            last_compiling_trait = pt;
            compiling_trait_name = old_trait;
            break;
        }
        case NODE_USE_TRAIT: bc_emit(compiling_bc, OP_USE_TRAIT, 0, (intptr_t)n->name); break;
        case NODE_TRY_CATCH: {
            /* An error that only passes through (a finally runs, then it goes
               on) is raised again from where it happened: the handler notes
               that place first (__glow_caught, before F, which may catch
               errors of its own) and __glow_rethrow puts it back, so the
               report names the failing line, not the finally block. */
            #define TRY_NOTE_PLACE(reg) do { \
                Node *_c = node_new(NODE_CALL); _c->name = intern_string("__glow_caught"); _c->line = n->line; \
                compile_expr(_c, (reg)); } while (0)
            #define TRY_RAISE_AGAIN(exc, where) do { \
                Node **_a = arena_alloc(sizeof(Node*) * 2); \
                _a[0] = node_new(NODE_REG); _a[0]->reg = (exc); _a[1] = node_new(NODE_REG); _a[1]->reg = (where); \
                Node *_c = node_new(NODE_CALL); _c->name = intern_string("__glow_rethrow"); \
                _c->call_args = _a; _c->call_arg_count = 2; _c->line = n->line; \
                compile_expr(_c, -1); \
                int _t = bc_emit(compiling_bc, OP_THROW, 0, 0); compiling_bc->code[_t].r0 = (exc); } while (0)
            /* The VM delivers the caught exception into a dedicated register
               (it used to overwrite register 0, i.e. `self` in methods or the
               first local in functions).

               Layout (F = the finally block, when there is one):
                   body; NOP; F; JUMP end
               h1: [catch: bind e; catch body; NOP; F; JUMP end
               h2:  F; THROW e2]           (an error in the catch body)
                   [no catch: F; THROW e]  (the error goes on after F)
               end: */
            if (next_free_reg < (compiling_func ? compiling_func->reg_floor : 0)) next_free_reg = compiling_func->reg_floor;
            Node *fin = n->third;
            int exc_reg = next_free_reg++;
            int start_pc = compiling_bc->count;
            try_push(fin);
            compile_stmt(n->left);
            int body_end = bc_emit(compiling_bc, OP_NOP, 0, 0);
            TryCtx body_ctx = try_stack[--try_depth];
            if (fin) compile_stmt(fin);
            int jumps[2]; int njumps = 0;
            jumps[njumps++] = bc_emit(compiling_bc, OP_JUMP, 0, 0);
            int h1 = compiling_bc->count;
            /* A catch always names its variable; its body may be empty (only
               a comment), so test the name, not the body. */
            if (n->name) {
                {
                    int var_reg = get_local_reg(n->name);
                    if (compiling_func && var_reg == -1 && !global_is_declared(n->name)) {
                        func_add_local(compiling_func, n->name);
                        var_reg = get_local_reg(n->name);
                    }
                    if (var_reg == -1 && !compiling_func) global_mark_declared(global_get_slot(n->name));
                    emit_store_name(n->name, exc_reg, OP_STORE_VAR);
                }
                /* In a generator's body, close() raises a signal at the
                   paused yield so finally blocks run; a catch passes it on
                   (Python's except Exception does not take GeneratorExit). */
                Node *catch_body = n->right;
                if (compiling_bc->is_generator) {
                    Node **ca = arena_alloc(sizeof(Node*));
                    ca[0] = node_new(NODE_REG); ca[0]->reg = exc_reg;
                    Node *is_exit = node_new(NODE_CALL);
                    is_exit->name = intern_string("__glow_gen_closing");
                    is_exit->call_args = ca; is_exit->call_arg_count = 1; is_exit->line = n->line;
                    Node *again = node_new(NODE_THROW);
                    again->left = node_new(NODE_REG); again->left->reg = exc_reg; again->line = n->line;
                    catch_body = newSeqNode(newIfNode(is_exit, again, NULL), catch_body);
                }
                if (fin) {
                    int exc2 = next_free_reg++;
                    int c_start = compiling_bc->count;
                    try_push(fin);
                    compile_stmt(catch_body);
                    int c_end = bc_emit(compiling_bc, OP_NOP, 0, 0);
                    TryCtx catch_ctx = try_stack[--try_depth];
                    compile_stmt(fin);
                    jumps[njumps++] = bc_emit(compiling_bc, OP_JUMP, 0, 0);
                    int h2 = compiling_bc->count;
                    int where2 = next_free_reg++;
                    TRY_NOTE_PLACE(where2);
                    compile_stmt(fin);
                    TRY_RAISE_AGAIN(exc2, where2);
                    try_add_ranges(&catch_ctx, c_start, c_end + 1, h2, exc2);
                } else {
                    compile_stmt(catch_body);
                }
            } else {
                /* try / finally without catch: run F, then the error goes on. */
                int where = next_free_reg++;
                TRY_NOTE_PLACE(where);
                compile_stmt(fin);
                TRY_RAISE_AGAIN(exc_reg, where);
            }
            #undef TRY_NOTE_PLACE
            #undef TRY_RAISE_AGAIN
            for (int k = 0; k < njumps; k++) compiling_bc->code[jumps[k]].arg = compiling_bc->count;
            try_add_ranges(&body_ctx, start_pc, body_end + 1, h1, exc_reg);
            break;
        }
        case NODE_THROW: { int r = compile_expr(n->left, -1); int idx = bc_emit(compiling_bc, OP_THROW, 0, 0); compiling_bc->code[idx].r0 = r; break; }
        case NODE_SPAWN: {
             Node *call = n->left; int ac = call->call_arg_count;
             int base = next_free_reg;
             next_free_reg += ac + 1;
             for (int i=0; i<ac; i++) compile_expr(call->call_args[i], base + i);
             int callee_reg = base + ac;
             if (call->type == NODE_CALL) {
                 int slot = global_get_slot(call->name);
                 int idx = bc_emit(compiling_bc, OP_LOAD_VAR, slot, 0);
                 compiling_bc->code[idx].r0 = callee_reg;
             } else {
                 compile_expr(call->left, callee_reg);
             }
             const char *fn_name = (call->type == NODE_CALL && call->name) ? call->name : ((call->left && call->left->name) ? call->left->name : NULL);
             int idx = bc_emit(compiling_bc, OP_SPAWN, ac, (intptr_t)fn_name);
             compiling_bc->code[idx].r0 = callee_reg;
             compiling_bc->code[idx].r1 = base;
             break;
        }
        case NODE_IMPORT: {
            if (n->left) {   /* use "m.glow" with [...]: the list goes in r1 */
                int r = compile_expr(n->left, -1);
                compiling_line = n->line;
                int idx = bc_emit(compiling_bc, OP_USE_FILE, 1, (intptr_t)n->name);
                compiling_bc->code[idx].r1 = r;
            } else {
                bc_emit(compiling_bc, OP_USE_FILE, 0, (intptr_t)n->name);
            }
            break;
        }
        case NODE_WHENEVER: {
            // Refined edge-triggered semantic: spawn a background monitor
            const char *last_name = intern_string("_whenever_last");
            const char *curr_name = intern_string("_whenever_curr");

            Node *init_last = node_new(NODE_LET);
            init_last->name = last_name;
            init_last->left = newBoolNode(0);

            Node *get_curr = node_new(NODE_LET);
            get_curr->name = curr_name;
            get_curr->left = n->left;

            Node *not_last = node_new(NODE_NOT);
            not_last->left = newVarNode(last_name);
            Node *trigger_cond = node_new(NODE_AND);
            trigger_cond->left = newVarNode(curr_name);
            trigger_cond->right = not_last;

            Node *action = newIfNode(trigger_cond, n->right, NULL);
            Node *update_last = newAssignNode(last_name, newVarNode(curr_name));

            Node *sleep_call;
            if (reads_only_variables(n->left)) {
                Node **wait_args = arena_alloc(sizeof(Node*) * 2);
                wait_args[0] = trigger_cond;   /* the body ran */
                wait_args[1] = newVarNode(intern_string("len"));
                sleep_call = node_new(NODE_CALL);
                sleep_call->name = intern_string("__glow_whenever_wait");
                sleep_call->call_args = wait_args; sleep_call->call_arg_count = 2; sleep_call->line = n->line;
            } else {
                Node *os_var = newVarNode(intern_string("os"));
                Node *sleep_var = node_new(NODE_INDEX);
                sleep_var->left = os_var;
                sleep_var->name = intern_string("sleep");

                Node **sleep_args = malloc(sizeof(Node*));
                sleep_args[0] = newFloatNode(1.0); /* poll every millisecond */
                sleep_call = newCallExprNode(sleep_var, sleep_args, 1);
            }

            Node *loop_content = newSeqNode(get_curr, newSeqNode(action, newSeqNode(sleep_call, update_last)));
            Node *while_loop = newWhileNode(newBoolNode(1), loop_content);
            Node *lambda_body = newSeqNode(init_last, while_loop);

            char buf[64]; snprintf(buf, sizeof(buf), "whenever_%d", global_lambda_count++);
            Node *lambda = newFuncNode(intern_string(buf), 0, NULL, lambda_body);
            lambda->type = NODE_LAMBDA;

            Node *spawn_node = node_new(NODE_SPAWN);
            spawn_node->left = newCallExprNode(lambda, NULL, 0);

            compile_stmt(spawn_node);
            /* The monitor loops forever, so it must not keep the program
               alive: mark the spawn as a daemon thread (r2 = 1). */
            if (compiling_bc->count > 0 && compiling_bc->code[compiling_bc->count - 1].op == OP_SPAWN)
                compiling_bc->code[compiling_bc->count - 1].r2 = 1;
            break;
        }
        case NODE_UNPACK: {
            /* Every value is computed into a register of its own before any
               target is stored, so `a, b = b, a` swaps. Then each target is
               an ordinary assignment of its register (NODE_REG). */
            int count = n->element_count;
            int base = next_free_reg;
            int *regs = malloc(sizeof(int) * (count > 0 ? count : 1));
            if (n->call_arg_count) {
                for (int i = 0; i < count; i++) regs[i] = next_free_reg++;
                for (int i = 0; i < count; i++) compile_expr(n->call_args[i], regs[i]);
            } else {
                /* The value must be a list of that many items; then item i
                   goes to register i. */
                int list_reg = next_free_reg++;
                if (n->has_rest) {
                    /* __glow_unpack(value, count, i) gives the list its items
                       rearranged: item i is the list of the ones the other
                       names leave. */
                    Node **args = arena_alloc(sizeof(Node*) * 3);
                    args[0] = n->left;
                    args[1] = newIntNode(count);
                    args[2] = newIntNode(n->has_rest - 1);
                    args[1]->line = args[2]->line = n->line;
                    Node *call = node_new(NODE_CALL);
                    call->name = intern_string("__glow_unpack");
                    call->call_args = args; call->call_arg_count = 3; call->line = n->line;
                    compile_expr(call, list_reg);
                } else {
                    compile_expr(n->left, list_reg);
                    int c = bc_emit_reg(compiling_bc, OP_CHECK_UNPACK, list_reg, 0, 0);
                    compiling_bc->code[c].arg = count;
                    compiling_bc->code[c].line = n->line;
                }
                for (int i = 0; i < count; i++) regs[i] = next_free_reg++;
                for (int i = 0; i < count; i++) {
                    Node *ref = node_new(NODE_REG);
                    ref->reg = list_reg; ref->line = n->line;
                    Node *item = node_new(NODE_INDEX);
                    item->left = ref; item->right = newIntNode(i); item->line = n->line;
                    item->right->line = n->line;
                    compile_expr(item, regs[i]);
                }
            }
            note_reg_peak();
            for (int i = 0; i < count; i++) {
                Node *s = n->elements[i];
                Node *ph = s->type == NODE_INDEX_ASSIGN ? s->third : s->left;
                ph->reg = regs[i];
                compile_stmt(s);
            }
            free(regs);
            next_free_reg = reg_restore(base);
            break;
        }
        case NODE_ENUM: {
            /* enum Color: RED, GREEN = 5 end becomes a class Color whose
               objects have a name and a value and show as Color.RED, then
               Color = __glow_enum(Color, ["RED", "GREEN"], [none, 5]): a dict
               from each name to its member (none: the previous value + 1,
               starting at 0). */
            char code[1024];
            snprintf(code, sizeof code,
                "class %s:\n"
                "    func init(name, value):\n"
                "        self.name = name\n"
                "        self.value = value\n"
                "    end\n"
                "    func to_string():\n"
                "        return \"%s.\" + self.name\n"
                "    end\n"
                "end\n", n->name, n->name);
            Node *cls = parse_snippet(code);
            if (!cls) break;
            int line = n->line;
            compile_stmt(cls);
            int count = 0;
            for (Node *m = n->left; m; m = m->third) count++;
            Node **names = arena_alloc(sizeof(Node*) * (count > 0 ? count : 1));
            Node **vals = arena_alloc(sizeof(Node*) * (count > 0 ? count : 1));
            int i = 0;
            for (Node *m = n->left; m; m = m->third, i++) {
                names[i] = newStringNode(m->name);
                vals[i] = m->left ? m->left : newVarNode(intern_string("none"));
            }
            Node *nl = node_new(NODE_LIST_LITERAL); nl->elements = names; nl->element_count = count;
            Node *vl = node_new(NODE_LIST_LITERAL); vl->elements = vals; vl->element_count = count;
            Node **args = arena_alloc(sizeof(Node*) * 3);
            args[0] = newVarNode(n->name); args[1] = nl; args[2] = vl;
            Node *call = node_new(NODE_CALL);
            call->name = intern_string("__glow_enum");
            call->call_args = args; call->call_arg_count = 3;
            Node *assign = newAssignNode(n->name, call);
            call->line = nl->line = vl->line = args[0]->line = assign->line = line;
            compile_stmt(assign);
            break;
        }
        case NODE_COMPOUND_INDEX: {
            /* x.name op= v / x[i] op= v (see compound_assign in glowlang.y):
               x and i go into registers first, so each is worked out once;
               the store (third) then reads the old value through them. */
            int base = next_free_reg;
            int obj = next_free_reg++;
            compile_expr(n->left, obj);
            n->comp_expr->reg = obj;
            if (n->comp_filter) {
                int key = next_free_reg++;
                compile_expr(n->right, key);
                n->comp_filter->reg = key;
            }
            note_reg_peak();
            compile_stmt(n->third);
            next_free_reg = reg_restore(base);
            break;
        }
        case NODE_INDEX_ASSIGN: {
            int val = compile_expr(n->third, -1);
            int obj = compile_expr(n->left, -1);
            if (n->name) {
                int idx = bc_emit(compiling_bc, OP_SET_PROPERTY, 0, (intptr_t)n->name);
                compiling_bc->code[idx].r0 = obj;
                compiling_bc->code[idx].r1 = val;
            } else {
                int key = compile_expr(n->right, -1);
                int idx = bc_emit(compiling_bc, OP_STORE_INDEX, 0, 0);
                compiling_bc->code[idx].r0 = obj;
                compiling_bc->code[idx].r1 = key;
                compiling_bc->code[idx].r2 = val;
            }
            break;
        }
        default: compile_expr(n, -1); break;
    }
}

/* Compiles the collection of a for-each loop. A call of range goes through
   __glow_range, which gives something that counts instead of a list: the loop
   is all that ever sees it. *counts is set for the OP_ITER_NEXT of the loop. */
static int compile_walked(Node *expr, int pair, unsigned char *counts) {
    /* newPairLoopNode wraps the source in __pairs_flat. Look through it
       for the range call, retaining the wrapper for a user-defined range. */
    Node *coll = pair ? expr->call_args[0] : expr;
    int n = coll->call_arg_count;
    *counts = coll->type == NODE_CALL_EXPR && coll->left->type == NODE_VAR && strcmp(coll->left->name, "range") == 0 && n >= 1 && n <= 3;
    if (!*counts) return compile_expr(expr, -1);
    Node **args = arena_alloc(sizeof(Node*) * (size_t)(n + 1));
    args[0] = coll->left;
    memcpy(args + 1, coll->call_args, sizeof(Node*) * (size_t)n);
    Node *call = newCallExprNode(newVarNode(intern_string("__glow_range")), args, n + 1);
    call->line = coll->line;
    if (pair) {
        Node **source = arena_alloc(sizeof(Node*));
        source[0] = call;
        call = newCallExprNode(expr->left, source, 1);
        call->line = expr->line;
        *counts = ITER_NUMBERED;
    }
    return compile_expr(call, -1);
}

static int calls_str(const Node *n) {
    const char *name = n->type == NODE_CALL ? n->name : n->type == NODE_CALL_EXPR && n->left->type == NODE_VAR ? n->left->name : NULL;
    return name && strcmp(name, "str") == 0 && n->call_arg_count == 1;
}

/* reg = the count pieces joined as one text. Each piece is made text before
   the next is worked out, as its to_string method may change what follows. */
static void compile_join_text(Node **piece, int count, int reg) {
    int base = next_free_reg, n = 0;
    next_free_reg += count < JOIN_TEXT_MAX ? count : JOIN_TEXT_MAX;
    for (int i = 0; i < count; i++) {
        if (n == JOIN_TEXT_MAX) {
            int at = bc_emit_reg(compiling_bc, OP_JOIN_TEXT, base, base, 0);
            compiling_bc->code[at].arg = n;
            n = 1;
        }
        compile_expr(piece[i], base + n);
        Instruction *last = &compiling_bc->code[compiling_bc->count - 1];
        if (calls_str(piece[i]) && last->op == OP_CALL_VALUE) last->type = CALL_FOR_JOIN;
        if (piece[i]->type != NODE_STRING_LIT && piece[i]->type != NODE_FSTRING) bc_emit_reg(compiling_bc, OP_TO_TEXT, base + n, base + n, 0);
        n++;
    }
    int at = bc_emit_reg(compiling_bc, OP_JOIN_TEXT, reg, base, 0);
    compiling_bc->code[at].arg = n;
    next_free_reg = reg_restore(base);
}

/* a + "text" + b + ... and "text" + a + b + ...: from the first text on every
   + joins texts. Returns 0, having done nothing, for any other sum and for
   two pieces, unless one is str(x). */
static int compile_text_chain(Node *n, int reg) {
    int count = 1, joined = 0;
    for (Node *a = n; a->type == NODE_ADD; a = a->left) {
        count++;
        if (a->right->type == NODE_STRING_LIT || a->left->type == NODE_STRING_LIT || a->left->type == NODE_FSTRING) joined = count;
    }
    if (joined < 3 && !(count == 2 && joined == 2 && (calls_str(n->left) || calls_str(n->right)))) return 0;
    Node **piece = arena_alloc(sizeof(Node*) * (size_t)joined);
    for (int i = joined - 1; i > 0; i--, n = n->left) piece[i] = n->right;
    piece[0] = n;
    compile_join_text(piece, joined, reg);
    return 1;
}

static int compile_expr(Node *n, int target_reg) {
    if (!n) {
        return -1;
    }
    compiling_line = n->line;
    if (too_deep(n)) { emit_too_deep(); return target_reg == -1 ? next_free_reg - 1 : target_reg; }
    if (n->type == NODE_REG) {
        /* Already in a register: use it there, or copy it to the target. */
        if (target_reg == -1 || target_reg == n->reg) return n->reg;
        bc_emit_reg(compiling_bc, OP_MOVE, target_reg, n->reg, 0);
        return target_reg;
    }
    int reg = target_reg;
    if (reg == -1) reg = next_free_reg++;

    switch (n->type) {
        case NODE_INT_LIT: {
            Value lit = n->value;
            if (GET_TYPE(lit) == VAL_INT && AS_INT(lit) >= INT32_MIN && AS_INT(lit) <= INT32_MAX) {
                /* Fits the 32-bit OP_CONST_INT immediate. */
                int idx = bc_emit(compiling_bc, OP_CONST_INT, (int)AS_INT(lit), 0);
                compiling_bc->code[idx].r0 = reg;
            } else {
                /* Wider-than-32-bit int, double, or heap big-int: carry it as a
                   generic Value constant (like FLOAT_LIT) so the value is not
                   truncated by the 32-bit immediate, and root big-ints so the GC
                   never frees a literal still referenced by the bytecode. */
                Value *vp = arena_alloc(sizeof(Value));
                *vp = lit;
                int idx = bc_emit(compiling_bc, OP_CONST_FLOAT, 0, (intptr_t)vp);
                compiling_bc->code[idx].r0 = reg;
                /* (a big-int literal was rooted when it was parsed) */
            }
            break;
        }
        case NODE_FLOAT_LIT: {
            Value *v = arena_alloc(sizeof(Value)); *v = n->value;
            int idx = bc_emit(compiling_bc, OP_CONST_FLOAT, 0, (intptr_t)v);
            compiling_bc->code[idx].r0 = reg;
            break;
        }
        case NODE_BOOL_LIT: {
            int idx = bc_emit(compiling_bc, OP_CONST_BOOL, AS_BOOL(n->value), 0);
            compiling_bc->code[idx].r0 = reg;
            break;
        }
        case NODE_STRING_LIT: {
            int idx = bc_emit(compiling_bc, OP_CONST_STRING, 0, (intptr_t)n->name);
            compiling_bc->code[idx].r0 = reg;
            break;
        }
        case NODE_VAR: {
            int src = get_local_reg(n->name);
            if (src != -1) {
                if (reg != src) bc_emit_reg(compiling_bc, OP_MOVE, reg, src, 0);
            } else {
                int slot = global_get_slot(scoped_func_name(n->name));
                int idx = bc_emit(compiling_bc, OP_LOAD_VAR, slot, 0);
                compiling_bc->code[idx].r0 = (unsigned short)reg;
            }
            break;
        }
        case NODE_AND: {
            // Short-circuit: evaluate the left operand into the result register and
            // branch on that SAME register. Keeping the branch condition and the
            // result in one register (instead of a separate temp joined by a MOVE)
            // stays coherent through the optimizer's copy-propagation/regalloc.
            int left = compile_expr(n->left, reg);
            if (left != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, left, 0);
            int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
            compiling_bc->code[jf].r0 = reg;               // left falsy -> keep reg (=left)
            int right = compile_expr(n->right, reg);
            if (right != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, right, 0);
            compiling_bc->code[jf].arg = compiling_bc->count;
            break;
        }
        case NODE_COND: {
            int cond = compile_expr(n->left, -1);
            int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
            compiling_bc->code[jf].r0 = cond;
            int yes = compile_expr(n->right, reg);
            if (yes != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, yes, 0);
            int j = bc_emit(compiling_bc, OP_JUMP, 0, 0);
            compiling_bc->code[jf].arg = compiling_bc->count;
            int no = compile_expr(n->third, reg);
            if (no != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, no, 0);
            compiling_bc->code[j].arg = compiling_bc->count;
            break;
        }
        case NODE_NULLISH: {
            /* left ?? right: left unless it is none. right runs only then. */
            int left = compile_expr(n->left, reg);
            if (left != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, left, 0);
            int none_reg = compile_expr(newVarNode(intern_string("none")), -1);
            int is_none = next_free_reg++;
            bc_emit_reg(compiling_bc, OP_EQ, is_none, reg, none_reg);
            int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
            compiling_bc->code[jf].r0 = is_none;
            int right = compile_expr(n->right, reg);
            if (right != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, right, 0);
            compiling_bc->code[jf].arg = compiling_bc->count;
            break;
        }
        case NODE_OPTCHAIN: {
            /* obj?.rest: none when obj is none, otherwise rest (built on the
               placeholder in third) with obj's value. */
            int obj = compile_expr(n->left, -1);
            int none_reg = compile_expr(newVarNode(intern_string("none")), -1);
            int is_none = next_free_reg++;
            bc_emit_reg(compiling_bc, OP_EQ, is_none, obj, none_reg);
            int jf = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
            compiling_bc->code[jf].r0 = is_none;
            bc_emit_reg(compiling_bc, OP_MOVE, reg, none_reg, 0);
            int jend = bc_emit(compiling_bc, OP_JUMP, 0, 0);
            compiling_bc->code[jf].arg = compiling_bc->count;
            n->third->reg = obj;
            int r = compile_expr(n->right, reg);
            if (r != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, r, 0);
            compiling_bc->code[jend].arg = compiling_bc->count;
            break;
        }
        case NODE_OR: {
            int left = compile_expr(n->left, reg);
            if (left != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, left, 0);
            int jt = bc_emit(compiling_bc, OP_JUMP_IF_TRUE, 0, 0);
            compiling_bc->code[jt].r0 = reg;               // left truthy -> keep reg (=left)
            int right = compile_expr(n->right, reg);
            if (right != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, right, 0);
            compiling_bc->code[jt].arg = compiling_bc->count;
            break;
        }
        case NODE_ADD:
        case NODE_SUB:
        case NODE_MUL:
        case NODE_DIV:
        case NODE_MOD:
        case NODE_POW:
        case NODE_LT:
        case NODE_GT:
        case NODE_LTE:
        case NODE_GTE:
        case NODE_EQ:
        case NODE_NEQ:
        case NODE_BITAND:
        case NODE_BITOR:
        case NODE_BITXOR:
        case NODE_SHL:
        case NODE_SHR:
        case NODE_FLOORDIV: {
            if (n->type == NODE_ADD && compile_text_chain(n, reg)) break;
            int left = compile_expr(n->left, -1);
            int right = compile_expr(n->right, -1);
            if (target_reg == -1) reg = next_free_reg++;
            OpCode op;
            switch(n->type) {
                case NODE_ADD: op = OP_ADD; break;
                case NODE_SUB: op = OP_SUB; break;
                case NODE_MUL: op = OP_MUL; break;
                case NODE_DIV: op = OP_DIV; break;
                case NODE_MOD: op = OP_MOD; break;
                case NODE_POW: op = OP_POW; break;
                case NODE_LT: op = OP_LT; break;
                case NODE_GT: op = OP_GT; break;
                case NODE_LTE: op = OP_LTE; break;
                case NODE_GTE: op = OP_GTE; break;
                case NODE_EQ: op = OP_EQ; break;
                case NODE_NEQ: op = OP_NEQ; break;
                case NODE_BITAND: op = OP_BITAND; break;
                case NODE_BITOR: op = OP_BITOR; break;
                case NODE_BITXOR: op = OP_BITXOR; break;
                case NODE_SHL: op = OP_SHL; break;
                case NODE_SHR: op = OP_SHR; break;
                case NODE_FLOORDIV: op = OP_FLOORDIV; break;
                default: op = OP_ADD; break;
            }
            bc_emit_reg(compiling_bc, op, reg, left, right);
            break;
        }
        case NODE_NOT: {
            int src = compile_expr(n->left, -1);
            bc_emit_reg(compiling_bc, OP_NOT, reg, src, 0);
            break;
        }
        case NODE_BITNOT: {
            int src = compile_expr(n->left, -1);
            bc_emit_reg(compiling_bc, OP_BITNOT, reg, src, 0);
            break;
        }
        case NODE_IN: {
            int elem = compile_expr(n->left, -1);
            Node *among = n->right;
            int count = among->type == NODE_LIST_LITERAL ? among->element_count : 0;
            if (count > 0 && count <= 8 && all_constant(among)) {
                /* x in [1, 2]: compared one by one, without making the list. */
                if (elem == reg) {   /* let x = x in [1, 2]: reg gets the results */
                    elem = next_free_reg++;
                    bc_emit_reg(compiling_bc, OP_MOVE, elem, reg, 0);
                }
                int found[8];
                for (int i = 0; i < count; i++) {
                    bc_emit_reg(compiling_bc, OP_EQ, reg, elem, compile_expr(among->elements[i], -1));
                    if (i == count - 1) break;
                    found[i] = bc_emit(compiling_bc, OP_JUMP_IF_TRUE, 0, 0);
                    compiling_bc->code[found[i]].r0 = reg;
                }
                for (int i = 0; i < count - 1; i++) compiling_bc->code[found[i]].arg = compiling_bc->count;
                break;
            }
            int coll = compile_expr(n->right, -1);
            int idx = bc_emit(compiling_bc, OP_IN, 0, 0);
            compiling_bc->code[idx].r0 = reg;
            compiling_bc->code[idx].r1 = elem;
            compiling_bc->code[idx].r2 = coll;
            break;
        }
        case NODE_NEG: {
            if (n->left->type == NODE_INT_LIT || n->left->type == NODE_FLOAT_LIT) {
                Node lit = *n->left;
                /* Not -2.0: negating gives the whole number -2. */
                int whole = GET_TYPE(lit.value) == VAL_INT;
                if (whole || (GET_TYPE(lit.value) == VAL_FLOAT && AS_FLOAT(lit.value) != floor(AS_FLOAT(lit.value)))) {
                    lit.value = whole ? value_int(-AS_INT(lit.value)) : value_float(-AS_FLOAT(lit.value));
                    compile_expr(&lit, reg);
                    break;
                }
            }
            int src = compile_expr(n->left, -1);
            bc_emit_reg(compiling_bc, OP_NEG, reg, src, 0);
            break;
        }
        case NODE_CALL_EXPR:
        case NODE_CALL: {
            if (n->type == NODE_CALL && n != named_slow_call && n->name && strcmp(n->name, "__glow_callv") == 0) {
                const char *flag = NULL;
                Node *fast = resolve_named_call(n, &flag);
                if (fast) {
                    Node *c = node_new(NODE_COND);
                    c->left = newVarNode(flag);
                    c->right = fast; c->third = n; c->line = n->line;
                    Node *saved = named_slow_call;
                    named_slow_call = n;
                    int r = compile_expr(c, reg);
                    named_slow_call = saved;
                    return r;
                }
            }
            if (n->type == NODE_CALL && n->name && (strcmp(n->name, "__glow_callv") == 0 || strcmp(n->name, "__glow_call") == 0) && n->call_arg_count >= 1) {
                Node *cal = n->call_args[0];
                if (cal && cal->type == NODE_INDEX && cal->name && cal->left && cal->left->type == NODE_VAR &&
                    cal->left->name && strcmp(cal->left->name, "super") == 0 && get_local_reg("super") == -1) {
                    int ok_ctx = in_method_body && method_parent_name;
                    Node **ba = arena_alloc(sizeof(Node*) * 3);
                    ba[0] = ok_ctx ? newVarNode(method_parent_name) : newStringNode(in_method_body ? "no-parent" : "not-in-method");
                    ba[1] = newStringNode(cal->name);
                    ba[2] = ok_ctx ? newVarNode(intern_string("self")) : newStringNode("");
                    Node *bind = node_new(NODE_CALL);
                    bind->name = intern_string("__glow_super_bind");
                    bind->call_args = ba; bind->call_arg_count = 3; bind->line = n->line;
                    n->call_args[0] = bind;
                }
            }
            /* super.m(args) -> __glow_super(Parent, "m", self, args...): calls
               the parent class's m (found up its chain) on the current self.
               Outside a method of a class that extends another, the helper
               raises a clear error instead. A local named super wins. */
            if (n->type == NODE_CALL_EXPR && n->left && n->left->type == NODE_INDEX && n->left->name &&
                n->left->left && n->left->left->type == NODE_VAR && n->left->left->name &&
                strcmp(n->left->left->name, "super") == 0 && get_local_reg("super") == -1) {
                int ac0 = n->call_arg_count;
                Node **sa = malloc(sizeof(Node*) * (size_t)(ac0 + 3));
                int ok_ctx = in_method_body && method_parent_name;
                sa[0] = ok_ctx ? newVarNode(method_parent_name) : newStringNode(in_method_body ? "no-parent" : "not-in-method");
                sa[1] = newStringNode(n->left->name);
                sa[2] = ok_ctx ? newVarNode(intern_string("self")) : newStringNode("");
                for (int i = 0; i < ac0; i++) sa[i + 3] = n->call_args[i];
                Node *sc = node_new(NODE_CALL);
                sc->name = intern_string("__glow_super");
                sc->call_args = sa;
                sc->call_arg_count = ac0 + 3;
                sc->line = n->line;
                return compile_expr(sc, reg);
            }
            int ac = n->call_arg_count;
            int start_reg = next_free_reg;

            // 1. Identify method status
            bool is_method = (n->type == NODE_CALL_EXPR && n->left->type == NODE_INDEX && n->left->name != NULL);

            // 2. Reserve the entire callee frame block immediately
            int callee_frame_base = start_reg;
            if (is_method) {
                next_free_reg += (ac + 1);
                // Compile the instance (receiver) directly into Local 0 of the new frame
                compile_expr(n->left->left, callee_frame_base);
                // Compile arguments starting at Local 1
                for (int i=0; i<ac; i++) {
                    compile_expr(n->call_args[i], callee_frame_base + i + 1);
                }
            } else {
                next_free_reg += ac;
                // Compile arguments starting at Local 0
                for (int i=0; i<ac; i++) {
                    compile_expr(n->call_args[i], callee_frame_base + i);
                }
            }

            // 3. Resolve the callee into a register outside the frame block
            int callee_obj_reg = next_free_reg++;
            if (is_method) {
                callee_obj_reg = callee_frame_base;
            } else if (n->type == NODE_CALL && n->name) {
                int slot = global_get_slot(n->name);
                int idx = bc_emit(compiling_bc, OP_LOAD_VAR, slot, 0);
                compiling_bc->code[idx].r0 = callee_obj_reg;
            } else {
                compile_expr(n->left, callee_obj_reg);
            }

            // 4. Emit the call. A name the program assigns to is called
            //    through its variable (see collect_assigned).
            int by_name = (n->type == NODE_CALL) && !(n->name && glow_name_reassigned(n->name));
            int idx = bc_emit(compiling_bc, is_method ? OP_CALL_METHOD : (by_name ? OP_CALL : OP_CALL_VALUE), ac, is_method ? (intptr_t)intern_string(n->left->name) : ((intptr_t)n->name));
            compiling_bc->code[idx].r0 = reg;
            compiling_bc->code[idx].r1 = callee_obj_reg;
            compiling_bc->code[idx].r2 = callee_frame_base;
            compiling_bc->code[idx].is_method = is_method;

            // 5. Restore the register pool
            next_free_reg = reg_restore(start_reg);
            break;
        }
        case NODE_INDEX: {
            int obj = compile_expr(n->left, -1);
            if (n->name) {
                int idx = bc_emit(compiling_bc, OP_GET_PROPERTY, 0, (intptr_t)n->name);
                compiling_bc->code[idx].r0 = reg;
                compiling_bc->code[idx].r1 = obj;
            } else {
                int key = compile_expr(n->right, -1);
                int idx = bc_emit(compiling_bc, OP_INDEX, 0, 0);
                compiling_bc->code[idx].r0 = reg;
                compiling_bc->code[idx].r1 = obj;
                compiling_bc->code[idx].r2 = key;
            }
            break;
        }
        case NODE_SLICE: {
            if (n->comp_expr) {
                /* x[start:stop:step]: Python's rules (a negative step walks
                   backwards; start and stop default to the right ends). */
                Node **sa = malloc(sizeof(Node*) * 4);
                sa[0] = n->left;
                sa[1] = n->right ? n->right : newVarNode(intern_string("none"));
                sa[2] = n->third ? n->third : newVarNode(intern_string("none"));
                sa[3] = n->comp_expr;
                Node *sc = node_new(NODE_CALL);
                sc->name = intern_string("__glow_slice");
                sc->call_args = sa; sc->call_arg_count = 4; sc->line = n->line;
                return compile_expr(sc, reg);
            }
            int obj = compile_expr(n->left, -1);
            int base = next_free_reg;
            next_free_reg += 2;

            if (n->right) {
                compile_expr(n->right, base);
            } else {
                int idx = bc_emit(compiling_bc, OP_CONST_INT, -999999, 0);
                compiling_bc->code[idx].r0 = base;
            }

            if (n->third) {
                compile_expr(n->third, base + 1);
            } else {
                int idx = bc_emit(compiling_bc, OP_CONST_INT, -999999, 0);
                compiling_bc->code[idx].r0 = base + 1;
            }

            int idx = bc_emit(compiling_bc, OP_SLICE, 0, 0);
            compiling_bc->code[idx].r0 = reg;
            compiling_bc->code[idx].r1 = obj;
            compiling_bc->code[idx].r2 = base;

            next_free_reg = reg_restore(base);
            break;
        }
        case NODE_FSTRING: {
            /* f"text {expression} text": each {...} is a full expression,
               {{ and }} are literal braces, and the usual escapes apply.
               The pieces are joined as text, starting from "" so numbers
               are converted, not added. */
            const char *str = n->name;
            size_t len = strlen(str);
            char *lit = malloc(len + 1);
            size_t lit_len = 0;
            int room = 2;
            for (size_t k = 0; k < len; k++) if (str[k] == '{') room += 2;
            Node **piece = arena_alloc(sizeof(Node*) * (size_t)room);
            int count = 0;
            size_t i = 0;
            while (i <= len) {
                int flush = (i == len);
                if (!flush && str[i] == '{' && i + 1 < len && str[i + 1] == '{') { lit[lit_len++] = '{'; i += 2; continue; }
                if (!flush && str[i] == '}' && i + 1 < len && str[i + 1] == '}') { lit[lit_len++] = '}'; i += 2; continue; }
                if (!flush && str[i] == '\\' && i + 1 < len) {
                    char e = str[i + 1];
                    lit[lit_len++] = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e;
                    i += 2;
                    continue;
                }
                if (!flush && str[i] != '{') { lit[lit_len++] = str[i++]; continue; }
                /* A literal run ends here. */
                if (lit_len > 0) {
                    lit[lit_len] = '\0';
                    piece[count++] = newStringNode(intern_string(lit));
                    lit_len = 0;
                }
                if (flush) break;
                /* An expression: up to the matching closing brace. */
                size_t start = ++i;
                int depth = 1;
                while (i < len && depth > 0) {
                    if (str[i] == '{') depth++;
                    else if (str[i] == '}') depth--;
                    if (depth > 0) i++;
                }
                size_t elen = i - start;
                char *src = malloc(elen + 1);
                memcpy(src, str + start, elen);
                src[elen] = '\0';
                /* {expr:spec}: the last ':' outside brackets, followed by a
                   valid format spec, splits off the spec (a lambda's ':' is
                   followed by code, so it is not taken for one). */
                char *spec = NULL;
                {
                    int d = 0, cut = -1;
                    for (size_t k = 0; k < elen; k++) {
                        char ch = src[k];
                        if (ch == '(' || ch == '[' || ch == '{') d++;
                        else if (ch == ')' || ch == ']' || ch == '}') d--;
                        else if (ch == ':' && d == 0) cut = (int)k;
                    }
                    if (cut >= 0) {
                        const char *sp = src + cut + 1;
                        int ok = 1;
                        for (const char *q = sp; *q; q++)
                            if (!strchr("<>^=+- 0123456789,_.dfFeEgG%xXobs*#", *q) || *q == '*' || *q == '#') { ok = 0; break; }
                        /* A fill character may be anything when an align follows it. */
                        if (!ok && sp[0] && sp[1] && strchr("<>^=", sp[1])) {
                            ok = 1;
                            for (const char *q = sp + 2; *q; q++) if (!strchr("+- 0123456789,_.dfFeEgG%xXobs", *q)) { ok = 0; break; }
                        }
                        if (ok) { spec = strdup(sp); src[cut] = '\0'; }
                    }
                }
                Node *e = parse_fstring_expr(src);
                if (!e) {
                    Node **ea = malloc(sizeof(Node*));
                    ea[0] = newStringNode(intern_string(src));
                    e = node_new(NODE_CALL); e->name = intern_string("__glow_fstring_error"); e->call_args = ea; e->call_arg_count = 1; e->line = n->line;
                } else if (spec) {
                    Node **fa = malloc(sizeof(Node*) * 2);
                    fa[0] = e; fa[1] = newStringNode(intern_string(spec));
                    Node *fc = node_new(NODE_CALL); fc->name = intern_string("__glow_format"); fc->call_args = fa; fc->call_arg_count = 2; fc->line = n->line;
                    e = fc;
                }
                free(spec);
                free(src);
                if (i < len) i++; /* skip '}' */
                piece[count++] = e;
            }
            free(lit);
            if (count == 0) piece[count++] = newStringNode(intern_string(""));
            if (count == 1 && piece[0]->type == NODE_STRING_LIT) { compile_expr(piece[0], reg); break; }
            if (count == 1) { piece[count++] = piece[0]; piece[0] = newStringNode(intern_string("")); }
            compile_join_text(piece, count, reg);
            break;
        }
        case NODE_LIST_LITERAL: {
            int base = next_free_reg;
            int first = n->element_count < MAX_LITERAL_REGS ? n->element_count : MAX_LITERAL_REGS;
            next_free_reg += first;
            for (int i=0; i<first; i++) compile_expr(n->elements[i], base + i);
            int list = first < n->element_count ? base : reg;   /* a later item may still read what reg holds */
            int idx = bc_emit(compiling_bc, OP_LIST_LITERAL, first, 0);
            compiling_bc->code[idx].r0 = list;
            compiling_bc->code[idx].r1 = base;
            for (int i=first; i<n->element_count; i++) {
                next_free_reg = reg_restore(base + 1);
                bc_emit_reg(compiling_bc, OP_APPEND, list, compile_expr(n->elements[i], -1), 0);
            }
            if (list != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, list, 0);
            next_free_reg = reg_restore(base); // Restore pool
            break;
        }
        case NODE_LIST_COMP: {
            int start_reg = next_free_reg;

            // 1. Compile the collection/iterable first (e.g. n->left)
            unsigned char counts;
            int coll_reg = compile_walked(n->left, 0, &counts);

            // 2. Allocate the destination list literal register (which is `reg`)
            int idx_list = bc_emit(compiling_bc, OP_LIST_LITERAL, 0, 0);
            compiling_bc->code[idx_list].r0 = reg;
            compiling_bc->code[idx_list].r1 = 0;

            // 3. Handle loop variable (e.g. n->comp_var)
            if (compiling_func && get_local_reg(n->comp_var) == -1) {
                func_add_local(compiling_func, n->comp_var);
                next_free_reg++;
            }
            int var_reg = get_local_reg(n->comp_var);

            // 4. Allocate iterator register and value register
            int iter_reg = next_free_reg++;
            int val_reg = var_reg != -1 && !name_type(n->comp_var) ? var_reg : next_free_reg++;

            // 5. Emit iterator start
            bc_emit_reg(compiling_bc, OP_ITER_START, iter_reg, coll_reg, 0);
            int loop_start = compiling_bc->count;

            // 6. Emit iterator next
            int jf_idx = bc_emit_reg(compiling_bc, OP_ITER_NEXT, val_reg, iter_reg, 0);
            compiling_bc->code[jf_idx].type = counts;

            // 7. Store in the variable if it is global or typed
            if (val_reg != var_reg) emit_store_name(n->comp_var, val_reg, OP_STORE_VAR);

            // 8. Compile filter condition if present
            int filter_jump_idx = -1;
            if (n->comp_filter) {
                int cond_reg = compile_expr(n->comp_filter, -1);
                filter_jump_idx = bc_emit(compiling_bc, OP_JUMP_IF_FALSE, 0, 0);
                compiling_bc->code[filter_jump_idx].r0 = cond_reg;
            }

            // 9. Evaluate the item expression
            int val_item_reg = compile_expr(n->comp_expr, -1);

            // 10. Append to the destination list
            bc_emit_reg(compiling_bc, OP_APPEND, reg, val_item_reg, 0);

            // 11. Patch filter jump destination
            if (filter_jump_idx != -1) {
                compiling_bc->code[filter_jump_idx].arg = compiling_bc->count;
            }

            // 12. Jump back to loop start
            bc_emit(compiling_bc, OP_JUMP, loop_start, 0);

            // 13. Patch iterator exit jump destination
            compiling_bc->code[jf_idx].arg = compiling_bc->count;

            // 14. Restore the register pool (except the returned `reg`)
            next_free_reg = reg_restore(start_reg);
            break;
        }
        case NODE_DICT_LITERAL: {
            int base = next_free_reg;
            int first = n->dict_count < MAX_LITERAL_REGS / 2 ? n->dict_count : MAX_LITERAL_REGS / 2;
            next_free_reg += first * 2;
            for (int i=0; i<first; i++) {
                compile_expr(n->dict_keys[i], base + i * 2);
                compile_expr(n->dict_values[i], base + i * 2 + 1);
            }
            int dict = first < n->dict_count ? base : reg;
            int idx = bc_emit(compiling_bc, OP_DICT_LITERAL, first, 0);
            compiling_bc->code[idx].r0 = dict;
            compiling_bc->code[idx].r1 = base;
            for (int i=first; i<n->dict_count; i++) {
                next_free_reg = reg_restore(base + 1);
                int key = compile_expr(n->dict_keys[i], -1);
                int val = compile_expr(n->dict_values[i], -1);
                bc_emit_reg(compiling_bc, OP_STORE_INDEX, dict, key, val);
            }
            if (dict != reg) bc_emit_reg(compiling_bc, OP_MOVE, reg, dict, 0);
            next_free_reg = reg_restore(base); // Restore pool
            break;
        }
        case NODE_LAMBDA: {
            FuncEntry *fe = func_table_add(n->name);
            func_retire_code(fe);
            if (fe->local_names) free(fe->local_names);
            if (fe->local_regs) free(fe->local_regs);
            free(fe->local_types);
            fe->local_names = NULL; fe->local_regs = NULL; fe->local_types = NULL;
            fe->local_count = 0; fe->local_capacity = 0; fe->reg_floor = 0;
            if (!n->generator && contains_yield(n->left)) n->left = make_generator(n, "lambda");
            fe->param_count = n->func_param_count;
            fe->rest_param = n->has_rest;
            fe->params = n->func_params;
            fe->body = bc_new(fe);
            if (n->generator) {
                /* Runs only through glow_gen_resume, in the interpreter: a
                   paused body lives in the generator, not on any frame
                   compiled code could hold. */
                fe->body->is_generator = 1;
                fe->body->jit_failed = 1;
                fe->body->osr_failed = 1;
            }
            Bytecode *p = compiling_bc; compiling_bc = fe->body; FuncEntry *pf = compiling_func; compiling_func = fe;
            fe->body->captures = pf != NULL;
            push_outer(pf);
            int old_free = next_free_reg;
            next_free_reg = 0; /* parameters occupy registers 0..n-1 */
            for (int i = 0; i < fe->param_count; i++) {
                func_add_local(fe, n->func_params[i]);
            }
            fe->body->preserved_locals = fe->local_count;
            hoist_locals(fe, n->left);
            next_free_reg = fe->local_count;
            int saved_peak = reg_peak; reg_peak = next_free_reg;
            int saved_try_depth_l = try_depth;
            try_depth = 0;   /* a return in a lambda does not run the caller's finally */
            GlowType saved_return_type; const char *saved_return_what;
            enter_return_type(n, "lambda", &saved_return_type, &saved_return_what);
            compile_stmt(n->left);
            try_depth = saved_try_depth_l;
            emit_implicit_return();
            compiling_return_type = saved_return_type; compiling_return_what = saved_return_what;
            note_reg_peak();
            compiling_bc->local_count = reg_peak > fe->reg_floor ? reg_peak : fe->reg_floor;
            compiling_bc = p; compiling_func = pf; next_free_reg = old_free; reg_peak = saved_peak;
            pop_outer();

            int idx = bc_emit(compiling_bc, OP_LAMBDA, 0, (intptr_t)n->name);
            compiling_bc->code[idx].r0 = reg;
            compiling_bc->code[idx].cache[0].key = compiling_func;
            break;
        }
        default: break;
    }
    return reg;
}

/* Names the program assigns with `name = value` (or `let name = value`).
   A call by name normally goes straight to the function defined with that
   name, which is fast but ignores the variable: after `f = wrap(f)` (or
   `fib = cache(fib)`) calls to f still ran the old function. Calls to a
   name in this set go through the variable instead (OP_CALL_VALUE), so they
   reach whatever it holds now; calls to functions never assigned to stay
   direct. The set only grows: a module or REPL input compiled later adds
   to it. Each interpreter has its own (GlowCompiled). */

int glow_name_reassigned(const char *name) {
    GlowCompiled *c = &glow_vm->compiled;
    if (!name || !c->assigned_count) return 0;
    unsigned mask = (unsigned)(c->assigned_cap - 1);
    for (unsigned i = name_hash(name) & mask;; i = (i + 1) & mask) {
        if (!c->assigned[i]) return 0;
        if (c->assigned[i] == name || strcmp(c->assigned[i], name) == 0) return 1;
    }
}

static void assigned_add(const char *name) {
    if (!name || glow_name_reassigned(name)) return;
    GlowCompiled *c = &glow_vm->compiled;
    if ((c->assigned_count + 1) * 2 > c->assigned_cap) {
        int old_cap = c->assigned_cap;
        const char **old = c->assigned;
        c->assigned_cap = old_cap ? old_cap * 2 : 64;
        c->assigned = calloc((size_t)c->assigned_cap, sizeof(char *));
        for (int i = 0; i < old_cap; i++) {
            if (!old[i]) continue;
            unsigned j = name_hash(old[i]) & (unsigned)(c->assigned_cap - 1);
            while (c->assigned[j]) j = (j + 1) & (unsigned)(c->assigned_cap - 1);
            c->assigned[j] = old[i];
        }
        free(old);
    }
    unsigned j = name_hash(name) & (unsigned)(c->assigned_cap - 1);
    while (c->assigned[j]) j = (j + 1) & (unsigned)(c->assigned_cap - 1);
    c->assigned[j] = name;
    c->assigned_count++;
}

static void collect_assigned(Node *n) {
    while (n && !too_deep(n)) {
        if (n->type == NODE_SEQ) {
            /* Statement chains lean left (see hoist_locals): walk the left
               spine without recursion. */
            collect_assigned(n->right);
            n = n->left;
            continue;
        }
        if ((n->type == NODE_ASSIGN || n->type == NODE_LET) && n->name) assigned_add(n->name);
        collect_assigned(n->right); collect_assigned(n->third);
        collect_assigned(n->comp_expr); collect_assigned(n->comp_filter);
        for (int i = 0; i < n->element_count; i++) collect_assigned(n->elements[i]);
        for (int i = 0; i < n->print_count; i++) collect_assigned(n->print_items[i]);
        for (int i = 0; i < n->dict_count; i++) { collect_assigned(n->dict_keys[i]); collect_assigned(n->dict_values[i]); }
        for (int i = 0; i < n->call_arg_count; i++) collect_assigned(n->call_args[i]);
        for (int i = 0; i < n->fstring_part_count; i++) collect_assigned(n->fstring_parts[i]);
        n = n->left;
    }
}

/* The lexer, the parser and the compiler keep their state in globals
   (flex, bison and this file), so one thread at a time parses and compiles,
   whichever interpreter it belongs to. It nests: the compiler parses
   f-strings and enums while it compiles. */
static pthread_mutex_t compile_mutex = PTHREAD_MUTEX_INITIALIZER;
static THREAD_LOCAL int compile_depth = 0;
void glow_compile_begin(void) { if (compile_depth++ == 0) pthread_mutex_lock(&compile_mutex); }
void glow_compile_end(void) { if (--compile_depth == 0) pthread_mutex_unlock(&compile_mutex); }

void compile(Node *n) {
    collect_assigned(n);
    collect_named_defs(n);
    compile_stmt(n);
}

/* The REPL: parse what has been typed so far (src, its first line numbered
   first_line). Returns 0 when it parsed (root holds it), 1 when it stops
   too soon, inside a block or brackets not yet closed, so the REPL should
   read another line, and 2 after reporting a syntax error. With final set
   (no more lines will come), input that stops too soon is an error too. */
int glow_repl_parse(const char *src, int first_line, int final) {
    for (int pass = 0; pass < 2; pass++) {
        YY_BUFFER_STATE b = yy_scan_string(src);
        root = NULL;
        line_num = first_line;
        error_at_eof = 0;
        quiet_parse = (pass == 0);
        int rc = yyparse();
        quiet_parse = 0;
        yy_delete_buffer(b);
        if (rc == 0 && glow_error_count == 0) return 0;
        if (pass == 1) break;
        if (error_at_eof) {
            glow_clear_errors();
            if (!final) return 1;
            /* Given up on (two empty lines, or the end of the input). */
            line_num = first_line;
            yyerror("this statement was not finished (a block needs its 'end', or a bracket is still open), so it did not run");
            root = NULL;
            return 2;
        }
        glow_clear_errors();   /* again, loudly, to report the error */
    }
    root = NULL;
    return 2;
}

/* The REPL: compile an expression typed on its own into a fresh register
   and return that register, so the REPL can show its value. */
int compile_repl_value(Node *e) {
    compiling_line = e->line;
    int r = next_free_reg++;
    compile_expr(e, r);
    return r;
}

/* The word that line `line` of `file` starts with (after indentation),
   copied into out; empty when the line cannot be read. */
static void line_first_word(const char *file, int line, char *out, size_t cap) {
    out[0] = '\0';
    if (!file || line <= 0) return;
    DiagnosticSource src;
    if (!diagnostic_open(&src, file)) return;
    char buf[1024];
    int curr = 1;
    while (diagnostic_read(&src, buf, sizeof buf)) {
        if (curr == line) {
            const char *p = buf;
            while (*p == ' ' || *p == '\t') p++;
            size_t n = 0;
            while (p[n] && ((p[n] >= 'a' && p[n] <= 'z') || (p[n] >= 'A' && p[n] <= 'Z') || p[n] == '_') && n + 1 < cap) n++;
            memcpy(out, p, n);
            out[n] = '\0';
            break;
        }
        curr++;
    }
    if (src.file) fclose(src.file);
}

#include <ctype.h>
/* Whether the code on line `line` ends with '{' or is a lone '}'. */
static int line_has_brace(const char *file, int line) {
    if (!file || line <= 0) return 0;
    DiagnosticSource src;
    if (!diagnostic_open(&src, file)) return 0;
    char buf[1024];
    int curr = 1, yes = 0;
    while (diagnostic_read(&src, buf, sizeof buf)) {
        if (curr++ != line) continue;
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '\t')) n--;
        const char *p = buf;
        while (*p == ' ' || *p == '\t') p++;
        yes = (n > 0 && buf[n - 1] == '{') || (p[0] == '}' && (size_t)(p - buf) + 1 == n);
        break;
    }
    if (src.file) fclose(src.file);
    return yes;
}

/* When a file ends inside a block: which block has no `end`. Every line
   ending in ':' opens a block (except eif, otherwise, catch, finally and
   case, which continue one), and an `end` closes the open block indented
   as far as it is; a block indented further that is still open is the one
   missing its `end`. Writes the message to out and returns that block's
   line, or 0 when the indentation does not tell. */
static int unclosed_block(const char *file, char *out, size_t cap) {
    if (!file) return 0;
    DiagnosticSource src;
    if (!diagnostic_open(&src, file)) return 0;
    enum { MAXB = 256 };
    int ind[MAXB], at[MAXB], sp = 0, line = 0, found = 0, end_line = 0, end_with = 0;
    char word[MAXB][16];
    char buf[8192];
    while (diagnostic_read(&src, buf, sizeof buf)) {
        line++;
        int indent = 0;
        char *p = buf;
        for (; *p == ' ' || *p == '\t'; p++) indent += *p == '\t' ? 4 : 1;
        /* The code part: up to a # that is not inside quotes. */
        char quote = 0, *q = p;
        for (; *q && *q != '\n' && *q != '\r'; q++) {
            if (quote) { if (*q == '\\' && q[1]) q++; else if (*q == quote) quote = 0; }
            else if (*q == '"' || *q == '\'') quote = *q;
            else if (*q == '#') break;
        }
        while (q > p && (q[-1] == ' ' || q[-1] == '\t')) q--;
        if (q == p) continue;
        size_t wl = 0;
        while (p + wl < q && (isalnum((unsigned char)p[wl]) || p[wl] == '_')) wl++;
        if (wl == 3 && strncmp(p, "end", 3) == 0) {
            while (sp > 0 && ind[sp - 1] > indent) {
                if (!found) { found = sp; end_line = line; }
                sp--;
            }
            if (found && !end_with && sp > 0 && ind[sp - 1] == indent) end_with = at[sp - 1];
            if (sp > 0 && ind[sp - 1] == indent) sp--;
            if (found) break;
            continue;
        }
        if (q[-1] != ':') continue;
        static const char *cont[] = { "eif", "otherwise", "else", "catch", "finally", "case", NULL };
        int is_cont = 0;
        for (int i = 0; cont[i]; i++) if (wl == strlen(cont[i]) && strncmp(p, cont[i], wl) == 0) is_cont = 1;
        if (is_cont || sp == MAXB) continue;
        ind[sp] = indent; at[sp] = line;
        snprintf(word[sp], sizeof word[sp], "%.*s", (int)(wl < 15 ? wl : 15), p);
        sp++;
    }
    if (src.file) fclose(src.file);
    int b;
    if (found) {
        /* The innermost block the end skipped over. */
        b = found - 1;
        snprintf(out, cap, "the '%s' block on line %d has no 'end' (the 'end' on line %d lines up with line %d)",
                 word[b][0] ? word[b] : "block", at[b], end_line, end_with ? end_with : at[b]);
        return at[b];
    }
    if (sp == 0) return 0;
    b = sp - 1;
    snprintf(out, cap, "the '%s' block on line %d has no 'end' before the file ends", word[b][0] ? word[b] : "block", at[b]);
    return at[b];
}

/* ---- number literals: 1_000, 0xff, 0b1010, 0o17 ---- */

/* Takes the _ separators out of the literal. */
const char *glow_strip_underscores(char *text) {
    char *o = text;
    for (const char *p = text; *p; p++) if (*p != '_') *o++ = *p;
    *o = '\0';
    return text;
}

/* 0x / 0b / 0o literal -> its value as decimal text (interned), exact at
   any size: the digits are accumulated in base 10^9 limbs. */
const char *glow_radix_literal(const char *text) {
    int base = (text[1] == 'x' || text[1] == 'X') ? 16 : (text[1] == 'b' || text[1] == 'B') ? 2 : 8;
    size_t n = strlen(text);
    uint32_t *limbs = calloc(n + 2, sizeof(uint32_t));   /* little-endian, base 1e9 */
    size_t used = 1;
    for (const char *p = text + 2; *p; p++) {
        if (*p == '_') continue;
        int d = isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10);
        uint64_t carry = (uint64_t)d;
        for (size_t i = 0; i < used; i++) {
            uint64_t v = (uint64_t)limbs[i] * (uint64_t)base + carry;
            limbs[i] = (uint32_t)(v % 1000000000u);
            carry = v / 1000000000u;
        }
        while (carry) { limbs[used++] = (uint32_t)(carry % 1000000000u); carry /= 1000000000u; }
    }
    char *out = malloc(used * 9 + 2);
    int o = sprintf(out, "%u", limbs[used - 1]);
    for (size_t i = used - 1; i-- > 0; ) o += sprintf(out + o, "%09u", limbs[i]);
    const char *r = intern_string(out);
    free(out); free(limbs);
    return r;
}

/* The lexer's BAD_TOKEN: the next syntax error says what is wrong with it. */
static char bad_token[200];
void glow_bad_literal(const char *text) {
    snprintf(bad_token, sizeof bad_token, "'%.80s' is not a valid number (write 1_000, 0xff, 0b1010 or 0o17; _ only between digits)", text);
}
void glow_bad_char(unsigned char c) {
    if (c == ';') snprintf(bad_token, sizeof bad_token, "unexpected ';': a statement ends at the end of its line");
    else if (c > 0x20 && c < 0x7f) snprintf(bad_token, sizeof bad_token, "unexpected character '%c'", c);
    else snprintf(bad_token, sizeof bad_token, "unexpected byte 0x%02x outside a string", c);
}

extern int yychar;

void yyerror(const char *s) {
    error_at_eof = (yychar == 0);
    if (quiet_parse) { bad_token[0] = 0; return; }
    char tokhint[200];
    if (bad_token[0]) {
        snprintf(tokhint, sizeof tokhint, "%s", bad_token);
        bad_token[0] = 0;
        s = tokhint;
    }
    /* Other languages' spellings of else-if are a common slip; say what
       GlowLang writes instead of a bare "syntax error". */
    char word[32], hint[400];
    line_first_word(compiling_file, line_num, word, sizeof(word));
    if (strcmp(word, "elif") == 0 || strcmp(word, "elseif") == 0 || strcmp(word, "elsif") == 0) {
        snprintf(hint, sizeof(hint), "%s: GlowLang writes else-if as 'eif' (not '%s')", s, word);
        s = hint;
    }
    /* Other languages' words for func and let, keywords written with a
       capital, and braces instead of ':' ... 'end'. */
    else if (strcmp(word, "def") == 0 || strcmp(word, "function") == 0 || strcmp(word, "fn") == 0 || strcmp(word, "fun") == 0) {
        snprintf(hint, sizeof(hint), "%s: GlowLang starts a function with 'func' (not '%s')", s, word);
        s = hint;
    } else if (strcmp(word, "var") == 0 || strcmp(word, "const") == 0 || strcmp(word, "val") == 0) {
        snprintf(hint, sizeof(hint), "%s: GlowLang makes a variable with 'let' (not '%s')", s, word);
        s = hint;
    } else if (word[0] >= 'A' && word[0] <= 'Z') {
        static const char *kw[] = { "show", "let", "func", "when", "eif", "otherwise", "for", "while", "return",
            "end", "blueprint", "action", "try", "catch", "finally", "import", "use", "match", "repeat", "stop",
            "skip", "spawn", "throw", "every", "with", NULL };
        char low[32];
        size_t k = 0;
        for (; word[k] && k + 1 < sizeof low; k++) low[k] = (char)tolower((unsigned char)word[k]);
        low[k] = 0;
        for (int i = 0; kw[i]; i++) if (strcmp(low, kw[i]) == 0) {
            snprintf(hint, sizeof(hint), "%s: keywords are lowercase, so write '%s', not '%s'", s, kw[i], word);
            s = hint;
            break;
        }
    } else if (strcmp(word, "else") == 0 || line_has_brace(compiling_file, line_num)) {
        snprintf(hint, sizeof(hint), "%s: a GlowLang block starts with ':' and closes with 'end' (else-if is 'eif'), not braces", s);
        s = hint;
    }
    /* The file ended inside a block: point at the block missing its end. */
    char endhint[300];
    if (error_at_eof && compiling_file && s != tokhint) {
        int at = unclosed_block(compiling_file, endhint, sizeof endhint);
        if (at > 0) { s = endhint; line_num = at; }
    }
    /* Recorded too, for the LSP's diagnostics and the REPL (they used to
       see no errors at all). */
    glow_add_error(line_num, s);
    if (glow_quiet_errors) return;
    fprintf(stderr, "\033[31mSyntaxError:\033[0m %s\n\n", s);
    if (compiling_file) {
        print_error_line(compiling_file, line_num);
        fprintf(stderr, "\n  in %s:%d\n\n", compiling_file, line_num);
    } else {
        fprintf(stderr, "  at line %d\n\n", line_num);
    }
}

