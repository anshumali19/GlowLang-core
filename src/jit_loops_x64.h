/* The x86-64 code of the loop copies that jit_loops.h plans (included by
   jit.c).

   A whole number in a CPU register is shifted left by 16, so that its 48 bits
   are the top ones: sums and products then overflow the register exactly when
   they leave the 48-bit range, and comparisons need no change. rax, rcx and
   rdx are for calculations, r12 is R, r13 where the interpreter resumes and
   r15 the whole number tag, as in the rest of the compiled code. */

enum { RAX, RCX, RDX, RBX };
static const int loop_homes[] = { 6, 7, 8, 9, 10, 11, 14, RBX };   /* the last two hold constants (emit_pins) that need restoring */
#define LOOP_HOMES 8
#define LOOP_FREE_HOMES 6

/* A move or a constant is not done when it is met: many are only for the next
   instruction, which can use the source itself. */
enum { LATE_NO, LATE_CONST, LATE_COPY };
typedef struct { int how, arg; } LoopLate;   /* the constant, or the variable to copy */

enum { LEAVE_AT, LEAVE_TO, LEAVE_POLL };   /* at instruction i of the ordinary code; to what follows a jump to i; let another thread run, then start again */
typedef struct { int how, i, miss; LoopLate late[LOOP_VARS]; } LoopExit;
typedef struct { uint32_t pos; int exit, label; } LoopPatch;   /* exit -1: to the instruction label; NO_COPY: to the ordinary code after the copy */
#define NO_COPY -2

typedef struct {
    JITBuffer *buf;
    LoopPlan *l;
    int home[LOOP_VARS];
    LoopLate late[LOOP_VARS];
    uint64_t checked;        /* lists checked before the loop */
    LoopExit *exits; int nexits;
    LoopPatch *patches; int npatches;
    uint32_t *labels;        /* per instruction, from head */
    int fail;                /* the exit for a failed check of this instruction, or -1 */
    int i;
} LoopCode;

static void x_rr(JITBuffer *b, int op, int reg, int rm) {
    jit_emit_byte(b, (uint8_t)(0x48 | (reg >> 3) << 2 | rm >> 3)); jit_emit_byte(b, (uint8_t)op);
    jit_emit_byte(b, (uint8_t)(0xc0 | (reg & 7) << 3 | (rm & 7)));
}
enum { X_ADD = 0x01, X_OR = 0x09, X_AND = 0x21, X_SUB = 0x29, X_XOR = 0x31, X_CMP = 0x39, X_TEST = 0x85, X_MOV = 0x89 };   /* rm op= reg */
static void x_mov(JITBuffer *b, int to, int from) { if (to != from) x_rr(b, X_MOV, from, to); }
static void x_ri(JITBuffer *b, int op, int rm, int32_t imm) { x_rr(b, 0x81, (op >> 3) & 7, rm); jit_emit_u32(b, (uint32_t)imm); }
static void x_at(JITBuffer *b, int reg, int base, int32_t offset) {   /* the operands reg, [base + offset] */
    jit_emit_byte(b, (uint8_t)(0x80 | (reg & 7) << 3 | (base & 7)));
    if ((base & 7) == 4) jit_emit_byte(b, 0x24);
    jit_emit_u32(b, (uint32_t)offset);
}
enum { X_SHL = 4, X_SHR = 5, X_SAR = 7 };
static void x_shift(JITBuffer *b, int how, int rm, int n) { if (n) { x_rr(b, 0xc1, how, rm); jit_emit_byte(b, (uint8_t)n); } }
static void x_imm(JITBuffer *b, int reg, int64_t v) {
    if (v == (int32_t)v) { x_rr(b, 0xc7, 0, reg); jit_emit_u32(b, (uint32_t)v); return; }
    jit_emit_byte(b, (uint8_t)(0x48 | reg >> 3)); jit_emit_byte(b, (uint8_t)(0xb8 | (reg & 7))); jit_emit_u64(b, (uint64_t)v);
}
/* op 0x8b: reg = variable r of LoopPlan.reg; 0x89: the variable = reg, which may be rax or rdx and costs rcx for a global. */
static void x_slot(JITBuffer *b, int op, int reg, int r) {
    if (r >= LOOP_REGS) {
        int at = op == 0x8b ? reg : RCX;
        jit_emit_byte(b, (uint8_t)(0x48 | at >> 3)); jit_emit_byte(b, (uint8_t)(0xb8 | (at & 7))); jit_emit_u64(b, (uintptr_t)&glow_vm->globals.values);
        jit_emit_byte(b, (uint8_t)(0x48 | (at >> 3) << 2 | at >> 3)); jit_emit_byte(b, 0x8b); x_at(b, at, at, 0);
        jit_emit_byte(b, (uint8_t)(0x48 | (reg >> 3) << 2 | at >> 3)); jit_emit_byte(b, (uint8_t)op); x_at(b, reg, at, (r - LOOP_REGS) * 8);
        return;
    }
    jit_emit_byte(b, (uint8_t)(0x49 | (reg >> 3) << 2)); jit_emit_byte(b, (uint8_t)op);
    jit_emit_byte(b, (uint8_t)(0x84 | (reg & 7) << 3)); jit_emit_byte(b, 0x24); jit_emit_u32(b, (uint32_t)(r * 8));
}
static void x_bytes(JITBuffer *b, const char *s, int n) { for (int k = 0; k < n; k++) jit_emit_byte(b, (uint8_t)s[k]); }
#define X(b, s) x_bytes(b, s, (int)sizeof(s) - 1)

enum { CC_ALWAYS = 0, CC_O = 0x80, CC_AE = 0x83, CC_E = 0x84, CC_NE = 0x85, CC_L = 0x8c, CC_GE = 0x8d, CC_LE = 0x8e, CC_G = 0x8f };
static void lc_jump(LoopCode *c, int cc, int exit, int label) {
    if (cc) jit_emit_byte(c->buf, 0x0f);
    jit_emit_byte(c->buf, cc ? (uint8_t)cc : 0xe9);
    c->patches[c->npatches++] = (LoopPatch){ c->buf->size, exit, label };
    jit_emit_u32(c->buf, 0);
}
static int lc_exit(LoopCode *c, int how, int i, int miss) {
    LoopExit *e = &c->exits[c->nexits];
    e->how = how; e->i = i; e->miss = miss;
    memcpy(e->late, c->late, sizeof(LoopLate) * (size_t)c->l->n);
    return c->nexits++;
}
/* A check of this instruction fails on condition cc: the ordinary code does it. */
static void lc_fail(LoopCode *c, int cc) {
    if (c->fail < 0) c->fail = lc_exit(c, LEAVE_AT, c->l->start ? c->l->start[c->i] : c->i, 1);
    lc_jump(c, cc, c->fail, 0);
}

/* Where v's value is now: the variable a late move copies, or v. */
static int lc_source(const LoopCode *c, int v) { return c->late[v].how == LATE_COPY ? c->late[v].arg : v; }
static int lc_const(const LoopCode *c, int v, int *k) { *k = c->late[v].arg; return c->late[v].how == LATE_CONST; }

/* The whole number v, shifted, into register m. */
static void lc_int(LoopCode *c, int m, int v) {
    int k;
    if (lc_const(c, v, &k)) { x_imm(c->buf, m, (int64_t)((uint64_t)(int64_t)k << 16)); return; }
    v = lc_source(c, v);
    if (c->home[v] >= 0) { x_mov(c->buf, m, loop_homes[c->home[v]]); return; }
    x_slot(c->buf, 0x8b, m, c->l->reg[v]);
    x_shift(c->buf, X_SHL, m, 16);
}
/* m op= the shifted whole number v; may use rcx. */
static void lc_with(LoopCode *c, int op, int m, int v) {
    int k, s = lc_source(c, v), from = RCX;
    if (lc_const(c, v, &k) && k >= -32768 && k < 32768) { x_ri(c->buf, op, m, k * 65536); return; }
    if (c->late[v].how != LATE_CONST && c->home[s] >= 0) from = loop_homes[c->home[s]];
    else lc_int(c, RCX, v);
    x_rr(c->buf, op, from, m);
}
/* v as R holds it, into register m. */
static void lc_boxed(LoopCode *c, int m, int v) {
    int k, s = lc_source(c, v);
    if (lc_const(c, v, &k)) { x_imm(c->buf, m, (int64_t)(c->l->kind[v] == LV_BOOL ? value_bool(k) : value_int(k))); return; }
    if (c->l->kind[s] != LV_INT || c->home[s] < 0) { x_slot(c->buf, 0x8b, m, c->l->reg[s]); return; }
    x_mov(c->buf, m, loop_homes[c->home[s]]);
    x_shift(c->buf, X_SHR, m, 16);
    x_rr(c->buf, X_OR, 15, m);
}
/* Does the late move or constant of v; uses rdx only. */
static void lc_do(LoopCode *c, int v) {
    if (c->l->kind[v] == LV_INT && c->home[v] >= 0) lc_int(c, loop_homes[c->home[v]], v);
    else { lc_boxed(c, RDX, v); x_slot(c->buf, 0x89, RDX, c->l->reg[v]); }
    c->late[v].how = LATE_NO;
}
/* Before variable w (or -1) changes and what is not live any more loses its
   register: does the late moves that still need them. */
static void lc_settle(LoopCode *c, uint64_t live, int w) {
    for (int v = 0; v < c->l->n; v++) {
        if (c->late[v].how == LATE_NO) continue;
        if (v == w || !(live & loop_bit(v))) c->late[v].how = LATE_NO;
        else if (c->late[v].how == LATE_COPY && (c->late[v].arg == w || !(live & loop_bit(c->late[v].arg)))) lc_do(c, v);
    }
}
/* The end of a straight run of code: what the instructions of the copy that
   may follow read has to be in its place. */
static void lc_flush(LoopCode *c, uint64_t live) {
    for (int v = 0; v < c->l->n; v++) if (c->late[v].how != LATE_NO && (live & loop_bit(v))) lc_do(c, v);
}
static void lc_nothing_late(LoopCode *c) { memset(c->late, 0, sizeof(c->late)); }

/* The result of this instruction, in rax: a shifted whole number, or a value as R holds it. */
static void lc_set_int(LoopCode *c, uint64_t live, int w) {
    lc_settle(c, live, w);
    if (!(live & loop_bit(w))) return;
    if (c->home[w] >= 0) { x_mov(c->buf, loop_homes[c->home[w]], RAX); return; }
    x_shift(c->buf, X_SHR, RAX, 16);
    x_rr(c->buf, X_OR, 15, RAX);
    x_slot(c->buf, 0x89, RAX, c->l->reg[w]);
}
static void lc_set(LoopCode *c, uint64_t live, int w) {
    lc_settle(c, live, w);
    if (live & loop_bit(w)) x_slot(c->buf, 0x89, RAX, c->l->reg[w]);
}

/* rax (shifted) % or // the whole number v, into rax (shifted). */
static void lc_divide(LoopCode *c, int v, int quotient) {
    JITBuffer *b = c->buf;
    int d;
    if (lc_const(c, v, &d) && d >= 1) {
        int k = 0;
        while (((int64_t)1 << k) < d) k++;
        if (((int64_t)1 << k) == d) {   /* a power of two: the high bits or the low ones, also below zero */
            int64_t low = ((int64_t)d << 16) - 1;
            if (quotient) { x_shift(b, X_SAR, RAX, k); x_ri(b, X_AND, RAX, -65536); }
            else if (low == (int32_t)low) x_ri(b, X_AND, RAX, (int32_t)low);
            else { x_imm(b, RCX, low); x_rr(b, X_AND, RCX, RAX); }
            return;
        }
        x_shift(b, X_SAR, RAX, 16);
        uint64_t off = emit_reciprocal(b, d);
        if (quotient) { x_imm(b, RAX, (int64_t)(off / (uint64_t)d)); x_rr(b, X_SUB, RAX, RDX); x_mov(b, RAX, RDX); }
        else { emit_minus_multiple(b, d); x_mov(b, RAX, RCX); }
        x_shift(b, X_SHL, RAX, 16);
        return;
    }
    lc_int(c, RCX, v);
    x_shift(b, X_SAR, RCX, 16);
    x_rr(b, X_TEST, RCX, RCX);
    lc_fail(c, CC_E);                       /* by zero: the ordinary code raises */
    x_shift(b, X_SAR, RAX, 16);
    /* Two numbers below 2^32 divide faster, and need no rounding. */
    x_mov(b, RDX, RAX); x_rr(b, X_OR, RCX, RDX); x_shift(b, X_SHR, RDX, 32);
    X(b, "\x75\x06");                       /* jnz long */
    X(b, "\x31\xd2\xf7\xf1");               /* xor edx, edx; div ecx */
    uint32_t done = b->size; X(b, "\xeb\x00");   /* jmp done */
    X(b, "\x48\x99\x48\xf7\xf9");           /* long: cqo; idiv rcx */
    x_rr(b, X_TEST, RDX, RDX);
    uint32_t exact = b->size; X(b, "\x74\x00");  /* jz done */
    if (!quotient) x_mov(b, RAX, RDX);      /* the one that is not the result finds the sign */
    x_rr(b, X_XOR, RCX, quotient ? RDX : RAX);
    uint32_t down = b->size; X(b, "\x79\x00");   /* jns done: it was rounded down already */
    if (quotient) X(b, "\x48\xff\xc8");     /* dec rax */
    else x_rr(b, X_ADD, RCX, RDX);
    if (b->size < b->capacity) {
        b->code[done + 1] = (uint8_t)(b->size - (done + 2));
        b->code[exact + 1] = (uint8_t)(b->size - (exact + 2));
        b->code[down + 1] = (uint8_t)(b->size - (down + 2));
    }
    if (!quotient) { x_mov(b, RAX, RDX); x_shift(b, X_SHL, RAX, 16); return; }
    x_rr(b, 0x69, RAX, RAX); jit_emit_u32(b, 65536);   /* imul rax, rax, 65536 */
    lc_fail(c, CC_O);                       /* the lowest whole number // -1 */
}

/* The list v into rax and the index v2 into rcx, once both are known to be good. */
static void lc_item(LoopCode *c, int list, int index) {
    JITBuffer *b = c->buf;
    int k, s = lc_source(c, list);
    if (lc_const(c, index, &k)) x_imm(b, RCX, k);
    else { lc_int(c, RCX, index); x_shift(b, X_SAR, RCX, 16); }
    x_slot(b, 0x8b, RAX, c->l->reg[s]);
    if (!(c->checked & loop_bit(s))) {
        x_mov(b, RDX, RAX); x_shift(b, X_SHR, RDX, 48);
        X(b, "\x81\xfa\xfc\x7f\x00\x00");   /* cmp edx, 0x7ffc (list) */
        lc_fail(c, CC_NE);
    }
    x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
    X(b, "\x8b\x50\x24");                   /* mov edx, [rax + 36] (size) */
    x_rr(b, X_CMP, RDX, RCX);
    lc_fail(c, CC_AE);                      /* also below zero: from the end */
}

/* Goes to instruction i on condition cc. */
static void lc_go(LoopCode *c, int cc, int i) {
    if (i != c->l->head) {
        if (loop_inside(c->l, i)) lc_jump(c, cc, -1, i);
        else lc_jump(c, cc, lc_exit(c, LEAVE_TO, i, 0), 0);
        return;
    }
    /* Back to the start; another thread may be waiting to run. */
    uint32_t skip = c->buf->size;
    if (cc) { jit_emit_byte(c->buf, (uint8_t)((cc ^ 1) - 0x10)); jit_emit_byte(c->buf, 0); }   /* j!cc over it */
    emit_mov_rax_imm64(c->buf, (uintptr_t)&glow_vm->gil.waiters);
    X(c->buf, "\x83\x38\x00");              /* cmp dword [rax], 0 */
    lc_jump(c, CC_NE, lc_exit(c, LEAVE_POLL, i, 0), 0);
    lc_jump(c, CC_ALWAYS, -1, i);
    if (cc && c->buf->size < c->buf->capacity) c->buf->code[skip + 1] = (uint8_t)(c->buf->size - (skip + 2));
}

/* The conditional jump at i, true on condition cc. */
static void lc_branch(LoopCode *c, int cc, int i) {
    const Instruction *p = &c->l->bc->code[i];
    lc_go(c, p->op == OP_JUMP_IF_TRUE ? cc : cc ^ 1, p->arg);
    if (!loop_inside(c->l, i + 1)) lc_go(c, CC_ALWAYS, i + 1);
    lc_nothing_late(c);
}
/* What the copy itself reads after instruction i, which jumps. */
static uint64_t lc_live_inside(const LoopCode *c, int i) {
    int next[2];
    uint64_t live = 0;
    for (int k = loop_next(c->l, i, next); k-- > 0;) if (loop_inside(c->l, next[k])) live |= c->l->live[next[k]];
    return live;
}

/* The top 16 bits of a value of this kind. */
static uint32_t lc_tag(int kind) { return kind == LV_INT ? 0x7ff8 : kind == LV_BOOL ? 0x7ffa : kind == LV_LIST ? 0x7ffc : 0x7ffe; }

static int lc_condition(int op) {
    switch (op) {
        case OP_LT: case OP_LT_INT: return CC_L;
        case OP_GT: case OP_GT_INT: return CC_G;
        case OP_LTE: case OP_LTE_INT: return CC_LE;
        case OP_GTE: case OP_GTE_INT: return CC_GE;
        case OP_NEQ: return CC_NE;
        default: return CC_E;
    }
}

/* One instruction; returns how many it did (2: a comparison and its jump). */
static int lc_instruction(LoopCode *c, int i) {
    LoopPlan *l = c->l;
    JITBuffer *b = c->buf;
    const Instruction *p = &l->bc->code[i];
    LoopOp o;
    int v[3], k;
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
        case OP_MOVE: case OP_LOAD_VAR: case OP_STORE_VAR: case OP_STORE_LET: {
            LoopLate from = c->late[v[0]];
            int s = lc_source(c, v[0]);
            if (s == w) { lc_settle(c, live, -1); return 1; }
            if (from.how == LATE_CONST) { lc_settle(c, live, w); c->late[w] = from; return 1; }
            if (live & loop_bit(s)) { lc_settle(c, live, w); c->late[w] = (LoopLate){ LATE_COPY, s }; return 1; }
            if (l->kind[w] == LV_INT) { lc_int(c, RAX, s); lc_set_int(c, live, w); }
            else { lc_boxed(c, RAX, s); lc_set(c, live, w); }
            return 1;
        }
        case OP_ADD: case OP_SUB: case OP_ADD_INT: case OP_SUB_INT:
            lc_int(c, RAX, v[0]);
            lc_with(c, p->op == OP_ADD || p->op == OP_ADD_INT ? X_ADD : X_SUB, RAX, v[1]);
            lc_fail(c, CC_O);
            lc_set_int(c, live, w);
            return 1;
        case OP_MUL: case OP_MUL_INT:
            if (lc_const(c, v[0], &k)) { int t = v[0]; v[0] = v[1]; v[1] = t; }
            lc_int(c, RAX, v[0]);
            if (lc_const(c, v[1], &k)) { x_rr(b, 0x69, RAX, RAX); jit_emit_u32(b, (uint32_t)k); }   /* imul rax, rax, k */
            else {
                int s = lc_source(c, v[1]), from = RCX;
                x_shift(b, X_SAR, RAX, 16);
                if (c->home[s] >= 0) from = loop_homes[c->home[s]]; else lc_int(c, RCX, v[1]);
                jit_emit_byte(b, (uint8_t)(0x48 | from >> 3)); X(b, "\x0f\xaf"); jit_emit_byte(b, (uint8_t)(0xc0 | (from & 7)));   /* imul rax, from */
            }
            lc_fail(c, CC_O);
            lc_set_int(c, live, w);
            return 1;
        case OP_MOD: case OP_FLOORDIV:
            lc_int(c, RAX, v[0]);
            lc_divide(c, v[1], p->op == OP_FLOORDIV);
            lc_set_int(c, live, w);
            return 1;
        case OP_BITAND: case OP_BITOR: case OP_BITXOR:
            lc_int(c, RAX, v[0]);
            lc_with(c, p->op == OP_BITAND ? X_AND : p->op == OP_BITOR ? X_OR : X_XOR, RAX, v[1]);
            lc_set_int(c, live, w);
            return 1;
        case OP_SHL:
            k = p[-1].arg;
            lc_int(c, RAX, v[0]);
            x_shift(b, X_SHL, RAX, k);
            x_mov(b, RDX, RAX); x_shift(b, X_SAR, RDX, k);
            lc_with(c, X_CMP, RDX, v[0]);
            lc_fail(c, CC_NE);              /* bits were lost */
            lc_set_int(c, live, w);
            return 1;
        case OP_SHR:
            lc_int(c, RAX, v[0]);
            x_shift(b, X_SAR, RAX, p[-1].arg); x_ri(b, X_AND, RAX, -65536);
            lc_set_int(c, live, w);
            return 1;
        case OP_NEG:
            x_imm(b, RAX, 0);
            lc_with(c, X_SUB, RAX, v[0]);
            lc_fail(c, CC_O);
            lc_set_int(c, live, w);
            return 1;
        case OP_BITNOT:
            lc_int(c, RAX, v[0]);
            X(b, "\x48\xf7\xd0"); x_ri(b, X_AND, RAX, -65536);   /* not rax */
            lc_set_int(c, live, w);
            return 1;
        case OP_NOT:
            if (l->kind[v[0]] == LV_BOOL) { lc_boxed(c, RAX, v[0]); X(b, "\x48\x83\xf0\x01"); }   /* xor rax, 1 */
            else {
                lc_int(c, RAX, v[0]); x_rr(b, X_TEST, RAX, RAX);
                X(b, "\x0f\x94\xc0\x0f\xb6\xc0");                /* sete al; movzx eax, al */
                x_imm(b, RCX, (int64_t)value_bool(0)); x_rr(b, X_OR, RCX, RAX);
            }
            lc_set(c, live, w);
            return 1;
        case OP_JUMP_IF_FALSE: case OP_JUMP_IF_TRUE:
            lc_flush(c, lc_live_inside(c, i));
            if (l->kind[v[0]] == LV_BOOL) { lc_boxed(c, RAX, v[0]); X(b, "\xa8\x01"); }   /* test al, 1 */
            else { lc_int(c, RAX, v[0]); x_rr(b, X_TEST, RAX, RAX); }
            lc_branch(c, CC_NE, i);
            return 1;
        case OP_INDEX:
            lc_item(c, v[0], v[1]);
            X(b, "\x48\x8b\x50\x30\x48\x8b\x04\xca");   /* mov rdx, [rax + 48] (items); mov rax, [rdx + rcx*8] */
            if (l->kind[w] == LV_INT || l->kind[w] == LV_BOOL) {
                x_mov(b, RDX, RAX); x_shift(b, X_SHR, RDX, 48);
                X(b, "\x81\xfa"); jit_emit_u32(b, lc_tag(l->kind[w]));   /* cmp edx, tag */
                lc_fail(c, CC_NE);
            }
            if (l->kind[w] == LV_INT) { x_shift(b, X_SHL, RAX, 16); lc_set_int(c, live, w); }
            else lc_set(c, live, w);
            return 1;
        case OP_ITER_NEXT:
            x_slot(b, 0x8b, RAX, l->reg[lc_source(c, v[0])]);
            x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
            X(b, "\x48\x8b"); x_at(b, RCX, RAX, offsetof(Iterator, index));      /* mov rcx, [rax + index] */
            X(b, "\x48\x8b"); x_at(b, RDX, RAX, offsetof(Iterator, iterable));   /* mov rdx, [rax + iterable] */
            x_shift(b, X_SHL, RDX, 16); x_shift(b, X_SHR, RDX, 16);
            X(b, "\x3b\x4a\x24");                       /* cmp ecx, [rdx + 36] (size) */
            lc_go(c, CC_AE, p->arg);
            X(b, "\x48\x8b\x52\x30\x48\x8b\x14\xca");   /* mov rdx, [rdx + 48] (items); mov rdx, [rdx + rcx*8] */
            if (l->kind[w] == LV_INT || l->kind[w] == LV_BOOL) {
                x_mov(b, RCX, RDX); x_shift(b, X_SHR, RCX, 48);
                X(b, "\x81\xf9"); jit_emit_u32(b, lc_tag(l->kind[w]));   /* cmp ecx, tag */
                lc_fail(c, CC_NE);
            }
            X(b, "\x48\xff"); x_at(b, 0, RAX, offsetof(Iterator, index));       /* inc qword [rax + index] */
            x_mov(b, RAX, RDX);
            if (l->kind[w] == LV_INT) { x_shift(b, X_SHL, RAX, 16); lc_set_int(c, live, w); }
            else lc_set(c, live, w);
            return 1;
        case OP_STORE_INDEX: {
            lc_item(c, v[0], v[1]);
            /* The write barrier, as in emit_fast_store_index. It is for the
               collector, which does not look for numbers and bools. */
            if (l->kind[v[2]] != LV_INT && l->kind[v[2]] != LV_BOOL) {
            X(b, "\x80\x78"); jit_emit_byte(b, JIT_OFF_GENERATION); jit_emit_byte(b, 0);    /* cmp byte [rax + generation], 0 */
            uint32_t young = b->size; X(b, "\x74\x00");                                     /* je young */
            X(b, "\x80\x78"); jit_emit_byte(b, JIT_OFF_REMEMBERED); jit_emit_byte(b, 0);    /* cmp byte [rax + in_remembered_set], 0 */
            lc_fail(c, CC_E);
            X(b, "\x48\x63\x50"); jit_emit_byte(b, JIT_OFF_DIRTY_FROM);                     /* movsxd rdx, dword [rax + dirty_from] */
            x_rr(b, X_CMP, RDX, RCX);
            lc_fail(c, CC_L);
            if (b->size < b->capacity) b->code[young + 1] = (uint8_t)(b->size - (young + 2));
            }
            X(b, "\x48\x8b\x50\x30");                                                       /* mov rdx, [rax + 48] (items) */
            lc_boxed(c, RAX, v[2]);
            X(b, "\x48\x89\x04\xca");                                                       /* mov [rdx + rcx*8], rax */
            lc_settle(c, live, -1);
            return 1;
        }
        default: {   /* a comparison */
            int cc = lc_condition(p->op), j = i + 1;
            const Instruction *q = &l->bc->code[j];
            int fused = loop_inside(l, j) && !l->targets[j] && (q->op == OP_JUMP_IF_FALSE || q->op == OP_JUMP_IF_TRUE) &&
                        q->r0 == p->r0 && l->run[j - l->head] == LR_FAST && !(loop_live_after(l, j) & loop_bit(w));
            if (fused) lc_flush(c, lc_live_inside(c, j));
            int s = lc_source(c, v[0]), left = RAX;
            if (l->kind[v[0]] == LV_BOOL) { lc_boxed(c, RAX, v[0]); lc_boxed(c, RCX, v[1]); x_rr(b, X_CMP, RCX, RAX); }
            else {
            if (c->late[v[0]].how != LATE_CONST && c->home[s] >= 0) left = loop_homes[c->home[s]];
            else lc_int(c, RAX, v[0]);
            lc_with(c, X_CMP, left, v[1]);
            }
            if (fused) { lc_branch(c, cc, j); return 2; }
            jit_emit_byte(b, 0x0f); jit_emit_byte(b, (uint8_t)(cc + 0x10)); X(b, "\xc0\x0f\xb6\xc0");   /* setcc al; movzx eax, al */
            x_imm(b, RCX, (int64_t)value_bool(0)); x_rr(b, X_OR, RCX, RAX);
            lc_set(c, live, w);
            return 1;
        }
    }
}

/* The code that leaves the copy: writes back what the program still reads. */
static void lc_leave(LoopCode *c, const LoopExit *e, int pins, uint32_t entry, unsigned int *misses, X86Jump *jumps, int *njumps) {
    LoopPlan *l = c->l;
    memcpy(c->late, e->late, sizeof(LoopLate) * (size_t)l->n);
    for (int v = 0; v < l->n; v++) {
        if (!(l->live[e->i] & l->written & loop_bit(v))) continue;
        if (c->late[v].how == LATE_NO && (l->kind[v] != LV_INT || c->home[v] < 0)) continue;
        lc_boxed(c, RAX, v);
        x_slot(c->buf, 0x89, RAX, l->reg[v]);
    }
    if (pins) emit_pins(c->buf);
    if (e->miss) { emit_mov_rax_imm64(c->buf, (uintptr_t)misses); X(c->buf, "\xff\x00"); }   /* inc dword [rax] */
    if (e->how == LEAVE_POLL) { emit_mov_rax_imm64(c->buf, (uintptr_t)glow_gil_yield); emit_call_rax(c->buf); }
    jit_emit_byte(c->buf, 0xe9);
    if (e->how == LEAVE_POLL) { jit_emit_u32(c->buf, entry - (c->buf->size + 4)); return; }
    int to = l->from ? l->from[e->i] : e->i;
    jumps[*njumps].instr_idx = e->how == LEAVE_AT ? X86_PAST_LOOP(to) : to;
    jumps[(*njumps)++].patch_pos = c->buf->size;
    jit_emit_u32(c->buf, 0);
}

/* Before the ordinary code of instruction head, when a loop starts there that
   gets a copy: the copy. */
static void emit_loop_copy(JITBuffer *b, const Bytecode *bc, Bytecode *owner, JitLoops *loops, const unsigned char *targets, int at_head, X86Jump *jumps, int *njumps) {
    LoopPlan l;
    if (!loops->end || !loops->end[at_head]) return;
    size_t room = LOOP_COPY_ROOM((size_t)(loops->end[at_head] - at_head + 1));
    if (!loop_plan(&l, bc, targets, at_head, loops->end[at_head], 1) && !loop_plan(&l, bc, targets, at_head, loops->end[at_head], 0)) return;
    int head = l.head;
    size_t n = (size_t)(l.end - head + 1);
    bc = l.bc; targets = l.targets;
    LoopCode c = { .buf = b, .l = &l };
    if (!owner->loop_misses) owner->loop_misses = calloc((size_t)owner->count, sizeof(unsigned int));
    c.exits = malloc(sizeof(LoopExit) * (n * 3 + 1));
    c.patches = malloc(sizeof(LoopPatch) * (n * 8 + LOOP_VARS * 4 + LOOP_CALLS + 1));
    c.labels = calloc(n, sizeof(uint32_t));
    if (!owner->loop_misses || !c.exits || !c.patches || !c.labels) goto done;
    loop_assign(&l, LOOP_HOMES, c.home);
    int pins = 0;
    for (int v = 0; v < l.n; v++) if (c.home[v] >= LOOP_FREE_HOMES) pins = 1;

    /* The way in: is every variable what the copy needs? */
    uint32_t entry = b->size, filled = loops->fill_at[at_head];
    int first_jump = *njumps;
    if (!loops->fill_at[at_head]) loops->fill_at[at_head] = entry;
    emit_mov_rax_imm64(b, (uintptr_t)&owner->loop_misses[at_head]);
    X(b, "\x83\x38"); jit_emit_byte(b, LOOP_MAX_MISSES);   /* cmp dword [rax], LOOP_MAX_MISSES */
    lc_jump(&c, CC_AE, NO_COPY, 0);
    for (int k = 0; k < l.ncalls; k++) {   /* is the function still the one written in? */
        emit_mov_rax_imm64(b, (uintptr_t)&l.callee[k]->body);
        emit_mov_rcx_imm64(b, (uintptr_t)l.body[k]);
        X(b, "\x48\x39\x08");              /* cmp [rax], rcx */
        lc_jump(&c, CC_NE, NO_COPY, 0);
    }
    for (int v = 0; v < l.n; v++) {
        if (!(l.live[head] & loop_bit(v)) || l.kind[v] == LV_ANY) continue;
        x_slot(b, 0x8b, RAX, l.reg[v]);
        x_shift(b, X_SHR, RAX, 48);
        jit_emit_byte(b, 0x3d); jit_emit_u32(b, lc_tag(l.kind[v]));   /* cmp eax, tag */
        lc_jump(&c, CC_NE, NO_COPY, 0);
        if (l.kind[v] == LV_ITER) {
            x_slot(b, 0x8b, RAX, l.reg[v]);
            x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
            lc_jump(&c, CC_E, NO_COPY, 0);      /* an object that is none */
            X(b, "\x80\xb8"); jit_emit_u32(b, offsetof(GCObject, type)); jit_emit_byte(b, OBJ_ITERATOR);   /* cmp byte [rax + type], OBJ_ITERATOR */
            lc_jump(&c, CC_NE, NO_COPY, 0);
            X(b, "\x48\x8b"); x_at(b, RAX, RAX, offsetof(Iterator, iterable));                            /* mov rax, [rax + iterable] */
            x_shift(b, X_SHR, RAX, 48);
            jit_emit_byte(b, 0x3d); jit_emit_u32(b, lc_tag(LV_LIST));
            lc_jump(&c, CC_NE, NO_COPY, 0);
        }
        if (l.kind[v] == LV_LIST && !(l.written & loop_bit(v))) c.checked |= loop_bit(v);
    }
    for (int v = 0; v < l.n; v++) {
        if (!(l.live[head] & loop_bit(v)) || l.kind[v] != LV_INT || c.home[v] < 0) continue;
        x_slot(b, 0x8b, loop_homes[c.home[v]], l.reg[v]);
        x_shift(b, X_SHL, loop_homes[c.home[v]], 16);
    }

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
        int op = bc->code[i].op, jumped = loop_jumps(&bc->code[i]) || op == OP_JUMP_IF_FALSE || op == OP_JUMP_IF_TRUE;
        int did = lc_instruction(&c, i);
        i += did;
        if (!jumped && did == 1 && targets[i]) { lc_flush(&c, l.live[i]); lc_nothing_late(&c); }   /* others jump to the next one */
    }
    int made = c.nexits;
    uint32_t *at = malloc(sizeof(uint32_t) * (size_t)(made + 1));
    for (int k = 0; at && k < made; k++) { at[k] = b->size; lc_leave(&c, &c.exits[k], pins, entry, &owner->loop_misses[at_head], jumps, njumps); }
    for (int k = 0; at && k < c.npatches; k++) {
        LoopPatch *q = &c.patches[k];
        uint32_t to = q->exit == NO_COPY ? b->size : q->exit >= 0 ? at[q->exit] : c.labels[q->label - head], rel = to - (q->pos + 4);
        if (q->pos + 4 <= b->capacity) memcpy(b->code + q->pos, &rel, 4);
    }
    if (!at || b->size - entry > room) { b->size = entry; loops->fill_at[at_head] = filled; *njumps = first_jump; }   /* no copy, then */
    free(at);
done:
    free(c.exits); free(c.patches); free(c.labels);
    loop_free(&l);
}
