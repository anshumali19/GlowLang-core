/* The x86-64 code of the loop copies that jit_loops.h plans (included by
   jit.c).

   A whole number in a CPU register is shifted left by 16, so that its 48 bits
   are the top ones: sums and products then overflow the register exactly when
   they leave the 48-bit range, and comparisons need no change. rax, rcx and
   rdx are for calculations, r12 is R, r13 where the interpreter resumes and
   r15 the whole number tag, as in the rest of the compiled code. One more
   (x_mark) is 0 until the copy has done a round. */

enum { RAX, RCX, RDX, RBX };
#ifdef GLOW_JIT_WIN64
enum { ARG1 = RCX, ARG2 = RDX, ARG3 = 8 };
#else
enum { ARG1 = 7, ARG2 = 6, ARG3 = RDX };
#endif
static const int loop_homes[] = { 6, 7, 8, 9, 10, 11, 14, RBX };   /* the last two hold constants (emit_pins) that need restoring */

static const int loop_call_homes[] = { RBX, 14, 6, 7, 8, 9, 10, 11 };   /* where the copy makes calls: first those that a call keeps */

static void x_rr(JITBuffer *b, int op, int reg, int rm) {
    jit_emit_byte(b, (uint8_t)(0x48 | (reg >> 3) << 2 | rm >> 3)); jit_emit_byte(b, (uint8_t)op);
    jit_emit_byte(b, (uint8_t)(0xc0 | (reg & 7) << 3 | (rm & 7)));
}
enum { X_ADD = 0x01, X_OR = 0x09, X_AND = 0x21, X_SUB = 0x29, X_XOR = 0x31, X_CMP = 0x39, X_TEST = 0x85, X_MOV = 0x89 };   /* rm op= reg */
static void lc_mov(JITBuffer *b, int to, int from) { if (to != from) x_rr(b, X_MOV, from, to); }
static void x_ri(JITBuffer *b, int op, int rm, int32_t imm) { x_rr(b, 0x81, (op >> 3) & 7, rm); jit_emit_u32(b, (uint32_t)imm); }
static void x_at(JITBuffer *b, int reg, int base, int32_t offset) {   /* the operands reg, [base + offset] */
    jit_emit_byte(b, (uint8_t)(0x80 | (reg & 7) << 3 | (base & 7)));
    if ((base & 7) == 4) jit_emit_byte(b, 0x24);
    jit_emit_u32(b, (uint32_t)offset);
}
enum { X_SHL = 4, X_SHR = 5, X_SAR = 7 };
static void x_shift(JITBuffer *b, int how, int rm, int n) { if (n) { x_rr(b, 0xc1, how, rm); jit_emit_byte(b, (uint8_t)n); } }
static void lc_imm(JITBuffer *b, int reg, int64_t v) {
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
static void lc_load(JITBuffer *b, int to, int r) { x_slot(b, 0x8b, to, r); }
static void lc_store(JITBuffer *b, int from, int r) { x_slot(b, 0x89, from, r); }
static void lc_word(JITBuffer *b, int to, const void *at) {
    lc_imm(b, to, (int64_t)(uintptr_t)at);
    jit_emit_byte(b, (uint8_t)(0x48 | (to >> 3) << 2 | to >> 3)); jit_emit_byte(b, 0x8b); x_at(b, to, to, 0);
}
static void lc_half(JITBuffer *b, int to, const void *at) {
    lc_imm(b, to, (int64_t)(uintptr_t)at);
    jit_emit_byte(b, (uint8_t)(0x40 | (to >> 3) << 2 | to >> 3)); jit_emit_byte(b, 0x8b); x_at(b, to, to, 0);
}
static void x_bytes(JITBuffer *b, const char *s, int n) { for (int k = 0; k < n; k++) jit_emit_byte(b, (uint8_t)s[k]); }
#define X(b, s) x_bytes(b, s, (int)sizeof(s) - 1)

enum { CC_O = 0x80, CC_B = 0x82, CC_AE = 0x83, CC_E = 0x84, CC_NE = 0x85, CC_BE = 0x86, CC_A = 0x87, CC_P = 0x8a, CC_L = 0x8c, CC_GE = 0x8d, CC_LE = 0x8e, CC_G = 0x8f };
/* A jump on condition cc, still to be patched; returns where. */
static uint32_t lc_hop(JITBuffer *b, int cc) {
    if (cc != CC_ALWAYS) jit_emit_byte(b, 0x0f);
    jit_emit_byte(b, cc == CC_ALWAYS ? 0xe9 : (uint8_t)cc);
    jit_emit_u32(b, 0);
    return (uint32_t)b->size - 4;
}
static int lc_patch(JITBuffer *b, uint32_t at, uint32_t to) {
    uint32_t rel = to - (at + 4);
    if (at + 4 <= b->capacity) memcpy(b->code + at, &rel, 4);
    return 1;
}
static void lc_box(JITBuffer *b, int m) { x_shift(b, X_SHR, m, 16); x_rr(b, X_OR, 15, m); }
static void lc_unbox(JITBuffer *b, int m) { x_shift(b, X_SHL, m, 16); }

/* ---- Floating-point registers ---- */

/* The first one that a function must leave as it was. */
#ifdef GLOW_JIT_WIN64
#define LOOP_KEEP_XMM 6
#elif !defined(LOOP_KEEP_XMM)   /* a build for testing may want the Windows rule */
#define LOOP_KEEP_XMM 16
#endif
static const int loop_float_homes[] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

enum { SD_MOV = 0x28, SD_CMP = 0x2e, SD_FROM_INT = 0x2a, SD_TO_INT = 0x2c, SD_SQRT = 0x51, SD_XOR = 0x57, SD_MUL = 0x59, SD_ADD = 0x58, SD_SUB = 0x5c, SD_DIV = 0x5e, SD_FROM_BITS = 0x6e, SD_TO_BITS = 0x7e };
static void x_sd(JITBuffer *b, int prefix, int op, int reg, int rm, int wide) {
    int rex = wide << 3 | (reg >> 3) << 2 | rm >> 3;
    if (prefix) jit_emit_byte(b, (uint8_t)prefix);
    if (rex) jit_emit_byte(b, (uint8_t)(0x40 | rex));
    jit_emit_byte(b, 0x0f); jit_emit_byte(b, (uint8_t)op); jit_emit_byte(b, (uint8_t)(0xc0 | (reg & 7) << 3 | (rm & 7)));
}
static void lc_float(JITBuffer *b, int to, int from) { if (to != from) x_sd(b, 0, SD_MOV, to, from, 0); }
static void lc_float_bits(JITBuffer *b, int to, int from) { x_sd(b, 0x66, SD_FROM_BITS, to, from, 1); }
static void lc_bits(JITBuffer *b, int to, int from) { x_sd(b, 0x66, SD_TO_BITS, from, to, 1); }
static void x_from_int(JITBuffer *b, int to, int from) {   /* cvtsi2sd keeps the rest of the register: cleared, so it need not wait for it */
    x_sd(b, 0, SD_XOR, to, to, 0); x_sd(b, 0xf2, SD_FROM_INT, to, from, 1);
}
static void lc_float_int(JITBuffer *b, int to, int from) { x_shift(b, X_SAR, from, 16); x_from_int(b, to, from); }
/* A short jump on condition cc, and where it lands. */
static uint32_t x_skip(JITBuffer *b, int cc) { jit_emit_byte(b, cc == CC_ALWAYS ? 0xeb : (uint8_t)(cc - 0x10)); jit_emit_byte(b, 0); return (uint32_t)b->size - 1; }
static void x_land(JITBuffer *b, uint32_t at) { if (b->size < b->capacity) b->code[at] = (uint8_t)(b->size - (at + 1)); }
/* The flags for whether from has a fraction; m is it without. Costs xmm2. */
static void x_fraction(JITBuffer *b, int m, int from) { x_sd(b, 0xf2, SD_TO_INT, m, from, 1); x_from_int(b, 2, m); x_sd(b, 0x66, SD_CMP, 2, from, 0); }
static int lc_inexact(JITBuffer *b, int from) { x_fraction(b, RAX, from); return CC_NE; }
static int lc_exponent(JITBuffer *b, int from, int least) {
    x_sd(b, 0x66, SD_TO_BITS, from, RAX, 1);
    x_rr(b, X_ADD, RAX, RAX); x_shift(b, X_SHR, RAX, 53); x_ri(b, X_CMP, RAX, least);
    return CC_AE;
}
static void lc_float_box(JITBuffer *b, int m, int from, int given) {
    uint32_t is = 0;
    if (given) {   /* costs xmm2, as the other registers may be in use */
        x_sd(b, 0x66, SD_FROM_BITS, 2, m, 1); x_shift(b, X_SHR, m, 48);
        x_ri(b, X_CMP, m, 0x7ff8);
        is = x_skip(b, CC_NE);
    }
    x_fraction(b, m, from);
    uint32_t fraction = x_skip(b, CC_NE);
    x_rr(b, 0x69, m, m); jit_emit_u32(b, 65536);   /* imul m, m, 65536: overflows when it does not fit in 48 bits */
    uint32_t large = x_skip(b, CC_O);
    lc_box(b, m);
    uint32_t done = x_skip(b, CC_ALWAYS);
    x_land(b, fraction);
    x_land(b, large);
    lc_float(b, 2, from);
    if (given) x_land(b, is);
    x_sd(b, 0x66, SD_TO_BITS, 2, m, 1);
    x_land(b, done);
}
static void lc_float_load(LoopCode *c, int to) {   /* costs rcx and rdx */
    JITBuffer *b = c->buf;
    lc_mov(b, RDX, RAX); x_shift(b, X_SHR, RDX, 48);
    X(b, "\x81\xfa\xf8\x7f\x00\x00");         /* cmp edx, 0x7ff8 (whole number) */
    uint32_t other = x_skip(b, CC_NE);
    lc_mov(b, RCX, RAX); x_shift(b, X_SHL, RCX, 16); lc_float_int(b, to, RCX);
    uint32_t done = x_skip(b, CC_ALWAYS);
    x_land(b, other);
    X(b, "\x81\xe2\xf8\xff\x00\x00\x81\xfa\xf8\x7f\x00\x00");   /* and edx, 0xfff8; cmp edx, 0x7ff8: IS_FLOAT_BITS */
    lc_fail(c, CC_E);
    lc_float_bits(b, to, RAX);
    x_land(b, done);
}
static void lc_float_op(JITBuffer *b, int op, int a, int d) {
    int how = op == OP_DIV ? SD_DIV : op == OP_MATH_SQRT ? SD_SQRT : op == OP_ADD || op == OP_ADD_INT ? SD_ADD : op == OP_SUB || op == OP_SUB_INT || op == OP_NEG ? SD_SUB : SD_MUL;
    lc_float(b, 0, a);
    x_sd(b, 0xf2, how, 0, d, 0);
}

/* m op= the shifted whole number v; may use rcx. */
static void lc_with(LoopCode *c, int op, int m, int v) {
    int k, s = lc_source(c, v), from = RCX;
    if (lc_const(c, v, &k) && k >= -32768 && k < 32768) { x_ri(c->buf, op, m, k * 65536); return; }
    if (c->late[v].how != LATE_CONST && c->home[s] >= 0) from = c->home[s];
    else lc_int(c, RCX, v);
    x_rr(c->buf, op, from, m);
}
/* How far v shifts: a constant, or -1 when it is in cl. */
static int lc_shift(LoopCode *c, int v) {
    int k;
    if (lc_const(c, v, &k) && loop_shift(k)) return k;
    lc_int(c, RCX, v); x_shift(c->buf, X_SAR, RCX, 16);
    x_rr(c->buf, 0x81, 7, RCX); jit_emit_u32(c->buf, 46);   /* cmp rcx, 46 */
    lc_fail(c, CC_A);                       /* also below zero */
    return -1;
}
static void x_shift_by(JITBuffer *b, int how, int rm, int n) { if (n < 0) x_rr(b, 0xd3, how, rm); else x_shift(b, how, rm, n); }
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
            else { lc_imm(b, RCX, low); x_rr(b, X_AND, RCX, RAX); }
            return;
        }
        x_shift(b, X_SAR, RAX, 16);
        uint64_t off = emit_reciprocal(b, d);
        if (quotient) { lc_imm(b, RAX, (int64_t)(off / (uint64_t)d)); x_rr(b, X_SUB, RAX, RDX); lc_mov(b, RAX, RDX); }
        else { emit_minus_multiple(b, d); lc_mov(b, RAX, RCX); }
        x_shift(b, X_SHL, RAX, 16);
        return;
    }
    lc_int(c, RCX, v);
    x_shift(b, X_SAR, RCX, 16);
    x_rr(b, X_TEST, RCX, RCX);
    lc_fail(c, CC_E);                       /* by zero: the ordinary code raises */
    x_shift(b, X_SAR, RAX, 16);
    /* Two numbers below 2^32 divide faster, and need no rounding. */
    lc_mov(b, RDX, RAX); x_rr(b, X_OR, RCX, RDX); x_shift(b, X_SHR, RDX, 32);
    X(b, "\x75\x06");                       /* jnz long */
    X(b, "\x31\xd2\xf7\xf1");               /* xor edx, edx; div ecx */
    uint32_t done = b->size; X(b, "\xeb\x00");   /* jmp done */
    X(b, "\x48\x99\x48\xf7\xf9");           /* long: cqo; idiv rcx */
    x_rr(b, X_TEST, RDX, RDX);
    uint32_t exact = b->size; X(b, "\x74\x00");  /* jz done */
    if (!quotient) lc_mov(b, RAX, RDX);      /* the one that is not the result finds the sign */
    x_rr(b, X_XOR, RCX, quotient ? RDX : RAX);
    uint32_t down = b->size; X(b, "\x79\x00");   /* jns done: it was rounded down already */
    if (quotient) X(b, "\x48\xff\xc8");     /* dec rax */
    else x_rr(b, X_ADD, RCX, RDX);
    if (b->size < b->capacity) {
        b->code[done + 1] = (uint8_t)(b->size - (done + 2));
        b->code[exact + 1] = (uint8_t)(b->size - (exact + 2));
        b->code[down + 1] = (uint8_t)(b->size - (down + 2));
    }
    if (!quotient) { lc_mov(b, RAX, RDX); x_shift(b, X_SHL, RAX, 16); return; }
    x_rr(b, 0x69, RAX, RAX); jit_emit_u32(b, 65536);   /* imul rax, rax, 65536 */
    lc_fail(c, CC_O);                       /* the lowest whole number // -1 */
}

/* The text v without its tag, once it is known to be in one piece. */
static void lc_flat(LoopCode *c, int m, int v) {
    JITBuffer *b = c->buf;
    lc_boxed(c, m, v);
    x_shift(b, X_SHL, m, 16); x_shift(b, X_SHR, m, 16);
    if (lc_char(c, v) || c->late[v].how == LATE_VALUE) return;
    lc_fail(c, CC_E);
    jit_emit_byte(b, 0x80); x_at(b, 7, m, offsetof(GCObject, type)); jit_emit_byte(b, OBJ_STRING);   /* cmp byte [m + type], OBJ_STRING */
    lc_fail(c, CC_NE);
}
/* The flags for whether the text in RAX, without its tag, is ASCII; its size in RDX. */
static void x_ascii(JITBuffer *b) {
    X(b, "\x8b"); x_at(b, RDX, RAX, offsetof(GCString, nchars1));   /* mov edx, [rax + nchars1] */
    X(b, "\xff\xca");                       /* dec edx */
    X(b, "\x3b"); x_at(b, RDX, RAX, offsetof(GCString, size));      /* cmp edx, [rax + size] */
}
/* The list or text in RAX, without its tag, and its size in RDX. */
static void lc_list(LoopCode *c, int list) {
    JITBuffer *b = c->buf;
    int s = lc_source(c, list);
    if (c->l->kind[list] == LV_TEXT) {
        int checked = (c->checked & loop_bit(s)) != 0;
        if (checked) { lc_load(b, RAX, c->l->reg[s]); x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16); X(b, "\x8b"); x_at(b, RDX, RAX, offsetof(GCString, size)); }
        else { lc_flat(c, RAX, list); x_ascii(b); lc_fail(c, CC_NE); }
        return;
    }
    lc_load(b, RAX, c->l->reg[s]);
    if (!(c->checked & loop_bit(s))) {
        lc_mov(b, RDX, RAX); x_shift(b, X_SHR, RDX, 48);
        X(b, "\x81\xfa\xfc\x7f\x00\x00");   /* cmp edx, 0x7ffc (list) */
        lc_fail(c, CC_NE);
    }
    x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
    X(b, "\x8b\x50\x24");                   /* mov edx, [rax + 36] (size) */
}

static void lc_add_size(JITBuffer *b) { x_rr(b, X_ADD, RDX, RCX); }
static int lc_outside(JITBuffer *b) { x_rr(b, X_CMP, RDX, RCX); return CC_AE; }

/* The list or text v into rax and the index v2 into rcx, once both are known to be good. */
static void lc_item(LoopCode *c, int list, int index) {
    JITBuffer *b = c->buf;
    int k;
    if (lc_const(c, index, &k)) lc_imm(b, RCX, k);
    else { lc_int(c, RCX, index); x_shift(b, X_SAR, RCX, 16); }
    lc_list(c, list);
    lc_aside(c, lc_outside(b), -1, 0);
}

static void x_mem(JITBuffer *b, int op, int reg, int base, size_t offset) {   /* reg op= [base + offset], or the other way round */
    jit_emit_byte(b, (uint8_t)(0x48 | (reg >> 3) << 2 | base >> 3)); jit_emit_byte(b, (uint8_t)op);
    x_at(b, reg, base, (int32_t)offset);
}
static void lc_at(JITBuffer *b, int store, int m, int base, int offset) { x_mem(b, store ? 0x89 : 0x8b, m, base, (size_t)offset); }   /* mov */
static int lc_null(JITBuffer *b, int m) { x_rr(b, X_TEST, m, m); return CC_E; }
static void lc_count(JITBuffer *b, int store, int m, int r) {
    lc_load(b, RAX, r); x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
    x_mem(b, store ? 0x89 : 0x8b, m, RAX, offsetof(Counter, next));   /* mov */
}

/* The object in RAX; returns the variable that has it. */
static int x_object(LoopCode *c, int object, int type) {
    JITBuffer *b = c->buf;
    int s = lc_source(c, object), known = type == OBJ_INSTANCE && (c->checked & loop_bit(s));
    lc_load(b, RAX, c->l->reg[s]);
    if (!known) {
        lc_mov(b, RDX, RAX); x_shift(b, X_SHR, RDX, 48);
        X(b, "\x81\xfa"); jit_emit_u32(b, lc_tag(LV_OBJECT));   /* cmp edx, tag */
        lc_fail(c, CC_NE);
    }
    lc_imm(b, RDX, 0xffffffffffff);
    x_rr(b, X_AND, RDX, RAX);   /* one step, not two shifts: a walk along a list waits for it */
    if (!known) {
        lc_fail(c, CC_E);
        jit_emit_byte(b, 0x80); x_at(b, 7, RAX, offsetof(GCObject, type)); jit_emit_byte(b, (unsigned char)type);   /* cmp byte [rax + type], type */
        lc_fail(c, CC_NE);
    }
    return s;
}
static void lc_class(LoopCode *c, int object, intptr_t number) {
    x_object(c, object, OBJ_INSTANCE);
    X(c->buf, "\x48\x8b"); x_at(c->buf, RAX, RAX, offsetof(Instance, klass));   /* mov rax, [rax + klass] */
    X(c->buf, "\x48\x81"); x_at(c->buf, 7, RAX, offsetof(Class, id)); jit_emit_u32(c->buf, (uint32_t)number);   /* cmp qword [rax + id], number */
    lc_fail(c, CC_NE);
}
static void lc_function(LoopCode *c, int v, const Instruction *p) {
    JITBuffer *b = c->buf;
    x_object(c, v, p->r2 ? OBJ_BOUND_METHOD : OBJ_CLOSURE);
    lc_imm(b, RDX, p->ptr);
    X(b, "\x48\x39"); x_at(b, RDX, RAX, p->r2 ? offsetof(BoundMethod, method) : offsetof(Closure, body));   /* cmp [rax + ..], rdx */
    lc_fail(c, CC_NE);
    if (!p->r2) return;
    lc_imm(b, RDX, (int64_t)value_none());
    X(b, "\x48\x39"); x_at(b, RDX, RAX, offsetof(BoundMethod, instance));   /* not a method of an object */
    lc_fail(c, CC_NE);
}
static void lc_field(LoopCode *c, int object, const Instruction *p) {
    JITBuffer *b = c->buf;
    int s = x_object(c, object, OBJ_INSTANCE), at = (int)(p->cache[0].val - 1);
    X(b, "\x48\x8b"); x_at(b, RDX, RAX, offsetof(Instance, properties));      /* mov rdx, [rax + properties] */
    if (!lc_field_checked(c, s, p)) {
        jit_emit_byte(b, 0x81); x_at(b, 7, RDX, offsetof(Dict, capacity)); jit_emit_u32(b, (uint32_t)at);   /* cmp dword [rdx + capacity], at */
        lc_fail(c, CC_LE);
        X(b, "\x48\x8b"); x_at(b, RDX, RDX, offsetof(Dict, keys));            /* mov rdx, [rdx + keys] */
        lc_imm(b, RCX, (int64_t)make_value(VAL_STRING, (uintptr_t)p->cache[0].key));
        X(b, "\x48\x39"); x_at(b, RCX, RDX, at * 8);                          /* cmp [rdx + at*8], rcx */
        lc_fail(c, CC_NE);
        X(b, "\x48\x8b"); x_at(b, RDX, RAX, offsetof(Instance, properties));
    }
    X(b, "\x48\x8b"); x_at(b, RDX, RDX, offsetof(Dict, values));              /* mov rdx, [rdx + values] */
}

/* The value in RAX, of a list or an object, becomes w, once it is of its kind. */
static void lc_take(LoopCode *c, uint64_t live, int w) {
    JITBuffer *b = c->buf;
    int kind = c->l->kind[w];
    if (kind == LV_INT || kind == LV_BOOL || kind == LV_TEXT) {
        lc_mov(b, RDX, RAX); x_shift(b, X_SHR, RDX, 48);
        X(b, "\x81\xfa"); jit_emit_u32(b, lc_tag(kind));   /* cmp edx, tag */
        lc_fail(c, CC_NE);
    }
    if (kind == LV_INT) { x_shift(b, X_SHL, RAX, 16); lc_set_int(c, live, w); }
    else if (kind == LV_NUM) { lc_float_load(c, 0); lc_set_number(c, live, w); }
    else lc_set(c, live, w);
}

/* The register for that: one that no variable has, or rax, which cannot tell.
   shortcut: then every exit counts for LOOP_MAX_MISSES; saving another register slows down short loops. */
static int x_mark(const LoopCode *c) {
    for (int k = 5; k >= 0; k--) {
        int v = 0;
        while (v < c->l->n && (c->home[v] != loop_homes[k] || c->l->kind[v] == LV_NUM)) v++;
        if (v == c->l->n) return loop_homes[k];
    }
    return RAX;
}

/* Back to the start on condition cc; another thread may be waiting to run. */
static void lc_round(LoopCode *c, int cc) {
    uint32_t skip = c->buf->size;
    if (cc != CC_ALWAYS) { jit_emit_byte(c->buf, (uint8_t)((cc ^ 1) - 0x10)); jit_emit_byte(c->buf, 0); }   /* j!cc over it */
    int mark = x_mark(c);
    jit_emit_byte(c->buf, (uint8_t)(0x48 | mark >> 3)); jit_emit_byte(c->buf, (uint8_t)(0xb8 | (mark & 7)));   /* mov mark, ... */
    jit_emit_u64(c->buf, (uintptr_t)&glow_vm->gil.waiters);
    jit_emit_byte(c->buf, (uint8_t)(0x40 | mark >> 3)); jit_emit_byte(c->buf, 0x83);                          /* cmp dword [mark], 0 */
    jit_emit_byte(c->buf, (uint8_t)(0x78 | (mark & 7))); X(c->buf, "\0\0");
    lc_jump(c, CC_NE, lc_exit(c, LEAVE_POLL, c->l->head, 0), 0);
    lc_jump(c, CC_ALWAYS, -1, c->l->head);
    if (cc != CC_ALWAYS && c->buf->size < c->buf->capacity) c->buf->code[skip + 1] = (uint8_t)(c->buf->size - (skip + 2));
}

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

/* The flags for whether v is true; returns the condition. */
static int lc_truth(LoopCode *c, int v) {
    if (c->l->kind[v] == LV_BOOL) { lc_boxed(c, RAX, v); X(c->buf, "\xa8\x01"); }   /* test al, 1 */
    else { lc_int(c, RAX, v); x_rr(c->buf, X_TEST, RAX, RAX); }
    return CC_NE;
}

/* The condition for op after a comparison of numbers without a sign. */
static int x_unsigned(int op) {
    int cc = lc_condition(op);
    return cc == CC_L ? CC_B : cc == CC_G ? CC_A : cc == CC_LE ? CC_BE : cc == CC_GE ? CC_AE : cc;
}

/* shortcut: longer texts are only told apart by their length and first byte,
   and only single characters are put in order; the ordinary code does the rest. */
static int lc_compare_texts(LoopCode *c, int op, const int *v) {
    JITBuffer *b = c->buf;
    int equal = op == OP_EQ || op == OP_NEQ, chars = lc_char(c, v[0]) && lc_char(c, v[1]);
    if (equal && chars) { lc_boxed(c, RAX, v[0]); lc_boxed(c, RCX, v[1]); x_rr(b, X_CMP, RCX, RAX); return lc_condition(op); }
    lc_flat(c, RAX, v[0]); lc_flat(c, RCX, v[1]);
    x_rr(b, X_CMP, RCX, RAX);
    uint32_t same = x_skip(b, CC_E), length = 0, empty = 0;
    if (!chars) {
        X(b, "\x8b"); x_at(b, RDX, RAX, offsetof(GCString, size));             /* mov edx, [rax + size] */
        if (equal) {
            X(b, "\x3b"); x_at(b, RDX, RCX, offsetof(GCString, size));         /* cmp edx, [rcx + size] */
            length = x_skip(b, CC_NE);
            x_rr(b, X_TEST, RDX, RDX);
            empty = x_skip(b, CC_E);
        } else {
            x_ri(b, X_CMP, RDX, 1);
            lc_fail(c, CC_NE);
            X(b, "\x83"); x_at(b, 7, RCX, offsetof(GCString, size)); jit_emit_byte(b, 1);   /* cmp dword [rcx + size], 1 */
            lc_fail(c, CC_NE);
        }
    }
    X(b, "\x0f\xb6"); x_at(b, RAX, RAX, offsetof(GCString, chars));            /* movzx eax, byte [rax + chars] */
    X(b, "\x3a"); x_at(b, RAX, RCX, offsetof(GCString, chars));                /* cmp al, [rcx + chars] */
    if (!chars && equal) {
        uint32_t differ = x_skip(b, CC_NE);
        x_ri(b, X_CMP, RDX, 1);
        lc_fail(c, CC_NE);
        x_land(b, differ); x_land(b, length); x_land(b, empty);
    }
    x_land(b, same);
    return x_unsigned(op);
}

/* The flags for v[0] compared with v[1]; returns the condition for op. */
static int lc_compare(LoopCode *c, int op, const int *v) {
    int s = lc_source(c, v[0]), left = RAX;
    if (c->l->kind[v[0]] == LV_BOOL || c->l->kind[v[1]] == LV_NONE) { lc_boxed(c, RAX, v[0]); lc_boxed(c, RCX, v[1]); x_rr(c->buf, X_CMP, RCX, RAX); return lc_condition(op); }
    if (c->l->kind[v[0]] == LV_TEXT) return lc_compare_texts(c, op, v);
    if (c->l->kind[v[0]] == LV_NUM || c->l->kind[v[1]] == LV_NUM) {
        int a = lc_number(c, 0, v[0]);
        x_sd(c->buf, 0x66, SD_CMP, a, lc_number(c, 1, v[1]), 0);
        lc_fail(c, CC_P);                       /* not a number */
        return x_unsigned(op);
    }
    if (c->late[v[0]].how != LATE_CONST && c->home[s] >= 0) left = c->home[s];
    else lc_int(c, RAX, v[0]);
    lc_with(c, X_CMP, left, v[1]);
    return lc_condition(op);
}

/* The bool cc, as R holds it, into rax. */
static void lc_bool(JITBuffer *b, int cc) {
    jit_emit_byte(b, 0x0f); jit_emit_byte(b, (uint8_t)(cc + 0x10)); X(b, "\xc0\x0f\xb6\xc0");   /* setcc al; movzx eax, al */
    lc_imm(b, RCX, (int64_t)value_bool(0)); x_rr(b, X_OR, RCX, RAX);
}

static void lc_fail_minus_zero(LoopCode *c) {
    lc_imm(c->buf, RCX, INT64_MIN); x_rr(c->buf, X_CMP, RCX, RAX);
    lc_fail(c, CC_E);
}

/* The shared character with code rcx, below 128, into rax. */
static void x_char(LoopCode *c) {
    lc_imm(c->buf, RAX, (int64_t)(uintptr_t)lc_chars());
    X(c->buf, "\x48\x8b\x04\xc8");         /* mov rax, [rax + rcx*8] */
    x_rr(c->buf, X_TEST, RAX, RAX);
    lc_fail(c, CC_E);                       /* a zero byte is no shared character */
}

/* The instruction p that reads the variables v and writes w. */
static void lc_calculate(LoopCode *c, const Instruction *p, int *v, int w, uint64_t live) {
    LoopPlan *l = c->l;
    JITBuffer *b = c->buf;
    int k;
    switch (p->op) {
        case OP_ADD: case OP_SUB: case OP_ADD_INT: case OP_SUB_INT:
            if (l->kind[v[0]] == LV_TEXT) { lc_join(c, v[0], v[1]); lc_set(c, live, w); return; }
            lc_int(c, RAX, v[0]);
            lc_with(c, p->op == OP_ADD || p->op == OP_ADD_INT ? X_ADD : X_SUB, RAX, v[1]);
            lc_fail(c, CC_O);
            lc_set_int(c, live, w);
            return;
        case OP_MUL: case OP_MUL_INT:
            if (lc_const(c, v[0], &k)) { int t = v[0]; v[0] = v[1]; v[1] = t; }
            lc_int(c, RAX, v[0]);
            if (lc_const(c, v[1], &k)) { x_rr(b, 0x69, RAX, RAX); jit_emit_u32(b, (uint32_t)k); }   /* imul rax, rax, k */
            else {
                int s = lc_source(c, v[1]), from = RCX;
                x_shift(b, X_SAR, RAX, 16);
                if (c->home[s] >= 0) from = c->home[s]; else lc_int(c, RCX, v[1]);
                jit_emit_byte(b, (uint8_t)(0x48 | from >> 3)); X(b, "\x0f\xaf"); jit_emit_byte(b, (uint8_t)(0xc0 | (from & 7)));   /* imul rax, from */
            }
            lc_fail(c, CC_O);
            lc_set_int(c, live, w);
            return;
        case OP_MOD: case OP_FLOORDIV:
            lc_int(c, RAX, v[0]);
            lc_divide(c, v[1], p->op == OP_FLOORDIV);
            lc_set_int(c, live, w);
            return;
        case OP_BITAND: case OP_BITOR: case OP_BITXOR:
            lc_int(c, RAX, v[0]);
            lc_with(c, p->op == OP_BITAND ? X_AND : p->op == OP_BITOR ? X_OR : X_XOR, RAX, v[1]);
            lc_set_int(c, live, w);
            return;
        case OP_SHL:
            k = lc_shift(c, v[1]);
            lc_int(c, RAX, v[0]);
            x_shift_by(b, X_SHL, RAX, k);
            lc_mov(b, RDX, RAX); x_shift_by(b, X_SAR, RDX, k);
            lc_with(c, X_CMP, RDX, v[0]);
            lc_fail(c, CC_NE);              /* bits were lost */
            lc_set_int(c, live, w);
            return;
        case OP_SHR:
            k = lc_shift(c, v[1]);
            lc_int(c, RAX, v[0]);
            x_shift_by(b, X_SAR, RAX, k); x_ri(b, X_AND, RAX, -65536);
            lc_set_int(c, live, w);
            return;
        case OP_NEG:
            lc_imm(b, RAX, 0);
            lc_with(c, X_SUB, RAX, v[0]);
            lc_fail(c, CC_O);
            lc_set_int(c, live, w);
            return;
        case OP_BITNOT:
            lc_int(c, RAX, v[0]);
            X(b, "\x48\xf7\xd0"); x_ri(b, X_AND, RAX, -65536);   /* not rax */
            lc_set_int(c, live, w);
            return;
        case OP_WHOLE:
            if (l->kind[v[0]] == LV_NUM) {
                int from = lc_number(c, 0, v[0]);
                x_sd(b, 0xf2, SD_TO_INT, RDX, from, 1);       /* toward zero */
                lc_mov(b, RAX, RDX); x_shift(b, X_SHL, RAX, 16);
                lc_mov(b, RCX, RAX); x_shift(b, X_SAR, RCX, 16);
                x_rr(b, X_CMP, RCX, RDX);
                lc_fail(c, CC_NE);              /* too large, infinite or not a number */
                if (p->arg != WHOLE_INT) {
                    x_from_int(b, 1, RDX);
                    lc_float(b, 0, from);
                    x_sd(b, 0xf2, SD_SUB, 0, 1, 0);           /* xmm0 = the fraction, exactly */
                    if (p->arg == WHOLE_ROUND) {
                        x_sd(b, 0xf2, SD_ADD, 0, 0, 0);
                        x_sd(b, 0xf2, SD_TO_INT, RCX, 0, 1);  /* rcx = twice that toward zero: -1, 0 or 1 */
                    } else {
                        x_sd(b, 0, SD_XOR, 1, 1, 0);
                        if (p->arg == WHOLE_FLOOR) x_sd(b, 0x66, SD_CMP, 0, 1, 0); else x_sd(b, 0x66, SD_CMP, 1, 0, 0);
                        X(b, "\x48\x19\xc9");                 /* sbb rcx, rcx: -1 when it is below 0, or above 0 for ceil */
                    }
                    x_shift(b, X_SHL, RCX, 16);
                    x_rr(b, p->arg == WHOLE_CEIL ? X_SUB : X_ADD, RCX, RAX);
                    lc_fail(c, CC_O);
                }
            } else lc_int(c, RAX, v[0]);
            lc_set_int(c, live, w);
            return;
        case OP_ORD:
            lc_flat(c, RAX, v[0]);
            if (!lc_char(c, v[0])) {
                X(b, "\x83"); x_at(b, 7, RAX, offsetof(GCString, size)); jit_emit_byte(b, 0);   /* cmp dword [rax + size], 0 */
                lc_fail(c, CC_E);
            }
            X(b, "\x0f\xb6"); x_at(b, RAX, RAX, offsetof(GCString, chars));   /* movzx eax, byte [rax + chars] */
            if (!lc_char(c, v[0])) { x_ri(b, X_CMP, RAX, 128); lc_fail(c, CC_AE); }   /* more bytes to read */
            x_shift(b, X_SHL, RAX, 16);
            lc_set_int(c, live, w);
            return;
        case OP_CHR:
            lc_int(c, RCX, v[0]); x_shift(b, X_SAR, RCX, 16);
            x_ri(b, X_CMP, RCX, 128);
            lc_fail(c, CC_AE);                  /* also below zero */
            x_char(c);
            lc_set(c, live, w);
            return;
        case OP_NOT:
            if (l->kind[v[0]] == LV_BOOL) { lc_boxed(c, RAX, v[0]); X(b, "\x48\x83\xf0\x01"); }   /* xor rax, 1 */
            else {
                lc_int(c, RAX, v[0]); x_rr(b, X_TEST, RAX, RAX);
                lc_bool(b, CC_E);
            }
            lc_set(c, live, w);
            return;
        case OP_LEN:
            lc_list(c, v[0]);
            lc_mov(b, RAX, RDX); x_shift(b, X_SHL, RAX, 16);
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
                X(b, "\x0f\xb6\x4c\x08"); jit_emit_byte(b, offsetof(GCString, chars));   /* movzx ecx, byte [rax + rcx + chars] */
                x_char(c);
                lc_set(c, live, w);
                return;
            }
            X(b, "\x48\x8b\x50\x30\x48\x8b\x04\xca");   /* mov rdx, [rax + 48] (items); mov rax, [rdx + rcx*8] */
            lc_take(c, live, w);
            return;
        case OP_GET_PROPERTY:
            lc_field(c, v[0], p);
            X(b, "\x48\x8b"); x_at(b, RAX, RDX, (int)(p->cache[0].val - 1) * 8);   /* mov rax, [rdx + at*8] */
            lc_take(c, live, w);
            return;
        case OP_SET_PROPERTY:
            lc_field(c, v[0], p);
            if (!loop_is_number(l->kind[v[1]]) && l->kind[v[1]] != LV_BOOL) {   /* the write barrier, as below */
                jit_emit_byte(b, 0x80); x_at(b, 7, RAX, offsetof(GCObject, generation)); jit_emit_byte(b, 0);          /* cmp byte [rax + generation], 0 */
                uint32_t young = x_skip(b, CC_E);
                jit_emit_byte(b, 0x80); x_at(b, 7, RAX, offsetof(GCObject, in_remembered_set)); jit_emit_byte(b, 0);   /* cmp byte [rax + in_remembered_set], 0 */
                lc_fail(c, CC_E);
                x_land(b, young);
            }
            lc_keep_old(c, (int)(p->cache[0].val - 1) * 8);
            lc_boxed(c, RAX, v[1]);
            X(b, "\x48\x89"); x_at(b, RAX, RDX, (int)(p->cache[0].val - 1) * 8);   /* mov [rdx + at*8], rax */
            lc_settle(c, live, -1);
            return;
        case OP_ITER_INDEX:
            lc_load(b, RAX, l->reg[lc_source(c, v[0])]);
            x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
            x_mem(b, 0x8b, RCX, RAX, offsetof(Counter, index));
            X(b, "\x48\xff"); x_at(b, 0, RAX, offsetof(Counter, index));   /* inc qword [rax + index] */
            lc_mov(b, RAX, RCX); x_shift(b, X_SHL, RAX, 16);
            lc_set_int(c, live, w);
            return;
        case OP_ITER_NEXT:
            lc_load(b, RAX, l->reg[lc_source(c, v[0])]);
            x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
            if (p->type) {
                int home = c->home[lc_source(c, v[0])], next = home < 0 ? RCX : home;
                if (home < 0) x_mem(b, 0x8b, next, RAX, offsetof(Counter, next));    /* mov next, [rax + next] */
                x_mem(b, 0x3b, next, RAX, offsetof(Counter, stop));                  /* cmp next, [rax + stop] */
                lc_go(c, CC_E, p->arg);
                lc_mov(b, RDX, next);
                x_mem(b, 0x03, next, RAX, offsetof(Counter, step));                  /* add next, [rax + step] */
                if (home < 0) x_mem(b, 0x89, next, RAX, offsetof(Counter, next));    /* mov [rax + next], next */
                lc_mov(b, RAX, RDX);
                lc_set_int(c, live, w);
                return;
            }
            X(b, "\x48\x8b"); x_at(b, RCX, RAX, offsetof(Iterator, index));      /* mov rcx, [rax + index] */
            X(b, "\x48\x8b"); x_at(b, RDX, RAX, offsetof(Iterator, iterable));   /* mov rdx, [rax + iterable] */
            x_shift(b, X_SHL, RDX, 16); x_shift(b, X_SHR, RDX, 16);
            if (l->kind[v[0]] == LV_TEXT_ITER) {
                X(b, "\x3b"); x_at(b, RCX, RDX, offsetof(GCString, size));
                lc_go(c, CC_AE, p->arg);
                X(b, "\x0f\xb6\x4c\x0a"); jit_emit_byte(b, offsetof(GCString, chars));   /* movzx ecx, [rdx + rcx + chars] */
                x_ri(b, X_CMP, RCX, 128); lc_fail(c, CC_AE);   /* malformed single bytes */
                lc_mov(b, RDX, RAX);
                x_char(c);
                /* Leave the index alone until the character is available. */
                X(b, "\x48\xff"); x_at(b, 0, RDX, offsetof(Iterator, index));
                lc_set(c, live, w);
                return;
            }
            X(b, "\x3b\x4a\x24");                       /* cmp ecx, [rdx + 36] (size) */
            lc_go(c, CC_AE, p->arg);
            X(b, "\x48\x8b\x52\x30\x48\x8b\x14\xca");   /* mov rdx, [rdx + 48] (items); mov rdx, [rdx + rcx*8] */
            if (l->kind[w] == LV_INT || l->kind[w] == LV_BOOL || l->kind[w] == LV_TEXT) {
                lc_mov(b, RCX, RDX); x_shift(b, X_SHR, RCX, 48);
                X(b, "\x81\xf9"); jit_emit_u32(b, lc_tag(l->kind[w]));   /* cmp ecx, tag */
                lc_fail(c, CC_NE);
            }
            if (l->kind[w] == LV_NUM) {
                lc_mov(b, RAX, RDX); lc_float_load(c, 0);
                lc_load(b, RCX, l->reg[lc_source(c, v[0])]);
                x_shift(b, X_SHL, RCX, 16); x_shift(b, X_SHR, RCX, 16);
                X(b, "\x48\xff"); x_at(b, 0, RCX, offsetof(Iterator, index));   /* inc qword [rcx + index] */
                lc_set_number(c, live, w);
                return;
            }
            X(b, "\x48\xff"); x_at(b, 0, RAX, offsetof(Iterator, index));       /* inc qword [rax + index] */
            lc_mov(b, RAX, RDX);
            if (l->kind[w] == LV_INT) { x_shift(b, X_SHL, RAX, 16); lc_set_int(c, live, w); }
            else lc_set(c, live, w);
            return;
        case OP_STORE_INDEX: {
            if (l->kind[v[0]] == LV_DICT) { lc_dict(c, (const void *)glow_dict_write_in_loop, v[0], v[1], v[2]); lc_settle(c, live, -1); return; }
            lc_item(c, v[0], v[1]);
            /* The write barrier, as in emit_fast_store_index. It is for the
               collector, which does not look for numbers and bools. */
            if (!loop_is_number(l->kind[v[2]]) && l->kind[v[2]] != LV_BOOL) {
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
            return;
        }
        default: return;   /* loop_op lets no other through */
    }
}

enum { X_SHADOW = 40 };   /* room that a Windows function may write to, and 8 bytes for lc_dict */
/* A call may change all registers but r12 to r15 and rbx, so what is needed of
   the others waits on the stack: before it (load 0) and after it (1). */
static void x_around_call(LoopCode *c, int load) {
    JITBuffer *b = c->buf;
    int regs[sizeof(loop_homes) / sizeof(*loop_homes) + 1], floats[sizeof(loop_float_homes) / sizeof(*loop_float_homes)];
    int n = lc_in_use(c, 0, regs), nfloats = lc_in_use(c, 1, floats);
    if (x_mark(c) != RAX) regs[n++] = x_mark(c);
    int room = (X_SHADOW + (n + nfloats) * 8 + 15) & ~15;
    if (!load) x_ri(b, X_SUB, 4, room);     /* sub rsp */
    for (int k = 0; k < n; k++) {
        if (regs[k] == RBX || regs[k] >= 12) continue;
        jit_emit_byte(b, (uint8_t)(0x48 | (regs[k] >> 3) << 2)); jit_emit_byte(b, load ? 0x8b : 0x89); x_at(b, regs[k], 4, X_SHADOW + k * 8);
    }
    for (int k = 0; k < nfloats; k++) {   /* movsd */
        jit_emit_byte(b, 0xf2);
        if (floats[k] > 7) jit_emit_byte(b, 0x44);
        jit_emit_byte(b, 0x0f); jit_emit_byte(b, load ? 0x10 : 0x11); x_at(b, floats[k], 4, X_SHADOW + (n + k) * 8);
    }
    if (load) x_ri(b, X_ADD, 4, room);
}
static void lc_math(LoopCode *c, double (*fn)(double), int from) {
    lc_float(c->buf, 0, from);
    x_around_call(c, 0);
    emit_mov_rax_imm64(c->buf, (uintptr_t)fn); emit_call_rax(c->buf);
    x_around_call(c, 1);
}

/* rax = R[r][key] for a dict and a literal key that is where it is looked for
   first and not none. Returns where the jump for that is; else goes on, with nothing done. */
static uint32_t x_literal_entry(JITBuffer *b, int r, Value key) {
    GCString *g = (GCString *)(uintptr_t)(key & MASK_PAYLOAD);
    uint32_t other[5];
    lc_load(b, RAX, r); x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
    X(b, "\x83"); x_at(b, 7, RAX, offsetof(Dict, capacity)); jit_emit_byte(b, 0);   /* cmp dword [rax + capacity], 0: no index yet */
    other[0] = lc_hop(b, CC_E);
    X(b, "\x8b"); x_at(b, RDX, RAX, offsetof(Dict, index_cap));                     /* mov edx, [rax + index_cap] */
    X(b, "\xff\xca\x81\xe2"); jit_emit_u32(b, g->key_hash);                        /* dec edx; and edx, hash */
    x_mem(b, 0x8b, RCX, RAX, offsetof(Dict, index));
    X(b, "\x48\x63\x0c\x91");                                                      /* movsxd rcx, dword [rcx + rdx*4] */
    x_rr(b, X_TEST, RCX, RCX);
    other[1] = lc_hop(b, CC_L);
    x_mem(b, 0x8b, RDX, RAX, offsetof(Dict, keys));
    X(b, "\x81\x3c\xca"); jit_emit_u32(b, (uint32_t)key);                          /* cmp dword [rdx + rcx*8], key */
    other[2] = lc_hop(b, CC_NE);
    X(b, "\x81\x7c\xca\x04"); jit_emit_u32(b, (uint32_t)(key >> 32));              /* cmp dword [rdx + rcx*8 + 4], key >> 32 */
    other[3] = lc_hop(b, CC_NE);
    x_mem(b, 0x8b, RAX, RAX, offsetof(Dict, values));
    X(b, "\x48\x8b\x04\xc8");                                                      /* mov rax, [rax + rcx*8] */
    lc_imm(b, RDX, (int64_t)value_none());
    x_rr(b, X_CMP, RAX, RDX);
    other[4] = lc_hop(b, CC_E);
    uint32_t found = lc_hop(b, CC_ALWAYS);
    for (int k = 0; k < 5; k++) lc_patch(b, other[k], b->size);
    return found;
}

/* rax = what fn gives for the arguments in their registers, after x_around_call; fails for the sentinel. */
static void x_call(LoopCode *c, const void *fn) {
    emit_mov_rax_imm64(c->buf, (uintptr_t)fn); emit_call_rax(c->buf);
    x_around_call(c, 1);
    lc_imm(c->buf, RDX, (int64_t)VAL_DEOPT_SENTINEL);
    x_rr(c->buf, X_CMP, RAX, RDX);
    lc_fail(c, CC_E);
}

/* rax = what fn, one of the three in stdlib.c, gives for dict, key and, when it is not -1, value. */
static void lc_dict(LoopCode *c, const void *fn, int dict, int key, int value) {
    JITBuffer *b = c->buf;
    int r = c->l->reg[lc_source(c, dict)], writes = value >= 0;
    if (!(c->checked & loop_bit(lc_source(c, dict)))) {
        lc_load(b, RAX, r); x_shift(b, X_SHR, RAX, 48);
        jit_emit_byte(b, 0x3d); jit_emit_u32(b, lc_tag(LV_DICT));   /* cmp eax, tag */
        lc_fail(c, CC_NE);
    }
    for (int k = 0; writes && k < c->l->ncalls; k++) {   /* a module: what was written in may be read from there */
        if (!c->l->callee[k].dict) continue;
        lc_load(b, RAX, r); lc_imm(b, RDX, (int64_t)value_dict(c->l->callee[k].dict));
        x_rr(b, X_CMP, RAX, RDX);
        lc_fail(c, CC_E);
    }
    Value literal = fn == (const void *)glow_dict_read_in_loop ? lc_literal_key(c, key) : 0;
    uint32_t found = literal ? x_literal_entry(b, r, literal) : 0;
    x_around_call(c, 0);
    if (writes) { lc_boxed(c, RAX, value); x_mem(b, 0x89, RAX, 4, X_SHADOW - 8); }
    lc_boxed(c, RAX, key); lc_mov(b, ARG2, RAX);
    if (writes) x_mem(b, 0x8b, ARG3, 4, X_SHADOW - 8);
    lc_load(b, ARG1, r);
    x_call(c, fn);
    if (literal) lc_patch(b, found, b->size);
}

/* rax = the texts a and d joined. */
static void lc_join(LoopCode *c, int a, int d) {
    lc_root(c);
    x_around_call(c, 0);
    lc_boxed(c, ARG1, a); lc_boxed(c, ARG2, d);
    x_call(c, (const void *)glow_join_in_loop);
}

/* How many floating-point registers have to be as before when the copy is left; saves (op 0x11) or loads (0x10) them. */
static int x_kept(const LoopCode *c) {
    int last = LOOP_KEEP_XMM - 1;
    for (int v = 0; v < c->l->n; v++) if (c->l->kind[v] == LV_NUM && c->home[v] > last) last = c->home[v];
    return last - (LOOP_KEEP_XMM - 1);
}
static void x_keep(JITBuffer *b, int op, int n) {
    for (int k = 0; k < n; k++) {   /* movups [rsp + k*16], xmm */
        int x = LOOP_KEEP_XMM + k;
        if (x > 7) jit_emit_byte(b, 0x44);
        jit_emit_byte(b, 0x0f); jit_emit_byte(b, (uint8_t)op); x_at(b, x, 4, k * 16);
    }
}

/* Does the copy call a function in every round? */
static int loop_makes_calls(LoopPlan *l) {
    for (int i = l->head; i <= l->end; i++) {
        int op = l->bc->code[i].op;
        LoopOp o;
        if (l->run[i - l->head] != LR_FAST || (op != OP_INDEX && op != OP_STORE_INDEX && op != OP_IN && op != OP_ADD && op != OP_MATH_CALL)) continue;
        loop_op(l, i, &o);
        int kind = l->kind[loop_var(l, o.r[0], 0)];
        if (op == OP_MATH_CALL || kind == LV_DICT || (op == OP_ADD && kind == LV_TEXT)) return 1;
    }
    return 0;
}

/* The way in: goes to the ordinary code unless every variable is what the copy
   needs, and loads the CPU registers. */
static int lc_enter(LoopCode *c, const unsigned int *misses) {
    LoopPlan *l = c->l;
    JITBuffer *b = c->buf;
    loop_assign(l, LV_INT, loop_makes_calls(l) ? loop_call_homes : loop_homes, sizeof(loop_homes) / sizeof(*loop_homes), c->home);
    loop_assign(l, LV_NUM, loop_float_homes, sizeof(loop_float_homes) / sizeof(*loop_float_homes), c->home);
    for (int v = 0; v < l->n; v++) if (l->kind[v] == LV_NUM && c->home[v] < 0) return 0;
    emit_mov_rax_imm64(b, (uintptr_t)misses);
    X(b, "\x83\x38"); jit_emit_byte(b, LOOP_MAX_MISSES);   /* cmp dword [rax], LOOP_MAX_MISSES */
    lc_jump(c, CC_AE, NO_COPY, 0);
    for (int k = 0; k < l->ncalls; k++) {   /* is the function still the one written in? */
        for (int step = 0; lc_callee(c, k, step); step++) {
            x_rr(b, X_CMP, RAX, RDX);
            lc_jump(c, CC_NE, NO_COPY, 0);
        }
    }
    for (int v = 0; v < l->n; v++) {        /* first, as it calls a function */
        if ((l->live[l->head] & loop_bit(v)) && l->kind[v] == LV_TEXT_ITER) {
            lc_load(b, ARG1, l->reg[v]);
            emit_mov_rax_imm64(b, (uintptr_t)jit_ascii_iterator);
            emit_call_rax(b);
            x_rr(b, X_TEST, RAX, RAX);
            lc_jump(c, CC_E, NO_COPY, 0);
            c->checked |= loop_bit(v);
            continue;
        }
        if (!(l->live[l->head] & l->walked & ~l->written & loop_bit(v))) continue;
        lc_load(b, RAX, l->reg[v]);
        lc_mov(b, ARG1, RAX);
        x_shift(b, X_SHR, RAX, 48);
        jit_emit_byte(b, 0x3d); jit_emit_u32(b, lc_tag(LV_TEXT));   /* cmp eax, tag */
        lc_jump(c, CC_NE, NO_COPY, 0);
        emit_mov_rax_imm64(b, (uintptr_t)(l->read & loop_bit(v) ? glow_str_flat_ascii : glow_str_counted_ascii)); emit_call_rax(b);
        x_rr(b, X_TEST, RAX, RAX);
        lc_jump(c, CC_E, NO_COPY, 0);
        lc_store(b, RAX, l->reg[v]);
        c->checked |= loop_bit(v);
    }
    for (int v = 0; v < l->n; v++) {
        if (!(l->live[l->head] & ~c->checked & loop_bit(v)) || l->kind[v] == LV_ANY) continue;
        lc_load(b, RAX, l->reg[v]);
        if (l->kind[v] == LV_NUM) { lc_float_load(c, c->home[v] < LOOP_KEEP_XMM ? c->home[v] : 0); continue; }
        x_shift(b, X_SHR, RAX, 48);
        jit_emit_byte(b, 0x3d); jit_emit_u32(b, lc_tag(l->kind[v]));   /* cmp eax, tag */
        lc_jump(c, CC_NE, NO_COPY, 0);
        if (l->kind[v] == LV_ITER || l->kind[v] == LV_COUNTER) {
            lc_load(b, RAX, l->reg[v]);
            x_shift(b, X_SHL, RAX, 16); x_shift(b, X_SHR, RAX, 16);
            lc_jump(c, CC_E, NO_COPY, 0);      /* an object that is none */
            X(b, "\x80\xb8"); jit_emit_u32(b, offsetof(GCObject, type)); jit_emit_byte(b, l->kind[v] == LV_ITER ? OBJ_ITERATOR : OBJ_COUNTER);   /* cmp byte [rax + type], ... */
            lc_jump(c, CC_NE, NO_COPY, 0);
            if (l->kind[v] == LV_COUNTER) continue;
            X(b, "\x48\x8b"); x_at(b, RAX, RAX, offsetof(Iterator, iterable));                            /* mov rax, [rax + iterable] */
            x_shift(b, X_SHR, RAX, 48);
            jit_emit_byte(b, 0x3d); jit_emit_u32(b, lc_tag(LV_LIST));
            lc_jump(c, CC_NE, NO_COPY, 0);
        }
        if ((l->kind[v] == LV_LIST || l->kind[v] == LV_DICT) && !(l->written & loop_bit(v))) c->checked |= loop_bit(v);
    }
    lc_enter_fields(c);
    for (int v = 0; v < l->n; v++) {
        if (!(l->live[l->head] & loop_bit(v)) || (l->kind[v] != LV_INT && l->kind[v] != LV_COUNTER) || c->home[v] < 0) continue;
        if (l->kind[v] == LV_COUNTER) { lc_count(b, 0, c->home[v], l->reg[v]); continue; }
        lc_load(b, c->home[v], l->reg[v]);
        x_shift(b, X_SHL, c->home[v], 16);
    }
    if (x_mark(c) != RAX) x_rr(b, X_XOR, x_mark(c), x_mark(c));
    int keep = x_kept(c);
    if (keep) { x_ri(b, X_SUB, 4, keep * 16); x_keep(b, 0x11, keep); }   /* sub rsp */
    for (int v = 0; v < l->n; v++) {
        if (!(l->live[l->head] & loop_bit(v)) || l->kind[v] != LV_NUM || c->home[v] < LOOP_KEEP_XMM) continue;
        lc_load(b, RAX, l->reg[v]);
        lc_float_load(c, c->home[v]);   /* a number: that was checked */
    }
    return 1;
}

static int lc_left(JITBuffer *b, const unsigned int *misses) {
    emit_mov_rax_imm64(b, (uintptr_t)(misses + 1)); X(b, "\x83\x38\x00");   /* cmp dword [rax], 0 */
    return CC_NE;
}
static void lc_not_left(JITBuffer *b) { X(b, "\xc7\x00\0\0\0\0"); }          /* mov dword [rax], 0 */

/* Before the copy is left, once R has what the program still reads. */
static void lc_restore(LoopCode *c, const LoopExit *e, const unsigned int *misses) {
    int pins = 0;
    for (int v = 0; v < c->l->n; v++) if (c->home[v] == 14 || c->home[v] == RBX) pins = 1;
    if (pins) emit_pins(c->buf);
    int keep = x_kept(c);
    if (keep) { x_keep(c->buf, 0x10, keep); x_ri(c->buf, X_ADD, 4, keep * 16); }
    if (e->miss) {
        int mark = x_mark(c);
        emit_mov_rax_imm64(c->buf, (uintptr_t)misses);
        if (mark != RAX) { X(c->buf, "\x31\xc9"); x_rr(c->buf, X_TEST, mark, mark); X(c->buf, "\x75\x02"); }   /* xor ecx, ecx; jne over the next */
        X(c->buf, "\x8b\x08");                  /* mov ecx, [rax] */
        X(c->buf, "\xff\xc1\x89\x08");          /* inc ecx; mov [rax], ecx */
        X(c->buf, "\xc7\x40\x04\1\0\0\0");      /* mov dword [rax + 4], 1 */
    }
    if (e->how == LEAVE_POLL) { emit_mov_rax_imm64(c->buf, (uintptr_t)glow_gil_yield); emit_call_rax(c->buf); }
}
