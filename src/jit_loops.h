/* Loops over numbers, compiled a second time (included by jit.c).

   The ordinary compiled code keeps every variable in the register file R and
   checks the type of every operand of every instruction. An inner loop that
   only counts, compares, calculates with numbers and reads or writes
   lists gets a second copy, placed before its first instruction. That copy
   checks the types of its variables once, at its start, and keeps them in
   CPU registers.

   The copy never has to finish an instruction it cannot do: a sum that leaves
   the 48-bit range, a list item that is not a whole number, a call. All
   checks of an instruction come before it changes anything, so the copy then
   writes the variables the program still needs back to R and jumps to that
   same instruction in the ordinary code, which finishes the round and starts
   the next one in the copy again.

   A number that may have a fraction (LV_NUM) is in a floating-point register,
   as the double equal to it. A program can tell a whole number from a float
   that holds one (type(2.0)). What the copy calculates is a whole number when it
   has no fraction and fits in 48 bits, and else a float, as in num_from_double.
   Exact whole numbers from 2^53 on are left to the ordinary code (lc_float_do).
   A variable that may get a value as it is, from
   a list, a constant or before the loop (LoopPlan.given), has that value in R
   too. A calculation puts a whole number there instead: then the register
   tells what the value is.

   A text is read by character as fast as a list when it is ASCII and in one
   piece (LoopPlan.walked); the way in puts its pieces together, but not when
   the loop only asks for the length (not in LoopPlan.read). Each character
   then is one of the shared texts of glow_vm->ascii_chars. Where both texts
   are such ones (LoopPlan.chars), they are equal when they are the same
   object.

   A dict is read and written by a call of the C function for it (lc_dict), or
   for a literal key by the copy itself. Storing under a new key and a method
   such as d.keys are left to the ordinary code.

   Two texts are joined by a call too (lc_join), the only one that makes an
   object, so a collection may run in it. It does not see the registers of a
   function written in. There the ordinary code joins, and lc_root puts what
   came from such a register where it is seen.

   A field of an object is read and written at the place where the ordinary
   code found it last (Instruction.cache). That it is there is checked before
   the loop for an object that stays the same (lc_enter_fields), else each
   time. An object never loses a field or moves one.

   A global counts as a variable too: nothing but this thread can look at it
   until another thread gets its turn, and the copy writes back before that.

   A call of a small function or method that only calculates is written into the copy
   (loop_widen). Nothing it does can be seen from outside, so when something
   in it cannot be done, the ordinary code makes the call from its start. The
   built-in min, max, abs, len, int, floor, ceil and round are such functions too (loop_builtins),
   and math.sqrt, float, ord and chr; those in a module are called as math.floor(x) as well. For
   math.sin, cos, tan, exp and log the copy calls the C library (lc_math). A
   module field can supply a guarded value. List contents are still read at each use.

   This part finds out what the copy needs to know; jit_loops_x64.h and
   jit_loops_a64.h emit it. */

#define LOOP_VARS 64          /* a bit per variable */
#define LOOP_REGS 65536       /* an instruction names a register in 16 bits; from here on, the globals */
#define LOOP_CALLS 8          /* calls written into a copy, */
                              /* LOOP_CALLEE (jit.c): the instructions of such a function, */
#define LOOP_CALLEE_FIRST 32  /* the same when the loop gets no copy with all of them, */
#define LOOP_WRITES 16        /* fields that all of them write */
#define LOOP_CALL_REGS 256    /* and the registers of all of them: they lie above the frame, where the stack always has 512 left */
#define LOOP_SPLITS 32        /* registers with more than one lifetime, and those lifetimes */
#define LOOP_LIVES 255
#define LOOP_FIELDS 16        /* fields checked before the loop */
#define LOOP_MAX_MISSES 64    /* shortcut: after leaving the copy in its first round this often in a row, a loop stays in the ordinary code for good */

/* What the copy knows about a variable. A whole number may be in a CPU
   register, and a number that may have a fraction is; all others stay in R. */
enum { LV_UNKNOWN, LV_INT, LV_NUM, LV_BOOL, LV_TEXT, LV_LIST, LV_DICT, LV_OBJECT, LV_ITER, LV_TEXT_ITER, LV_COUNTER, LV_NONE, LV_ANY };   /* LV_ITER and LV_TEXT_ITER: a list and a flat ASCII text, LV_COUNTER: over a range, whose next number is in the CPU register, LV_NONE: the global none, see loop_none_before */
enum { LR_NOT_REACHED, LR_FAST, LR_LEAVE };   /* per instruction */

/* What is written in for a call or a module field. The copy is right
   while fe still has that body or, without fe, global still holds value or the
   dict that has it. The program may drop that dict, so another may be at its
   address: all that is read of it is checked, and first how much room it has. */
typedef struct {
    const FuncEntry *fe;
    const Bytecode *body;               /* NULL for a field value */
    int load, global;                   /* the instruction that loads the global, and its slot */
    Value value;                        /* the built-in or the field value */
    Dict *dict;                         /* the module, or NULL */
    const Value *keys;                  /* its own, with the values behind them, */
    int room, entry;                    /* for how many, and where name and value are */
    Value name;
} LoopCallee;

/* A field that a function written in writes, by instruction i of wide. When a
   later check of the same call fails, the ordinary code makes the call again
   from its start, so the field gets its old value back first. R[slot] holds
   where the values of the object's fields are, R[slot + 1] the old value.
   maybe: the function has a branch, so R[slot] is 0 until the write is done. */
typedef struct { int i, slot, maybe; } LoopWrite;

typedef struct {
    const Bytecode *bc;                 /* the function, or wide */
    const unsigned char *targets;
    Bytecode wide;                      /* the function with the calls of the loop replaced by what they call */
    int *from, *start;                  /* per instruction of wide: the one of the function it stands for, and the first that stands for the same call */
    int ncalls;
    LoopCallee callee[LOOP_CALLS];
    int nwrites;
    LoopWrite writes[LOOP_WRITES];
    int head, end;
    int globals;                        /* how many the program has */
    int text;                           /* try the ASCII iterator at the loop head */
    int floats;                         /* numbers may have a fraction; else such instructions are left to the ordinary code */
    int more;                           /* write in methods, functions that write fields and longer ones too */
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
    uint64_t given, made;               /* LV_NUM variables that may get a value as it is, and those that may get one the copy calculated */
    uint64_t walked, chars;             /* LV_TEXT variables whose length or characters are read, and those that only get shared characters */
    uint64_t read;                      /* LV_TEXT variables used for more than their length */
    uint64_t apart[LOOP_VARS];          /* variables needed at the same time */
    unsigned char *run;                 /* per instruction of the loop, from head */
    unsigned char *at;                  /* per register or global: 1 + its variable, or 0 */
    uint64_t *live;                     /* per instruction of the function: what may be read from there on */
} LoopPlan;

/* What one instruction reads and writes, as kinds (LV_UNKNOWN: a value of any
   kind, the same for a move's two sides). numbers: it reads numbers of either
   kind. result: LV_INT when whole numbers give a whole number, else LV_NUM. */
typedef struct { int w, wkind, n, r[3], rkind[3], truth, moves, equal, numbers, result; } LoopOp;

/* Can a call of the function be written into a copy? It must be short, only
   calculate, read and write fields, and only jump forward. Marks the instructions that can run. */
static int loop_callee(const LoopPlan *l, const FuncEntry *fe, unsigned char *runs) {
    const Bytecode *body = fe->body;
    if (body->count > (l->more ? LOOP_CALLEE : LOOP_CALLEE_FIRST) || body->exception_count) return 0;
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
            case OP_NOP: case OP_MOVE: case OP_CONST_INT: case OP_CONST_FLOAT: case OP_CONST_BOOL: case OP_DIV:
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
            case OP_MOD: case OP_FLOORDIV: case OP_BITAND: case OP_BITOR: case OP_BITXOR: case OP_SHL: case OP_SHR:
            case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
            case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            case OP_NEG: case OP_BITNOT: case OP_NOT: case OP_INDEX: case OP_GET_PROPERTY:
                break;
            case OP_LOAD_VAR:
                if (body->captures) return 0;   /* may be a variable of the function around it */
                break;
            case OP_SET_PROPERTY:
                if (!l->more) return 0;
                break;
            default: return 0;
        }
        runs[i + 1] = 1;
    }
    return !runs[body->count];
}

/* What the built-in functions do with numbers and texts, and len with a list or a text. An
   argument of another kind is left to the ordinary code, which makes the call.
   abs adds 0 because it gives a whole number for 2.0, and 0 for -0.0. */
static Instruction loop_min[] = { {.op = OP_LT, .r0 = 2, .r1 = 1, .r2 = 0}, {.op = OP_JUMP_IF_FALSE, .r0 = 2, .arg = 3}, {.op = OP_RETURN, .r0 = 1}, {.op = OP_RETURN, .r0 = 0} };
static Instruction loop_max[] = { {.op = OP_GT, .r0 = 2, .r1 = 1, .r2 = 0}, {.op = OP_JUMP_IF_FALSE, .r0 = 2, .arg = 3}, {.op = OP_RETURN, .r0 = 1}, {.op = OP_RETURN, .r0 = 0} };
static Instruction loop_abs[] = { {.op = OP_CONST_INT, .r0 = 1, .arg = 0}, {.op = OP_LT, .r0 = 2, .r1 = 0, .r2 = 1}, {.op = OP_JUMP_IF_FALSE, .r0 = 2, .arg = 5},
                                  {.op = OP_SUB, .r0 = 3, .r1 = 1, .r2 = 0}, {.op = OP_RETURN, .r0 = 3}, {.op = OP_ADD, .r0 = 3, .r1 = 0, .r2 = 1}, {.op = OP_RETURN, .r0 = 3} };
enum LoopWhole { WHOLE_INT, WHOLE_FLOOR, WHOLE_CEIL, WHOLE_ROUND };   /* toward zero, down, up, the nearest (halves away from zero) */
#define LOOP_WHOLE(how) { {.op = OP_WHOLE, .r0 = 1, .r1 = 0, .arg = how}, {.op = OP_RETURN, .r0 = 1} }
static Instruction loop_int[] = LOOP_WHOLE(WHOLE_INT), loop_floor[] = LOOP_WHOLE(WHOLE_FLOOR), loop_ceil[] = LOOP_WHOLE(WHOLE_CEIL), loop_round[] = LOOP_WHOLE(WHOLE_ROUND);
#define LOOP_ONE(does) { {.op = does, .r0 = 1, .r1 = 0}, {.op = OP_RETURN, .r0 = 1} }
static Instruction loop_len[] = LOOP_ONE(OP_LEN), loop_sqrt[] = LOOP_ONE(OP_MATH_SQRT), loop_float[] = LOOP_ONE(OP_TO_FLOAT), loop_ord[] = LOOP_ONE(OP_ORD), loop_chr[] = LOOP_ONE(OP_CHR);
static double (*const loop_math[])(double) = { sin, cos, tan, exp, log };   /* what stdlib.c and corelib.c call too */
#define LOOP_MATH(k) { {.op = OP_MATH_CALL, .r0 = 1, .r1 = 0, .arg = k}, {.op = OP_RETURN, .r0 = 1} }
static Instruction loop_sin[] = LOOP_MATH(0), loop_cos[] = LOOP_MATH(1), loop_tan[] = LOOP_MATH(2), loop_exp[] = LOOP_MATH(3), loop_log[] = LOOP_MATH(4);
#define LOOP_BODY(code_, regs) { .code = code_, .count = sizeof(code_) / sizeof(*code_), .local_count = regs }
static const struct { Value (*func)(int argc, Value *args); int argc; Bytecode body; } loop_builtins[] = {
    { core_min, 2, LOOP_BODY(loop_min, 3) }, { core_max, 2, LOOP_BODY(loop_max, 3) },
    { core_abs, 1, LOOP_BODY(loop_abs, 4) }, { native_len, 1, LOOP_BODY(loop_len, 2) },
    { native_int, 1, LOOP_BODY(loop_int, 2) }, { math_floor, 1, LOOP_BODY(loop_floor, 2) },
    { math_ceil, 1, LOOP_BODY(loop_ceil, 2) }, { math_round, 1, LOOP_BODY(loop_round, 2) },
    { math_sqrt, 1, LOOP_BODY(loop_sqrt, 2) }, { core_float, 1, LOOP_BODY(loop_float, 2) },
    { core_ord, 1, LOOP_BODY(loop_ord, 2) }, { core_chr, 1, LOOP_BODY(loop_chr, 2) },
    { math_sin, 1, LOOP_BODY(loop_sin, 2) }, { math_cos, 1, LOOP_BODY(loop_cos, 2) }, { math_tan, 1, LOOP_BODY(loop_tan, 2) },
    { math_exp, 1, LOOP_BODY(loop_exp, 2) }, { math_log, 1, LOOP_BODY(loop_log, 2) },
};

/* Fills in c for what the module that instruction load loads from a global has under this name; 0 when that is nothing. */
static int loop_entry(const LoopPlan *l, const Instruction *load, const char *name, LoopCallee *c) {
    if (load->arg < 0 || load->arg >= l->globals || !name) return 0;
    Value module = glow_vm->globals.values[load->arg];
    if (GET_TYPE(module) != VAL_DICT) return 0;
    c->global = load->arg;
    c->dict = AS_DICT(module);
    c->name = jit_const_string(intern_string(name));
    c->entry = dict_get_idx_shared(c->dict, c->name);
    if (c->entry < 0) return 0;
    c->keys = c->dict->keys; c->room = c->dict->capacity;
    c->value = c->dict->values[c->entry];
    return 1;
}

/* Does the loop itself put something else in the global? */
static int loop_stores(const LoopPlan *l, int global) {
    for (int j = l->head; j <= l->end; j++) {
        const Instruction *p = &l->bc->code[j];
        if ((p->op == OP_STORE_VAR || p->op == OP_STORE_LET) && p->arg == global) return 1;
    }
    return 0;
}

static const Bytecode *loop_small(const LoopPlan *l, int i, unsigned char *runs, LoopCallee *c);

/* Do instruction i of bc, a function or one written in, and the next read a field such as math.pi? */
static int loop_constant(const LoopPlan *l, const Bytecode *bc, int i, LoopCallee *c) {
    const Instruction *p = &bc->code[i];
    *c = (LoopCallee){ .load = i };
    if (p->op != OP_LOAD_VAR || i + 1 >= bc->count || p[1].op != OP_GET_PROPERTY || p[1].r1 != p->r0) return 0;
    if (!loop_entry(l, p, (const char *)p[1].ptr, c) || loop_stores(l, c->global)) return 0;
    if (GET_TYPE(c->value) == VAL_STRING || GET_TYPE(c->value) == VAL_LIST) {
        /* A write through another name can replace the field every few rounds. */
        for (int j = l->head; j <= l->end; j++) {
            const Instruction *q = &l->bc->code[j];
            if (q->op == OP_STORE_INDEX || q->op == OP_CALL_SELF_FAST) return 0;
            if (q->op == OP_SET_PROPERTY && !strcmp((const char *)q->ptr, (const char *)p[1].ptr)) return 0;
            if (q->op == OP_CALL || q->op == OP_CALL_VALUE || q->op == OP_CALL_METHOD) {
                LoopCallee callee;
                unsigned char runs[LOOP_CALLEE + 1];
                const Bytecode *body = loop_small(l, j, runs, &callee);
                if (!body) return 0;
                for (int k = 0; k < body->count; k++)
                    if (body->code[k].op == OP_SET_PROPERTY) return 0;
            }
        }
    } else if (!IS_INT(c->value) && GET_TYPE(c->value) != VAL_FLOAT && GET_TYPE(c->value) != VAL_BOOL) return 0;
    if (bc == l->bc) return !l->targets[i + 1];
    for (int j = 0; j < i; j++) if (glow_jump_target(&bc->code[j]) == i + 1) return 0;   /* one written in jumps only forward */
    return 1;
}

/* The copy uses the boxed constant form for fields that do not fit in arg.
   The dict roots the value under the GIL. After a poll lc_callee checks it again. */
static Instruction loop_put_constant(LoopPlan *l, const LoopCallee *c, int r) {
    int k = 0;
    while (k < l->ncalls && !(l->callee[k].dict == c->dict && l->callee[k].name == c->name && l->callee[k].global == c->global)) k++;
    if (k == l->ncalls) l->callee[l->ncalls++] = *c;
    Instruction q = { .op = OP_CONST_FLOAT, .r0 = (unsigned short)r, .ptr = (intptr_t)&l->callee[k].value };
    if (GET_TYPE(c->value) == VAL_BOOL) { q.op = OP_CONST_BOOL; q.arg = AS_BOOL(c->value); }
    else if (IS_INT(c->value) && AS_INT(c->value) == (int32_t)AS_INT(c->value)) { q.op = OP_CONST_INT; q.arg = (int)AS_INT(c->value); }
    return q;
}

/* The function that instruction i calls when it is one of a module in a global:
   math.floor(x). The module was loaded before the arguments. Fills in c, or
   returns 0. */
static int loop_member(const LoopPlan *l, int i, LoopCallee *c) {
    const Instruction *p = &l->bc->code[i];
    int j = i;
    do if (j == l->head || l->targets[j]) return 0; while (!op_may_write(&l->bc->code[--j], p->r1));
    const Instruction *load = &l->bc->code[j];
    if (load->op != OP_LOAD_VAR || load->r0 != p->r1 || !loop_entry(l, load, (const char *)p->ptr, c)) return 0;
    if (strcmp((const char *)p->ptr, "type") == 0) return 0;   /* every value has a type() */
    c->load = j;
    return GET_TYPE(c->value) == VAL_OBJECT && (c->value & MASK_PAYLOAD) && GET_OBJ_TYPE(c->value) == OBJ_NATIVE_FUNC;
}

/* The body of the built-in function that instruction i calls, when that can be
   written into the copy, or NULL. An instruction before loads the function or
   its module; nothing in the loop may put another there. */
static const Bytecode *loop_builtin(const LoopPlan *l, int i, LoopCallee *c) {
    const Instruction *p = &l->bc->code[i];
    *c = (LoopCallee){ .load = i - 1 };
    if (i <= l->head || i > l->end) return NULL;
    if (p->op != OP_CALL_METHOD) {
        c->value = jit_builtin_callee(p, i, l->targets);
        if (!c->value) return NULL;
        c->global = p[-1].arg;
    } else if (!loop_member(l, i, c)) return NULL;
    if (loop_stores(l, c->global)) return NULL;
    for (size_t k = 0; k < sizeof(loop_builtins) / sizeof(*loop_builtins); k++)
        if (AS_NATIVE_FUNC(c->value)->func == loop_builtins[k].func && p->arg == loop_builtins[k].argc) return c->body = &loop_builtins[k].body;
    return NULL;
}

/* Does instruction i load the function or the module of a call that can be written in, or of a field? */
static int loop_loads_builtin(const LoopPlan *l, int i) {
    int r = l->bc->code[i].r0;
    LoopCallee c;
    if (loop_constant(l, l->bc, i, &c)) return 1;
    for (int j = i + 1; j <= l->end && !l->targets[j]; j++) {
        const Instruction *p = &l->bc->code[j];
        if ((p->op == OP_CALL_VALUE || p->op == OP_CALL_METHOD) && p->r1 == r) return loop_builtin(l, j, &c) && c.load == i;
        if (op_may_write(p, r)) return 0;
    }
    return 0;
}

/* The body of the function that instruction i calls, when that can be written
   into the copy, or NULL. */
static const Bytecode *loop_small(const LoopPlan *l, int i, unsigned char *runs, LoopCallee *c) {
    const Instruction *p = &l->bc->code[i];
    FuncEntry *fe = jit_method_target(p);
    if (fe) {
        *c = (LoopCallee){ .fe = fe };
        return l->more && fe->body->preserved_locals == p->arg + 1 && loop_callee(l, fe, runs) ? c->body = fe->body : NULL;   /* self and the arguments */
    }
    if (p->op == OP_CALL_VALUE || p->op == OP_CALL_METHOD) {
        memset(runs, 1, LOOP_CALLEE);
        const Bytecode *body = loop_builtin(l, i, c);
        if (body || p->op != OP_CALL_VALUE || p->is_method || !l->bc->loops_hot) return body;
        fe = (FuncEntry *)p->cache[0].val;   /* what the variable held: see jit_note_callees */
        *c = (LoopCallee){ .fe = fe };
        const Instruction *from = fe ? jit_callee_load(l->bc, i) : NULL;
        if (!from || (from->op == OP_LOAD_VAR && loop_stores(l, from->arg))) return NULL;
        for (int j = l->head; from->op == OP_MOVE && j <= l->end; j++)
            if (op_may_write(&l->bc->code[j], from->r1)) return NULL;   /* another one in some rounds: entering and leaving the copy costs more */
        return fe->body && !fe->rest_param && p->arg == fe->param_count && loop_callee(l, fe, runs) ? c->body = fe->body : NULL;
    }
    if (p->op != OP_CALL || !p->ptr) return NULL;
    fe = func_get((const char *)p->ptr);
    *c = (LoopCallee){ .fe = fe };
    return jit_direct_target(p, fe) && p->arg == fe->param_count && !jit_calls_nested(l->bc, p, fe) && loop_callee(l, fe, runs) ? c->body = fe->body : NULL;
}

static int loop_const_before(const LoopPlan *l, int i, int *c) {
    const Instruction *p = &l->bc->code[i];
    if (i <= l->head || l->targets[i] || p[-1].op != OP_CONST_INT || p[-1].r0 != p->r2 || p->r1 == p->r2) return 0;
    *c = p[-1].arg;
    return 1;
}

/* Does == or != at i compare with a global that holds none? The copy checks at
   its start that it still does: `none` is a global like any other. */
static int loop_none_before(const LoopPlan *l, int i) {
    const Instruction *p = &l->bc->code[i];
    if (i <= l->head || i > l->end || l->targets[i] || (p->op != OP_EQ && p->op != OP_NEQ) || p[-1].op != OP_LOAD_VAR || p[-1].r0 != p->r2 || p->r1 == p->r2) return 0;
    return p[-1].arg >= 0 && p[-1].arg < l->globals && glow_vm->globals.values[p[-1].arg] == value_none();
}

/* A shift by this much is done in the copy, on whole numbers that are 16 bits up. */
static int loop_shift(int64_t by) { return by >= 0 && by <= 46; }

/* Is the last thing put into register r before instruction i a literal text?
   Known at once, so "key" + i does not get the function compiled again for a
   copy that its loop cannot have. */
static int loop_text_before(const LoopPlan *l, int i, int r) {
    while (i > l->head && !l->targets[i]) {
        OpTouch t;
        op_touch(&l->bc->code[--i], &t);
        if (t.w == r) return l->bc->code[i].op == OP_CONST_STRING;
    }
    return 0;
}

/* `skip` and `stop` are jumps too; -1: a `stop` outside any loop. */
static int loop_jumps(const Instruction *p) { return p->op == OP_JUMP || ((p->op == OP_SKIP || p->op == OP_STOP) && p->arg >= 0); }

/* Is global slot known to hold a built-in function or a module, as the copy checks at its start? */
static int loop_holds_builtin(const LoopPlan *l, int slot) {
    for (int k = 0; k < l->ncalls; k++) if (!l->callee[k].fe && l->callee[k].global == slot) return 1;
    return 0;
}

/* Is it known where the field of instruction p is? While only looking, it may become known later. */
static int loop_field(const LoopPlan *l, const Instruction *p) { return l->calls || (p->cache[0].val > 0 && p->cache[0].val <= 1024); }

static int loop_op_raw(const LoopPlan *l, int i, LoopOp *o) {
    const Instruction *p = &l->bc->code[i];
    int c;
    LoopCallee callee;
    memset(o, 0, sizeof(*o));
    o->w = -1;
    switch (p->op) {
        case OP_NOP: return 1;
        case OP_JUMP: case OP_SKIP: case OP_STOP: return loop_jumps(p);
        case OP_CONST_INT: o->w = p->r0; o->wkind = LV_INT; return 1;
        case OP_CONST_FLOAT: {   /* also a whole number that does not fit in 32 bits; a very large one is an object */
            Value value = *(const Value *)p->ptr;
            o->w = p->r0;
            if (GET_TYPE(value) == VAL_STRING) { o->wkind = LV_TEXT; return 1; }
            if (GET_TYPE(value) == VAL_LIST) { o->wkind = LV_LIST; return 1; }
            o->wkind = LV_NUM;
            return l->floats && (IS_INT(value) || GET_TYPE(value) == VAL_FLOAT);
        }
        case OP_CONST_BOOL: o->w = p->r0; o->wkind = LV_BOOL; return 1;
        case OP_CONST_STRING: o->w = p->r0; o->wkind = LV_TEXT; return 1;
        case OP_MOVE: o->w = p->r0; o->r[0] = p->r1; o->n = 1; o->moves = 1; return 1;
        case OP_SELF: o->w = p->r0; o->r[0] = p->r1; o->n = 1; o->moves = 1; o->wkind = o->rkind[0] = LV_OBJECT; return 1;
        case OP_SAME_FUNCTION: o->r[0] = p->r1; o->n = 1; o->rkind[0] = LV_OBJECT; return 1;
        case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET:
            if (l->calls && loop_loads_builtin(l, i)) return 1;
            if (l->bc->captures || p->arg < 0 || p->arg >= l->globals || !(global_slot_declared(p->arg) || loop_holds_builtin(l, p->arg))) return 0;
            o->n = o->moves = 1;
            if (p->op == OP_LOAD_VAR) { o->w = p->r0; o->r[0] = LOOP_REGS + p->arg; }
            else { o->w = LOOP_REGS + p->arg; o->r[0] = p->r0; }
            if (loop_holds_builtin(l, p->arg)) { o->moves = 0; o->wkind = o->rkind[0] = LV_ANY; }   /* not what else is in that register at other times */
            if (loop_none_before(l, i + 1)) { o->moves = 0; o->wkind = o->rkind[0] = LV_NONE; }
            return 1;
        case OP_SHL: case OP_SHR:
            if (loop_const_before(l, i, &c) && !loop_shift(c)) return 0;
            goto two_ints;
        case OP_DIV:
            if (!l->floats) return 0;   /* fall through */
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT:
            if (p->op != OP_ADD && (loop_text_before(l, i, p->r1) || loop_text_before(l, i, p->r2))) return 0;   /* for + see loop_texts */
            o->w = p->r0; o->result = p->op == OP_DIV ? LV_NUM : LV_INT;
            o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->numbers = 1;
            return 1;
        case OP_MOD: case OP_FLOORDIV: case OP_BITAND: case OP_BITOR: case OP_BITXOR:
        two_ints:
            o->w = p->r0; o->wkind = LV_INT;
            o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->rkind[0] = o->rkind[1] = LV_INT;
            return 1;
        case OP_EQ: case OP_NEQ:   /* two whole numbers, bools or texts */
            o->w = p->r0; o->wkind = LV_BOOL;
            o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2;
            if (loop_none_before(l, i)) o->rkind[1] = LV_NONE;   /* with a value of any kind */
            else o->equal = 1;
            return 1;
        case OP_LT: case OP_GT: case OP_LTE: case OP_GTE:
        case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT:
            o->w = p->r0; o->wkind = LV_BOOL;
            o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->numbers = 1;
            return 1;
        case OP_NEG:
            o->w = p->r0; o->result = LV_INT; o->n = 1; o->r[0] = p->r1; o->numbers = 1;
            return 1;
        case OP_BITNOT:
            o->w = p->r0; o->wkind = LV_INT; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_INT;
            return 1;
        case OP_NOT:
            o->w = p->r0; o->wkind = LV_BOOL; o->n = 1; o->r[0] = p->r1; o->truth = 1;
            return 1;
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
            o->n = 1; o->r[0] = p->r0; o->truth = 1;
            return 1;
        case OP_INDEX:
            if (p->type) return 0;   /* a buffer so far; for a text see loop_texts */
            o->w = p->r0; o->n = 2; o->r[0] = p->r1; o->r[1] = p->r2; o->rkind[0] = LV_LIST; o->rkind[1] = LV_INT;
            return 1;
        case OP_IN:   /* in a dict (loop_texts) */
            o->w = p->r0; o->wkind = LV_BOOL; o->n = 2; o->r[0] = p->r2; o->r[1] = p->r1; o->rkind[0] = LV_DICT;
            return 1;
        case OP_STORE_INDEX:
            if (p->type) return 0;
            o->n = 3; o->r[0] = p->r0; o->r[1] = p->r1; o->r[2] = p->r2; o->rkind[0] = LV_LIST; o->rkind[1] = LV_INT;
            return 1;
        case OP_GET_PROPERTY:
            o->w = p->r0; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_OBJECT;
            return loop_field(l, p);
        case OP_SET_PROPERTY:
            o->n = 2; o->r[0] = p->r0; o->r[1] = p->r1; o->rkind[0] = LV_OBJECT;
            return loop_field(l, p);
        case OP_ITER_INDEX:
            o->w = p->r0; o->wkind = LV_INT; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_COUNTER;
            return 1;
        case OP_ITER_NEXT:
            if (p->arg >= l->head && p->arg <= l->end) return 0;   /* its end is the loop's */
            o->w = p->r0; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_ITER;
            if (p->type) { o->rkind[0] = LV_COUNTER; o->wkind = LV_INT; }
            else if (l->text && i == l->head) { o->rkind[0] = LV_TEXT_ITER; o->wkind = LV_TEXT; }
            return 1;
        case OP_WHOLE:
            o->w = p->r0; o->wkind = LV_INT; o->n = 1; o->r[0] = p->r1; o->numbers = 1;
            return 1;
        case OP_MATH_SQRT: case OP_MATH_CALL:
            o->w = p->r0; o->result = LV_NUM; o->n = 1; o->r[0] = p->r1; o->numbers = 1;
            return l->floats;
        case OP_TO_FLOAT:   /* not a result: 2.0 stays a float */
            o->w = p->r0; o->wkind = LV_NUM; o->n = 1; o->r[0] = p->r1; o->numbers = 1;
            return l->floats;
        case OP_ORD:
            o->w = p->r0; o->wkind = LV_INT; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_TEXT;
            return 1;
        case OP_CHR:
            o->w = p->r0; o->wkind = LV_TEXT; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_INT;
            return 1;
        case OP_LEN:
            o->w = p->r0; o->wkind = LV_INT; o->n = 1; o->r[0] = p->r1; o->rkind[0] = LV_LIST;
            return 1;
        case OP_CALL: case OP_CALL_VALUE: case OP_CALL_METHOD: {
            unsigned char runs[LOOP_CALLEE + 1];
            if (l->calls && p->op == OP_CALL_VALUE && !p->is_method && !l->bc->loops_hot) return 1;   /* not known yet what it calls */
            return l->calls && loop_small(l, i, runs, &callee);
        }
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

static int loop_is_number(int kind) { return kind == LV_INT || kind == LV_NUM; }

/* The same for a number: LV_INT, or LV_NUM when it may have a fraction. */
static int loop_number(LoopPlan *l, int v, int kind, int *changed) {
    if (!l->kind[v] || (l->kind[v] == LV_INT && kind == LV_NUM)) { l->kind[v] = (unsigned char)kind; *changed = 1; }
    return loop_is_number(l->kind[v]);
}

/* Did the register or global of variable v hold a float when the loops had
   run long? Only a hint: the copy checks what it reads. */
static int loop_saw_float(const LoopPlan *l, int v) {
    int r = l->reg[v];
    if (!l->floats) return 0;
    if (r >= LOOP_REGS) return IS_FLOAT_BITS(glow_vm->globals.values[r - LOOP_REGS]);
    return r < l->own_regs && l->bc->loop_floats && l->bc->loop_floats[r] == 1;
}
static int loop_saw_text(const LoopPlan *l, int v) {
    int r = l->reg[v];
    if (r >= LOOP_REGS) return GET_TYPE(glow_vm->globals.values[r - LOOP_REGS]) == VAL_STRING;
    return r < l->own_regs && l->bc->loop_floats && l->bc->loop_floats[r] == 2;
}
static int loop_saw_dict(const LoopPlan *l, int v) {
    int r = l->reg[v];
    if (r >= LOOP_REGS) return GET_TYPE(glow_vm->globals.values[r - LOOP_REGS]) == VAL_DICT;
    return r < l->own_regs && l->bc->loop_floats && l->bc->loop_floats[r] == 3;
}
/* Is what variable v has at the start of a round what its register had then? */
static int loop_at_head(const LoopPlan *l, int v) {
    if (l->name[v] < LOOP_REGS + l->globals) return 1;
    for (int s = 0; s < l->nsplits; s++)
        if (l->split[s][l->head] && loop_life(l, l->split[s][l->head]) == l->name[v]) return 1;
    return 0;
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
    for (int i = l->head; i <= l->end && !written; i++) { OpTouch t; op_touch(&bc->code[i], &t); written = t.w == r; }
    if (!written) return 0;
    unsigned char *split = calloc((size_t)n + 1, 2), *writes = calloc((size_t)n + 1, 2), *live = writes + n + 1;
    int *part = malloc(sizeof(int) * ((size_t)n + 1));
    if (!split || !writes || !part) goto done;
    for (int changed = 1; changed;) {
        changed = 0;
        for (int i = n - 1; i >= 0; i--) {
            const Instruction *p = &bc->code[i];
            int to = glow_jump_target(p), now = loop_falls(p) && live[i + 1];
            OpTouch t;
            op_touch(p, &t);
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

/* Where v's value at instruction i comes from, as far as this straight run
   tells: a register holds many things in turn. Returns the variable, with the
   instruction that made the value in *i, or -1 when it came from before. */
static int loop_origin(const LoopPlan *l, const LoopOp *ops, int *i, int v) {
    for (int k = *i; k > l->head && !l->targets[k] && l->run[k - 1 - l->head] == LR_FAST;) {
        const LoopOp *o = &ops[--k - l->head];
        if (o->w != v) continue;
        if (!o->moves) { *i = k; return v; }
        v = o->r[0];
    }
    *i = -1;
    return v;
}
/* What instruction i adds from v: a text (2), an item that was a text before (1), or something else. */
static int loop_adds_text(const LoopPlan *l, const LoopOp *ops, int i, int v, uint64_t texts, uint64_t items) {
    v = loop_origin(l, ops, &i, v);
    if (i < 0) return texts & loop_bit(v) ? 2 : (items & loop_bit(v)) != 0;
    const LoopOp *o = &ops[i - l->head];
    return o->wkind == LV_TEXT ? 2 : !o->wkind && !o->result && loop_saw_text(l, v);
}
/* Is what instruction i reads from v a text that the copy joined? */
static int loop_joined(const LoopPlan *l, const LoopOp *ops, int i, int v, uint64_t joined) {
    v = loop_origin(l, ops, &i, v);
    return i < 0 ? (joined & loop_bit(v)) != 0 : l->bc->code[i].op == OP_ADD && ops[i - l->head].wkind == LV_TEXT;
}

/* Which of the instructions that take lists or numbers get texts here: those
   whose variable held one and does not change in the loop, or gets a literal
   or a character of a text. The same for lists and dicts, without the last.
   A + joins two texts, or a text and an item that was one before; *joins gets
   the variables with the results. Returns 0 when it left something to the
   ordinary code: an `in` that is not in a dict, or a literal text added to
   what may be no text. */
static int loop_texts(const LoopPlan *l, LoopOp *ops, unsigned char *leave, uint64_t *joins) {
    int n = l->end - l->head + 1;
    uint64_t texts = 0, dicts = 0, writes = 0, items = 0, made = 0, joined = 0, before, had;
    for (int i = 0; i < n; i++) if (l->run[i] == LR_FAST && ops[i].w >= 0) {
        writes |= loop_bit(ops[i].w);
        if (ops[i].wkind || ops[i].moves || ops[i].result) made |= loop_bit(ops[i].w);
    }
    for (int v = 0; v < l->n; v++) if ((writes & ~made & loop_bit(v)) && loop_saw_text(l, v)) items |= loop_bit(v);
    for (int v = 0; v < l->n; v++) if (!(writes & loop_bit(v))) {
        if (loop_saw_text(l, v)) texts |= loop_bit(v);
        if (loop_saw_dict(l, v)) dicts |= loop_bit(v);
    }
    do {
        before = texts | dicts; had = joined;
        for (int i = 0; i < n; i++) {
            LoopOp *o = &ops[i];
            if (l->run[i] != LR_FAST) continue;
            if (o->wkind == LV_TEXT) texts |= loop_bit(o->w);
            if (!o->n) continue;
            int op = l->bc->code[l->head + i].op;
            if (o->moves && (dicts & loop_bit(o->r[0]))) dicts |= loop_bit(o->w);
            if (joined && o->moves && loop_joined(l, ops, l->head + i, o->r[0], joined)) joined |= loop_bit(o->w);
            if (op == OP_ADD && o->numbers && texts && !(l->start && l->start[l->head + i] != l->head + i)) {
                int a = loop_adds_text(l, ops, l->head + i, o->r[0], texts, items), d = loop_adds_text(l, ops, l->head + i, o->r[1], texts, items);
                if (a && d && a + d > 2) {
                    o->numbers = o->result = 0; o->wkind = o->rkind[0] = o->rkind[1] = LV_TEXT;
                    texts |= loop_bit(o->w); joined |= loop_bit(o->w);
                }
            }
            if (o->moves && (texts & loop_bit(o->r[0]))) texts |= loop_bit(o->w);
            else if ((op == OP_INDEX || op == OP_STORE_INDEX) && (dicts & loop_bit(o->r[0]))) { o->rkind[0] = LV_DICT; o->rkind[1] = LV_UNKNOWN; }
            else if ((op == OP_INDEX || op == OP_LEN) && (texts & loop_bit(o->r[0]))) {
                o->rkind[0] = LV_TEXT;
                if (op == OP_INDEX) o->wkind = LV_TEXT;
            }
            else if ((o->equal || (o->numbers && o->n == 2 && !o->result)) && (texts & (loop_bit(o->r[0]) | loop_bit(o->r[1])))) {
                o->numbers = 0; o->rkind[0] = o->rkind[1] = LV_TEXT;
            }
        }
    } while ((texts | dicts) != before || joined != had);
    int ok = 1;
    for (int i = 0; i < n; i++) {
        const Instruction *p = &l->bc->code[l->head + i];
        if (l->run[i] != LR_FAST) continue;
        if ((p->op == OP_IN && !(dicts & loop_bit(ops[i].r[0]))) ||
            (p->op == OP_ADD && ops[i].numbers && (loop_text_before(l, l->head + i, p->r1) || loop_text_before(l, l->head + i, p->r2)))) { leave[i] = 1; ok = 0; }
    }
    *joins = joined;
    return ok;
}

/* Finds every variable's kind. An instruction that needs a variable to be
   two things gets its registers split; if that was done already, it is left
   to the ordinary code. Then the search starts again. When that need was a
   whole number and it may have a fraction, there is no plan with floats. */
static int loop_kinds(LoopPlan *l, unsigned char *leave) {
    int number, split, whole = 0;   /* too many variables when registers are split */
    LoopOp *ops = malloc(sizeof(LoopOp) * (size_t)(l->end - l->head + 1));   /* with variables for registers */
    int i, full, done = 0;
    if (!ops) return 0;
again:
    if (!loop_reach(l, leave)) goto end;
    memset(l->kind, 0, sizeof(l->kind));
    uint64_t joins, needs = 0, reads = 0, rounds = 0;   /* variables that must be whole numbers; those that get items of a list; those made whole, which may have a fraction */
    split = 0;
    for (i = l->head; i <= l->end; i++) {
        LoopOp *o = &ops[i - l->head];
        if (l->run[i - l->head] != LR_FAST) continue;
        loop_op(l, i, o);
        if (o->w >= 0 && (o->w = loop_var(l, o->w, 1)) < 0) goto conflict;
        for (int k = 0; k < o->n; k++) if ((o->r[k] = loop_var(l, o->r[k], 1)) < 0) goto conflict;
    }
    if (!loop_texts(l, ops, leave, &joins)) goto anew;
    for (int pass = 0; pass < 3; pass++) {
        /* A number is a whole one until something shows it may have a fraction.
           0: what the instructions need. 1: what only decides a jump is a
           bool, and what is only compared a whole number. 2: what is only carried around may be anything. */
        if (pass == 2) for (int v = 0; v < l->n; v++) if (!l->kind[v]) l->kind[v] = LV_ANY;
        for (int changed = 1; changed;) {
            changed = 0;
            for (int v = 0; v < l->n; v++)
                if (l->kind[v] == LV_INT && loop_at_head(l, v) && loop_saw_float(l, v)) { l->kind[v] = LV_NUM; changed = 1; }
            for (i = l->head; i <= l->end; i++) {
                if (l->run[i - l->head] != LR_FAST) continue;
                const LoopOp *o = &ops[i - l->head];
                int a = o->r[0], b = o->r[1], ok = 1;
                if (o->w >= 0) ok = loop_is_number(o->wkind) ? loop_number(l, o->w, o->wkind, &changed) : loop_kind(l, o->w, o->wkind, &changed);
                for (int k = 0; ok && k < o->n; k++) ok = loop_kind(l, o->r[k], o->rkind[k], &changed);
                for (int k = 0; k < o->n; k++) if (o->rkind[k] == LV_INT || (o->w >= 0 && (o->moves || o->result) && (needs & loop_bit(o->w)))) {
                    if (!(needs & loop_bit(o->r[k]))) { needs |= loop_bit(o->r[k]); changed = 1; }
                }
                if (l->floats && (l->bc->code[i].op == OP_WHOLE || (o->moves && (rounds & loop_bit(o->w)))) && !(rounds & loop_bit(a))) { rounds |= loop_bit(a); changed = 1; }
                if (ok && o->numbers) {
                    int kind = o->result;
                    for (int k = 0; ok && k < o->n; k++) {
                        ok = loop_number(l, o->r[k], LV_INT, &changed);
                        if (l->kind[o->r[k]] == LV_NUM) kind = LV_NUM;
                    }
                    if (ok && o->result) ok = loop_number(l, o->w, kind, &changed);
                    /* An item of a list used with a number that may have a fraction may have one too. */
                    for (int k = 0; ok && pass && kind == LV_NUM && k < o->n; k++) {
                        int v = o->r[k];
                        if (l->kind[v] != LV_INT || !(reads & loop_bit(v))) continue;
                        if (!(needs & loop_bit(v))) { l->kind[v] = LV_NUM; changed = 1; }
                        else if (!whole && loop_split(l, l->reg[v])) { split = 1; goto conflict; }
                    }
                } else if (ok && o->w >= 0 && !o->wkind && !o->moves) {   /* read from a list or an object */
                    reads |= loop_bit(o->w);
                    ok = l->kind[o->w] != LV_ITER && l->kind[o->w] != LV_TEXT_ITER && l->kind[o->w] != LV_COUNTER;   /* the check for it is only at the start */
                    if (l->kind[o->w] == LV_INT && (loop_saw_float(l, o->w) || (rounds & ~needs & loop_bit(o->w)))) { l->kind[o->w] = LV_NUM; changed = 1; }
                }
                if (ok && o->moves && (loop_is_number(l->kind[a]) || loop_is_number(l->kind[o->w])))
                    ok = loop_number(l, a, LV_INT, &changed) && loop_number(l, o->w, l->kind[a], &changed);
                else if (ok && o->moves) ok = loop_kind(l, o->w, l->kind[a], &changed) && loop_kind(l, a, l->kind[o->w], &changed);
                if (ok && o->equal) {
                    if (pass == 1 && !l->kind[a] && !l->kind[b]) { l->kind[a] = LV_INT; changed = 1; }
                    if (loop_is_number(l->kind[a]) || loop_is_number(l->kind[b])) ok = loop_number(l, a, LV_INT, &changed) && loop_number(l, b, LV_INT, &changed);
                    else ok = loop_kind(l, a, l->kind[b], &changed) && loop_kind(l, b, l->kind[a], &changed) && l->kind[a] <= LV_TEXT;
                }
                if (ok && o->truth) {
                    if (pass == 1 && !l->kind[a]) { l->kind[a] = LV_BOOL; changed = 1; }
                    ok = !l->kind[a] || l->kind[a] == LV_INT || l->kind[a] == LV_BOOL;
                }
                if (!ok) goto conflict;
            }
        }
    }
    for (i = l->head; joins && i <= l->end; i++) {   /* a joined text may be in pieces: the ordinary code knows its length and characters */
        int op = l->bc->code[i].op, v = ops[i - l->head].r[0];
        if (l->run[i - l->head] != LR_FAST || (op != OP_LEN && op != OP_INDEX) || l->kind[v] != LV_TEXT || !loop_joined(l, ops, i, v, joins)) continue;
        leave[i - l->head] = 1;
        goto anew;
    }
    done = 1;
    goto end;
anew:
    while (l->n) l->at[loop_place(l, l->name[--l->n])] = 0;
    goto again;
conflict:
    full = l->n == LOOP_VARS;
    if (full && !l->nsplits) goto end;
    number = 0;
    if (!full) {
        const LoopOp *o = &ops[i - l->head];
        number = o->w >= 0 && l->kind[o->w] == LV_NUM;
        for (int k = 0; k < o->n; k++) number |= l->kind[o->r[k]] == LV_NUM;
    }
    while (l->n) l->at[loop_place(l, l->name[--l->n])] = 0;   /* while the lifetimes they name are still known */
    if (full) { loop_unsplit(l); whole = 1; }
    else if (split) goto again;
    else if (whole || !loop_split_at(l, i)) {
        if (number) goto end;
        leave[i - l->head] = 1;
    }
    goto again;
end:
    free(ops);
    return done;
}

/* The variables instruction i of any kind may read and those it always
   writes before the next one. */
static void loop_reads(const LoopPlan *l, int i, uint64_t *reads, uint64_t *writes) {
    LoopPlan *m = (LoopPlan *)l;
    OpTouch t;
    op_touch(&l->bc->code[i], &t);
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
   there are none, or l->more changes nothing. */
static int loop_widen(LoopPlan *l, const Bytecode *bc, int head, int end) {
    unsigned char runs[LOOP_CALLEE + 1];
    LoopCallee callee;
    size_t room = (size_t)bc->count + 1;
    int found = 0, more = 0, k = 0, *pos;
    for (int i = head; i <= end; i++) {
        if (loop_small(l, i, runs, &callee)) {
            found = 1; room += LOOP_CALLEE * 2 + 16;
            if (l->more) { l->more = 0; more |= !loop_small(l, i, runs, &callee); l->more = 1; }
        } else if (loop_constant(l, bc, i, &callee)) found = 1;
    }
    if (!found || l->more != more) return 0;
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
        const Bytecode *body = NULL;
        int call = i;
        if (i >= head && i <= end && l->ncalls < LOOP_CALLS) {
            if (p->op == OP_LOAD_VAR && i < end && p[1].op == OP_CALL_VALUE) {
                body = loop_small(l, i + 1, runs, &callee);
                if (callee.fe) body = NULL;   /* a global that holds a function is loaded like any other */
                if (body) call++;
            } else if (p->op == OP_CALL || p->op == OP_CALL_VALUE || p->op == OP_CALL_METHOD) {
                body = loop_small(l, i, runs, &callee);
                if (p->op == OP_CALL_VALUE && !callee.fe) body = NULL;   /* a built-in goes with its load */
            }
        }
        if (!body && i >= head && i < end && l->ncalls < LOOP_CALLS && loop_constant(l, bc, i, &callee)) {
            pos[i] = pos[i + 1] = k;
            PUT(i, k, *p);
            PUT(i, k - 1, loop_put_constant(l, &callee, p[1].r0));
            i++;
            continue;
        }
        pos[i] = pos[call] = k;
        int writes = 0, branches = 0;
        for (int j = 0; body && j < body->count; j++) if (runs[j]) { writes += body->code[j].op == OP_SET_PROPERTY; branches |= glow_jump_target(&body->code[j]) >= 0; }
        if (!body || l->nwrites + writes > LOOP_WRITES || w->local_count + 17 + body->local_count + 2 * writes - bc->local_count > LOOP_CALL_REGS) { PUT(i, k, *p); continue; }
        int first = k, base = w->local_count + (w->local_count == bc->local_count ? 16 : 0), at[LOOP_CALLEE], last = 0, body_at;
        w->local_count = base + body->local_count + 1 + 2 * writes;   /* one more for the module */
        int slot = base + body->local_count + 1;
        l->callee[l->ncalls++] = callee;
        if (!callee.fe) {   /* the copy compares with its address */
            gc_register_constant_root(callee.value);
            if (callee.dict) {
                /* The ordinary code may make the call and needs the module where it was loaded. */
                PUT(i, first, (Instruction){ .op = OP_MOVE, .r0 = (unsigned short)(base + body->local_count), .r1 = p->r1 });
            } else PUT(i, first, *p);
            p = &bc->code[call];
        }
        int self = callee.fe && p->op == OP_CALL_METHOD;
        if (callee.fe && p->op == OP_CALL_VALUE) PUT(i, first, (Instruction){ .op = OP_SAME_FUNCTION, .r1 = p->r1, .r2 = p->cache_next, .ptr = p->cache_next ? (intptr_t)callee.fe : (intptr_t)body });
        if (self) PUT(i, first, (Instruction){ .op = OP_SELF, .r0 = (unsigned short)base, .r1 = p->r1, .ptr = (intptr_t)p->cache[0].key });
        for (int a = 0; a < p->arg; a++) PUT(i, first, (Instruction){ .op = OP_MOVE, .r0 = (unsigned short)(base + self + a), .r1 = (unsigned short)(p->r2 + p->is_method + a) });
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
            if (q.op == OP_SET_PROPERTY) { l->writes[l->nwrites++] = (LoopWrite){ k, slot, branches }; slot += 2; }
            if (j && runs[j - 1] && l->ncalls < LOOP_CALLS && loop_constant(l, body, j - 1, &callee)) q = loop_put_constant(l, &callee, q.r0);
            PUT(i, first, q);
        }
        for (int j = body_at; j < k; j++) {
            Instruction *q = &w->code[j];
            if (glow_jump_target(q) >= 0) q->arg = at[q->arg];
            else if (q->op == OP_JUMP) q->arg = k;
        }
        i = call;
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
        l->bc = bc; l->targets = targets; l->head = head; l->end = end; l->globals = glow_vm->globals.count; l->calls = l->floats = l->more = 1; l->run = leave + n;
        ok = loop_reach(l, leave);
    }
    free(leave); free(l);
    return ok;
}

/* Is this literal one of the shared characters? */
static int loop_char(const Instruction *p) {
    const char *s = (const char *)p->ptr;
    return s[0] && !(s[0] & 0x80) && !s[1] && jit_const_string(s) == value_char(s, 1);
}

/* Does instruction i only ask for the length of what it reads? So does a copy
   on its way to len that nothing reads after that: it is never made (LATE_COPY). */
static int loop_only_length(LoopPlan *l, int i) {
    uint64_t copies = 0;
    for (int copy = -1; i <= l->end && l->run[i - l->head] == LR_FAST; i++) {
        const Instruction *p = &l->bc->code[i];
        LoopOp o;
        loop_op(l, i, &o);
        int w = o.w < 0 ? -1 : loop_var(l, o.w, 0);
        if (copy >= 0 && p->op == OP_LOAD_VAR && !(copies & loop_bit(w))) continue;   /* the function len */
        if (copy >= 0 && (o.n != 1 || loop_var(l, o.r[0], 0) != copy)) return 0;
        if (p->op == OP_LEN) {
            while (++i <= l->end && l->start && l->start[i] != i) {}   /* up to there the ordinary code may still make the call */
            return !(copies & l->live[i]);
        }
        if (!o.moves || w < 0) return 0;
        copy = w;
        copies |= loop_bit(w);
    }
    return 0;
}

/* Plans the copy of the loop from head to end, with the small functions it
   calls written in (widen: 2 with l->more, 1 without) or not; 0 when it gets none. */
static int loop_plan(LoopPlan *l, const Bytecode *bc, const unsigned char *targets, int head, int end, int widen, int floats, int text) {
    memset(l, 0, sizeof(*l));
    l->bc = bc; l->targets = targets; l->head = head; l->end = end; l->globals = glow_vm->globals.count;
    l->own_regs = bc->local_count;
    l->text = text;
    l->floats = floats;
    l->more = widen == 2;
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
    for (int v = 0; v < l->n; v++) if (l->kind[v] == LV_NUM) l->given |= l->live[head] & loop_bit(v);
    for (int changed = 1; changed;) {
        uint64_t given = l->given, made = l->made;
        for (int i = head; i <= end; i++) {
            LoopOp o;
            if (l->run[i - head] != LR_FAST) continue;
            loop_op(l, i, &o);
            int w = o.w < 0 ? -1 : loop_var(l, o.w, 0);
            if (w < 0 || l->kind[w] != LV_NUM) continue;
            int from = o.moves ? loop_var(l, o.r[0], 0) : -1;
            int is_int = (o.moves ? l->kind[from] : o.wkind) == LV_INT;
            if (is_int || o.result || (l->made & loop_bit(from))) l->made |= loop_bit(w);
            if (o.moves ? (l->given & loop_bit(from)) != 0 : !is_int && !o.result) l->given |= loop_bit(w);
        }
        changed = given != l->given || made != l->made;
    }
    for (int v = 0; v < l->n; v++) if (l->kind[v] == LV_TEXT) l->chars |= loop_bit(v) & ~l->live[head];
    uint64_t chars, walked;
    do {
        chars = l->chars; walked = l->walked;
        for (int i = head; i <= end; i++) {
            const Instruction *p = &bc->code[i];
            LoopOp o;
            if (l->run[i - head] != LR_FAST) continue;
            loop_op(l, i, &o);
            int w = o.w < 0 ? -1 : loop_var(l, o.w, 0), from = o.n ? loop_var(l, o.r[0], 0) : -1, text = from >= 0 && l->kind[from] == LV_TEXT;
            for (int k = 0; k < o.n && !loop_only_length(l, i); k++) l->read |= loop_bit(loop_var(l, o.r[k], 0));
            if (text && (p->op == OP_INDEX || p->op == OP_LEN || (o.moves && (walked & loop_bit(w))))) l->walked |= loop_bit(from);
            if (w < 0 || l->kind[w] != LV_TEXT) continue;
            if (o.moves ? !(chars & loop_bit(from)) : p->op == OP_CONST_STRING ? !loop_char(p) : !(p->op == OP_CHR || (p->op == OP_INDEX && text) || (p->op == OP_ITER_NEXT && o.wkind == LV_TEXT))) l->chars &= ~loop_bit(w);
        }
    } while (chars != l->chars || walked != l->walked);
    return 1;
}

/* Gives the variables of this kind one of the count CPU registers in regs each, the most used
   first; variables never needed at the same time share one. The others keep -1. */
static void loop_assign(const LoopPlan *l, int kind, const int *regs, int count, int *home) {
    uint64_t left = 0, in[LOOP_VARS] = {0};
    for (int v = 0; v < l->n; v++) if (l->kind[v] == kind || (kind == LV_INT && l->kind[v] == LV_COUNTER)) left |= loop_bit(v);
    while (left) {
        int best = -1, h = 0;
        for (int v = 0; v < l->n; v++) if ((left & loop_bit(v)) && (best < 0 || l->uses[v] > l->uses[best])) best = v;
        left &= ~loop_bit(best);
        while (h < count && (l->apart[best] & in[h])) h++;
        if (h < count) { home[best] = regs[h]; in[h] |= loop_bit(best); }
    }
}

/* ---- What both back ends need to write a copy ---- */

/* A move or a constant is not done when it is met: many are only for the next
   instruction, which can use the source itself. */
enum { LATE_NO, LATE_CONST, LATE_VALUE, LATE_COPY };
typedef struct { int how, arg; } LoopLate;   /* the constant, the instruction that has the float or text, or the variable to copy */

enum { LEAVE_AT, LEAVE_TO, LEAVE_POLL };   /* at instruction i of the ordinary code; to what follows a jump to i; let another thread run, then start again */
typedef struct { int how, i, miss, at; LoopLate late[LOOP_VARS]; } LoopExit;   /* at: the instruction that leaves */
typedef struct { uint32_t pos; int exit, label; } LoopPatch;   /* exit -1: to the instruction label; NO_COPY: to the ordinary code after the copy */
#define NO_COPY -2

typedef struct { uint32_t from, back; int a, d, exit; } LoopAside;   /* see lc_large and, where a is -1, lc_from_end */

typedef struct {
    JITBuffer *buf;
    LoopPlan *l;
    int home[LOOP_VARS];     /* the CPU register of each variable, or -1; the floating-point register of an LV_NUM one */
    LoopLate late[LOOP_VARS];
    uint64_t checked;        /* lists, objects and walked texts checked before the loop */
    struct { int v; CacheEntry at; } fields[LOOP_FIELDS]; int nfields;   /* and fields: of the object v, the key and the place */
    struct { int v; intptr_t number; } classes[LOOP_CALLS]; int nclasses;   /* and the classes of objects, or which functions variables hold */
    LoopExit *exits; int nexits;
    LoopPatch *patches; int npatches;
    LoopAside *aside; int nasides;
    uint32_t *labels;        /* per instruction, from head */
    int fail;                /* the exit for a failed check of this instruction, or -1 */
    int i;                   /* the instruction, or -1: on the way in */
} LoopCode;

enum { CC_ALWAYS = -1 };              /* else a condition of the CPU, whose inverse is ^ 1 */
enum { LC_RESULT = 0, LC_OTHER = 1, LC_SPARE = 2 };   /* rax, rcx and rdx, or x0 to x2 */

/* These the back end has: jit_loops_x64.h or jit_loops_a64.h. */
static void lc_mov(JITBuffer *b, int to, int from);
static void lc_imm(JITBuffer *b, int reg, int64_t v);
static void lc_load(JITBuffer *b, int to, int r);      /* from r of LoopPlan.reg */
static void lc_store(JITBuffer *b, int from, int r);
static void lc_word(JITBuffer *b, int to, const void *at);   /* the 8 bytes at this address */
static void lc_half(JITBuffer *b, int to, const void *at);   /* the 4 bytes */
static void lc_at(JITBuffer *b, int store, int m, int base, int offset);   /* the 8 bytes at base + offset: into register m, or from there */
static int lc_null(JITBuffer *b, int m);               /* the condition for register m being 0 */
static void lc_box(JITBuffer *b, int m);               /* a shifted whole number to how R holds it */
static void lc_unbox(JITBuffer *b, int m);
static void lc_float(JITBuffer *b, int to, int from);              /* a move between floating-point registers; 0 to 2 are for calculations */
static void lc_float_bits(JITBuffer *b, int to, int from);         /* the double whose bits are in the CPU register from */
static void lc_float_int(JITBuffer *b, int to, int from);          /* the double equal to a shifted whole number; changes from */
static void lc_bits(JITBuffer *b, int to, int from);   /* the number in floating-point register from, as a float in R */
static void lc_fail_minus_zero(LoopCode *c);           /* fails when LC_RESULT holds the bits of -0.0 */
static void lc_float_box(JITBuffer *b, int m, int from, int given);   /* m = what R holds for a number the copy calculated; given: unless m is a float, then that is it. Costs 2 */
static void lc_float_load(LoopCode *c, int to);                    /* the number LC_RESULT, as R holds it; fails for any other value */
static void lc_add_size(JITBuffer *b);                            /* the place += the size */
static int lc_outside(JITBuffer *b);                              /* the condition for the place being below 0, or the size or more */
static void lc_aside(LoopCode *c, int cc, int a, int d);
static void lc_float_op(JITBuffer *b, int op, int a, int d);      /* 0 = a op d */
enum { EXPONENT_EXACT = 0x434, EXPONENT_ALL = 0x7ff };   /* of a double that is 2^53, or infinite or not a number */
static int lc_exponent(JITBuffer *b, int from, int least);        /* the condition for from's exponent being at least that */
static int lc_inexact(JITBuffer *b, int from);                    /* the condition for from having a fraction or being 2^63 or more */
static int lc_left(JITBuffer *b, const unsigned int *misses);     /* the condition for the copy having just been left in the middle */
static void lc_not_left(JITBuffer *b);                            /* after that: notes that it is entered again */
static uint32_t lc_hop(JITBuffer *b, int cc);
static int lc_patch(JITBuffer *b, uint32_t at, uint32_t to);   /* 0: too far */
static void lc_round(LoopCode *c, int cc);
static int lc_truth(LoopCode *c, int v);
static int lc_compare(LoopCode *c, int op, const int *v);
static void lc_bool(JITBuffer *b, int cc);
static void lc_calculate(LoopCode *c, const Instruction *p, int *v, int w, uint64_t live);
static void lc_count(JITBuffer *b, int store, int m, int r);   /* the next number of the Counter in R[r]: into register m, or from there */
static void lc_class(LoopCode *c, int object, intptr_t number);   /* fails unless object is of this class */
static void lc_function(LoopCode *c, int v, const Instruction *p);   /* fails unless v holds the function of this OP_SAME_FUNCTION */
static void lc_field(LoopCode *c, int object, const Instruction *p);   /* the values of object's fields into LC_SPARE, once it is known to have p's */
static void lc_math(LoopCode *c, double (*fn)(double), int from);   /* 0 = fn(from) */
static void lc_join(LoopCode *c, int a, int d);   /* LC_RESULT = a + d, two texts */
static void lc_dict(LoopCode *c, const void *fn, int dict, int key, int value);   /* LC_RESULT = fn(dict, key), or fn(dict, key, value) when that is not -1 */
static int lc_enter(LoopCode *c, const unsigned int *misses);   /* 0: too few floating-point registers */
static void lc_restore(LoopCode *c, const LoopExit *e, const unsigned int *misses);

static void lc_jump(LoopCode *c, int cc, int exit, int label) {
    c->patches[c->npatches++] = (LoopPatch){ lc_hop(c->buf, cc), exit, label };
}

static int lc_exit(LoopCode *c, int how, int i, int miss) {
    LoopExit *e = &c->exits[c->nexits];
    e->how = how; e->i = i; e->miss = miss; e->at = c->i;
    memcpy(e->late, c->late, sizeof(LoopLate) * (size_t)c->l->n);
    return c->nexits++;
}
/* Where v's value is now: the variable a late move copies, or v. */
static int lc_source(const LoopCode *c, int v) { return c->late[v].how == LATE_COPY ? c->late[v].arg : v; }
static int lc_const(const LoopCode *c, int v, int *k) { *k = c->late[v].arg; return c->late[v].how == LATE_CONST; }

/* A check of this instruction fails on condition cc: the ordinary code does it. */
static void lc_fail(LoopCode *c, int cc) {
    if (c->i < 0) { lc_jump(c, cc, NO_COPY, 0); return; }
    if (c->fail < 0) c->fail = lc_exit(c, LEAVE_AT, c->l->start ? c->l->start[c->i] : c->i, 1);
    lc_jump(c, cc, c->fail, 0);
}

/* May the copy leave after write w and before the call it is in is over? */
static int loop_undoes(const LoopPlan *l, const LoopWrite *w) {
    for (int j = w->i + 1; j <= l->end && l->from[j] == l->from[w->i]; j++) {
        if (l->start[j] != l->start[w->i] || l->run[j - l->head] == LR_NOT_REACHED) continue;
        switch (l->run[j - l->head] == LR_LEAVE ? OP_RETURN : l->bc->code[j].op) {
            case OP_NOP: case OP_MOVE: case OP_JUMP: case OP_LOAD_VAR: case OP_CONST_INT: case OP_CONST_FLOAT: case OP_CONST_BOOL: continue;   /* these never fail */
            default: return 1;
        }
    }
    return 0;
}
/* Before instruction i: no field is written yet by the call that starts there. */
static void lc_unwritten(LoopCode *c, int i) {
    const LoopPlan *l = c->l;
    int zero = 0;
    for (const LoopWrite *w = l->writes; w < l->writes + l->nwrites; w++) {
        if (l->start[w->i] != i || !w->maybe || !loop_undoes(l, w)) continue;
        if (!zero++) lc_imm(c->buf, LC_SPARE, 0);
        lc_store(c->buf, LC_SPARE, w->slot);
    }
}
/* Before this instruction writes the field at this offset from LC_SPARE. */
static void lc_keep_old(LoopCode *c, int offset) {
    const LoopPlan *l = c->l;
    for (const LoopWrite *w = l->writes; w < l->writes + l->nwrites; w++) {
        if (w->i != c->i || !loop_undoes(l, w)) continue;
        lc_at(c->buf, 0, LC_OTHER, LC_SPARE, offset);
        lc_store(c->buf, LC_OTHER, w->slot + 1);
        lc_store(c->buf, LC_SPARE, w->slot);
    }
}
/* On the way out: gives the fields back what they had before the call, the last one written first. */
static void lc_undo(LoopCode *c, int at) {
    const LoopPlan *l = c->l;
    for (const LoopWrite *w = l->writes + l->nwrites; w-- > l->writes;) {
        if (w->i >= at || l->start[w->i] != l->start[at]) continue;
        lc_load(c->buf, LC_RESULT, w->slot);
        uint32_t none = w->maybe ? lc_hop(c->buf, lc_null(c->buf, LC_RESULT)) : 0;
        lc_load(c->buf, LC_OTHER, w->slot + 1);
        lc_at(c->buf, 1, LC_OTHER, LC_RESULT, (int)(l->bc->code[w->i].cache[0].val - 1) * 8);
        if (w->maybe) lc_patch(c->buf, none, c->buf->size);
    }
}

/* On condition cc, goes on behind the copy, which comes back here or leaves. */
static void lc_aside(LoopCode *c, int cc, int a, int d) {
    if (c->fail < 0) c->fail = lc_exit(c, LEAVE_AT, c->l->start ? c->l->start[c->i] : c->i, 1);
    LoopAside *g = &c->aside[c->nasides++];
    *g = (LoopAside){ .from = lc_hop(c->buf, cc), .a = a, .d = d, .exit = c->fail };
    g->back = c->buf->size;
}

/* The place in a list or text that lc_item has in a register, next to the
   size, was outside: one below 0 counts from the end. */
static int lc_from_end(LoopCode *c, const LoopAside *g) {
    int ok = lc_patch(c->buf, g->from, c->buf->size);
    lc_add_size(c->buf);
    ok &= lc_patch(c->buf, lc_hop(c->buf, lc_outside(c->buf) ^ 1), g->back);
    lc_jump(c, CC_ALWAYS, g->exit, 0);
    return ok;
}

/* Floating-point register 0 = a op d, unless the ordinary code has to do it: a
   division by zero, the root of a number below 0, and a sum or product of whole
   numbers that is 2^53 or more, which it calculates exactly. Whether a large
   one is of whole numbers is found out behind the copy (lc_large). */
static void lc_float_do(LoopCode *c, int op, int a, int d) {
    int rounds = op == OP_DIV || op == OP_NEG || op == OP_MATH_SQRT;
    lc_float_op(c->buf, op, a, d);
    int cc = lc_exponent(c->buf, 0, rounds ? EXPONENT_ALL : EXPONENT_EXACT);
    if (rounds) { lc_fail(c, cc); return; }
    lc_aside(c, cc, a, d);
}
static int lc_large(LoopCode *c, const LoopAside *g) {
    int ok = lc_patch(c->buf, g->from, c->buf->size);
    lc_jump(c, lc_exponent(c->buf, 0, EXPONENT_ALL), g->exit, 0);
    if (g->a) ok &= lc_patch(c->buf, lc_hop(c->buf, lc_inexact(c->buf, g->a)), g->back);   /* 0 has the result now */
    ok &= lc_patch(c->buf, lc_hop(c->buf, lc_inexact(c->buf, g->d)), g->back);
    lc_jump(c, CC_ALWAYS, g->exit, 0);
    return ok;
}

/* Was the field of instruction p checked before the loop, for the object v? */
static int lc_field_checked(const LoopCode *c, int v, const Instruction *p) {
    for (int k = 0; k < c->nfields; k++)
        if (c->fields[k].v == v && c->fields[k].at.key == p->cache[0].key && c->fields[k].at.val == p->cache[0].val) return 1;
    return 0;
}
static int lc_class_checked(const LoopCode *c, int v, intptr_t number) {
    for (int k = 0; k < c->nclasses; k++) if (c->classes[k].v == v && c->classes[k].number == number) return 1;
    return 0;
}
/* The variable that has the object of instruction i and stays the same in the loop, or -1. */
static int loop_same_object(LoopPlan *l, int i) {
    LoopOp o;
    loop_op(l, i, &o);
    int v = loop_var(l, o.r[0], 0);
    while (l->written & loop_bit(v)) {   /* a copy of one, made just before? */
        do {
            if (i == l->head || l->targets[i] || l->run[--i - l->head] != LR_FAST) return -1;
            loop_op(l, i, &o);
        } while (o.w < 0 || loop_var(l, o.w, 0) != v);
        if (!o.moves) return -1;
        v = loop_var(l, o.r[0], 0);
    }
    return v;
}
static void lc_enter_fields(LoopCode *c) {
    LoopPlan *l = c->l;
    for (int i = l->head; i <= l->end; i++) {
        const Instruction *p = &l->bc->code[i];
        if (l->run[i - l->head] != LR_FAST || (p->op != OP_GET_PROPERTY && p->op != OP_SET_PROPERTY && p->op != OP_SELF && p->op != OP_SAME_FUNCTION)) continue;
        int v = loop_same_object(l, i);
        if (p->op == OP_SELF || p->op == OP_SAME_FUNCTION) {
            if (v < 0 || lc_class_checked(c, v, p->ptr)) continue;
            if (p->op == OP_SELF) { lc_class(c, v, p->ptr); c->checked |= loop_bit(v); }
            else lc_function(c, v, p);
            c->classes[c->nclasses].v = v;
            c->classes[c->nclasses++].number = p->ptr;
            continue;
        }
        if (v < 0 || c->nfields == LOOP_FIELDS || lc_field_checked(c, v, p)) continue;
        lc_field(c, v, p);
        c->checked |= loop_bit(v);
        c->fields[c->nfields].v = v;
        c->fields[c->nfields++].at = p->cache[0];
    }
}

/* The whole number v, shifted, into register m. */
static void lc_int(LoopCode *c, int m, int v) {
    int k;
    if (lc_const(c, v, &k)) { lc_imm(c->buf, m, (int64_t)((uint64_t)(int64_t)k << 16)); return; }
    v = lc_source(c, v);
    if (c->home[v] >= 0) { lc_mov(c->buf, m, c->home[v]); return; }
    lc_load(c->buf, m, c->l->reg[v]);
    lc_unbox(c->buf, m);
}
static int lc_given(const LoopCode *c, int v) { return (c->l->given & loop_bit(v)) != 0; }
/* The interned literal or the boxed value of a constant in the loop copy. */
static Value lc_literal(const LoopCode *c, int i) {
    const Instruction *p = &c->l->bc->code[i];
    return p->op == OP_CONST_STRING ? jit_const_string((const char *)p->ptr) : *(const Value *)p->ptr;
}
/* The literal text that v is, with its hash in it, or 0. */
static Value lc_literal_key(const LoopCode *c, int v) {
    Value key = c->late[v].how == LATE_VALUE ? lc_literal(c, c->late[v].arg) : 0;
    if (GET_TYPE(key) != VAL_STRING || !(key & MASK_PAYLOAD)) return 0;
    glow_string_key_hash(key);
    return key;
}
/* Is v a shared character? */
static int lc_char(const LoopCode *c, int v) { return (c->l->chars & loop_bit(v)) != 0; }
/* The shared characters, all of them made. */
static const Value *lc_chars(void) {
    for (char s[2] = { 1, 0 }; s[0] < 127; s[0]++) value_char(s, 1);
    value_char("\x7f", 1);
    return glow_vm->ascii_chars;
}

/* The floating-point register that has the number v: its own, or x. Costs LC_SPARE. */
static int lc_number(LoopCode *c, int x, int v) {
    int k, s = lc_source(c, v);
    if (lc_const(c, v, &k) || c->late[v].how == LATE_VALUE) {
        Value number = c->late[v].how == LATE_VALUE ? lc_literal(c, k) : value_int(k);
        lc_imm(c->buf, LC_SPARE, (int64_t)(IS_INT(number) ? value_float((double)AS_INT(number)) : number));
        lc_float_bits(c->buf, x, LC_SPARE);
        return x;
    }
    if (c->l->kind[s] == LV_NUM) return c->home[s];
    lc_int(c, LC_SPARE, s);
    lc_float_int(c->buf, x, LC_SPARE);
    return x;
}
/* v as R holds it, into register m. */
static void lc_boxed(LoopCode *c, int m, int v) {
    int k, s = lc_source(c, v);
    if (c->late[v].how == LATE_VALUE) { lc_imm(c->buf, m, (int64_t)lc_literal(c, c->late[v].arg)); return; }
    if (lc_const(c, v, &k)) { lc_imm(c->buf, m, (int64_t)(c->l->kind[v] == LV_BOOL ? value_bool(k) : value_int(k))); return; }
    if (c->l->kind[s] == LV_NUM) {
        if (lc_given(c, s)) lc_load(c->buf, m, c->l->reg[s]);
        if (c->l->made & loop_bit(s)) lc_float_box(c->buf, m, c->home[s], lc_given(c, s));
        return;
    }
    if (c->l->kind[s] != LV_INT || c->home[s] < 0) { lc_load(c->buf, m, c->l->reg[s]); return; }
    lc_mov(c->buf, m, c->home[s]);
    lc_box(c->buf, m);
}
/* What R[w] becomes when w gets the number v, into register m. */
static void lc_given_as(LoopCode *c, int m, int v) {
    int s = lc_source(c, v);
    if (c->late[v].how == LATE_CONST || c->late[v].how == LATE_VALUE) lc_boxed(c, m, v);
    else if (lc_given(c, s)) lc_load(c->buf, m, c->l->reg[s]);
    else lc_imm(c->buf, m, (int64_t)value_int(0));
}
/* Does the late move or constant of v; uses LC_SPARE only. */
static void lc_do(LoopCode *c, int v) {
    if (c->l->kind[v] == LV_INT && c->home[v] >= 0) lc_int(c, c->home[v], v);
    else if (c->l->kind[v] != LV_NUM) { lc_boxed(c, LC_SPARE, v); lc_store(c->buf, LC_SPARE, c->l->reg[v]); }
    else {
        if (lc_given(c, v)) { lc_given_as(c, LC_SPARE, v); lc_store(c->buf, LC_SPARE, c->l->reg[v]); }
        lc_float(c->buf, c->home[v], lc_number(c, c->home[v], v));
    }
    c->late[v].how = LATE_NO;
}
/* Before a call that may run a collection: late copies of what is in a
   register of a function written in, above the frame, which it does not see. */
static void lc_root(LoopCode *c) {
    for (int v = 0; v < c->l->n; v++) {
        if (c->late[v].how != LATE_COPY || !(c->l->live[c->i] & loop_bit(v)) || loop_is_number(c->l->kind[v])) continue;
        int from = c->l->reg[c->late[v].arg];
        if (from >= c->l->own_regs && from < LOOP_REGS) lc_do(c, v);
    }
}
/* Is the value of s still there after this instruction? A CPU register gets
   another variable when s is not live any more; R keeps it until something is
   written to the same register. */
static int lc_kept(const LoopCode *c, uint64_t live, int s) {
    return (live & loop_bit(s)) || (!loop_is_number(c->l->kind[s]) && c->l->kind[s] != LV_COUNTER);
}
/* Before variable w (or -1) changes and what is not live any more loses its
   register: does the late moves that still need them. */
static void lc_settle(LoopCode *c, uint64_t live, int w) {
    for (int v = 0; v < c->l->n; v++) {
        if (c->late[v].how == LATE_NO) continue;
        if (v == w || !(live & loop_bit(v))) c->late[v].how = LATE_NO;
        else if (c->late[v].how == LATE_COPY && ((w >= 0 && c->l->reg[c->late[v].arg] == c->l->reg[w]) || !lc_kept(c, live, c->late[v].arg))) lc_do(c, v);
    }
}
/* The end of a straight run of code: what the instructions of the copy that
   may follow read has to be in its place. */
static void lc_flush(LoopCode *c, uint64_t live) {
    for (int v = 0; v < c->l->n; v++) if (c->late[v].how != LATE_NO && (live & loop_bit(v))) lc_do(c, v);
}
static void lc_nothing_late(LoopCode *c) { memset(c->late, 0, sizeof(c->late)); }

/* What the copy itself reads after instruction i, which jumps. */
static uint64_t lc_live_inside(const LoopCode *c, int i) {
    int next[2];
    uint64_t live = 0;
    for (int k = loop_next(c->l, i, next); k-- > 0;) if (loop_inside(c->l, next[k])) live |= c->l->live[next[k]];
    return live;
}

/* The CPU registers (or the floating-point ones) whose values are still needed when this
   instruction is done, or when it fails and the ordinary code makes the call; returns how many. */
static int lc_in_use(const LoopCode *c, int floats, int *regs) {
    const LoopPlan *l = c->l;
    uint64_t live = loop_live_after(l, c->i) | l->live[l->start ? l->start[c->i] : c->i], seen = 0;
    int n = 0;
    for (int v = 0; v < l->n; v++) {
        int s = lc_source(c, v), home = c->home[s];
        if (!(live & loop_bit(v)) || home < 0 || (l->kind[s] == LV_NUM) != floats || seen >> home & 1) continue;
        seen |= (uint64_t)1 << home;
        regs[n++] = home;
    }
    return n;
}

/* What was written in for call or field k is right when LC_RESULT and LC_SPARE
   are the same after each step; 0 when there are no more. */
static int lc_callee(LoopCode *c, int k, int step) {
    const LoopCallee *f = &c->l->callee[k];
    const void *at;
    int64_t is;
    if (step > (f->dict ? 4 : 0)) return 0;
    if (f->fe) { at = &f->fe->body; is = (int64_t)(uintptr_t)f->body; }
    else if (!step) { at = NULL; is = f->dict ? (int64_t)value_dict(f->dict) : (int64_t)f->value; }
    else if (step == 1) { lc_half(c->buf, LC_RESULT, &f->dict->capacity); lc_imm(c->buf, LC_SPARE, f->room); return 1; }
    else if (step == 2) { at = &f->dict->keys; is = (int64_t)(uintptr_t)f->keys; }
    else if (step == 3) { at = &f->keys[f->entry]; is = (int64_t)f->name; }
    else { at = &f->keys[f->room + f->entry]; is = (int64_t)f->value; }
    if (at) lc_word(c->buf, LC_RESULT, at); else lc_load(c->buf, LC_RESULT, LOOP_REGS + f->global);
    lc_imm(c->buf, LC_SPARE, is);
    return 1;
}

/* The top 16 bits of a value of this kind. */
static uint32_t lc_tag(int kind) { return kind == LV_INT ? 0x7ff8 : kind == LV_BOOL ? 0x7ffa : kind == LV_TEXT ? 0x7ffb : kind == LV_LIST ? 0x7ffc : kind == LV_DICT ? 0x7ffd : kind == LV_NONE ? 0x7fff : 0x7ffe; }

/* The result of this instruction, in LC_RESULT: a shifted whole number, or a value as R holds it. */
static void lc_set_int(LoopCode *c, uint64_t live, int w) {
    lc_settle(c, live, w);
    if (!(live & loop_bit(w))) return;
    if (c->l->kind[w] == LV_NUM) {
        lc_float_int(c->buf, c->home[w], LC_RESULT);
        if (lc_given(c, w)) { lc_imm(c->buf, LC_RESULT, (int64_t)value_int(0)); lc_store(c->buf, LC_RESULT, c->l->reg[w]); }
        return;
    }
    if (c->home[w] >= 0) { lc_mov(c->buf, c->home[w], LC_RESULT); return; }
    lc_box(c->buf, LC_RESULT);
    lc_store(c->buf, LC_RESULT, c->l->reg[w]);
}
static void lc_set(LoopCode *c, uint64_t live, int w) {
    lc_settle(c, live, w);
    if (live & loop_bit(w)) lc_store(c->buf, LC_RESULT, c->l->reg[w]);
}

/* The same for a number in floating-point register 0; LC_RESULT is what R[w] becomes. */
static void lc_set_number(LoopCode *c, uint64_t live, int w) {
    lc_settle(c, live, w);
    if (!(live & loop_bit(w))) return;
    lc_float(c->buf, c->home[w], 0);
    if (lc_given(c, w)) lc_store(c->buf, LC_RESULT, c->l->reg[w]);
}

/* Goes to instruction i on condition cc. */
static void lc_go(LoopCode *c, int cc, int i) {
    if (i != c->l->head) {
        if (loop_inside(c->l, i)) lc_jump(c, cc, -1, i);
        else lc_jump(c, cc, lc_exit(c, LEAVE_TO, i, 0), 0);
        return;
    }
    lc_round(c, cc);
}

/* The conditional jump at i, true on condition cc. */
static void lc_branch(LoopCode *c, int cc, int i) {
    const Instruction *p = &c->l->bc->code[i];
    lc_go(c, p->op == OP_JUMP_IF_TRUE ? cc : cc ^ 1, p->arg);
    if (!loop_inside(c->l, i + 1)) lc_go(c, CC_ALWAYS, i + 1);
    lc_nothing_late(c);
}

/* One instruction; returns how many it did (2: a comparison and its jump). */
static int lc_instruction(LoopCode *c, int i) {
    LoopPlan *l = c->l;
    const Instruction *p = &l->bc->code[i];
    LoopOp o;
    int v[3];
    loop_op(l, i, &o);
    for (int j = 0; j < o.n; j++) v[j] = loop_var(l, o.r[j], 0);
    int w = o.w < 0 ? -1 : loop_var(l, o.w, 0);
    uint64_t live = loop_live_after(l, i);
    switch (p->op) {
        case OP_NOP: lc_settle(c, live, -1); return 1;
        case OP_JUMP: case OP_SKIP: case OP_STOP:
            lc_flush(c, lc_live_inside(c, i));
            lc_go(c, CC_ALWAYS, p->arg);
            lc_nothing_late(c);
            return 1;
        case OP_CONST_INT: case OP_CONST_BOOL:
            lc_settle(c, live, w);
            c->late[w] = (LoopLate){ LATE_CONST, p->arg };
            return 1;
        case OP_CONST_FLOAT: case OP_CONST_STRING:
            /* Only literal text is known to be flat. A module can hold a rope.
               List operations also expect the value in its frame slot. */
            if (p->op == OP_CONST_FLOAT && (o.wkind == LV_LIST || o.wkind == LV_TEXT)) {
                lc_imm(c->buf, LC_RESULT, (int64_t)lc_literal(c, i));
                lc_set(c, live, w);
                return 1;
            }
            lc_settle(c, live, w);
            c->late[w] = (LoopLate){ LATE_VALUE, i };
            return 1;
        case OP_SAME_FUNCTION: {
            int f = loop_same_object(l, i);
            if (f < 0 || !lc_class_checked(c, f, p->ptr)) lc_function(c, v[0], p);
            lc_settle(c, live, -1);
            return 1;
        }
        case OP_SELF:
            if (!lc_class_checked(c, lc_source(c, v[0]), p->ptr)) lc_class(c, v[0], p->ptr);   /* fall through */
        case OP_MOVE: case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET: {
            LoopLate from = c->late[v[0]];
            int s = lc_source(c, v[0]);
            if (s == w) { lc_settle(c, live, -1); return 1; }
            if (from.how == LATE_CONST || from.how == LATE_VALUE) { lc_settle(c, live, w); c->late[w] = from; return 1; }
            if (lc_kept(c, live, s)) { lc_settle(c, live, w); c->late[w] = (LoopLate){ LATE_COPY, s }; return 1; }
            if (l->kind[w] == LV_NUM) {
                lc_float(c->buf, 0, lc_number(c, 0, s));
                if (lc_given(c, w)) lc_given_as(c, LC_RESULT, s);
                lc_set_number(c, live, w);
            }
            else if (l->kind[w] == LV_INT) { lc_int(c, LC_RESULT, s); lc_set_int(c, live, w); }
            else { lc_boxed(c, LC_RESULT, s); lc_set(c, live, w); }
            return 1;
        }
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
            lc_flush(c, lc_live_inside(c, i));
            lc_branch(c, lc_truth(c, v[0]), i);
            return 1;
        case OP_LT: case OP_GT: case OP_LTE: case OP_GTE: case OP_EQ: case OP_NEQ:
        case OP_LT_INT: case OP_GT_INT: case OP_LTE_INT: case OP_GTE_INT: case OP_EQ_INT: {
            int j = i + 1;
            const Instruction *q = &l->bc->code[j];
            int fused = loop_inside(l, j) && !l->targets[j] && (q->op == OP_JUMP_IF_FALSE || q->op == OP_JUMP_IF_TRUE) &&
                        q->r0 == p->r0 && l->run[j - l->head] == LR_FAST && !(loop_live_after(l, j) & loop_bit(w));
            if (fused) lc_flush(c, lc_live_inside(c, j));
            int cc = lc_compare(c, p->op, v);
            if (fused) { lc_branch(c, cc, j); return 2; }
            lc_bool(c->buf, cc);
            lc_set(c, live, w);
            return 1;
        }
        case OP_MATH_CALL:   /* without a finite result the ordinary code makes the call, and raises the error */
            lc_math(c, loop_math[p->arg], lc_number(c, 0, v[0]));
            lc_fail(c, lc_exponent(c->buf, 0, EXPONENT_ALL));
            if (lc_given(c, w)) lc_imm(c->buf, LC_RESULT, (int64_t)value_int(0));
            lc_set_number(c, live, w);
            return 1;
        case OP_TO_FLOAT:
            lc_float(c->buf, 0, lc_number(c, 0, v[0]));
            lc_bits(c->buf, LC_RESULT, 0);
            /* What the copy calculated as -0.0 is the whole number 0, but a float that was -0.0 stays that. */
            if (l->kind[v[0]] == LV_NUM) lc_fail_minus_zero(c);
            lc_set_number(c, live, w);
            return 1;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_ADD_INT: case OP_SUB_INT: case OP_MUL_INT: case OP_DIV: case OP_NEG: case OP_MATH_SQRT:
            if (p->op == OP_DIV || p->op == OP_MATH_SQRT || l->kind[v[0]] == LV_NUM || (o.n == 2 && l->kind[v[1]] == LV_NUM)) {
                int a = 0;
                if (p->op == OP_NEG) { lc_imm(c->buf, LC_SPARE, 0); lc_float_bits(c->buf, 0, LC_SPARE); }   /* 0 - v */
                else a = lc_number(c, 0, v[0]);
                lc_float_do(c, p->op, a, p->op == OP_MATH_SQRT ? a : lc_number(c, 1, v[o.n - 1]));
                if (lc_given(c, w)) lc_imm(c->buf, LC_RESULT, (int64_t)value_int(0));
                lc_set_number(c, live, w);
                return 1;
            }   /* fall through */
        case OP_INDEX: case OP_GET_PROPERTY: {
            /* n = n.next: straight into n. The next round waits for it, and a
               store and a load of the register between would double that. */
            int j = i + 1;
            const Instruction *q = &l->bc->code[j];
            if (loop_inside(l, j) && !l->targets[j] && q->op == OP_MOVE && q->r1 == p->r0 && l->run[j - l->head] == LR_FAST &&
                !loop_is_number(l->kind[w]) && !(loop_live_after(l, j) & loop_bit(w))) {
                loop_op(l, j, &o);
                int to = loop_var(l, o.w, 0);
                if (to != w && l->kind[to] == l->kind[w]) { lc_calculate(c, p, v, to, loop_live_after(l, j)); return 2; }
            }
        }   /* fall through */
        default: lc_calculate(c, p, v, w, live); return 1;
    }
}

/* The code that leaves the copy: writes back what the program still reads. */
static void lc_leave(LoopCode *c, const LoopExit *e, uint32_t entry, const unsigned int *misses, JitJump *jumps, int *njumps) {
    LoopPlan *l = c->l;
    memcpy(c->late, e->late, sizeof(LoopLate) * (size_t)l->n);
    for (int v = 0; v < l->n; v++) {
        if (l->kind[v] == LV_COUNTER && c->home[v] >= 0 && (l->live[e->i] & loop_bit(v))) lc_count(c->buf, 1, c->home[v], l->reg[v]);
        if (!(l->live[e->i] & l->written & loop_bit(v))) continue;
        if (c->late[v].how == LATE_NO && !(l->made & loop_bit(v)) && (l->kind[v] != LV_INT || c->home[v] < 0)) continue;
        lc_boxed(c, LC_RESULT, v);
        lc_store(c->buf, LC_RESULT, l->reg[v]);
    }
    if (e->how == LEAVE_AT) lc_undo(c, e->at);
    lc_restore(c, e, misses);
    uint32_t at = lc_hop(c->buf, CC_ALWAYS);
    if (e->how == LEAVE_POLL) { lc_patch(c->buf, at, entry); return; }
    int to = l->from ? l->from[e->i] : e->i;
    jumps[(*njumps)++] = (JitJump){ e->how == LEAVE_AT ? JIT_PAST_LOOP(to) : to, at };
}

/* The copy, with calls written in and numbers that have a fraction or not; 0 when there is none like that. */
static int loop_copy(JITBuffer *b, const Bytecode *bc, Bytecode *owner, JitLoops *loops, const unsigned char *targets, int at_head, JitJump *jumps, int *njumps, int widen, int floats, int text, uint32_t retry) {
    LoopPlan l;
    int ok = 0;
    size_t room = LOOP_COPY_ROOM((size_t)(loops->end[at_head] - at_head + 1));
    if (!loop_plan(&l, bc, targets, at_head, loops->end[at_head], widen, floats, text)) return 0;
    int head = l.head;
    size_t n = (size_t)(l.end - head + 1);
    bc = l.bc; targets = l.targets;
    LoopCode c = { .buf = b, .l = &l, .i = -1 };
    for (int v = 0; v < l.n; v++) c.home[v] = -1;
    if (!owner->loop_misses) owner->loop_misses = calloc((size_t)owner->count * 2, sizeof(unsigned int));
    c.exits = malloc(sizeof(LoopExit) * (n * 3 + 1));
    c.patches = malloc(sizeof(LoopPatch) * (n * 14 + LOOP_VARS * 8 + LOOP_FIELDS * 5 + LOOP_CALLS * 5 + 1));
    c.labels = calloc(n, sizeof(uint32_t));
    c.aside = malloc(sizeof(LoopAside) * (n + 1));
    if (!owner->loop_misses || !c.exits || !c.patches || !c.labels || !c.aside) goto done;

    unsigned int *misses = &owner->loop_misses[at_head * 2];
    uint32_t entry = b->size, filled = loops->fill_at[at_head];
    int first_jump = *njumps;
    if (!lc_enter(&c, misses)) goto done;
    if (!loops->fill_at[at_head]) loops->fill_at[at_head] = entry;

    for (int i = head; i <= l.end;) {
        if (l.run[i - head] == LR_NOT_REACHED) { i++; continue; }
        c.i = i; c.fail = -1;
        c.labels[i - head] = b->size;
        if (l.run[i - head] == LR_LEAVE) {
            lc_jump(&c, CC_ALWAYS, lc_exit(&c, LEAVE_AT, l.start ? l.start[i] : i, bc->code[i].op != OP_RETURN && bc->code[i].op != OP_THROW), 0);
            lc_nothing_late(&c);
            i++;
            continue;
        }
        lc_unwritten(&c, i);
        i += lc_instruction(&c, i);
        int op = bc->code[i - 1].op, jumped = loop_jumps(&bc->code[i - 1]) || op == OP_JUMP_IF_FALSE || op == OP_JUMP_IF_TRUE;
        if (!jumped && targets[i]) { lc_flush(&c, l.live[i]); lc_nothing_late(&c); }   /* others jump to the next one */
    }
    int made = c.nexits, reached = 1;
    for (int k = 0; k < c.nasides; k++) reached &= c.aside[k].a < 0 ? lc_from_end(&c, &c.aside[k]) : lc_large(&c, &c.aside[k]);
    /* Inlining can add exits beyond the room reserved for the extra copy. */
    int fits = !text || (size_t)made <= LOOP_COPY_JUMPS((size_t)(loops->end[at_head] - at_head + 1));
    uint32_t *at = fits ? malloc(sizeof(uint32_t) * (size_t)(made + 1)) : NULL;
    for (int k = 0; at && k < made; k++) { at[k] = b->size; lc_leave(&c, &c.exits[k], entry, misses, jumps, njumps); }
    uint32_t back = b->size;
    lc_not_left(b);
    reached &= lc_patch(b, lc_hop(b, CC_ALWAYS), retry);
    uint32_t again = b->size;
    reached &= lc_patch(b, lc_hop(b, lc_left(b, misses)), back);
    for (int k = 0; at && k < c.npatches; k++) {
        LoopPatch *q = &c.patches[k];
        reached &= lc_patch(b, q->pos, q->exit == NO_COPY ? (uint32_t)b->size : q->exit >= 0 ? at[q->exit] : c.labels[q->label - head]);
    }
    ok = at && reached && b->size - entry <= room;
    if (!ok) { b->size = entry; loops->fill_at[at_head] = filled; *njumps = first_jump; }
    else loops->again[at_head] = again;
    free(at);
done:
    free(c.exits); free(c.patches); free(c.labels); free(c.aside);
    loop_free(&l);
    return ok;
}

/* Before the ordinary code of instruction head, when a loop starts there that
   gets a copy: the copy. */
static void emit_loop_copy(JITBuffer *b, const Bytecode *bc, Bytecode *owner, JitLoops *loops, const unsigned char *targets, int at_head, JitJump *jumps, int *njumps) {
    if (!loops->end || !loops->end[at_head]) return;
    /* A later call may pass a list. Let the text guard fall through to the
       usual list copy so neither input makes the other lose its fast path. */
    uint32_t retry = b->size;   /* after an ordinary round, try the first copy again */
    for (int text = jit_text_loop(&bc->code[at_head]); text >= 0; text--)
        for (int how = 5; how >= 0; how--)
            if (loop_copy(b, bc, owner, loops, targets, at_head, jumps, njumps, how % 3, how / 3, text, retry)) break;
}
