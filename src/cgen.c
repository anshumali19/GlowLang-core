/* glowlang build --c: the program's typed functions as C.

   A declined call runs the original GlowLang body. Functions with a buffer
   store must check the entire call without writing before they commit.

   Each function becomes g_<name>(args..., &result), returning 0 with the
   result or 1 to decline, and c_<name>, its GlowCBody. The generated main()
   registers the C bodies and then runs glow_main(), so the program and its
   modules are packaged onto it the way `glowlang package` does. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "glowlang.h"

typedef struct { char *s; size_t len, cap; } Buf;

static void bput(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (b->len + (size_t)n + 1 > b->cap) {
        b->cap = (b->len + (size_t)n + 1) * 2;
        b->s = realloc(b->s, b->cap);
    }
    va_start(ap, fmt);
    vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

typedef struct {
    Node *def;
    const char *name;
    const char *destination;
    int ok;           /* still a candidate for C */
    const char *why;  /* why it stays GlowLang */
} CFunc;

static CFunc *funcs;
static int func_count;

/* The variables visible at the point being generated, innermost last. A
   GlowLang variable lives for the whole function, but one that goes to C
   is read only after its `let` in the same block or a block inside it, so
   C's block scope gives it the same value. */
typedef struct {
    const char *name;
    GlowType type;
    int declared;   /* a parameter or `let x: type`: an int stored in a float is converted */
    int loop_var;   /* a `for x from` variable, which the body must not assign */
} CVar;

static CVar vars[256];
static int var_count;
static Buf *out;
static const char *why;
static int temps, loop_depth;
static GlowType return_type;
static Node *write_loop, *store;
static int in_writer_loop;

static int fail(const char *reason) { if (!why) why = reason; return 0; }

static const char *ctype(GlowType t) {
    if (is_buffer_type(t)) return "const GlowCBuffer *";
    return t == GT_INT ? "int64_t" : t == GT_FLOAT ? "double" : "int";
}

static int c_name_ok(const char *s) {
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) return 0;
    return *s != 0;
}

static CVar *find_var(const char *name) {
    for (int i = var_count - 1; i >= 0; i--) if (strcmp(vars[i].name, name) == 0) return &vars[i];
    return NULL;
}

static CFunc *find_func(const char *name) {
    for (int i = 0; i < func_count; i++) if (strcmp(funcs[i].name, name) == 0) return &funcs[i];
    return NULL;
}

static int add_var(const char *name, GlowType t, int declared, int loop_var) {
    if (var_count == 256) return fail("it has more than 256 variables");
    if (!c_name_ok(name)) return fail("a variable name C cannot use");
    vars[var_count++] = (CVar){ name, t, declared, loop_var };
    return 1;
}

/* A value of type from fits a variable or parameter of type to: the same
   type, or an int where a float was declared (the check converts it). */
static int fits(GlowType from, GlowType to, int declared) {
    return from == to || (declared && to == GT_FLOAT && from == GT_INT);
}

static int new_temp(void) { return ++temps; }

static int gen_expr(Node *n, GlowType *t, char *res);

/* Both sides of a binary operator, into l and r. */
static int gen_pair(Node *n, GlowType *lt, char *l, GlowType *rt, char *r) {
    return gen_expr(n->left, lt, l) && gen_expr(n->right, rt, r);
}

static int gen_arith(Node *n, GlowType *t, char *res) {
    GlowType lt, rt;
    char l[64], r[64];
    if (!gen_pair(n, &lt, l, &rt, r)) return 0;
    if (lt == GT_BOOL || rt == GT_BOOL) return fail("arithmetic on a bool");
    int k = new_temp();
    if (n->type == NODE_DIV) {
        /* On two ints, / gives an int or a float depending on the values. */
        if (lt == GT_INT && rt == GT_INT) return fail("/ on two ints");
        bput(out, "    if ((double)%s == 0.0) return 1;\n    double t%d = (double)%s / (double)%s;\n", r, k, l, r);
        *t = GT_FLOAT;
    } else if (n->type == NODE_MOD) {
        if (lt != GT_INT || rt != GT_INT) return fail("% on a float");
        /* The sign of the result follows the divisor, as in GlowLang. */
        bput(out, "    if (%s == 0) return 1;\n    int64_t t%d = %s == -1 ? 0 : %s %% %s;\n"
                  "    if (t%d != 0 && ((t%d < 0) != (%s < 0))) t%d += %s;\n", r, k, r, l, r, k, k, r, k, r);
        *t = GT_INT;
    } else if (lt == GT_INT && rt == GT_INT) {
        const char *op = n->type == NODE_ADD ? "add" : n->type == NODE_SUB ? "sub" : "mul";
        bput(out, "    int64_t t%d;\n    if (__builtin_%s_overflow(%s, %s, &t%d)) return 1;\n", k, op, l, r, k);
        *t = GT_INT;
    } else {
        /* Above 2^53 a double can lose an integer unit on conversion or in arithmetic.
           Let the VM redo the call with exact integers in those cases. */
        const char *integer = lt == GT_INT ? l : rt == GT_INT ? r : NULL;
        if (integer && (lt == GT_INT ? n->left : n->right)->type != NODE_INT_LIT)
            bput(out, "    if (%s < -INT64_C(9007199254740992) || %s > INT64_C(9007199254740992)) return 1;\n", integer, integer);
        const char *op = n->type == NODE_ADD ? "+" : n->type == NODE_SUB ? "-" : "*";
        bput(out, "    double t%d = (double)%s %s (double)%s;\n", k, l, op, r);
        bput(out, "    if (fabs(t%d) >= 0x1p53) return 1;\n", k);
        *t = GT_FLOAT;
    }
    sprintf(res, "t%d", k);
    return 1;
}

static int gen_compare(Node *n, GlowType *t, char *res) {
    GlowType lt, rt;
    char l[64], r[64];
    if (!gen_pair(n, &lt, l, &rt, r)) return 0;
    if (lt != rt) return fail("a comparison of an int with a float");
    int eq = n->type == NODE_EQ || n->type == NODE_NEQ;
    if (lt == GT_BOOL && !eq) return fail("an order comparison of bools");
    const char *op = n->type == NODE_LT ? "<" : n->type == NODE_GT ? ">" : n->type == NODE_LTE ? "<="
                   : n->type == NODE_GTE ? ">=" : n->type == NODE_EQ ? "==" : "!=";
    int k = new_temp();
    bput(out, "    int t%d = %s %s %s;\n", k, l, op, r);
    *t = GT_BOOL;
    sprintf(res, "t%d", k);
    return 1;
}

/* and / or: the right side runs only when it decides the result. */
static int gen_logic(Node *n, GlowType *t, char *res) {
    GlowType lt, rt;
    char l[64], r[64];
    if (!gen_expr(n->left, &lt, l)) return 0;
    if (lt != GT_BOOL) return fail("and/or on a value that is not a bool");
    int k = new_temp();
    bput(out, "    int t%d = %s;\n    if (%st%d) {\n", k, l, n->type == NODE_AND ? "" : "!", k);
    if (!gen_expr(n->right, &rt, r)) return 0;
    if (rt != GT_BOOL) return fail("and/or on a value that is not a bool");
    bput(out, "    t%d = %s;\n    }\n", k, r);
    *t = GT_BOOL;
    sprintf(res, "t%d", k);
    return 1;
}

/* value when condition otherwise other: each side is generated into a
   buffer of its own, since the result's C type is known only after both. */
static int gen_cond(Node *n, GlowType *t, char *res) {
    GlowType ct, at, bt;
    char c[64], a[64], b[64];
    if (!gen_expr(n->left, &ct, c)) return 0;
    if (ct != GT_BOOL) return fail("a condition that is not a bool");
    Buf *saved = out, ba = {0}, bb = {0};
    out = &ba; int ok = gen_expr(n->right, &at, a);
    out = &bb; ok = ok && gen_expr(n->third, &bt, b);
    out = saved;
    if (ok && at != bt) ok = fail("a when/otherwise value whose two sides have different types");
    if (ok) {
        int k = new_temp();
        bput(out, "    %s t%d;\n    if (%s) {\n%s    t%d = %s;\n    } else {\n%s    t%d = %s;\n    }\n",
             ctype(at), k, c, ba.s ? ba.s : "", k, a, bb.s ? bb.s : "", k, b);
        *t = at;
        sprintf(res, "t%d", k);
    }
    free(ba.s); free(bb.s);
    return ok;
}

/* f(args) is a NODE_CALL_EXPR on the name f; a // b a NODE_CALL. */
static int gen_call(Node *n, GlowType *t, char *res) {
    if (store) return fail("a call inside a writer");
    const char *name = n->type == NODE_CALL ? n->name : n->left && n->left->type == NODE_VAR ? n->left->name : NULL;
    if (!name) return fail("a call of a value");
    if (strcmp(name, "__glow_floordiv") == 0 && n->call_arg_count == 2) {
        GlowType lt, rt;
        char l[64], r[64];
        if (!gen_expr(n->call_args[0], &lt, l) || !gen_expr(n->call_args[1], &rt, r)) return 0;
        if (lt != GT_INT || rt != GT_INT) return fail("// on a float");
        int k = new_temp();
        bput(out, "    if (%s == 0 || (%s == INT64_MIN && %s == -1)) return 1;\n"
                  "    int64_t t%d = %s / %s;\n    if (%s %% %s != 0 && ((%s < 0) != (%s < 0))) t%d--;\n",
             r, l, r, k, l, r, l, r, l, r, k);
        *t = GT_INT;
        sprintf(res, "t%d", k);
        return 1;
    }
    CFunc *f = find_func(name);
    if (!f || find_var(name)) return fail("a call of a function that does not go to C");
    if (!f->ok) return fail("a call of a function that stays GlowLang");
    if (f->destination) return fail("a call to a buffer writer");
    if (n->call_arg_count != f->def->func_param_count) return fail("a call with the wrong number of arguments");
    Buf args = {0};
    for (int i = 0; i < n->call_arg_count; i++) {
        GlowType at;
        char a[64];
        if (n->call_args[i]->type == NODE_KWARG || n->call_args[i]->type == NODE_SPREAD) { free(args.s); return fail("a call with a named or spread argument"); }
        if (!gen_expr(n->call_args[i], &at, a)) { free(args.s); return 0; }
        if (!fits(at, f->def->param_types[i], 1)) { free(args.s); return fail("a call with an argument of the wrong type"); }
        bput(&args, "%s, ", a);
    }
    int k = new_temp();
    bput(out, "    %s t%d;\n    if (g_%s(%s&t%d)) return 1;\n", ctype(f->def->decl_type), k, f->name, args.s ? args.s : "", k);
    free(args.s);
    *t = f->def->decl_type;
    sprintf(res, "t%d", k);
    return 1;
}

static int gen_expr(Node *n, GlowType *t, char *res) {
    switch (n->type) {
        case NODE_INT_LIT:
            if (!IS_INT(n->value)) return fail("an int literal past 47 bits");
            *t = GT_INT;
            sprintf(res, "INT64_C(%lld)", (long long)AS_INT(n->value));
            return 1;
        case NODE_FLOAT_LIT:
            *t = GT_FLOAT;
            sprintf(res, "((double)%.17g)", AS_FLOAT(n->value));
            return 1;
        case NODE_BOOL_LIT:
            *t = GT_BOOL;
            strcpy(res, AS_BOOL(n->value) ? "1" : "0");
            return 1;
        case NODE_INDEX: {
            if (store && (!in_writer_loop || !n->right || n->right->type != NODE_VAR ||
                          strcmp(n->right->name, write_loop->name))) return fail("a read outside the current element");
            if (n->name || n->left->type != NODE_VAR) return fail("an unsupported indexed expression");
            CVar *v = find_var(n->left->name);
            if (!v || !is_buffer_type(v->type)) return fail("indexing a value other than a buffer parameter");
            GlowType it;
            char index[64];
            if (!gen_expr(n->right, &it, index)) return 0;
            if (it != GT_INT) return fail("a buffer index not declared int");
            static const char *const element[BUF_DTYPE_COUNT] = {
                [BUF_FLOAT32] = "float", [BUF_FLOAT16] = "uint16_t", [BUF_INT32] = "int32_t",
                [BUF_INT8] = "int8_t", [BUF_UINT8] = "uint8_t"
            };
            BufferDtype dtype = v->type - GT_BUFFER;
            *t = dtype == BUF_FLOAT32 || dtype == BUF_FLOAT16 ? GT_FLOAT : GT_INT;
            int pos = new_temp(), k = new_temp();
            bput(out, "    int64_t t%d = %s;\n    if (t%d < 0) t%d += v_%s->count;\n"
                      "    if ((uint64_t)t%d >= (uint64_t)v_%s->count) return 1;\n",
                 pos, index, pos, pos, v->name, pos, v->name);
            bput(out, "    %s t%d = %s(((const %s *)v_%s->data)[t%d]);\n",
                 ctype(*t), k, dtype == BUF_FLOAT16 ? "glow_half_to_double" : "", element[dtype], v->name, pos);
            sprintf(res, "t%d", k);
            return 1;
        }
        case NODE_VAR: {
            CVar *v = find_var(n->name);
            if (!v) return fail(strcmp(n->name, "none") == 0 ? "none (a parameter default, or a bare return)"
                                                             : "a name that is not a variable of the function");
            if (is_buffer_type(v->type)) return fail("using a buffer other than for indexed reads");
            *t = v->type;
            sprintf(res, "v_%s", v->name);
            return 1;
        }
        case NODE_ADD: case NODE_SUB: case NODE_MUL: case NODE_DIV: case NODE_MOD:
            return gen_arith(n, t, res);
        case NODE_LT: case NODE_GT: case NODE_LTE: case NODE_GTE: case NODE_EQ: case NODE_NEQ:
            return gen_compare(n, t, res);
        case NODE_AND: case NODE_OR:
            return gen_logic(n, t, res);
        case NODE_NOT: {
            char a[64];
            if (!gen_expr(n->left, t, a)) return 0;
            if (*t != GT_BOOL) return fail("not on a value that is not a bool");
            int k = new_temp();
            bput(out, "    int t%d = !%s;\n", k, a);
            sprintf(res, "t%d", k);
            return 1;
        }
        case NODE_NEG: {
            char a[64];
            if (!gen_expr(n->left, t, a)) return 0;
            if (*t == GT_BOOL) return fail("- on a bool");
            int k = new_temp();
            if (*t == GT_INT) bput(out, "    if (%s == INT64_MIN) return 1;\n", a);
            bput(out, "    %s t%d = -%s;\n", ctype(*t), k, a);
            sprintf(res, "t%d", k);
            return 1;
        }
        case NODE_COND:
            return gen_cond(n, t, res);
        case NODE_CALL: case NODE_CALL_EXPR:
            return gen_call(n, t, res);
        default:
            return fail("an operation that has no C form yet");
    }
}

/* Store the value res of type t in variable name. */
static int gen_store(const char *name, GlowType t, const char *res) {
    CVar *v = find_var(name);
    if (!v) return fail("an assignment to a name that is not a variable of the function");
    if (v->loop_var) return fail("an assignment to a for loop's variable");
    if (!fits(t, v->type, v->declared)) return fail("a variable that would change its type");
    bput(out, "    v_%s = %s;\n", name, res);
    return 1;
}

static int gen_stmt(Node *n);

/* A block: its new variables end with it. */
static int gen_block(Node *n) {
    int saved = var_count;
    bput(out, "    {\n");
    int ok = !n || gen_stmt(n);
    bput(out, "    }\n");
    var_count = saved;
    return ok;
}

static int gen_stmt(Node *n) {
    if (!n) return 1;
    GlowType t;
    char res[64];
    switch (n->type) {
        case NODE_SEQ:
            return gen_stmt(n->left) && gen_stmt(n->right);
        case NODE_INDEX_ASSIGN: {
            if (n != store || !in_writer_loop) return fail("an indexed write cannot be replayed");
            CVar *dst = find_var(n->left->name);
            if (!dst || !is_buffer_type(dst->type)) return fail("not a buffer destination");
            if (!gen_expr(n->third, &t, res)) return 0;
            if (t == GT_BOOL) return fail("a boolean store");
            bput(out, "    if (v_%s >= v_%s->count) return 1;\n", write_loop->name, dst->name);
            const char *ct;
            if (dst->type == GT_BUFFER + BUF_FLOAT32) ct = "float";
            else if (dst->type == GT_BUFFER + BUF_UINT8 && t == GT_INT) {
                ct = "uint8_t";
                bput(out, "    if ((uint64_t)%s > 255) return 1;\n", res);
            } else return fail("unsupported store conversion");
            bput(out, "    if (commit) ((%s *)v_%s->data)[v_%s] = (%s)%s%s;\n",
                 ct, dst->name, write_loop->name, ct,
                 dst->type == GT_BUFFER + BUF_FLOAT32 ? "(double)" : "", res);
            return 1;
        }
        case NODE_COMPOUND_INDEX:
            return fail("an indexed write cannot be replayed");
        case NODE_CHECK_TYPE:
            return 1;   /* a typed parameter: C gets it unboxed by that type */
        case NODE_LET: {
            if (!gen_expr(n->left, &t, res)) return 0;
            if (find_var(n->name)) {
                CVar *v = find_var(n->name);
                if (n->decl_type && n->decl_type != v->type) return fail("a let that changes a variable's type");
                return gen_store(n->name, t, res);
            }
            GlowType vt = n->decl_type ? n->decl_type : t;
            if (!fits(t, vt, n->decl_type != 0)) return fail("a let whose value does not have the declared type");
            if (!add_var(n->name, vt, n->decl_type != 0, 0)) return 0;
            bput(out, "    %s v_%s = %s;\n", ctype(vt), n->name, res);
            return 1;
        }
        case NODE_ASSIGN:
            return gen_expr(n->left, &t, res) && gen_store(n->name, t, res);
        case NODE_COMPOUND_ADD: case NODE_COMPOUND_SUB: case NODE_COMPOUND_MUL:
        case NODE_COMPOUND_DIV: case NODE_COMPOUND_MOD: {
            Node var = { .type = NODE_VAR, .name = n->name };
            Node op = { .type = n->type == NODE_COMPOUND_ADD ? NODE_ADD : n->type == NODE_COMPOUND_SUB ? NODE_SUB
                              : n->type == NODE_COMPOUND_MUL ? NODE_MUL : n->type == NODE_COMPOUND_DIV ? NODE_DIV : NODE_MOD,
                        .left = &var, .right = n->left };
            return gen_arith(&op, &t, res) && gen_store(n->name, t, res);
        }
        case NODE_IF: {
            if (!gen_expr(n->left, &t, res)) return 0;
            if (t != GT_BOOL) return fail("a condition that is not a bool");
            bput(out, "    if (%s)\n", res);
            if (!gen_block(n->right)) return 0;
            if (!n->third) return 1;
            bput(out, "    else\n");
            return gen_block(n->third);
        }
        case NODE_WHILE: {
            if (store) return fail("a while loop in a writer");
            /* The condition is worked out again before each round. */
            bput(out, "    for (;;) {\n");
            int saved = var_count;
            if (!gen_expr(n->left, &t, res)) return 0;
            if (t != GT_BOOL) return fail("a condition that is not a bool");
            bput(out, "    if (!%s) break;\n", res);
            loop_depth++;
            int ok = gen_block(n->right);
            loop_depth--;
            var_count = saved;
            bput(out, "    }\n");
            return ok;
        }
        case NODE_FOR_RANGE: {
            GlowType st, et;
            char s[64], e[64];
            if (find_var(n->name)) return fail("a for loop over a variable that already exists");
            bput(out, "    {\n");
            if (!gen_expr(n->left, &st, s) || !gen_expr(n->right, &et, e)) return 0;
            if (st != GT_INT || et != GT_INT) return fail("a for loop whose bounds are not ints");
            if (store) {
                if (n != write_loop) return fail("multiple loops in a writer");
                bput(out, "    if (%s < 0) return 1;\n", s);
                in_writer_loop = 1;
            }
            /* The body can reassign the variable used as the upper bound. */
            int bound = new_temp();
            bput(out, "    int64_t t%d = %s;\n", bound, e);
            /* GlowLang goes past the end with a big int; C would overflow. */
            bput(out, "    if (t%d == INT64_MAX) return 1;\n    for (int64_t v_%s = %s; v_%s <= t%d; v_%s++) {\n",
                 bound, n->name, s, n->name, bound, n->name);
            int saved = var_count;
            if (!add_var(n->name, GT_INT, 0, 1)) return 0;
            loop_depth++;
            int ok = gen_block(n->third);
            in_writer_loop = 0;
            loop_depth--;
            var_count = saved;
            bput(out, "    }\n    }\n");
            return ok;
        }
        case NODE_STOP:
        case NODE_SKIP:
            if (!loop_depth) return fail("stop or skip outside a loop");
            bput(out, n->type == NODE_STOP ? "    break;\n" : "    continue;\n");
            return 1;
        case NODE_RETURN:
            if (!gen_expr(n->left, &t, res)) return 0;
            if (!fits(t, return_type, 1)) return fail("a return value of the wrong type");
            bput(out, "    *result = %s;\n    return 0;\n", res);
            return 1;
        default:
            return fail("a statement that has no C form yet");
    }
}

static int sig_type_ok(GlowType t) { return t == GT_INT || t == GT_FLOAT || t == GT_BOOL; }

/* Why the definition can never go to C, or NULL. */
static const char *signature_problem(Node *d) {
    if (!c_name_ok(d->name)) return "a name C cannot use";
    if (!sig_type_ok(d->decl_type)) return "its return value is not declared int, float or bool";
    if (d->has_rest) return "a rest parameter";
    if (d->func_param_count > 15) return "more than 15 parameters";
    for (int i = 0; i < d->func_param_count; i++)
        if (!d->param_types || (!sig_type_ok(d->param_types[i]) && !is_buffer_type(d->param_types[i]))) return "a parameter not declared int, float, bool or a typed buffer";
    return NULL;
}

/* static int g_<name><suffix>(<parameters>, <return type> *result) */
static void prototype(Buf *b, CFunc *f, const char *suffix) {
    bput(b, "static int g_%s%s(", f->name, suffix);
    for (int i = 0; i < f->def->func_param_count; i++)
        bput(b, "%s v_%s, ", ctype(f->def->param_types[i]), f->def->func_params[i]);
    if (f->destination && *suffix) bput(b, "int commit, ");
    bput(b, "%s *result)", ctype(f->def->decl_type));
}

/* A last store prevents reads from seeing different values on the two
   passes. gen_stmt rejects any other loop or store in this function. */
static void find_store(Node *stmt, CFunc *f) {
    if (!stmt) return;
    if (stmt->type == NODE_SEQ) {
        find_store(stmt->left, f);
        find_store(stmt->right, f);
    } else if (stmt->type == NODE_FOR_RANGE) {
        Node *last = stmt->third;
        while (last && last->type == NODE_SEQ) last = last->right;
        if (last && last->type == NODE_INDEX_ASSIGN && !last->name && last->left->type == NODE_VAR &&
            last->right && last->right->type == NODE_VAR && !strcmp(last->right->name, stmt->name)) {
            store = last;
            write_loop = stmt;
            f->destination = last->left->name;
        }
    }
}

static int gen_func(CFunc *f, Buf *b) {
    Node *d = f->def;
    store = write_loop = NULL;
    in_writer_loop = 0;
    find_store(d->left, f);
    var_count = 0; temps = 0; loop_depth = 0; why = NULL;
    return_type = d->decl_type;
    for (int i = 0; i < d->func_param_count; i++)
        if (!add_var(d->func_params[i], d->param_types[i], 1, 0)) return 0;
    out = b;
    prototype(b, f, "_body");
    bput(b, " {\n");
    if (!gen_stmt(d->left)) return 0;
    /* Falling off the end returns none, which the GlowLang body reports. */
    bput(b, "    return 1;\n}\n");
    return 1;
}

/* Top-level definitions of name, and whether the top level assigns it. */
static void count_defs(Node *n, const char *name, int *defs, int *assigned) {
    if (!n) return;
    switch (n->type) {
        case NODE_FUNC_DEF:
            if (n->name && strcmp(n->name, name) == 0) (*defs)++;
            return;   /* its body is not the top level */
        case NODE_LAMBDA: case NODE_CLASS: case NODE_TRAIT:
            return;
        case NODE_ASSIGN: case NODE_LET: case NODE_FOR_EACH: case NODE_FOR_RANGE:
            if (n->name && strcmp(n->name, name) == 0) (*assigned)++;
            break;
        default: break;
    }
    count_defs(n->left, name, defs, assigned);
    count_defs(n->right, name, defs, assigned);
    count_defs(n->third, name, defs, assigned);
}

static void collect(Node *n) {
    if (!n) return;
    if (n->type == NODE_SEQ) { collect(n->left); collect(n->right); return; }
    if (n->type != NODE_FUNC_DEF || !n->name) return;
    funcs = realloc(funcs, sizeof(CFunc) * (size_t)(func_count + 1));
    funcs[func_count++] = (CFunc){ n, n->name, NULL, 1, NULL };
}

int glow_cgen_write(Node *root, const char *c_path) {
    funcs = NULL; func_count = 0;
    collect(root);
    for (int i = 0; i < func_count; i++) {
        CFunc *f = &funcs[i];
        int defs = 0, assigned = 0;
        count_defs(root, f->name, &defs, &assigned);
        const char *p = signature_problem(f->def);
        if (p) { f->ok = 0; f->why = p; }
        else if (defs > 1 || assigned) { f->ok = 0; f->why = "the name is defined more than once or assigned"; }
    }
    /* A function that calls one that stays GlowLang stays GlowLang too:
       repeat until nothing changes. */
    Buf *bodies = calloc((size_t)(func_count ? func_count : 1), sizeof(Buf));
    for (int changed = 1; changed; ) {
        changed = 0;
        for (int i = 0; i < func_count; i++) {
            if (!funcs[i].ok) continue;
            bodies[i].len = 0;
            if (!gen_func(&funcs[i], &bodies[i])) { funcs[i].ok = 0; funcs[i].why = why; changed = 1; }
        }
    }
    int n_c = 0;
    Buf c = {0};
    bput(&c, "/* Generated by glowlang build --c. */\n#include <stdint.h>\n#include <math.h>\n#include \"glowlang_embed.h\"\n\n"
             "int glow_main(int argc, char **argv);\n\n"
             "/* C recursion stops here; the GlowLang body goes deeper or reports it. */\n"
             "static _Thread_local int depth;\n\n");
    for (int i = 0; i < func_count; i++) if (funcs[i].ok) { prototype(&c, &funcs[i], ""); bput(&c, ";\n"); }
    for (int i = 0; i < func_count; i++) {
        CFunc *f = &funcs[i];
        if (!f->ok) { printf("  %s stays GlowLang: %s\n", f->name, f->why); continue; }
        printf("  %s goes to C\n", f->name);
        n_c++;
        bput(&c, "\n%s", bodies[i].s);
        prototype(&c, f, "");
        if (f->destination) {
            bput(&c, " {\n");
            for (int k = 0; k < f->def->func_param_count; k++) {
                if (!is_buffer_type(f->def->param_types[k])) continue;
                const char *arg = f->def->func_params[k];
                bput(&c, "    if (!v_%s->owner) return 1;\n", arg);
                if (strcmp(arg, f->destination) != 0)
                    bput(&c, "    if (v_%s->owner == v_%s->owner && v_%s->data != v_%s->data) return 1;\n",
                         arg, f->destination, arg, f->destination);
            }
            /* No mapped or shared inputs, or shifted aliases. Reads use the nonnegative
               loop counter, so earlier writes cannot affect later iterations. */
            bput(&c, "    for (int commit = 0; commit <= 1; commit++) {\n        if (g_%s_body(", f->name);
            for (int k = 0; k < f->def->func_param_count; k++) bput(&c, "v_%s, ", f->def->func_params[k]);
            bput(&c, "commit, result)) return 1;\n    }\n    return 0;\n}\n");
        } else {
            bput(&c, " {\n    if (depth >= 5000) return 1;\n    depth++;\n    int declined = g_%s_body(", f->name);
            for (int k = 0; k < f->def->func_param_count; k++) bput(&c, "v_%s, ", f->def->func_params[k]);
            bput(&c, "result);\n    depth--;\n    return declined;\n}\n");
        }
        bput(&c, "static int c_%s(const GlowCValue *a, GlowCValue *r) {\n", f->name);
        for (int k = 0; k < f->def->func_param_count; k++) {
            GlowType pt = f->def->param_types[k];
            if (is_buffer_type(pt)) bput(&c, "    if (a[%d].buffer->dtype != %d) return 1;\n", k, (int)pt - GT_BUFFER);
        }
        bput(&c, "    return g_%s(", f->name);
        for (int k = 0; k < f->def->func_param_count; k++) {
            GlowType pt = f->def->param_types[k];
            bput(&c, "a[%d].%s, ", k, pt == GT_INT ? "i" : pt == GT_FLOAT ? "f" : pt == GT_BOOL ? "b" : "buffer");
        }
        GlowType rt = f->def->decl_type;
        bput(&c, "&r->%s);\n}\n", rt == GT_INT ? "i" : rt == GT_FLOAT ? "f" : "b");
    }
    bput(&c, "\nint main(int argc, char **argv) {\n");
    for (int i = 0; i < func_count; i++)
        if (funcs[i].ok) bput(&c, "    glow_embed_set_c_body(\"%s\", c_%s);\n", funcs[i].name, funcs[i].name);
    bput(&c, "    return glow_main(argc, argv);\n}\n");
    for (int i = 0; i < func_count; i++) free(bodies[i].s);
    free(bodies);
    free(funcs);
    FILE *f = fopen(c_path, "w");
    int bad = !f || fwrite(c.s, 1, c.len, f) != c.len;
    if (f && fclose(f) != 0) bad = 1;
    free(c.s);
    if (bad) { fprintf(stderr, "glowlang build: could not write %s\n", c_path); return -1; }
    return n_c;
}

/* Compile c_path into exe_path with the C compiler, against the runtime
   library and glowlang_embed.h in lib_dir (the folder of this glowlang,
   where the build and the downloads put them). */
int glow_cgen_link(const char *c_path, const char *lib_dir, const char *exe_path) {
    char lib[1200], inc[1200];
    const char *cc = getenv("CC");
#ifdef _WIN32
    /* clang-cl, because the generated code uses __builtin_*_overflow. The
       library holds OpenSSL and SQLite too; these are the Windows libraries
       it needs. /MT and /STACK match glowlang.exe (CMakeLists.txt). The
       libraries go after /link: clang-cl takes /Fo<file> for one input only. */
    char out[1200], obj[1200];
    if (!cc || !*cc) cc = "clang-cl";
    snprintf(lib, sizeof lib, "%s\\libglowlang.lib", lib_dir);
    snprintf(inc, sizeof inc, "/I%s", lib_dir);
    snprintf(out, sizeof out, "/Fe%s", exe_path);
    snprintf(obj, sizeof obj, "/Fo%s.obj", c_path);
    char *argv[] = { (char *)cc, "/nologo", "/O2", "/MT", inc, (char *)c_path, out, obj, "/link", lib,
                     "ws2_32.lib", "crypt32.lib", "advapi32.lib", "user32.lib", "shell32.lib", "dbghelp.lib",
                     "/STACK:536870912,4194304", NULL };
#else
    if (!cc || !*cc) cc = "cc";
    snprintf(lib, sizeof lib, "%s/libglowlang.a", lib_dir);
    snprintf(inc, sizeof inc, "-I%s", lib_dir);
    /* The libraries libglowlang.a itself uses (Makefile: CFLAGS, LDFLAGS).
       On macOS it holds OpenSSL (CMakeLists.txt). Without the second option
       GCC may round a * b + c once instead of twice where the CPU can, as
       every ARM64 one can, and glowlang run prints other digits. */
    char *argv[] = { (char *)cc, "-O2", "-ffp-contract=off", inc, (char *)c_path, lib, "-o", (char *)exe_path,
                     "-lm", "-pthread", "-lsqlite3",
#ifdef __APPLE__
                     "-framework", "CoreServices",
#else
                     "-lssl", "-lcrypto", "-ldl",
#endif
                     NULL };
#endif
    FILE *f = fopen(lib, "rb");
    if (!f) {
        fprintf(stderr, "glowlang build --c: %s is missing; it comes with the downloads, "
                        "and the CMake build (or `make lib` on Linux) makes it\n", lib);
        return 1;
    }
    fclose(f);
    char err[1200];
    int code = glow_run_program(argv, err, sizeof err);
#ifdef _WIN32
    remove(obj + 3);
#endif
    if (code < 0) {
        fprintf(stderr, "glowlang build --c: could not run the C compiler: %s (set CC to choose one)\n", err);
        return 1;
    }
    if (code != 0) {
        fprintf(stderr, "glowlang build --c: the C compiler failed on %s\n", c_path);
        return 1;
    }
    return 0;
}
