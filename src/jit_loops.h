/* Loops over whole numbers, compiled a second time (included by jit.c).

   The ordinary compiled code keeps every variable in the register file R and
   checks the type of every operand of every instruction. An inner loop that
   only counts, compares, calculates with whole numbers and reads or writes
   lists gets a second copy, placed before its first instruction. That copy
   checks the types of its variables once, at its start, and keeps them in
   CPU registers.

   The copy never has to finish an instruction it cannot do: a sum that leaves
   the 48-bit range, a list item that is not a whole number, a call. All
   checks of an instruction come before it changes anything, so the copy then
   writes the variables the program still needs back to R and jumps to that
   same instruction in the ordinary code. The ordinary code does not change.

   A global counts as a variable too: nothing but this thread can look at it
   until another thread gets its turn, and the copy writes back before that.

   A call of a small function that only calculates is written into the copy
   (loop_widen). Nothing it does can be seen from outside, so when something
   in it cannot be done, the ordinary code makes the call from its start.

   This part finds out what the copy needs to know; jit.c emits it. */

#define LOOP_VARS 64          /* a bit per variable */
#define LOOP_REGS 65536       /* an instruction names a register in 16 bits; from here on, the globals */
#define LOOP_CALLS 8          /* calls written into a copy, */
                              /* LOOP_CALLEE (jit.c): the instructions of such a function, */
#define LOOP_CALL_REGS 256    /* and the registers of all of them: they lie above the frame, where the stack always has 512 left */
#define LOOP_SPLITS 32        /* registers with more than one lifetime, and those lifetimes */
#define LOOP_LIVES 255
#define LOOP_MAX_MISSES 64    /* shortcut: after leaving the copy in the middle this often, a loop stays in the ordinary code for good */

/* What the copy knows about a variable. A whole number may be in a CPU
   register; all others stay in R. */
enum { LV_UNKNOWN, LV_INT, LV_BOOL, LV_LIST, LV_ITER, LV_ANY };   /* LV_ITER: a `for each` over a list */
enum { LR_NOT_REACHED, LR_FAST, LR_LEAVE };   /* per instruction */

typedef struct {
    const Bytecode *bc;                 /* the function, or wide */
    const unsigned char *targets;
    Bytecode wide;                      /* the function with the calls of the loop replaced by what they call */
    int *from, *start;                  /* per instruction of wide: the one of the function it stands for, and the first that stands for the same call */
    int ncalls;
    const FuncEntry *callee[LOOP_CALLS];   /* what was written in: the copy is right while each still has that body */
    const Bytecode *body[LOOP_CALLS];
    int head, end;
    int globals;                        /* how many the program has */
    int calls;                          /* only looking: calls that can be written in count as possible */
    int own_regs;                       /* the registers of the function; from here on, those of functions written in */
    int n;                              /* variables */
    int name[LOOP_VARS];                /* a register, LOOP_REGS + the slot of a global, or after those a lifetime of a split register */
    int reg[LOOP_VARS];                 /* where in R, or LOOP_REGS + the slot of a global */
    int nsplits, split_reg[LOOP_SPLITS];
    unsigned char *split[LOOP_SPLITS];  /* per instruction 1 + the lifetime that may be read from there on, or 0; then the same for what each instruction writes */
    int nlives, live_reg[LOOP_LIVES];   /* the lifetimes, and the register of each */
    unsigned char kind[LOOP_VARS];
    int uses[LOOP_VARS];
    uint64_t written;                   /* variables the copy writes */
    uint64_t apart[LOOP_VARS];          /* variables needed at the same time */
    unsigned char *run;                 /* per instruction of the loop, from head */
    unsigned char *at;                  /* per register or global: 1 + its variable, or 0 */
    uint64_t *live;                     /* per instruction of the function: what may be read from there on */
} LoopPlan;

/* What one instruction reads and writes, as kinds (LV_UNKNOWN: a value of any
   kind, the same for a move's two sides). */
typedef struct { int w, wkind, n, r[3], rkind[3], truth, moves, equal; } LoopOp;

/* Can a call of the function be written into a copy? It must be short, only
   calculate, and only jump forward. Marks the instructions that can run. */
static int loop_callee(const FuncEntry *fe, unsigned char *runs) {
    const Bytecode *body = fe->body;
    if (body->count > LOOP_CALLEE || body->exception_count) return 0;
    memset(runs, 0, LOOP_CALLEE + 1);
    runs[0] = 1;
    for (int i = 0; i < body->count; i++) {
        const Instruction *p = &body->code[i];
        if (!runs[i]) continue;
        switch (p->op) {
            case OP_RETURN: continue;
            case OP_JUMP: case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
                if (p->arg <= i || p->arg >= body->count) return 0;
                runs[p->arg] = 1;
                if (p->op == OP_JUMP) continue;
                break;
            case OP_NOP: case OP_MOVE: case OP_CONST_INT: case OP_CONST_BOOL: case OP_LOAD_VAR:
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
            case OP_MOD: case OP_FLOORDIV: case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR:
            case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
            case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            case OP_NEG: case OP_BITNOT: case OP_NOT: case OP_INDEX:
                break;
            default: return 0;
        }
        runs[i + 1] = 1;
    }
    return !runs[body->count];
}

/* The function whose call instruction i can be written into the copy, or NULL. */
static const FuncEntry *loop_small(const Bytecode *bc, int i, unsigned char *runs) {
    const Instruction *p = &bc->code[i];
    if (p->op != OP_CALL || !p->ptr) return NULL;
    const FuncEntry *fe = func_get((const char *)p->ptr);
    return jit_direct_target(p, fe) && !jit_calls_nested(bc, p, fe) && loop_callee(fe, runs) ? fe : NULL;
}

static int loop_const_before(const LoopPlan *l, int i, int *c) {
    const Instruction *p = &l->bc->code[i];
    if (i <= l->head || l->targets[i] || p[-1].op != OP_CONST_INT || p[-1].r0 != p->r2 || p->r1 == p->r2) return 0;
    *c = p[-1].arg;
    return 1;
}

/* `skip` and `stop` are jumps too; -1: a `stop` outside any loop. */
static int loop_jumps(const Instruction *p) { return p->op == OP_JUMP || ((p->op == OP_SKIP || p->op == OP_STOP) && p->arg >= 0); }

static int loop_op_raw(const LoopPlan *l, int i, LoopOp *o) {
    const Instruction *p = &l->bc->code[i];
    int c;
    memset(o, 0, sizeof(*o));
    o->w = -1;
    switch (p->op) {
        case OP_NOP: return 1;
        case OP_JUMP: case OP_SKIP: case OP_STOP: return loop_jumps(p);
        case OP_CONST_INT: o->w = p->r0; o->wkind = LV_INT; return 1;
        case OP_CONST_BOOL: o->w = p->r0; o->wkind = LV_BOOL; return 1;
        case OP_MOVE: o->w = p->r0; o->r[0] = p->r1; o->n = 1; o->moves = 1; return 1;
        case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET:
            if (l->bc->captures || p->arg < 0 || p->arg >= l->globals || !global_slot_declared(p->arg)) return 0;
            o->n = o->moves = 1;
            if (p->op == OP_LOAD_VAR) { o->w = p->r0; o->r[0] = LOOP_REGS + p->arg; }
            else { o->w = LOOP_REGS + p->arg; o->r[0] = p->r0; }
            return 1;
        case OP_SHL: case OP_SHR:
            if (!loop_const_before(l, i, &c) || c < 0 || c > 46) return 0;
            goto two_ints;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
        case OP_MOD: case OP_FLOORDIV: case OP_BITAND: case OP_BITOR: case OP_BITXOR:
        two_ints:
            o->w = p->r0; o->wkind = LV_INT;
            o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->rkind[0] = o->rkind[1] = LV_INT;
            return 1;
        case OP_EQ: case OP_NEQ:   /* two whole numbers or two bools */
            o->w = p->r0; o->wkind = LV_BOOL;
            o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->equal = 1;
            return 1;
        case OP_LT: case OP_GT: case OP_LTE: case OP_GTE:
        case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            o->w = p->r0; o->wkind = LV_BOOL;
            o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->rkind[0] = o->rkind[1] = LV_INT;
            return 1;
        case OP_NEG: case OP_BITNOT:
            o->w = p->r0; o->wkind = LV_INT; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_INT;
            return 1;
        case OP_NOT:
            o->w = p->r0; o->wkind = LV_BOOL; o->n = 1; o->r[0] = p->r1; o->truth = 1;
            return 1;
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
            o->n = 1; o->r[0] = p->r0; o->truth = 1;
            return 1;
        case OP_INDEX:
            if (p->type) return 0;   /* a buffer so far */
            o->w = p->r0; o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->rkind[0] = LV_LIST; o->rkind[1] = LV_INT;
            return 1;
        case OP_STORE_INDEX:
            if (p->type) return 0;
            o->n = 3; o->r[0] = p->r0; o->r[1] = p->r1; o->r[2] = p->r2; o->rkind[0] = LV_LIST; o->rkind[1] = LV_INT;
            return 1;
        case OP_ITER_NEXT:
            if (p->arg >= l->head && p->arg <= l->end) return 0;   /* its end is the loop's */
            o->w = p->r0; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_ITER;
            return 1;
        case OP_CALL: { unsigned char runs[LOOP_CALLEE + 1]; return l->calls && loop_small(l->bc, i, runs); }
        default: return 0;
    }
}

/* The name of a lifetime, from an entry of split. */
static int loop_life(const LoopPlan *l, int entry) { return LOOP_REGS + l->globals + entry - 1; }

/* What instruction i does to the variables; 0 when the copy cannot do it. */
static int loop_op(const LoopPlan *l, int i, LoopOp *o) {
    if (!loop_op_raw(l, i, o)) return 0;
    for (int s = 0; s < l->nsplits; s++) {
        for (int k = 0; k < o->n; k++) if (o->r[k] == l->split_reg[s]) o->r[k] = loop_life(l, l->split[s][i]);
        if (o->w == l->split_reg[s]) o->w = loop_life(l, l->split[s][l->bc->count + 1 + i]);
    }
    return 1;
}

/* Where in at register, global or lifetime r is, or -1. */
static int loop_place(const LoopPlan *l, int r) {
    int regs = l->bc->local_count;
    if (r >= LOOP_REGS) return r - LOOP_REGS < l->globals + l->nlives ? regs + r - LOOP_REGS : -1;
    return r >= 0 && r < regs ? r : -1;
}
/* The variable of register or global r, or -1; add makes one. */
static int loop_var(LoopPlan *l, int r, int add) {
    int k = loop_place(l, r);
    if (k < 0) return -1;
    if (l->at[k]) return l->at[k] - 1;
    if (!add || l->n == LOOP_VARS) return -1;
    l->name[l->n] = r;
    l->reg[l->n] = r >= LOOP_REGS + l->globals ? l->live_reg[r - LOOP_REGS - l->globals] : r;
    l->at[k] = (unsigned char)(l->n + 1);
    return l->n++;
}
static uint64_t loop_bit(int v) { return v < 0 ? 0 : (uint64_t)1 << v; }

static int loop_next(const LoopPlan *l, int i, int next[2]) {
    const Instruction *p = &l->bc->code[i];
    int n = 0;
    if (!loop_jumps(p)) next[n++] = i + 1;
    if (loop_jumps(p) || p->op == OP_JUMP_IF_FALSE || p->op == OP_JUMP_IF_TRUE || p->op == OP_ITER_NEXT) next[n++] = p->arg;
    return n;
}
static int loop_inside(const LoopPlan *l, int i) { return i >= l->head && i <= l->end; }

/* Which instructions the copy has: those reached from the head by
   instructions it can do. Returns 0 when it cannot do even one full round. */
static int loop_reach(LoopPlan *l, const unsigned char *leave) {
    int round = 0, more = 1;
    memset(l->run, LR_NOT_REACHED, (size_t)(l->end - l->head + 1));
    l->run[0] = LR_FAST;   /* settled below, like the others */
    while (more) {
        more = 0;
        for (int i = l->head; i <= l->end; i++) {
            LoopOp o;
            int next[2];
            if (l->run[i - l->head] == LR_NOT_REACHED) continue;
            if (leave[i - l->head] || !loop_op(l, i, &o)) { l->run[i - l->head] = LR_LEAVE; continue; }
            for (int k = loop_next(l, i, next); k-- > 0;) {
                if (next[k] == l->head) round = 1;
                if (loop_inside(l, next[k]) && l->run[next[k] - l->head] == LR_NOT_REACHED) { l->run[next[k] - l->head] = LR_FAST; more = 1; }
            }
        }
    }
    return round && l->run[0] == LR_FAST;
}

/* Gives variable v the kind an instruction needs; 0 when it has another. */
static int loop_kind(LoopPlan *l, int v, int kind, int *changed) {
    if (!kind || l->kind[v] == kind) return 1;
    if (l->kind[v]) return 0;
    l->kind[v] = (unsigned char)kind;
    *changed = 1;
    return 1;
}

/* The registers an instruction may read, r and all in from..to, and the one it
   always writes before the next instruction, or -1. */
typedef struct { int w, n, r[3], from, to; } LoopTouch;
static void loop_touch(const Instruction *p, LoopTouch *t) {
    *t = (LoopTouch){ .w = -1, .to = -1 };
    if (jit_simple_rw(p, &t->w, t->r, &t->n)) return;
    switch (p->op) {
        case OP_JUMP: case OP_SKIP: case OP_STOP: return;
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE: case OP_RETURN: case OP_THROW: case OP_STORE_VAR: case OP_STORE_LET:
            t->n = 1; t->r[0] = p->r0;
            return;
        case OP_LOAD_VAR: t->w = p->r0; return;
        case OP_INDEX: case OP_FLOORDIV: case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR:
            t->w = p->r0; t->n = 2; t->r[0] = p->r1; t->r[1] = p->r2;
            return;
        case OP_BITNOT: case OP_ITER_START: case OP_GET_PROPERTY:
        case OP_ITER_NEXT:   /* writes nothing when it jumps, as the loop is over: see loop_live */
            t->w = p->r0; t->n = 1; t->r[0] = p->r1;
            return;
        case OP_CHECK_TYPE: t->n = 1; t->r[0] = p->r1; return;
        case OP_STORE_INDEX: case OP_APPEND: case OP_SET_PROPERTY: case OP_CHECK_UNPACK:
            t->n = 3; t->r[0] = p->r0; t->r[1] = p->r1; t->r[2] = p->r2;
            return;
        case OP_CALL: case OP_CALL_VALUE: case OP_CALL_METHOD: case OP_CALL_SELF_FAST:   /* the object of a method, the arguments */
            t->w = p->r0; t->n = 1; t->r[0] = p->r1; t->from = p->r2 - 1; t->to = p->r2 + p->arg;
            return;
        case OP_LIST_LITERAL: t->w = p->r0; t->from = p->r1; t->to = p->r1 + p->arg; return;
        case OP_DICT_LITERAL: t->w = p->r0; t->from = p->r1; t->to = p->r1 + 2 * p->arg; return;
        case OP_SHOW: t->from = p->r0; t->to = p->r0 + p->arg; return;
        default: t->to = LOOP_REGS - 1; return;   /* not known here: may read them all */
    }
}

static int loop_falls(const Instruction *p) { return !loop_jumps(p) && p->op != OP_RETURN; }

static void loop_unsplit(LoopPlan *l) {
    while (l->nsplits) free(l->split[--l->nsplits]);
    l->nlives = 0;
}

static int loop_root(int *part, int i) {
    while (part[i] != i) i = part[i] = part[part[i]];
    return i;
}

/* The compiler uses a register again when its value is not needed any more,
   often for another kind. This gives each such lifetime of register r a name
   of its own; 0 when the loop has only one. A lifetime is all instructions
   that a value written once, or one of several written on the ways there, may
   reach before it is last read. */
static int loop_split(LoopPlan *l, int r) {
    const Bytecode *bc = l->bc;
    int n = bc->count, first = l->nlives, ok = 0;
    if (r < 0 || r >= LOOP_REGS || l->nsplits == LOOP_SPLITS) return 0;
    for (int s = 0; s < l->nsplits; s++) if (l->split_reg[s] == r) return 0;
    int written = 0;   /* if not in the loop, all of it reads the one value from before */
    for (int i = l->head; i <= l->end && !written; i++) { LoopTouch t; loop_touch(&bc->code[i], &t); written = t.w == r; }
    if (!written) return 0;
    unsigned char *split = calloc((size_t)n + 1, 2), *writes = calloc((size_t)n + 1, 2), *live = writes + n + 1;
    int *part = malloc(sizeof(int) * ((size_t)n + 1));
    if (!split || !writes || !part) goto done;
    for (int changed = 1; changed;) {
        changed = 0;
        for (int i = n - 1; i >= 0; i--) {
            const Instruction *p = &bc->code[i];
            int to = glow_jump_target(p), now = loop_falls(p) && live[i + 1];
            LoopTouch t;
            loop_touch(p, &t);
            if (t.w == r) { writes[i] = 1; now = 0; }
            if (r >= t.from && r <= t.to) now = 1;
            for (int k = 0; k < t.n; k++) if (t.r[k] == r) now = 1;
            if (to >= 0 && live[to]) now = 1;
            for (int k = 0; k < bc->exception_count; k++)
                if (i >= bc->exception_table[k].start_pc && i < bc->exception_table[k].end_pc && live[bc->exception_table[k].handler_pc]) now = 1;
            if (now != live[i]) { live[i] = (unsigned char)now; changed = 1; }
        }
    }
    for (int i = 0; i <= n; i++) part[i] = i;
    for (int i = 0; i < n; i++) {
        const Instruction *p = &bc->code[i];
        int to = glow_jump_target(p);
        if (!live[i]) continue;
        if (loop_falls(p) && live[i + 1] && !writes[i]) part[loop_root(part, i + 1)] = loop_root(part, i);
        if (to >= 0 && live[to]) part[loop_root(part, to)] = loop_root(part, i);
        for (int k = 0; k < bc->exception_count; k++) {
            int h = bc->exception_table[k].handler_pc;
            if (i >= bc->exception_table[k].start_pc && i < bc->exception_table[k].end_pc && live[h]) part[loop_root(part, h)] = loop_root(part, i);
        }
    }
    for (int i = l->head; i <= l->end + 1; i++) {
        int root = live[i] ? loop_root(part, i) : 0;
        if (live[i] && !split[root]) {
            if (l->nlives == LOOP_LIVES) goto done;
            l->live_reg[l->nlives++] = r;
            split[root] = (unsigned char)l->nlives;
        }
        if (live[i]) split[i] = split[root];
        if (i == l->head || !writes[i - 1]) continue;
        if (!live[i]) {   /* written and never read */
            if (l->nlives == LOOP_LIVES) goto done;
            l->live_reg[l->nlives++] = r;
            split[n + 1 + i - 1] = (unsigned char)l->nlives;
        } else split[n + 1 + i - 1] = split[i];
    }
    ok = l->nlives - first > 1;
    for (int i = 0; i < n; i++) if (live[i]) split[i] = split[loop_root(part, i)];
done:
    if (ok) { l->split_reg[l->nsplits] = r; l->split[l->nsplits++] = split; }
    else { free(split); l->nlives = first; }
    free(writes); free(part);
    return ok;
}

/* Splits what instruction i reads and writes, or else what a move does, as
   the wrong kind may have come from there; 0 when nothing is left to split. */
static int loop_split_at(LoopPlan *l, int i) {
    LoopOp o;
    loop_op_raw(l, i, &o);
    int did = loop_split(l, o.w);
    for (int k = 0; k < o.n; k++) did |= loop_split(l, o.r[k]);
    for (int j = l->head; !did && j <= l->end; j++)
        if (l->run[j - l->head] == LR_FAST && loop_op_raw(l, j, &o) && o.moves) did = loop_split(l, o.w) || loop_split(l, o.r[0]);
    return did;
}

/* Finds every variable's kind. An instruction that needs a variable to be
   two things gets its registers split; if that was done already, it is left
   to the ordinary code. Then the search starts again. */
static int loop_kinds(LoopPlan *l, unsigned char *leave) {
    int whole = 0;   /* too many variables when registers are split */
    LoopOp *ops = malloc(sizeof(LoopOp) * (size_t)(l->end - l->head + 1));   /* with variables for registers */
    int i, full, done = 0;
    if (!ops) return 0;
again:
    if (!loop_reach(l, leave)) goto end;
    memset(l->kind, 0, sizeof(l->kind));
    for (i = l->head; i <= l->end; i++) {
        LoopOp *o = &ops[i - l->head];
        if (l->run[i - l->head] != LR_FAST) continue;
        loop_op(l, i, o);
        if (o->w >= 0 && (o->w = loop_var(l, o->w, 1)) < 0) goto conflict;
        for (int k = 0; k < o->n; k++) if ((o->r[k] = loop_var(l, o->r[k], 1)) < 0) goto conflict;
    }
    for (int pass = 0; pass < 3; pass++) {
        /* 0: what the instructions need. 1: what only decides a jump is a
           bool, and what is only compared a whole number. 2: what is only carried around may be anything. */
        if (pass == 2) for (int v = 0; v < l->n; v++) if (!l->kind[v]) l->kind[v] = LV_ANY;
        for (int changed = 1; changed;) {
            changed = 0;
            for (i = l->head; i <= l->end; i++) {
                if (l->run[i - l->head] != LR_FAST) continue;
                const LoopOp *o = &ops[i - l->head];
                int a = o->r[0], b = o->r[1], ok = 1;
                if (o->w >= 0) ok = loop_kind(l, o->w, o->wkind, &changed);
                for (int k = 0; ok && k < o->n; k++) ok = loop_kind(l, o->r[k], o->rkind[k], &changed);
                if (ok && o->w >= 0 && !o->wkind && !o->moves) ok = l->kind[o->w] != LV_ITER;   /* read from a list: the check for it is only at the start */
                if (ok && o->moves) ok = loop_kind(l, o->w, l->kind[a], &changed) && loop_kind(l, a, l->kind[o->w], &changed);
                if (ok && o->equal) {
                    if (pass == 1 && !l->kind[a] && !l->kind[b]) { l->kind[a] = LV_INT; changed = 1; }
                    ok = loop_kind(l, a, l->kind[b], &changed) && loop_kind(l, b, l->kind[a], &changed) && l->kind[a] <= LV_BOOL;
                }
                if (ok && o->truth) {
                    if (pass == 1 && !l->kind[a]) { l->kind[a] = LV_BOOL; changed = 1; }
                    ok = l->kind[a] != LV_LIST && l->kind[a] != LV_ITER;
                }
                if (!ok) goto conflict;
            }
        }
    }
    done = 1;
    goto end;
conflict:
    full = l->n == LOOP_VARS;
    if (full && !l->nsplits) goto end;
    while (l->n) l->at[loop_place(l, l->name[--l->n])] = 0;   /* while the lifetimes they name are still known */
    if (full) { loop_unsplit(l); whole = 1; }
    else if (whole || !loop_split_at(l, i)) leave[i - l->head] = 1;
    goto again;
end:
    free(ops);
    return done;
}

/* The variables instruction i of any kind may read and those it always
   writes before the next one. */
static void loop_reads(const LoopPlan *l, int i, uint64_t *reads, uint64_t *writes) {
    LoopPlan *m = (LoopPlan *)l;
    LoopTouch t;
    loop_touch(&l->bc->code[i], &t);
    *writes = loop_bit(loop_var(m, t.w, 0));
    *reads = 0;
    for (int k = 0; k < t.n; k++) *reads |= loop_bit(loop_var(m, t.r[k], 0));
    for (int v = 0; t.to >= t.from && v < l->n; v++) if (l->name[v] >= t.from && l->name[v] <= t.to) *reads |= loop_bit(v);
}

/* What may still be read, from each instruction of the function on. A global
   may always be. */
static int loop_live(LoopPlan *l) {
    const Bytecode *bc = l->bc;
    uint64_t globals = 0, *reads = malloc(sizeof(uint64_t) * 2 * (size_t)bc->count), *keeps = reads + bc->count;
    if (!reads) return 0;
    for (int v = 0; v < l->n; v++) if (l->reg[v] >= LOOP_REGS) globals |= loop_bit(v);
    for (int i = 0; i < bc->count; i++) {
        uint64_t writes;
        loop_reads(l, i, &reads[i], &writes);
        reads[i] |= globals;
        keeps[i] = ~writes;
        l->live[i] = globals;
    }
    l->live[bc->count] = globals;
    for (int changed = 1; changed;) {
        changed = 0;
        for (int i = bc->count - 1; i >= 0; i--) {
            const Instruction *p = &bc->code[i];
            int to = glow_jump_target(p);
            uint64_t live = loop_falls(p) ? l->live[i + 1] : 0;
            live = (live & keeps[i]) | reads[i];
            if (to >= 0 && to <= bc->count) live |= l->live[to];   /* no instruction that jumps has written anything */
            for (int k = 0; k < bc->exception_count; k++)   /* an error continues in the handler */
                if (i >= bc->exception_table[k].start_pc && i < bc->exception_table[k].end_pc) live |= l->live[bc->exception_table[k].handler_pc];
            /* The one before it is next in this round; only a way here from further on needs another. */
            if (live != l->live[i]) { l->live[i] = live; changed |= l->targets[i] || bc->exception_count; }
        }
    }
    free(reads);
    for (int s = 0; s < l->nsplits; s++)
        for (int i = 0; i <= bc->count; i++)
            if (l->split[s][i]) l->live[i] |= loop_bit(loop_var(l, loop_life(l, l->split[s][i]), 0));
    if (!l->start) return 1;
    uint64_t inner = 0;
    for (int v = 0; v < l->n; v++) if (l->reg[v] >= l->own_regs && l->reg[v] < LOOP_REGS) inner |= loop_bit(v);
    for (int i = l->head; i <= l->end; i++) {
        if (l->start[i] == i) { if (l->live[i] & inner) return 0; }   /* reads a variable it has not set: that is none, not what lies there */
        else l->live[i] |= l->live[l->start[i]];                      /* the call may be made again from its start */
    }
    return 1;
}

/* What is read after instruction i of the copy. */
static uint64_t loop_live_after(const LoopPlan *l, int i) {
    int next[2];
    uint64_t live = 0;
    for (int k = loop_next(l, i, next); k-- > 0;) live |= l->live[next[k]];
    return live;
}

static void loop_free(LoopPlan *l) {
    loop_unsplit(l);
    free(l->run); free(l->live); free(l->at);
    free(l->from); free(l->start); free(l->wide.code); free(l->wide.exception_table);
    if (l->bc == &l->wide) free((void *)l->targets);
}

/* Makes l->wide, with the small functions the loop calls written in; 0 when
   there are none. */
static int loop_widen(LoopPlan *l, const Bytecode *bc, int head, int end) {
    unsigned char runs[LOOP_CALLEE + 1];
    size_t room = (size_t)bc->count + 1;
    int found = 0, k = 0, *pos;
    for (int i = head; i <= end; i++) if (loop_small(bc, i, runs)) { found = 1; room += LOOP_CALLEE * 2 + 16; }
    if (!found) return 0;
    Bytecode *w = &l->wide;
    *w = *bc;
    w->code = malloc(room * sizeof(Instruction));
    w->exception_table = malloc(sizeof(ExceptionEntry) * (size_t)(bc->exception_count + 1));
    l->from = malloc(sizeof(int) * room); l->start = malloc(sizeof(int) * room);
    pos = malloc(sizeof(int) * (size_t)(bc->count + 1));
    if (!w->code || !w->exception_table || !l->from || !l->start || !pos) { free(pos); return 0; }
#define PUT(at, first, ...) (l->from[k] = (at), l->start[k] = (first), w->code[k++] = (__VA_ARGS__))
    for (int i = 0; i < bc->count; i++) {
        const Instruction *p = &bc->code[i];
        const FuncEntry *fe = i >= head && i <= end && l->ncalls < LOOP_CALLS ? loop_small(bc, i, runs) : NULL;
        pos[i] = k;
        if (!fe || w->local_count + 16 + fe->body->local_count - bc->local_count > LOOP_CALL_REGS) { PUT(i, k, *p); continue; }
        const Bytecode *body = fe->body;
        int first = k, base = w->local_count + (l->ncalls ? 0 : 16), at[LOOP_CALLEE], last = 0, body_at;
        w->local_count = base + body->local_count;
        l->callee[l->ncalls] = fe; l->body[l->ncalls++] = body;
        for (int a = 0; a < p->arg; a++) PUT(i, first, (Instruction){ .op = OP_MOVE, .r0 = (unsigned short)(base + a), .r1 = (unsigned short)(p->r2 + a) });
        if (k == first) PUT(i, first, (Instruction){ .op = OP_NOP });
        body_at = k;
        for (int j = 0; j < body->count; j++) if (runs[j]) last = j;
        for (int j = 0; j <= last; j++) {
            Instruction q = body->code[j];
            at[j] = k;
            if (!runs[j]) continue;
            if (q.op == OP_RETURN) {
                PUT(i, first, (Instruction){ .op = OP_MOVE, .r0 = p->r0, .r1 = (unsigned short)(base + q.r0) });
                if (j < last) PUT(i, k, (Instruction){ .op = OP_JUMP, .arg = -1 });
                continue;
            }
            q.r0 += base; q.r1 += base; q.r2 += base;
            PUT(i, first, q);
        }
        for (int j = body_at; j < k; j++) {
            Instruction *q = &w->code[j];
            if (glow_jump_target(q) >= 0) q->arg = at[q->arg];
            else if (q->op == OP_JUMP) q->arg = k;
        }
    }
#undef PUT
    pos[bc->count] = w->count = k;
    for (int j = 0; j < k; j++) if (l->start[j] == j && glow_jump_target(&w->code[j]) >= 0 && w->code[j].op == bc->code[l->from[j]].op) w->code[j].arg = pos[w->code[j].arg];
    for (int e = 0; e < bc->exception_count; e++) {
        ExceptionEntry *x = &w->exception_table[e];
        *x = bc->exception_table[e];
        x->start_pc = pos[x->start_pc]; x->end_pc = pos[x->end_pc]; x->handler_pc = pos[x->handler_pc];
    }
    l->head = pos[head]; l->end = pos[end];
    free(pos);
    l->bc = w;
    l->targets = jit_jump_targets(w);
    return l->targets != NULL;
}

/* Can the loop get a copy, as far as its instructions tell? */
static int loop_possible(const Bytecode *bc, const unsigned char *targets, int head, int end) {
    size_t n = (size_t)(end - head + 1);
    unsigned char *leave = calloc(n, 2);
    LoopPlan *l = calloc(1, sizeof(LoopPlan));
    int ok = 0;
    if (leave && l && targets) {
        l->bc = bc; l->targets = targets; l->head = head; l->end = end; l->globals = glow_vm->globals.count; l->calls = 1; l->run = leave + n;
        ok = loop_reach(l, leave);
    }
    free(leave); free(l);
    return ok;
}

/* Plans the copy of the loop from head to end, with the small functions it
   calls written in or not; 0 when it gets none. */
static int loop_plan(LoopPlan *l, const Bytecode *bc, const unsigned char *targets, int head, int end, int widen) {
    memset(l, 0, sizeof(*l));
    l->bc = bc; l->targets = targets; l->head = head; l->end = end; l->globals = glow_vm->globals.count;
    l->own_regs = bc->local_count;
    if (widen) {
        if (!loop_widen(l, bc, head, end)) { loop_free(l); return 0; }
        bc = l->bc; targets = l->targets; head = l->head; end = l->end;
    }
    size_t n = (size_t)(end - head + 1);
    unsigned char *leave = calloc(n, 1);
    l->run = calloc(n, 1);
    l->live = malloc(sizeof(uint64_t) * (size_t)(bc->count + 1));
    l->at = calloc((size_t)(bc->local_count + l->globals + LOOP_LIVES), 1);
    if (!leave || !l->at || !l->run || !l->live || !targets || !loop_kinds(l, leave) || !loop_live(l)) { free(leave); loop_free(l); return 0; }
    free(leave);
    for (int v = 0; v < l->n; v++) if (l->live[head] & loop_bit(v)) l->apart[v] |= l->live[head] & ~loop_bit(v);
    for (int i = head; i <= end; i++) {
        LoopOp o;
        if (l->run[i - head] != LR_FAST) continue;
        loop_op(l, i, &o);
        for (int k = 0; k < o.n; k++) l->uses[loop_var(l, o.r[k], 0)]++;
        if (o.w < 0) continue;
        int w = loop_var(l, o.w, 0);
        uint64_t others = loop_live_after(l, i) & ~loop_bit(w);
        l->uses[w]++;
        l->written |= loop_bit(w);
        l->apart[w] |= others;
        for (int v = 0; v < l->n; v++) if (others & loop_bit(v)) l->apart[v] |= loop_bit(w);
    }
    return 1;
}

/* Gives the whole numbers one of count CPU registers each, the most used
   first; variables never needed at the same time share one. -1: it stays in R. */
static void loop_assign(const LoopPlan *l, int count, int *home) {
    uint64_t left = 0, in[LOOP_VARS] = {0};
    for (int v = 0; v < l->n; v++) { home[v] = -1; if (l->kind[v] == LV_INT) left |= loop_bit(v); }
    while (left) {
        int best = -1, h = 0;
        for (int v = 0; v < l->n; v++) if ((left & loop_bit(v)) && (best < 0 || l->uses[v] > l->uses[best])) best = v;
        left &= ~loop_bit(best);
        while (h < count && (l->apart[best] & in[h])) h++;
        if (h < count) { home[best] = h; in[h] |= loop_bit(best); }
    }
}
