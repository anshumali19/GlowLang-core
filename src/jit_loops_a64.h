/* The ARM64 code of the loop copies that jit_loops.h plans (included by
   jit.c).

   As on x86-64, a whole number in a CPU register is shifted left by 16, so
   that sums overflow the register exactly when they leave the 48-bit range,
   and comparisons need no change. x0, x1, x2, x9, x16 and x17 are for
   calculations, x15 holds the address of the count of waiting threads, x30 is
   0 once the copy has done a round, and x19 is R, as in the rest of the
   compiled code. The ordinary code keeps nothing in the other registers, so
   nothing needs restoring. */

static const int loop_homes[] = { 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14 };

static void lc_mov(JITBuffer *b, int to, int from) { if (to != from) a64_emit(b, a64_mov_reg(to, from)); }
static void lc_imm(JITBuffer *b, int reg, int64_t v) { a64_mov_imm(b, reg, (uint64_t)v); }
static void a64_slot(JITBuffer *b, int store, int reg, int r) {   /* costs x17, and x16 for a far global */
    if (r < LOOP_REGS) { if (store) a64_store_reg(b, reg, r); else a64_load_reg(b, reg, r); return; }
    uint32_t off = (uint32_t)(r - LOOP_REGS) * 8;
    a64_mov_imm(b, 17, (uintptr_t)&glow_vm->globals.values);
    a64_emit(b, a64_ldr(17, 17, 0));
    if (off < 32768) { a64_emit(b, store ? a64_str(reg, 17, off) : a64_ldr(reg, 17, off)); return; }
    a64_mov_imm(b, 16, off);
    a64_emit(b, store ? a64_str_reg(reg, 17, 16) : a64_ldr_reg(reg, 17, 16));
}
static void lc_load(JITBuffer *b, int to, int r) { a64_slot(b, 0, to, r); }
static void lc_store(JITBuffer *b, int from, int r) { a64_slot(b, 1, from, r); }
static void lc_word(JITBuffer *b, int to, const void *at) { a64_mov_imm(b, to, (uintptr_t)at); a64_emit(b, a64_ldr(to, to, 0)); }
static void lc_half(JITBuffer *b, int to, const void *at) { a64_mov_imm(b, to, (uintptr_t)at); a64_emit(b, a64_ldr_w(to, to, 0)); }
static void lc_box(JITBuffer *b, int m) { a64_emit(b, a64_lsr_imm(m, m, 16)); a64_emit(b, a64_movk(m, 0x7FF8, 3)); }
static void lc_unbox(JITBuffer *b, int m) { a64_emit(b, a64_lsl_imm(m, m, 16)); }

static uint32_t lc_hop(JITBuffer *b, int cc) { return cc == CC_ALWAYS ? a64_b_fwd(b) : a64_bcond_fwd(b, cc); }
static int lc_patch(JITBuffer *b, uint32_t at, uint32_t to) {
    return at + 4 <= b->size && a64_patch_branch((uint32_t *)(b->code + at), at, to);
}

/* The register that has the whole number v, shifted: its own, or m. */
static int lc_in(LoopCode *c, int m, int v) {
    int s = lc_source(c, v);
    if (c->late[v].how != LATE_CONST && c->home[s] >= 0) return c->home[s];
    lc_int(c, m, v);
    return m;
}

/* to = the shifted whole number v plus or minus v2, with the flags. */
static void lc_sum(LoopCode *c, int to, int minus, int v, int v2) {
    int k, a = lc_in(c, 0, v);
    if (lc_const(c, v2, &k) && k > -256 && k < 256) {
        if (k < 0) { k = -k; minus = !minus; }
        a64_emit(c->buf, minus ? a64_subs_imm12(to, a, (uint32_t)k << 4) : a64_adds_imm12(to, a, (uint32_t)k << 4));
        return;
    }
    int d = lc_in(c, 1, v2);
    a64_emit(c->buf, minus ? a64_subs(to, a, d) : a64_adds(to, a, d));
}

/* The flags for the kind of the value in m, without its low bits: EQ when it is that one. */
static void lc_is(JITBuffer *b, int m, int kind) {
    a64_emit(b, a64_lsr_imm(9, m, 48));
    a64_emit(b, a64_movz_w(16, (uint16_t)lc_tag(kind)));
    a64_emit(b, a64_cmp(9, 16));
}

/* ---- Floating-point registers: d8 to d15 would need restoring ---- */

static const int loop_float_homes[] = { 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };

static void lc_float(JITBuffer *b, int to, int from) { if (to != from) a64_emit(b, a64_fmov(to, from)); }
static void lc_float_bits(JITBuffer *b, int to, int from) { a64_emit(b, a64_fmov_d_x(to, from)); }
static void lc_bits(JITBuffer *b, int to, int from) { a64_emit(b, a64_fmov_x_d(to, from)); }
static void lc_float_int(JITBuffer *b, int to, int from) { a64_emit(b, a64_scvtf_fixed(to, from, 16)); }
/* fcvtzs, fcvtms, fcvtps or fcvtas: m = from as a whole number, how a LoopWhole. */
static uint32_t a64_fcvt_whole(int m, int from, int how) {
    static const uint32_t ops[] = { 0x9E780000u, 0x9E700000u, 0x9E680000u, 0x9E640000u };
    return ops[how] | (uint32_t)from << 5 | (uint32_t)m;
}
static int lc_inexact(JITBuffer *b, int from) {   /* costs d2 */
    a64_emit(b, a64_fcvtzs(16, from)); a64_emit(b, a64_scvtf(2, 16)); a64_emit(b, a64_fcmp(2, from));
    return A64_NE;
}
static int lc_exponent(JITBuffer *b, int from, int least) {
    a64_emit(b, a64_fmov_x_d(9, from)); a64_emit(b, a64_ubfx(9, 9, 52, 11)); a64_emit(b, a64_cmp_imm(9, (uint32_t)least));
    return A64_HS;
}
static void lc_float_box(JITBuffer *b, int m, int from, int given) {
    uint32_t is = 0;
    if (given) {
        a64_emit(b, a64_lsr_imm(16, m, 48));
        a64_emit(b, a64_eor_ones(16, 16, 3, 12));   /* 0x7ff8 */
        is = a64_here(b);
        a64_emit(b, a64_cbnz(16, 0));
    }
    /* Shifted, so that it stops at the ends of the 48 bits and is not equal beyond them. */
    a64_emit(b, a64_fcvtzs_fixed(16, from, 16)); a64_emit(b, a64_asr_imm(16, 16, 16));
    a64_emit(b, a64_scvtf(2, 16)); a64_emit(b, a64_fcmp(2, from));
    a64_emit(b, a64_fmov_x_d(m, from));
    a64_emit(b, a64_movk(16, 0x7FF8, 3));
    a64_emit(b, a64_csel(m, 16, m, A64_EQ));
    if (given) a64_link_here(b, is);
}
static void lc_float_load(LoopCode *c, int to) {
    JITBuffer *b = c->buf;
    lc_is(b, 0, LV_INT);
    uint32_t other = a64_bcond_fwd(b, A64_NE);
    a64_emit(b, a64_lsl_imm(16, 0, 16)); lc_float_int(b, to, 16);
    uint32_t done = a64_b_fwd(b);
    a64_link_here(b, other);
    a64_emit(b, a64_and_ones(9, 9, 3, 13)); a64_emit(b, a64_cmp(9, 16));   /* IS_FLOAT_BITS */
    lc_fail(c, A64_EQ);
    lc_float_bits(b, to, 0);
    a64_link_here(b, done);
}
static void lc_float_op(JITBuffer *b, int op, int a, int d) {
    a64_emit(b, op == OP_MATH_SQRT ? a64_fsqrt(0, d) : op == OP_DIV ? a64_fdiv(0, a, d) : op == OP_ADD || op == OP_ADD_INT ? a64_fadd(0, a, d) : op == OP_SUB || op == OP_SUB_INT || op == OP_NEG ? a64_fsub(0, a, d) : a64_fmul(0, a, d));
}

/* x0 = v % or // v2, shifted. */
static void lc_divide(LoopCode *c, int v, int v2, int quotient) {
    JITBuffer *b = c->buf;
    int d, k = 0, constant = lc_const(c, v2, &d) && d >= 1, a = lc_in(c, 0, v);
    if (constant) {
        while (((int64_t)1 << k) < d) k++;
        if (((int64_t)1 << k) == d) {   /* a power of two: the high bits or the low ones, also below zero */
            if (quotient) { a64_emit(b, a64_asr_imm(0, a, k)); a64_emit(b, a64_and_ones(0, 0, 16, 48)); }
            else a64_emit(b, a64_and_ones(0, a, 0, 16 + k));
            return;
        }
    }
    int by = lc_in(c, 1, v2);
    if (!constant) {
        a64_emit(b, a64_cmp_imm(by, 0));
        lc_fail(c, A64_EQ);                       /* by zero: the ordinary code raises */
    }
    a64_emit(b, a64_sdiv(2, a, by));              /* both are shifted: this is the whole number itself */
    a64_emit(b, a64_msub(9, 2, by, a));           /* the rest, shifted */
    a64_emit(b, a64_eor(16, 9, by));
    a64_emit(b, a64_cmp_imm(9, 0));
    a64_emit(b, a64_ccmp_imm(16, 0, 0, A64_NE));   /* LT: there is a rest, and its sign is not the divisor's */
    if (!quotient) {
        a64_emit(b, a64_add(16, 9, by));
        a64_emit(b, a64_csel(0, 16, 9, A64_LT));
        return;
    }
    a64_emit(b, a64_cset(9, A64_LT));
    a64_emit(b, a64_sub(2, 2, 9));
    a64_emit(b, a64_lsl_imm(0, 2, 16));
    if (constant) return;
    a64_emit(b, a64_cmp_asr(2, 0, 16));
    lc_fail(c, A64_NE);                           /* the lowest whole number // -1 */
}

/* The text v without its tag, once it is known to be in one piece. */
static void lc_flat(LoopCode *c, int m, int v) {
    JITBuffer *b = c->buf;
    lc_boxed(c, m, v);
    a64_emit(b, a64_ubfx(m, m, 0, 48));
    if (lc_char(c, v) || c->late[v].how == LATE_VALUE) return;
    a64_emit(b, a64_cmp_imm(m, 0));
    lc_fail(c, A64_EQ);
    a64_emit(b, a64_ldrb(9, m, offsetof(GCObject, type)));
    a64_emit(b, a64_cmp_imm(9, OBJ_STRING));
    lc_fail(c, A64_NE);
}
/* The flags for whether the text in x0, without its tag, is ASCII; its size in x2. */
static void a64_ascii(JITBuffer *b) {
    a64_emit(b, a64_ldr_w(2, 0, offsetof(GCString, size)));
    a64_emit(b, a64_ldr_w(9, 0, offsetof(GCString, nchars1)));
    a64_emit(b, a64_add_imm(16, 2, 1));
    a64_emit(b, a64_cmp(9, 16));
}
/* The list or text in x0, without its tag, and its size in x2. */
static void lc_list(LoopCode *c, int list) {
    JITBuffer *b = c->buf;
    int s = lc_source(c, list);
    if (c->l->kind[list] == LV_TEXT) {
        int checked = (c->checked & loop_bit(s)) != 0;
        if (checked) { lc_load(b, 0, c->l->reg[s]); a64_emit(b, a64_ubfx(0, 0, 0, 48)); a64_emit(b, a64_ldr_w(2, 0, offsetof(GCString, size))); }
        else { lc_flat(c, 0, list); a64_ascii(b); lc_fail(c, A64_NE); }
        return;
    }
    lc_load(b, 0, c->l->reg[s]);
    if (!(c->checked & loop_bit(s))) { lc_is(b, 0, LV_LIST); lc_fail(c, A64_NE); }
    a64_emit(b, a64_ubfx(0, 0, 0, 48));
    a64_emit(b, a64_ldr_w(2, 0, offsetof(List, size)));
}

static void lc_add_size(JITBuffer *b) { a64_emit(b, a64_add(1, 1, 2)); }
static int lc_outside(JITBuffer *b) { a64_emit(b, a64_cmp(1, 2)); return A64_HS; }

/* The list or text v into x0 and the index v2 into x1, once both are known to be good. */
static void lc_item(LoopCode *c, int list, int index) {
    JITBuffer *b = c->buf;
    int k;
    if (lc_const(c, index, &k)) lc_imm(b, 1, k);
    else a64_emit(b, a64_asr_imm(1, lc_in(c, 1, index), 16));
    lc_list(c, list);
    lc_aside(c, lc_outside(b), -1, 0);
}

static void lc_at(JITBuffer *b, int store, int m, int base, int offset) { a64_emit(b, store ? a64_str(m, base, (uint32_t)offset) : a64_ldr(m, base, (uint32_t)offset)); }
static int lc_null(JITBuffer *b, int m) { a64_emit(b, a64_cmp_imm(m, 0)); return A64_EQ; }
static void lc_count(JITBuffer *b, int store, int m, int r) {
    lc_load(b, 0, r); a64_emit(b, a64_ubfx(0, 0, 0, 48));
    a64_emit(b, store ? a64_str(m, 0, offsetof(Counter, next)) : a64_ldr(m, 0, offsetof(Counter, next)));
}

/* The object in x0; returns the variable that has it. */
static int a64_object(LoopCode *c, int object, int type) {
    JITBuffer *b = c->buf;
    int s = lc_source(c, object), known = type == OBJ_INSTANCE && (c->checked & loop_bit(s));
    lc_load(b, 0, c->l->reg[s]);
    if (!known) { lc_is(b, 0, LV_OBJECT); lc_fail(c, A64_NE); }
    a64_emit(b, a64_ubfx(0, 0, 0, 48));
    if (!known) {
        a64_emit(b, a64_cmp_imm(0, 0));
        lc_fail(c, A64_EQ);
        a64_emit(b, a64_ldrb(9, 0, offsetof(GCObject, type)));
        a64_emit(b, a64_cmp_imm(9, type));
        lc_fail(c, A64_NE);
    }
    return s;
}
static void lc_class(LoopCode *c, int object, intptr_t number) {
    a64_object(c, object, OBJ_INSTANCE);
    a64_emit(c->buf, a64_ldr(9, 0, offsetof(Instance, klass)));
    a64_emit(c->buf, a64_ldr(9, 9, offsetof(Class, id)));
    lc_imm(c->buf, 1, number);
    a64_emit(c->buf, a64_cmp(9, 1));
    lc_fail(c, A64_NE);
}
static void lc_function(LoopCode *c, int v, const Instruction *p) {
    JITBuffer *b = c->buf;
    a64_object(c, v, p->r2 ? OBJ_BOUND_METHOD : OBJ_CLOSURE);
    a64_emit(b, a64_ldr(9, 0, p->r2 ? offsetof(BoundMethod, method) : offsetof(Closure, body)));
    lc_imm(b, 1, p->ptr);
    a64_emit(b, a64_cmp(9, 1));
    lc_fail(c, A64_NE);
    if (!p->r2) return;
    a64_emit(b, a64_ldr(9, 0, offsetof(BoundMethod, instance)));   /* not a method of an object */
    lc_imm(b, 1, (int64_t)value_none());
    a64_emit(b, a64_cmp(9, 1));
    lc_fail(c, A64_NE);
}
static void lc_field(LoopCode *c, int object, const Instruction *p) {
    JITBuffer *b = c->buf;
    int s = a64_object(c, object, OBJ_INSTANCE), at = (int)(p->cache[0].val - 1);
    a64_emit(b, a64_ldr(2, 0, offsetof(Instance, properties)));
    if (!lc_field_checked(c, s, p)) {
        a64_emit(b, a64_ldr_w(9, 2, offsetof(Dict, capacity)));
        a64_emit(b, a64_cmp_imm(9, (uint32_t)at));
        lc_fail(c, A64_LE);
        a64_emit(b, a64_ldr(9, 2, offsetof(Dict, keys)));
        a64_emit(b, a64_ldr(9, 9, (uint32_t)at * 8));
        lc_imm(b, 1, (int64_t)make_value(VAL_STRING, (uintptr_t)p->cache[0].key));
        a64_emit(b, a64_cmp(9, 1));
        lc_fail(c, A64_NE);
    }
    a64_emit(b, a64_ldr(2, 2, offsetof(Dict, values)));
}

/* The value in x0, of a list or an object, becomes w, once it is of its kind. */
static void lc_take(LoopCode *c, uint64_t live, int w) {
    int kind = c->l->kind[w];
    if (kind == LV_INT || kind == LV_BOOL || kind == LV_TEXT) { lc_is(c->buf, 0, kind); lc_fail(c, A64_NE); }
    if (kind == LV_INT) { lc_unbox(c->buf, 0); lc_set_int(c, live, w); }
    else if (kind == LV_NUM) { lc_float_load(c, 0); lc_set_number(c, live, w); }
    else lc_set(c, live, w);
}

/* Back to the start on condition cc; another thread may be waiting to run. */
static void lc_round(LoopCode *c, int cc) {
    uint32_t skip = cc == CC_ALWAYS ? 0 : a64_bcond_fwd(c->buf, cc ^ 1);
    a64_emit(c->buf, a64_ldr_w(30, 15, 0));
    a64_emit(c->buf, a64_cmp_imm(30, 0));
    lc_jump(c, A64_NE, lc_exit(c, LEAVE_POLL, c->l->head, 0), 0);
    lc_jump(c, CC_ALWAYS, -1, c->l->head);
    if (cc != CC_ALWAYS) a64_link_here(c->buf, skip);
}

static int lc_condition(int op) {
    switch (op) {
        case OP_LT: case OP_LT_INT: return A64_LT;
        case OP_GT: case OP_GT_INT: return A64_GT;
        case OP_LTE: case OP_LTE_INT: return A64_LE;
        case OP_GTE: case OP_GTE_INT: return A64_GE;
        case OP_NEQ: return A64_NE;
        default: return A64_EQ;
    }
}

/* The flags for whether v is true; returns the condition. */
static int lc_truth(LoopCode *c, int v) {
    if (c->l->kind[v] == LV_BOOL) { lc_boxed(c, 0, v); a64_emit(c->buf, a64_tst_ones(0, 0, 1)); }
    else a64_emit(c->buf, a64_cmp_imm(lc_in(c, 0, v), 0));
    return A64_NE;
}

/* shortcut: longer texts are only told apart by their length and first byte,
   and only single characters are put in order; the ordinary code does the rest. */
static void lc_compare_texts(LoopCode *c, int op, const int *v) {
    JITBuffer *b = c->buf;
    int equal = op == OP_EQ || op == OP_NEQ, chars = lc_char(c, v[0]) && lc_char(c, v[1]);
    if (equal && chars) { lc_boxed(c, 0, v[0]); lc_boxed(c, 1, v[1]); a64_emit(b, a64_cmp(0, 1)); return; }
    lc_flat(c, 0, v[0]); lc_flat(c, 1, v[1]);
    a64_emit(b, a64_cmp(0, 1));
    uint32_t same = a64_bcond_fwd(b, A64_EQ), length = 0, empty = 0;
    if (!chars) {
        a64_emit(b, a64_ldr_w(2, 0, offsetof(GCString, size)));
        a64_emit(b, a64_ldr_w(9, 1, offsetof(GCString, size)));
        if (equal) {
            a64_emit(b, a64_cmp(2, 9));
            length = a64_bcond_fwd(b, A64_NE);
            a64_emit(b, a64_cmp_imm(2, 0));
            empty = a64_bcond_fwd(b, A64_EQ);
        } else {
            a64_emit(b, a64_cmp_imm(2, 1)); lc_fail(c, A64_NE);
            a64_emit(b, a64_cmp_imm(9, 1)); lc_fail(c, A64_NE);
        }
    }
    a64_emit(b, a64_ldrb(0, 0, offsetof(GCString, chars)));
    a64_emit(b, a64_ldrb(16, 1, offsetof(GCString, chars)));
    a64_emit(b, a64_cmp(0, 16));
    if (!chars && equal) {
        uint32_t differ = a64_bcond_fwd(b, A64_NE);
        a64_emit(b, a64_cmp_imm(2, 1));
        lc_fail(c, A64_NE);
        a64_link_here(b, differ); a64_link_here(b, length); a64_link_here(b, empty);
    }
    a64_link_here(b, same);
}

/* The flags for v[0] compared with v[1]; returns the condition for op. */
static int lc_compare(LoopCode *c, int op, const int *v) {
    if (c->l->kind[v[0]] == LV_BOOL || c->l->kind[v[1]] == LV_NONE) { lc_boxed(c, 0, v[0]); lc_boxed(c, 1, v[1]); a64_emit(c->buf, a64_cmp(0, 1)); }
    else if (c->l->kind[v[0]] == LV_TEXT) lc_compare_texts(c, op, v);
    else if (c->l->kind[v[0]] == LV_NUM || c->l->kind[v[1]] == LV_NUM) {
        int a = lc_number(c, 0, v[0]);
        a64_emit(c->buf, a64_fcmp(a, lc_number(c, 1, v[1])));
        lc_fail(c, A64_VS);                       /* not a number */
    }
    else lc_sum(c, A64_XZR, 1, v[0], v[1]);
    return lc_condition(op);
}

/* The bool cc, as R holds it, into x0. */
static void lc_bool(JITBuffer *b, int cc) {
    a64_emit(b, a64_cset(0, cc));
    a64_emit(b, a64_movk(0, (uint16_t)lc_tag(LV_BOOL), 3));
}

/* How far v shifts: a constant, or -1 when it is in x2. */
static int lc_shift(LoopCode *c, int v) {
    int k;
    if (lc_const(c, v, &k) && loop_shift(k)) return k;
    a64_emit(c->buf, a64_asr_imm(2, lc_in(c, 2, v), 16));
    a64_emit(c->buf, a64_cmp_imm(2, 46));
    lc_fail(c, A64_HI);                           /* also below zero */
    return -1;
}

static void lc_fail_minus_zero(LoopCode *c) {
    lc_imm(c->buf, 9, INT64_MIN); a64_emit(c->buf, a64_subs(A64_XZR, 0, 9));
    lc_fail(c, A64_EQ);
}

/* The shared character with code x1, below 128, into x0. */
static void a64_char(LoopCode *c) {
    lc_imm(c->buf, 0, (int64_t)(uintptr_t)lc_chars());
    a64_emit(c->buf, a64_ldr_elem(0, 0, 1));
    a64_emit(c->buf, a64_cmp_imm(0, 0));
    lc_fail(c, A64_EQ);                       /* a zero byte is no shared character */
}

/* The instruction p that reads the variables v and writes w. */
static void lc_calculate(LoopCode *c, const Instruction *p, int *v, int w, uint64_t live) {
    LoopPlan *l = c->l;
    JITBuffer *b = c->buf;
    int k, a, d;
    switch (p->op) {
        case OP_ADD: case OP_SUB: case OP_ADD_INT: case OP_SUB_INT:
            if (l->kind[v[0]] == LV_TEXT) { lc_join(c, v[0], v[1]); lc_set(c, live, w); return; }
            lc_sum(c, 0, p->op == OP_SUB || p->op == OP_SUB_INT, v[0], v[1]);
            lc_fail(c, A64_VS);
            lc_set_int(c, live, w);
            return;
        case OP_MUL: case OP_MUL_INT:
            if (lc_const(c, v[0], &k)) { int t = v[0]; v[0] = v[1]; v[1] = t; }
            a = lc_in(c, 0, v[0]);
            if (lc_const(c, v[1], &k)) lc_imm(b, 1, k);
            else a64_emit(b, a64_asr_imm(1, lc_in(c, 1, v[1]), 16));
            a64_emit(b, a64_smulh(2, a, 1));
            a64_emit(b, a64_mul(0, a, 1));
            a64_emit(b, a64_cmp_asr(2, 0, 63));
            lc_fail(c, A64_NE);
            lc_set_int(c, live, w);
            return;
        case OP_MOD: case OP_FLOORDIV:
            lc_divide(c, v[0], v[1], p->op == OP_FLOORDIV);
            lc_set_int(c, live, w);
            return;
        case OP_BITAND: case OP_BITOR: case OP_BITXOR:
            a = lc_in(c, 0, v[0]); d = lc_in(c, 1, v[1]);
            a64_emit(b, p->op == OP_BITAND ? a64_and(0, a, d) : p->op == OP_BITOR ? a64_orr(0, a, d) : a64_eor(0, a, d));
            lc_set_int(c, live, w);
            return;
        case OP_SHL:
            k = lc_shift(c, v[1]);
            a = lc_in(c, 1, v[0]);
            if (k < 0) { a64_emit(b, a64_lslv(0, a, 2)); a64_emit(b, a64_asrv(9, 0, 2)); a64_emit(b, a64_cmp(a, 9)); }
            else { a64_emit(b, a64_lsl_imm(0, a, k)); a64_emit(b, a64_cmp_asr(a, 0, k)); }
            lc_fail(c, A64_NE);                   /* bits were lost */
            lc_set_int(c, live, w);
            return;
        case OP_SHR:
            k = lc_shift(c, v[1]);
            a = lc_in(c, 0, v[0]);
            a64_emit(b, k < 0 ? a64_asrv(0, a, 2) : a64_asr_imm(0, a, k));
            a64_emit(b, a64_and_ones(0, 0, 16, 48));
            lc_set_int(c, live, w);
            return;
        case OP_NEG:
            a64_emit(b, a64_subs(0, A64_XZR, lc_in(c, 0, v[0])));
            lc_fail(c, A64_VS);
            lc_set_int(c, live, w);
            return;
        case OP_BITNOT:
            a64_emit(b, a64_eor_ones(0, lc_in(c, 0, v[0]), 16, 48));
            lc_set_int(c, live, w);
            return;
        case OP_WHOLE:
            if (l->kind[v[0]] == LV_NUM) {
                int from = lc_number(c, 0, v[0]);
                a64_emit(b, a64_fcvt_whole(2, from, p->arg));
                a64_emit(b, a64_fcmp(from, from));
                lc_fail(c, A64_VS);                   /* not a number */
                a64_emit(b, a64_lsl_imm(0, 2, 16));
                a64_emit(b, a64_cmp_asr(2, 0, 16));
                lc_fail(c, A64_NE);                   /* too large or infinite */
            } else lc_int(c, 0, v[0]);
            lc_set_int(c, live, w);
            return;
        case OP_ORD:
            lc_flat(c, 0, v[0]);
            if (!lc_char(c, v[0])) {
                a64_emit(b, a64_ldr_w(9, 0, offsetof(GCString, size)));
                a64_emit(b, a64_cmp_imm(9, 0));
                lc_fail(c, A64_EQ);
            }
            a64_emit(b, a64_ldrb(0, 0, offsetof(GCString, chars)));
            if (!lc_char(c, v[0])) { a64_emit(b, a64_cmp_imm(0, 128)); lc_fail(c, A64_HS); }   /* more bytes to read */
            a64_emit(b, a64_lsl_imm(0, 0, 16));
            lc_set_int(c, live, w);
            return;
        case OP_CHR:
            lc_int(c, 1, v[0]); a64_emit(b, a64_asr_imm(1, 1, 16));
            a64_emit(b, a64_cmp_imm(1, 128));
            lc_fail(c, A64_HS);                   /* also below zero */
            a64_char(c);
            lc_set(c, live, w);
            return;
        case OP_NOT:
            if (l->kind[v[0]] == LV_BOOL) { lc_boxed(c, 0, v[0]); a64_emit(b, a64_eor_ones(0, 0, 0, 1)); }
            else { a64_emit(b, a64_cmp_imm(lc_in(c, 0, v[0]), 0)); lc_bool(b, A64_EQ); }
            lc_set(c, live, w);
            return;
        case OP_LEN:
            lc_list(c, v[0]);
            a64_emit(b, a64_lsl_imm(0, 2, 16));
            lc_set_int(c, live, w);
            return;
        case OP_IN:
            lc_dict(c, (const void *)glow_dict_has_in_loop, v[0], v[1], -1);
            lc_set(c, live, w);
            return;
        case OP_INDEX:
            if (l->kind[v[0]] == LV_DICT) {
                lc_dict(c, (const void *)glow_dict_read_in_loop, v[0], v[1], -1);
                lc_take(c, live, w);
                return;
            }
            lc_item(c, v[0], v[1]);
            if (l->kind[v[0]] == LV_TEXT) {
                a64_emit(b, a64_add_imm(0, 0, offsetof(GCString, chars)));
                a64_emit(b, a64_ldrb_reg(1, 0, 1));
                a64_char(c);
                lc_set(c, live, w);
                return;
            }
            a64_emit(b, a64_ldr(2, 0, offsetof(List, items)));
            a64_emit(b, a64_ldr_elem(0, 2, 1));
            lc_take(c, live, w);
            return;
        case OP_GET_PROPERTY:
            lc_field(c, v[0], p);
            a64_emit(b, a64_ldr(0, 2, (uint32_t)(p->cache[0].val - 1) * 8));
            lc_take(c, live, w);
            return;
        case OP_SET_PROPERTY:
            lc_field(c, v[0], p);
            if (!loop_is_number(l->kind[v[1]]) && l->kind[v[1]] != LV_BOOL) {   /* the write barrier, as below */
                a64_emit(b, a64_ldrb(1, 0, offsetof(GCObject, generation)));
                uint32_t young = a64_here(b);
                a64_emit(b, a64_cbz(1, 0));
                a64_emit(b, a64_ldrb(1, 0, offsetof(GCObject, in_remembered_set)));
                a64_emit(b, a64_cmp_imm(1, 0));
                lc_fail(c, A64_EQ);
                a64_link_here(b, young);
            }
            lc_keep_old(c, (int)(p->cache[0].val - 1) * 8);
            lc_boxed(c, 0, v[1]);
            a64_emit(b, a64_str(0, 2, (uint32_t)(p->cache[0].val - 1) * 8));
            lc_settle(c, live, -1);
            return;
        case OP_ITER_INDEX:
            lc_load(b, 0, l->reg[lc_source(c, v[0])]);
            a64_emit(b, a64_ubfx(0, 0, 0, 48));
            a64_emit(b, a64_ldr(1, 0, offsetof(Counter, index)));
            a64_emit(b, a64_add_imm(2, 1, 1));
            a64_emit(b, a64_str(2, 0, offsetof(Counter, index)));
            a64_emit(b, a64_lsl_imm(0, 1, 16));
            lc_set_int(c, live, w);
            return;
        case OP_ITER_NEXT:
            lc_load(b, 0, l->reg[lc_source(c, v[0])]);
            a64_emit(b, a64_ubfx(0, 0, 0, 48));
            if (p->type) {
                int home = c->home[lc_source(c, v[0])], next = home < 0 ? 1 : home;
                if (home < 0) a64_emit(b, a64_ldr(next, 0, offsetof(Counter, next)));
                a64_emit(b, a64_ldr(2, 0, offsetof(Counter, stop)));
                a64_emit(b, a64_cmp(next, 2));
                lc_go(c, A64_EQ, p->arg);
                a64_emit(b, a64_ldr(2, 0, offsetof(Counter, step)));
                lc_mov(b, 9, next);
                a64_emit(b, a64_add(next, next, 2));
                if (home < 0) a64_emit(b, a64_str(next, 0, offsetof(Counter, next)));
                lc_mov(b, 0, 9);
                lc_set_int(c, live, w);
                return;
            }
            a64_emit(b, a64_ldr(1, 0, offsetof(Iterator, index)));
            a64_emit(b, a64_ldr(2, 0, offsetof(Iterator, iterable)));
            a64_emit(b, a64_ubfx(2, 2, 0, 48));
            if (l->kind[v[0]] == LV_TEXT_ITER) {
                a64_emit(b, a64_ldr_w(9, 2, offsetof(GCString, size)));
                a64_emit(b, a64_cmp(1, 9));
                lc_go(c, A64_HS, p->arg);
                a64_emit(b, a64_add_imm(2, 2, offsetof(GCString, chars)));
                a64_emit(b, a64_add_imm(9, 1, 1));
                a64_emit(b, a64_ldrb_reg(1, 2, 1));
                a64_emit(b, a64_cmp_imm(1, 128)); lc_fail(c, A64_HS);
                lc_mov(b, 2, 0);
                a64_char(c);
                a64_emit(b, a64_str(9, 2, offsetof(Iterator, index)));
                lc_set(c, live, w);
                return;
            }
            a64_emit(b, a64_ldr_w(9, 2, offsetof(List, size)));
            a64_emit(b, a64_cmp(1, 9));
            lc_go(c, A64_HS, p->arg);
            a64_emit(b, a64_ldr(2, 2, offsetof(List, items)));
            a64_emit(b, a64_ldr_elem(2, 2, 1));
            if (l->kind[w] == LV_INT || l->kind[w] == LV_BOOL || l->kind[w] == LV_TEXT) { lc_is(b, 2, l->kind[w]); lc_fail(c, A64_NE); }
            if (l->kind[w] == LV_NUM) {
                lc_mov(b, 17, 0); lc_mov(b, 0, 2);
                lc_float_load(c, 0);
                a64_emit(b, a64_add_imm(1, 1, 1));
                a64_emit(b, a64_str(1, 17, offsetof(Iterator, index)));
                lc_set_number(c, live, w);
                return;
            }
            a64_emit(b, a64_add_imm(1, 1, 1));
            a64_emit(b, a64_str(1, 0, offsetof(Iterator, index)));
            lc_mov(b, 0, 2);
            if (l->kind[w] == LV_INT) { lc_unbox(b, 0); lc_set_int(c, live, w); }
            else lc_set(c, live, w);
            return;
        case OP_STORE_INDEX:
            if (l->kind[v[0]] == LV_DICT) { lc_dict(c, (const void *)glow_dict_write_in_loop, v[0], v[1], v[2]); lc_settle(c, live, -1); return; }
            lc_item(c, v[0], v[1]);
            /* The write barrier, as in a64_list_put. It is for the collector,
               which does not look for numbers and bools. */
            if (!loop_is_number(l->kind[v[2]]) && l->kind[v[2]] != LV_BOOL) {
                a64_emit(b, a64_ldrb(2, 0, offsetof(GCObject, generation)));
                uint32_t young = a64_here(b);
                a64_emit(b, a64_cbz(2, 0));
                a64_emit(b, a64_ldrb(2, 0, offsetof(GCObject, in_remembered_set)));
                a64_emit(b, a64_cmp_imm(2, 0));
                lc_fail(c, A64_EQ);
                a64_emit(b, a64_ldr_w(2, 0, offsetof(List, dirty_from)));
                a64_emit(b, a64_sbfx(2, 2, 0, 32));
                a64_emit(b, a64_cmp(1, 2));
                lc_fail(c, A64_LT);
                a64_link_here(b, young);
            }
            a64_emit(b, a64_ldr(2, 0, offsetof(List, items)));
            lc_boxed(c, 0, v[2]);
            a64_emit(b, a64_str_elem(0, 2, 1));
            lc_settle(c, live, -1);
            return;
        default: return;   /* loop_op lets no other through */
    }
}

/* A call may change all registers that the copy uses but x19, so what is needed
   of them waits on the stack: before it (load 0) and after it (1). The first
   8 bytes there are for lc_dict. */
static void a64_around_call(LoopCode *c, int load) {
    JITBuffer *b = c->buf;
    int regs[sizeof(loop_homes) / sizeof(*loop_homes) + 2], floats[sizeof(loop_float_homes) / sizeof(*loop_float_homes)];
    int n = lc_in_use(c, 0, regs), nfloats = lc_in_use(c, 1, floats);
    regs[n++] = 15; regs[n++] = 30;
    uint32_t room = ((uint32_t)(1 + n + nfloats) * 8 + 15) & ~15u;
    if (!load) a64_emit(b, a64_sub_imm(31, 31, room));   /* sp */
    for (int k = 0; k < n; k++) a64_emit(b, load ? a64_ldr(regs[k], 31, (uint32_t)(1 + k) * 8) : a64_str(regs[k], 31, (uint32_t)(1 + k) * 8));
    for (int k = 0; k < nfloats; k++) a64_emit(b, load ? a64_ldr_d(floats[k], 31, (uint32_t)(1 + n + k) * 8) : a64_str_d(floats[k], 31, (uint32_t)(1 + n + k) * 8));
    if (load) a64_emit(b, a64_add_imm(31, 31, room));
}
static void lc_math(LoopCode *c, double (*fn)(double), int from) {
    lc_float(c->buf, 0, from);
    a64_around_call(c, 0);
    a64_call(c->buf, (const void *)fn);
    a64_around_call(c, 1);
}

/* x0 = R[r][key] for a dict and a literal key that is where it is looked for
   first and not none. Returns where the jump for that is; else goes on, with nothing done. */
static uint32_t a64_literal_entry(JITBuffer *b, int r, Value key) {
    GCString *g = (GCString *)(uintptr_t)(key & MASK_PAYLOAD);
    uint32_t other[4];
    lc_load(b, 0, r);
    a64_emit(b, a64_ubfx(0, 0, 0, 48));
    a64_emit(b, a64_ldr_w(1, 0, offsetof(Dict, capacity)));
    a64_emit(b, a64_cmp_imm(1, 0));                          /* no index yet */
    other[0] = lc_hop(b, A64_EQ);
    a64_emit(b, a64_ldr_w(1, 0, offsetof(Dict, index_cap)));
    a64_emit(b, a64_sub_imm(1, 1, 1));
    a64_mov_imm(b, 2, g->key_hash);
    a64_emit(b, a64_and(1, 1, 2));
    a64_emit(b, a64_add(1, 1, 1));
    a64_emit(b, a64_add(1, 1, 1));
    a64_emit(b, a64_ldr(2, 0, offsetof(Dict, index)));
    a64_emit(b, a64_add(1, 1, 2));
    a64_emit(b, a64_ldr_w(1, 1, 0));
    a64_emit(b, a64_sbfx(1, 1, 0, 32));                      /* x1 = the entry */
    a64_emit(b, a64_cmp_imm(1, 0));
    other[1] = lc_hop(b, A64_LT);
    a64_emit(b, a64_ldr(2, 0, offsetof(Dict, keys)));
    a64_emit(b, a64_ldr_elem(2, 2, 1));
    a64_mov_imm(b, 9, key);
    a64_emit(b, a64_cmp(2, 9));
    other[2] = lc_hop(b, A64_NE);
    a64_emit(b, a64_ldr(0, 0, offsetof(Dict, values)));
    a64_emit(b, a64_ldr_elem(0, 0, 1));
    lc_imm(b, 2, (int64_t)value_none());
    a64_emit(b, a64_cmp(0, 2));
    other[3] = lc_hop(b, A64_EQ);
    uint32_t found = lc_hop(b, CC_ALWAYS);
    for (int k = 0; k < 4; k++) lc_patch(b, other[k], b->size);
    return found;
}

/* x0 = what fn gives for the arguments in their registers, after a64_around_call; fails for the sentinel. */
static void a64_call_in_loop(LoopCode *c, const void *fn) {
    a64_call(c->buf, fn);
    a64_around_call(c, 1);
    lc_imm(c->buf, 2, (int64_t)VAL_DEOPT_SENTINEL);
    a64_emit(c->buf, a64_cmp(0, 2));
    lc_fail(c, A64_EQ);
}

/* x0 = what fn, one of the three in stdlib.c, gives for dict, key and, when it is not -1, value. */
static void lc_dict(LoopCode *c, const void *fn, int dict, int key, int value) {
    JITBuffer *b = c->buf;
    int r = c->l->reg[lc_source(c, dict)], writes = value >= 0;
    if (!(c->checked & loop_bit(lc_source(c, dict)))) { lc_load(b, 0, r); lc_is(b, 0, LV_DICT); lc_fail(c, A64_NE); }
    for (int k = 0; writes && k < c->l->ncalls; k++) {   /* a module: what was written in may be read from there */
        if (!c->l->callee[k].dict) continue;
        lc_load(b, 0, r); lc_imm(b, 2, (int64_t)value_dict(c->l->callee[k].dict));
        a64_emit(b, a64_cmp(0, 2));
        lc_fail(c, A64_EQ);
    }
    Value literal = fn == (const void *)glow_dict_read_in_loop ? lc_literal_key(c, key) : 0;
    uint32_t found = literal ? a64_literal_entry(b, r, literal) : 0;
    a64_around_call(c, 0);
    if (writes) { lc_boxed(c, 0, value); a64_emit(b, a64_str(0, 31, 0)); }
    lc_boxed(c, 0, key); lc_mov(b, 1, 0);
    if (writes) a64_emit(b, a64_ldr(2, 31, 0));
    lc_load(b, 0, r);
    a64_call_in_loop(c, fn);
    if (literal) lc_patch(b, found, b->size);
}

/* x0 = the texts a and d joined. */
static void lc_join(LoopCode *c, int a, int d) {
    lc_root(c);
    a64_around_call(c, 0);
    lc_boxed(c, 0, a); lc_boxed(c, 1, d);
    a64_call_in_loop(c, (const void *)glow_join_in_loop);
}

/* The way in: goes to the ordinary code unless every variable is what the copy
   needs, and loads the CPU registers. */
static int lc_enter(LoopCode *c, const unsigned int *misses) {
    LoopPlan *l = c->l;
    JITBuffer *b = c->buf;
    loop_assign(l, LV_INT, loop_homes, sizeof(loop_homes) / sizeof(*loop_homes), c->home);
    loop_assign(l, LV_NUM, loop_float_homes, sizeof(loop_float_homes) / sizeof(*loop_float_homes), c->home);
    for (int v = 0; v < l->n; v++) if (l->kind[v] == LV_NUM && c->home[v] < 0) return 0;
    a64_mov_imm(b, 0, (uintptr_t)misses);
    a64_emit(b, a64_ldr_w(0, 0, 0));
    a64_emit(b, a64_cmp_imm(0, LOOP_MAX_MISSES));
    lc_jump(c, A64_HS, NO_COPY, 0);
    for (int k = 0; k < l->ncalls; k++) {   /* is the function still the one written in? */
        for (int step = 0; lc_callee(c, k, step); step++) {
            a64_emit(b, a64_cmp(0, 2));
            lc_jump(c, A64_NE, NO_COPY, 0);
        }
    }
    for (int v = 0; v < l->n; v++) {        /* first, as it calls a function */
        if ((l->live[l->head] & loop_bit(v)) && l->kind[v] == LV_TEXT_ITER) {
            lc_load(b, 0, l->reg[v]);
            a64_call(b, (const void *)jit_ascii_iterator);
            a64_emit(b, a64_cmp_imm(0, 0));
            lc_jump(c, A64_EQ, NO_COPY, 0);
            c->checked |= loop_bit(v);
            continue;
        }
        if (!(l->live[l->head] & l->walked & ~l->written & loop_bit(v))) continue;
        lc_load(b, 0, l->reg[v]);
        lc_is(b, 0, LV_TEXT);
        lc_jump(c, A64_NE, NO_COPY, 0);
        a64_call(b, (const void *)(l->read & loop_bit(v) ? glow_str_flat_ascii : glow_str_counted_ascii));
        a64_emit(b, a64_cmp_imm(0, 0));
        lc_jump(c, A64_EQ, NO_COPY, 0);
        lc_store(b, 0, l->reg[v]);
        c->checked |= loop_bit(v);
    }
    for (int v = 0; v < l->n; v++) {
        if (!(l->live[l->head] & ~c->checked & loop_bit(v)) || l->kind[v] == LV_ANY) continue;
        lc_load(b, 0, l->reg[v]);
        if (l->kind[v] == LV_NUM) { lc_float_load(c, c->home[v]); continue; }
        lc_is(b, 0, l->kind[v]);
        lc_jump(c, A64_NE, NO_COPY, 0);
        if (l->kind[v] == LV_ITER || l->kind[v] == LV_COUNTER) {
            a64_emit(b, a64_ubfx(0, 0, 0, 48));
            a64_emit(b, a64_cmp_imm(0, 0));
            lc_jump(c, A64_EQ, NO_COPY, 0);      /* an object that is none */
            a64_emit(b, a64_ldrb(1, 0, offsetof(GCObject, type)));
            a64_emit(b, a64_cmp_imm(1, l->kind[v] == LV_ITER ? OBJ_ITERATOR : OBJ_COUNTER));
            lc_jump(c, A64_NE, NO_COPY, 0);
            if (l->kind[v] == LV_COUNTER) continue;
            a64_emit(b, a64_ldr(0, 0, offsetof(Iterator, iterable)));
            lc_is(b, 0, LV_LIST);
            lc_jump(c, A64_NE, NO_COPY, 0);
        }
        if ((l->kind[v] == LV_LIST || l->kind[v] == LV_DICT) && !(l->written & loop_bit(v))) c->checked |= loop_bit(v);
    }
    lc_enter_fields(c);
    for (int v = 0; v < l->n; v++) {
        if (!(l->live[l->head] & loop_bit(v)) || (l->kind[v] != LV_INT && l->kind[v] != LV_COUNTER) || c->home[v] < 0) continue;
        if (l->kind[v] == LV_COUNTER) { lc_count(b, 0, c->home[v], l->reg[v]); continue; }
        lc_load(b, c->home[v], l->reg[v]);
        lc_unbox(b, c->home[v]);
    }
    a64_mov_imm(b, 15, (uintptr_t)&glow_vm->gil.waiters);
    a64_mov_imm(b, 30, 1);
    return 1;
}

static int lc_left(JITBuffer *b, const unsigned int *misses) {
    a64_mov_imm(b, 0, (uintptr_t)(misses + 1)); a64_emit(b, a64_ldr_w(1, 0, 0)); a64_emit(b, a64_cmp_imm(1, 0));
    return A64_NE;
}
static void lc_not_left(JITBuffer *b) { a64_emit(b, a64_str_w(31, 0, 0)); }

/* Before the copy is left, once R has what the program still reads. */
static void lc_restore(LoopCode *c, const LoopExit *e, const unsigned int *misses) {
    JITBuffer *b = c->buf;
    if (e->miss) {
        a64_mov_imm(b, 0, (uintptr_t)misses);
        a64_emit(b, a64_ldr_w(1, 0, 0));
        a64_emit(b, a64_cmp_imm(30, 0));
        a64_emit(b, a64_csel(1, 31, 1, A64_EQ));
        a64_emit(b, a64_add_imm(1, 1, 1));
        a64_emit(b, a64_str_w(1, 0, 0));
        a64_emit(b, a64_str_w(1, 0, 4));   /* not 0 */
    }
    if (e->how == LEAVE_POLL) a64_call(b, (const void *)glow_gil_yield);
}
