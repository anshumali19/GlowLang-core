#include "opt.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Is instruction i inside the body of a try? A call there must stay an
   ordinary call: a tail call replaces this function's frame, and with it
   the handler that should catch what the callee raises. */
static int opt_in_try(const Bytecode *bc, int i) {
    for (int k = 0; k < bc->exception_count; k++)
        if (i >= bc->exception_table[k].start_pc && i < bc->exception_table[k].end_pc) return 1;
    return 0;
}

/* The RETURN that returns what call i returns, or -1; NOPs between are
   skipped. So is the return type check when the call is to this function
   itself, which checked its own return value already: *check gets that
   check's index (or -1), so a tail call can drop it too. */
static int opt_return_after(const Bytecode *bc, int i, int self_call, int *check) {
    int r = bc->code[i].r0, j = i + 1;
    *check = -1;
    while (j < bc->count && bc->code[j].op == OP_NOP) j++;
    if (self_call && j < bc->count && bc->code[j].op == OP_CHECK_TYPE && bc->code[j].r0 == r && bc->code[j].r1 == r) {
        *check = j++;
        while (j < bc->count && bc->code[j].op == OP_NOP) j++;
    }
    return j < bc->count && bc->code[j].op == OP_RETURN && bc->code[j].r0 == r ? j : -1;
}

/* For the few simple instructions the scan below understands: the register
   it writes (or -1) and the ones it reads. Returns 0 for any other op. */
static int op_simple(const Instruction *p, int *w, int rd[2], int *nrd) {
    *w = -1; *nrd = 0;
    switch (p->op) {
        case OP_CONST_INT: case OP_CONST_FLOAT: case OP_CONST_BOOL: case OP_CONST_STRING:
            *w = p->r0; return 1;
        case OP_MOVE: case OP_NEG: case OP_NOT:
            *w = p->r0; rd[0] = p->r1; *nrd = 1; return 1;
        case OP_LOAD_LOCAL:
            *w = p->r0; rd[0] = p->arg; *nrd = 1; return 1;
        case OP_STORE_LOCAL:
            *w = p->arg; rd[0] = p->r0; *nrd = 1; return 1;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: case OP_POW:
        case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
        case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
        case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            *w = p->r0; rd[0] = p->r1; rd[1] = p->r2; *nrd = 2; return 1;
        case OP_NOP:
            return 1;
        default:
            return 0;
    }
}

void op_touch(const Instruction *p, OpTouch *t) {
    *t = (OpTouch){ .w = -1, .to = -1 };
    if (op_simple(p, &t->w, t->r, &t->n)) return;
    switch (p->op) {
        case OP_JUMP: case OP_SKIP: case OP_STOP: case OP_TRY_START: case OP_TRY_END: return;
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: case OP_RETURN: case OP_THROW: case OP_STORE_VAR: case OP_STORE_LET: case OP_YIELD:
            t->n = 1; t->r[0] = p->r0;
            return;
        case OP_LOAD_VAR: t->w = p->r0; return;
        case OP_INDEX: case OP_FLOORDIV: case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_IN:
            t->w = p->r0; t->n = 2; t->r[0] = p->r1; t->r[1] = p->r2;
            return;
        case OP_BITNOT: case OP_LEN: case OP_WHOLE: case OP_SELF: case OP_MATH_SQRT: case OP_MATH_CALL: case OP_TO_FLOAT: case OP_ORD: case OP_CHR: case OP_ITER_START: case OP_ITER_INDEX: case OP_GET_PROPERTY: case OP_TO_TEXT:
        case OP_ITER_NEXT: case OP_ITER_NEXT2:   /* writes nothing when it jumps, as the loop is over: see loop_live */
            t->w = p->r0; t->n = 1; t->r[0] = p->r1;
            return;
        case OP_CHECK_TYPE: case OP_SAME_FUNCTION: t->n = 1; t->r[0] = p->r1; return;
        case OP_STORE_INDEX: case OP_APPEND: case OP_SET_PROPERTY: case OP_CHECK_UNPACK:
            t->n = 3; t->r[0] = p->r0; t->r[1] = p->r1; t->r[2] = p->r2;
            return;
        case OP_CALL: case OP_CALL_VALUE: case OP_CALL_METHOD: case OP_CALL_SELF_FAST: case OP_TAIL_CALL:   /* the object of a method, the arguments */
            t->w = p->r0; t->n = 1; t->r[0] = p->r1; t->from = p->r2 - 1; t->to = p->r2 + p->arg;
            return;
        case OP_SLICE: t->w = p->r0; t->n = 1; t->r[0] = p->r1; t->from = p->r2; t->to = p->r2 + 1; return;
        case OP_LIST_LITERAL: case OP_JOIN_TEXT: t->w = p->r0; t->from = p->r1; t->to = p->r1 + p->arg; return;
        case OP_DICT_LITERAL: t->w = p->r0; t->from = p->r1; t->to = p->r1 + 2 * p->arg; return;
        case OP_SHOW: t->from = p->r0; t->to = p->r0 + p->arg; return;
        default: t->to = 65535; return;   /* not known here: may read them all; an instruction names a register in 16 bits */
    }
}

/* Is register x overwritten before anything can read it, on every path
   from instruction k, also through the handlers of errors? Running out of
   budget counts as a read. */
static int reg_dead_walk(const Bytecode *bc, int k, int x, int *budget) {
    while (k >= 0 && k < bc->count) {
        if (--*budget < 0) return 0;
        const Instruction *p = &bc->code[k];
        OpTouch t;
        op_touch(p, &t);
        for (int j = 0; j < t.n; j++) if (t.r[j] == x) return 0;
        if (x >= t.from && x <= t.to) return 0;
        for (int e = 0; e < bc->exception_count; e++)
            if (k >= bc->exception_table[e].start_pc && k < bc->exception_table[e].end_pc && !reg_dead_walk(bc, bc->exception_table[e].handler_pc, x, budget)) return 0;
        if (p->op == OP_RETURN || p->op == OP_TAIL_CALL) return 1;
        int to = glow_jump_target(p);
        if (p->op == OP_JUMP || p->op == OP_SKIP || p->op == OP_STOP) { k = to; continue; }
        if (to >= 0 && !reg_dead_walk(bc, to, x, budget)) return 0;   /* no instruction that jumps has written anything */
        if (t.w == x) return 1;
        k++;
    }
    return 0;
}
int bc_reg_dead_from(const Bytecode *bc, int from, int x) {
    int budget = 48;
    return reg_dead_walk(bc, from, x, &budget);
}

/* Can instruction p, run by compiled code, change register r? Yes for any
   instruction this does not know. A call may use the registers from its
   arguments on, and a method call the one before them. */
int op_may_write(const Instruction *p, int r) {
    int w, rd[2], nrd;
    if (op_simple(p, &w, rd, &nrd)) return w == r;
    switch (p->op) {
        case OP_JUMP: case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: case OP_SKIP: case OP_STOP:
        case OP_STORE_VAR: case OP_STORE_LET: case OP_STORE_INDEX: case OP_SET_PROPERTY: case OP_SHOW: case OP_APPEND:
        case OP_RETURN: case OP_THROW: case OP_CHECK_UNPACK:
            return 0;
        case OP_LOAD_VAR: case OP_INDEX: case OP_SLICE: case OP_IN: case OP_GET_PROPERTY: case OP_CHECK_TYPE:
        case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_FLOORDIV: case OP_BITNOT:
        case OP_LIST_LITERAL: case OP_DICT_LITERAL: case OP_ITER_START: case OP_ITER_NEXT: case OP_ITER_INDEX: case OP_TO_TEXT: case OP_JOIN_TEXT:
            return p->r0 == r;
        case OP_ITER_NEXT2: return p->r0 == r || p->r2 == r;
        case OP_CALL: case OP_CALL_VALUE: case OP_CALL_METHOD: case OP_CALL_SELF_FAST:
            return p->r0 == r || r >= p->r2 - 1;
        default: return 1;
    }
}

/* The registers of p that can name any register holding the same value.
   Returns how many. Those of calls and literals are read by position. */
static int opt_operands(Instruction *p, unsigned short *o[3]) {
    switch (p->op) {
        case OP_INDEX: case OP_FLOORDIV: case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR: case OP_IN:
            o[0] = &p->r1; o[1] = &p->r2; return 2;
        case OP_MOVE: case OP_NEG: case OP_NOT: case OP_BITNOT: case OP_GET_PROPERTY: case OP_ITER_START:
            o[0] = &p->r1; return 1;
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: case OP_RETURN: case OP_THROW: case OP_STORE_VAR: case OP_STORE_LET:
            o[0] = &p->r0; return 1;
        case OP_SET_PROPERTY: o[0] = &p->r0; o[1] = &p->r1; return 2;
        case OP_STORE_INDEX: o[0] = &p->r0; o[1] = &p->r1; o[2] = &p->r2; return 3;
        default:
            if (!((p->op >= OP_ADD && p->op <= OP_NEQ) || (p->op >= OP_ADD_INT && p->op <= OP_EQ_INT))) return 0;
            o[0] = &p->r1; o[1] = &p->r2; return 2;
    }
}

/* The MOVE that put into register x what instruction i finds there, when
   nothing in between can change x or where it was copied from; else -1.
   shortcut: looks at the last 256 instructions only. In a dictionary with
   thousands of entries, looking further took the square of its length. */
static int opt_copied_by(const Bytecode *bc, const signed char *targets, int i, int x) {
    int b = i;
    do {
        if (targets[b] || --b < 0 || i - b > 256) return -1;
    } while (!op_may_write(&bc->code[b], x));
    if (bc->code[b].op != OP_MOVE) return -1;
    for (int k = b + 1; k < i; k++) if (op_may_write(&bc->code[k], bc->code[b].r1)) return -1;
    return b;
}

/* Is instruction i the last one before the start or the end of a try range? The
   error of a built-in is noticed one instruction late, so a NOP there keeps it
   on its side (see try_unwind and NODE_TRY_CATCH in compiler.c). */
static int opt_ends_range(const Bytecode *bc, int i) {
    for (int k = 0; k < bc->exception_count; k++)
        if (bc->exception_table[k].start_pc == i + 1 || bc->exception_table[k].end_pc == i + 1) return 1;
    return 0;
}

/* Takes the other NOPs out; whatever names an instruction gets its new number. */
static void opt_drop_nops(Bytecode *bc) {
    int *now = malloc(sizeof(int) * ((size_t)bc->count + 1)), n = 0;
    if (!now) return;
    for (int i = 0; i < bc->count; i++) { now[i] = n; n += bc->code[i].op != OP_NOP || opt_ends_range(bc, i); }
    now[bc->count] = n;
    for (int i = 0; i < bc->count; i++) {
        Instruction *p = &bc->code[i];
        int to = glow_jump_target(p);
        if (to >= 0 && to <= bc->count) p->arg = now[to];
        if (now[i + 1] > now[i]) bc->code[now[i]] = *p;
    }
    for (int k = 0; k < bc->exception_count; k++) {
        ExceptionEntry *e = &bc->exception_table[k];
        e->start_pc = now[e->start_pc]; e->end_pc = now[e->end_pc]; e->handler_pc = now[e->handler_pc];
    }
    bc->count = n;
    free(now);
}

void optimize_bytecode(Bytecode *bc) {
    if (!bc || bc->count == 0) return;

    // Pass 1: Identify all jump targets to define basic block boundaries.
    // A catch block is one too: a throw anywhere in its try lands there.
    signed char *is_jump_target = calloc(bc->count, sizeof(signed char));
    for (int i = 0; i < bc->count; i++) {
        int t = glow_jump_target(&bc->code[i]);
        if (t >= 0 && t < bc->count) is_jump_target[t] = 1;
    }
    for (int k = 0; k < bc->exception_count; k++) {
        int t = bc->exception_table[k].handler_pc;
        if (t >= 0 && t < bc->count) is_jump_target[t] = 1;
    }

    // Determine the number of registers actually used so the per-register
    // tracking tables are sized dynamically instead of being hard-capped at
    // 1024 (which silently disabled optimization for programs using more
    // registers than that).
    int max_reg = -1;
    for (int i = 0; i < bc->count; i++) {
        Instruction *inst = &bc->code[i];
        if (inst->r0 >= 0 && inst->r0 > max_reg) max_reg = inst->r0;
        if (inst->r1 >= 0 && inst->r1 > max_reg) max_reg = inst->r1;
        if (inst->r2 >= 0 && inst->r2 > max_reg) max_reg = inst->r2;
    }
    int nregs = max_reg + 1;
    if (nregs < 0) nregs = 0;

    Value *const_vals = nregs ? calloc(nregs, sizeof(Value)) : NULL;
    signed char *is_const = nregs ? calloc(nregs, sizeof(signed char)) : NULL;
    unsigned char *reg_types = nregs ? calloc(nregs, sizeof(unsigned char)) : NULL; // 0=Unknown, 1=Int, 2=Float, 3=String, 4=Bool

    // Pass 2: Type Inference and Constant Folding (Multi-pass dataflow propagation)
    for (int pass = 0; pass < 3; pass++) {
    /* Each pass starts with no known constants: what a register held at the
       end of the code says nothing about what it holds at the start. */
    if (nregs) memset(is_const, 0, nregs * sizeof(*is_const));
    for (int i=0; i < bc->count; i++) {
        Instruction *inst = &bc->code[i];

        // If this instruction is a jump target, it starts a new basic block.
        // We invalidate constant tracking because jump sources may differ,
        // but preserve inferred variable types across loop boundaries.
        if (is_jump_target[i]) {
            memset(is_const, 0, nregs * sizeof(*is_const));
        }

        if (inst->op == OP_CONST_INT) {
            if (inst->r0 < nregs) {
                is_const[inst->r0] = 1;
                const_vals[inst->r0] = value_int(inst->arg);
                reg_types[inst->r0] = 1;
            }
            inst->type = 1;
        }
        else if (inst->op == OP_CONST_FLOAT) {
            if (inst->r0 < nregs) {
                /* No longer the integer constant it may have held before
                   (leaving that set folded `1 + 0.5` as if 0.5 were the old
                   integer). */
                is_const[inst->r0] = 0;
                reg_types[inst->r0] = 2;
            }
            inst->type = 2;
        }
        else if (inst->op == OP_CONST_STRING) {
            if (inst->r0 < nregs) {
                is_const[inst->r0] = 0;
                reg_types[inst->r0] = 3;
            }
            inst->type = 3;
        }
        else if (inst->op == OP_CONST_BOOL) {
            if (inst->r0 < nregs) {
                is_const[inst->r0] = 1;
                const_vals[inst->r0] = value_bool(inst->arg);
                reg_types[inst->r0] = 4;
            }
            inst->type = 4;
        }
        else if (inst->op == OP_ADD || inst->op == OP_SUB || inst->op == OP_MUL || inst->op == OP_DIV) {
            int r0 = inst->r0;
            int r1 = inst->r1;
            int r2 = inst->r2;
            int folded = 0;
            
            if (r1 < nregs && r2 < nregs) {
                // Type Inference
                if (reg_types[r1] == 1 && reg_types[r2] == 1) {
                    if (r0 < nregs) reg_types[r0] = 1;
                    inst->type = 1;
                    if (inst->op == OP_ADD) inst->op = OP_ADD_INT;
                    else if (inst->op == OP_SUB) inst->op = OP_SUB_INT;
                    else if (inst->op == OP_MUL) inst->op = OP_MUL_INT;
                } else if (reg_types[r1] == 2 || reg_types[r2] == 2) {
                    if (r0 < nregs) reg_types[r0] = 2;
                    inst->type = 2;
                }
                
                // Constant folding
                if (is_const[r1] && is_const[r2]) {
                    Value v1 = const_vals[r1];
                    Value v2 = const_vals[r2];
                    if (GET_TYPE(v1) == VAL_INT && GET_TYPE(v2) == VAL_INT) {
                        int64_t i1 = AS_INT(v1);
                        int64_t i2 = AS_INT(v2);
                        int64_t res = 0;
                        int ok = 1;
                        if (inst->op == OP_ADD || inst->op == OP_ADD_INT) res = i1 + i2;
                        else if (inst->op == OP_SUB || inst->op == OP_SUB_INT) res = i1 - i2;
                        else if (inst->op == OP_MUL || inst->op == OP_MUL_INT) res = i1 * i2;
                        else if (inst->op == OP_DIV) { if (i2 != 0 && i1 % i2 == 0) res = i1 / i2; else ok = 0; }
                        
                        if (ok && res >= INT32_MIN && res <= INT32_MAX && fits_int48(res)) {
                            inst->op = OP_CONST_INT;
                            inst->arg = (int)res;
                            folded = 1;
                            if (r0 < nregs) {
                                is_const[r0] = 1;
                                const_vals[r0] = value_int(res);
                                reg_types[r0] = 1;
                            }
                            inst->type = 1;
                        }
                    }
                }
            }
            /* A result that was not folded is not a known constant. */
            if (!folded && r0 < nregs) is_const[r0] = 0;
        }
        else if (inst->op >= OP_LT && inst->op <= OP_EQ) {
            int r1 = inst->r1;
            int r2 = inst->r2;
            if (inst->r0 < nregs) is_const[inst->r0] = 0;
            if (r1 < nregs && r2 < nregs) {
                if (reg_types[r1] == 1 && reg_types[r2] == 1) {
                    if (inst->op == OP_LT) inst->op = OP_LT_INT;
                    else if (inst->op == OP_GT) inst->op = OP_GT_INT;
                    else if (inst->op == OP_LTE) inst->op = OP_LTE_INT;
                    else if (inst->op == OP_GTE) inst->op = OP_GTE_INT;
                    else if (inst->op == OP_EQ) inst->op = OP_EQ_INT;
                }
            }
        }
        else if (inst->op == OP_MOVE) {
            if (inst->r1 < nregs && inst->r0 < nregs) {
                is_const[inst->r0] = is_const[inst->r1];
                const_vals[inst->r0] = const_vals[inst->r1];
                reg_types[inst->r0] = reg_types[inst->r1];
                inst->type = reg_types[inst->r1];
            }
        }
        else if (inst->op == OP_CHECK_TYPE) {
            /* Past the check the register holds the declared type (a float
               check may have turned an int constant into a float). */
            static const unsigned char known[GT_COUNT] = { 0, 1, 2, 4, 3, 0, 0, 0 };
            if (inst->r0 < nregs) {
                is_const[inst->r0] = 0;
                reg_types[inst->r0] = inst->arg > 0 && inst->arg < GT_COUNT ? known[inst->arg] : 0;
            }
        } else {
            if (inst->r0 < nregs) {
                is_const[inst->r0] = 0;
            }
            /* The two-value loop step also writes r2. */
            if (inst->op == OP_ITER_NEXT2 && inst->r2 < nregs) { is_const[inst->r2] = 0; reg_types[inst->r0] = 0; reg_types[inst->r2] = 0; }
        }
    }
    }

    // Pass 3: Scalar Replacement
    int *virtual_bases = nregs ? calloc(nregs, sizeof(int)) : NULL;
    int *virtual_sizes = nregs ? calloc(nregs, sizeof(int)) : NULL;
    for (int j=0; j<nregs; j++) { virtual_bases[j] = -1; virtual_sizes[j] = 0; }

    for (int i=0; i < bc->count; i++) {
        Instruction *inst = &bc->code[i];

        if (is_jump_target[i]) {
            for (int j=0; j<nregs; j++) { virtual_bases[j] = -1; virtual_sizes[j] = 0; }
        }

        if (inst->op == OP_LIST_LITERAL && inst->is_stack_alloc && inst->arg <= 4) {
            if (inst->r0 < nregs) {
                virtual_bases[inst->r0] = inst->r1;
                virtual_sizes[inst->r0] = inst->arg;
                inst->op = OP_NOP;
            }
        }
        else if (inst->op == OP_INDEX) {
            int coll_reg = inst->r1;
            int idx_reg = inst->r2;
            if (coll_reg < nregs && virtual_bases[coll_reg] != -1) {
                if (idx_reg < nregs && is_const[idx_reg]) {
                    int k = (int)AS_INT(const_vals[idx_reg]);
                    if (k >= 0 && k < virtual_sizes[coll_reg]) {
                        inst->op = OP_MOVE;
                        inst->r1 = virtual_bases[coll_reg] + k;
                    }
                }
            }
        }
        else if (inst->op == OP_LEN) {
             int coll_reg = inst->r1;
             if (coll_reg < nregs && virtual_bases[coll_reg] != -1) {
                 inst->op = OP_CONST_INT;
                 inst->arg = virtual_sizes[coll_reg];
             }
        }
        else if (inst->op == OP_STORE_INDEX) {
            int coll_reg = inst->r0;
            int idx_reg = inst->r1;
            int src_reg = inst->r2;
            if (coll_reg < nregs && virtual_bases[coll_reg] != -1) {
                if (idx_reg < nregs && is_const[idx_reg]) {
                    int k = (int)AS_INT(const_vals[idx_reg]);
                    if (k >= 0 && k < virtual_sizes[coll_reg]) {
                        inst->op = OP_MOVE;
                        inst->r0 = virtual_bases[coll_reg] + k;
                        inst->r1 = src_reg;
                    }
                }
            }
        }
    }
    
    // Pass 4.5: Devirtualize CALL_VALUE
    for (int i = 0; i < bc->count - 1; i++) {
        Instruction *load = &bc->code[i];
        Instruction *call = &bc->code[i+1];
        if (load->op == OP_LOAD_VAR && call->op == OP_CALL_VALUE && load->r0 == call->r1) {
            const char *name = glow_vm->globals.names[load->arg];
            FuncEntry *fe = func_get(name);
            /* Not for a name the program assigns to: the variable may hold
               something else than the function by the time this runs. */
            if (fe && fe->body && !glow_name_reassigned(name)) {
                call->op = OP_CALL;
                call->ptr = (intptr_t)name;
                load->op = OP_NOP;
            }
        }
    }
    
    // Pass 5: Tail Call & Self-Call Fast Optimization (Early Decision)
    for (int i = 0; i < bc->count; i++) {
        Instruction *pc = &bc->code[i];

        if (pc->op == OP_CALL || pc->op == OP_CALL_VALUE || pc->op == OP_CALL_SELF_FAST) {
            int check;
            int next_idx = opt_return_after(bc, i, pc->op == OP_CALL_SELF_FAST, &check);
            if (next_idx >= 0) {
                // Only tail-call when the target is a plain function. A class
                // constructor compiles to OP_CALL_VALUE loading the class, and
                // its result is the freshly-built instance, not the callee's
                // return value. The tail path forwards the callee's return, so
                // TCO'ing a constructor drops the instance (`return Foo(x)` then
                // yields a corrupt value). Named funcs and self-calls are safe;
                // a dynamic OP_CALL_VALUE callee (class/lambda/method) is not.
                int tco_safe = 0;
                /* Fast paths copy at most param_count arguments without a
                   check, so a call with too many stays an ordinary call,
                   which reports the error. */
                /* A function with a ...rest parameter is called the ordinary
                   way, which packs its extra arguments. */
                if (pc->op == OP_CALL_SELF_FAST) {
                    tco_safe = bc->owner && !bc->owner->rest_param && pc->arg <= bc->owner->param_count;
                } else if (pc->op == OP_CALL && pc->ptr) {
                    FuncEntry *fe = func_get((const char*)pc->ptr);
                    if (fe && fe->body && !fe->rest_param && pc->arg <= fe->param_count) tco_safe = 1;
                }
                if (tco_safe && !opt_in_try(bc, i)) {
                    pc->op = OP_TAIL_CALL;
                    bc->code[next_idx].op = OP_NOP;
                    if (check >= 0) bc->code[check].op = OP_NOP;
                    continue;
                }
            }
        }

        // 2. Self-Call Fast Path (if not already TCO'd)
        if (pc->op == OP_CALL) {
             const char *name = (const char*)pc->ptr;
             if (name && bc->owner && bc->owner->name && strcmp(name, bc->owner->name) == 0 && !bc->owner->rest_param && pc->arg <= bc->owner->param_count) {
                 pc->op = OP_CALL_SELF_FAST;
                 
                 // Re-check for TCO after patching to SELF_FAST
                 int check;
                 int next_idx = opt_return_after(bc, i, 1, &check);
                 if (next_idx >= 0 && !opt_in_try(bc, i)) {
                     pc->op = OP_TAIL_CALL;
                     bc->code[next_idx].op = OP_NOP;
                     if (check >= 0) bc->code[check].op = OP_NOP;
                 }
             }
        }
        }
    // Pass 6: Method Devirtualization
    for (int i = 0; i < bc->count - 1; i++) {
        Instruction *pc = &bc->code[i];
        if (pc->op == OP_GET_PROPERTY) {
            int next_idx = i + 1;
            while (next_idx < bc->count && bc->code[next_idx].op == OP_NOP) next_idx++;
            if (next_idx < bc->count && bc->code[next_idx].op == OP_CALL_VALUE) {
                Instruction *call_pc = &bc->code[next_idx];
                if (pc->r0 == call_pc->r1) {
                    call_pc->op = OP_CALL_METHOD;
                    call_pc->ptr = pc->ptr; // name of method
                    // r1 of OP_CALL_METHOD needs the object
                    call_pc->r1 = pc->r1;
                    
                    // We can eliminate OP_GET_PROPERTY
                    pc->op = OP_NOP;
                }
            }
        }
    }

    /* Pass 7: an operand that a MOVE copied into a temporary is read from where
       it came from, and the MOVE goes when nothing else reads the temporary.
       A MOVE into a variable always stays, as a closure made later reads it. */
    signed char *is_local = calloc((size_t)nregs + 1, 1);
    int *reads = calloc((size_t)nregs + 1, sizeof(int));   /* per register: instructions that may read it */
    for (int k = 0; bc->owner && k < bc->owner->local_count; k++)
        if (bc->owner->local_regs[k] < nregs) is_local[bc->owner->local_regs[k]] = 1;
    for (int i = 0; i < bc->count; i++) {
        OpTouch t;
        if (bc->code[i].op == OP_LAMBDA) continue;   /* reads variables only */
        op_touch(&bc->code[i], &t);
        for (int k = 0; k < t.n; k++) reads[t.r[k]]++;
        for (int r = t.from; r <= t.to && r < nregs; r++) if (r >= 0) reads[r]++;
    }
    for (int i = 0; i < bc->count; i++) {
        unsigned short *o[3];
        for (int k = opt_operands(&bc->code[i], o); k-- > 0;) {
            int temp = *o[k], b = is_local[temp] ? -1 : opt_copied_by(bc, is_jump_target, i, temp);
            if (b < 0) continue;
            *o[k] = bc->code[b].r1;
            reads[*o[k]]++;
            if (--reads[temp] && !bc_reg_dead_from(bc, b + 1, temp)) continue;
            bc->code[b].op = OP_NOP;
            reads[bc->code[b].r1]--;
        }
    }

    free(reads);
    opt_drop_nops(bc);
    free(is_local);
    free(virtual_bases);
    free(virtual_sizes);
    free(const_vals);
    free(is_const);
    free(reg_types);
    free(is_jump_target);
}
