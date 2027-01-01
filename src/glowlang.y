%code requires {
    #include "glowlang.h"
}

%{#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#define access _access
#else
#ifndef _WIN32
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#endif
#endif
#include "glowlang.h"
#include "lsp.h"
#include "version.h"

extern int yylex(void);
extern void lexer_cleanup(void);
extern void lexer_block_pop(void);
extern void lexer_block_reset(void);

#ifdef _WIN32
#include <windows.h>
#endif
/* Callers pass max_len one short of their buffer and NUL-terminate at the
   returned length themselves. */
static int get_self_exe_path(char *path, size_t max_len) {
    return glow_self_exe_path(path, max_len + 1);
}
/* A parameter with a default (`func f(a, b = 2)`) starts the body with
   `when b is none: b = 2`. A missing argument arrives as none, so the
   default is used both when it is left out and when none is passed. */
static Node *with_param_defaults(int count, char **names, struct Node **defaults, Node *body) {
    Node *prologue = NULL;
    for (int i = 0; i < count; i++) {
        if (!defaults || !defaults[i]) continue;
        Node *missing = newBinOp(NODE_EQ, newVarNode(names[i]), newVarNode(intern_string("none")));
        Node *set = newIfNode(missing, newAssignNode(names[i], defaults[i]), NULL);
        prologue = prologue ? newSeqNode(prologue, set) : set;
    }
    if (!prologue) return body;
    return body ? newSeqNode(prologue, body) : prologue;
}
/* Checks for the parameters declared with a type, ahead of body. They run
   after the defaults (with_param_defaults goes around this), so a typed
   parameter with a default is checked with its default. */
static Node *with_param_checks(const char *func, int count, char **names, GlowType *types, Node *body) {
    Node *checks = NULL;
    for (int i = 0; i < count; i++) {
        if (!types || !types[i]) continue;
        Node *c = node_new(NODE_CHECK_TYPE);
        c->name = names[i];
        c->decl_type = types[i];
        char what[256];
        snprintf(what, sizeof what, "%s: %s", func, names[i]);
        c->second_name = intern_string(what);
        checks = checks ? newSeqNode(checks, c) : c;
    }
    if (!checks) return body;
    return body ? newSeqNode(checks, body) : checks;
}
/* The body of a function with parameters: defaults first, then checks. */
#define PARAM_BODY(func, params, body) \
    with_param_defaults((params).count, (params).names, (params).defaults, \
                        with_param_checks((func), (params).count, (params).names, (params).types, (body)))
#define ONE_PARAM(out, name, dflt, rest_bits, type) do { \
    (out).count = 1; (out).rest = (rest_bits); \
    (out).names = arena_alloc(sizeof(char*)); (out).names[0] = (char*)intern_string(name); \
    (out).defaults = arena_alloc(sizeof(Node*)); (out).defaults[0] = (dflt); \
    (out).types = arena_alloc(sizeof(GlowType)); (out).types[0] = (type); } while (0)
/* A syntax error about a statement that starts on `line`. By the time a
   rule is reduced the lexer has read past the statement's newline, so
   yyerror alone would name the next line. */
static void error_at(int line, const char *msg) {
    int saved = line_num;
    if (line > 0) line_num = line;
    yyerror(msg);
    line_num = saved;
}
/* target = value. A slice target (xs[1:3] = items) calls the runtime's
   slice assignment; only names, x[i], x.name and slices can be assigned. */
static Node *assign_node(Node *target, Node *value) {
    if (target->type == NODE_VAR) return newAssignNode(target->name, value);
    if (target->type == NODE_INDEX) {
        target->type = NODE_INDEX_ASSIGN; target->third = value;
        return target;
    }
    if (target->type == NODE_SLICE) {
        Node **args = arena_alloc(sizeof(Node*) * 5);
        args[0] = target->left;
        args[1] = target->right ? target->right : newVarNode(intern_string("none"));
        args[2] = target->third ? target->third : newVarNode(intern_string("none"));
        args[3] = target->comp_expr ? target->comp_expr : newVarNode(intern_string("none"));
        args[4] = value;
        Node *call = node_new(NODE_CALL);
        call->name = intern_string("__glow_slice_set");
        call->call_args = args; call->call_arg_count = 5; call->line = target->line;
        return newExprStmtNode(call);
    }
    error_at(target->line, "Can only assign to a name, a list item or field (x[i], x.name) or a slice");
    return NULL;
}
/* Puts else_part at the end of an eif chain: the else branch of its last
   if. Returns the chain (or else_part when there is no chain). */
static Node *attach_else(Node *chain, Node *else_part) {
    if (!chain) return else_part;
    Node *last = chain;
    while (last->third) last = last->third;
    last->third = else_part;
    return chain;
}
/* Optional chains. a?.b starts one: a NODE_OPTCHAIN whose right is the
   access built on a placeholder for a's value. A following .c, (args) or
   [i] extends that inner access, so a?.b.c is none when a is none instead
   of failing on none.c. Parentheses close the chain. */
static Node *chain_base(Node *p) { return (p->type == NODE_OPTCHAIN && !p->closed) ? p->right : p; }
static Node *chain_put(Node *p, Node *n) {
    if (p->type == NODE_OPTCHAIN && !p->closed) { p->right = n; return p; }
    return n;
}
static Node *opt_start(Node *obj, Node *access) {
    Node *opt = node_new(NODE_OPTCHAIN);
    opt->left = obj; opt->right = access; opt->third = access->left; opt->line = obj->line;
    return opt;
}
/* ---- match ----
   match subject:
       case pattern, pattern when guard:
           body
       otherwise:
           body
   end
   becomes ordinary statements: the subject is computed once into a hidden
   variable, and each case is `if not matched and <pattern test>:`, which
   binds the pattern's names, checks the guard, then sets matched and runs
   its body. As in Python, a bare name captures the value (`none` is the
   value none), `_` matches anything, a list pattern [a, 0, ...rest, z]
   checks the items and captures its names, and anything else (a number,
   text, Color.RED, an expression) is compared with ==. */
static int match_count = 0;
static Node *helper_call(const char *fn, Node **args, int count, int line);
static Node *and_node(Node *a, Node *b) { return !a ? b : !b ? a : newBinOp(NODE_AND, a, b); }
static Node *index_node(Node *coll, Node *idx) {
    Node *n = node_new(NODE_INDEX); n->left = coll; n->right = idx; n->line = coll->line;
    return n;
}
static int is_wildcard(Node *p) { return p->type == NODE_VAR && strcmp(p->name, "_") == 0; }
static int is_capture(Node *p) { return p->type == NODE_VAR && strcmp(p->name, "_") != 0 && strcmp(p->name, "none") != 0; }
/* The items of a list pattern, or NULL when p is not one. */
static Node **list_pattern_items(Node *p, int *count) {
    if (p->type == NODE_LIST_LITERAL) { *count = p->element_count; return p->elements; }
    if (p->type == NODE_CALL && p->name && strcmp(p->name, "__glow_concat") == 0 && p->elements) {
        *count = p->element_count; return p->elements;
    }
    return NULL;
}
/* The test for pattern p against the value subj (NULL means always), and
   the assignments its names make (appended to *binds). */
static Node *pattern_test(Node *p, Node *subj, Node **binds) {
    int count;
    Node **items = list_pattern_items(p, &count);
    if (!items) {
        if (is_wildcard(p)) return NULL;
        if (is_capture(p)) { *binds = newSeqNode(*binds, newAssignNode(p->name, subj)); return NULL; }
        return newBinOp(NODE_EQ, subj, p);
    }
    int rest = -1;
    for (int i = 0; i < count; i++) {
        if (items[i]->type == NODE_SPREAD) {
            if (rest >= 0 || items[i]->left->type != NODE_VAR) { error_at(p->line, "A list pattern can have one ...name"); return NULL; }
            rest = i;
        }
    }
    int fixed = rest >= 0 ? count - 1 : count;
    /* __glow_list_len(x): len(x) for a list, -1 for anything else. */
    Node **la = arena_alloc(sizeof(Node*));
    la[0] = subj;
    Node *len = helper_call("__glow_list_len", la, 1, p->line);
    Node *test = newBinOp(rest >= 0 ? NODE_GTE : NODE_EQ, len, newIntNode(fixed));
    for (int i = 0; i < count; i++) {
        if (i == rest) {
            Node *name = items[i]->left;
            if (is_wildcard(name)) continue;
            int after = count - 1 - rest;
            Node *sl = node_new(NODE_SLICE);
            sl->left = subj; sl->right = newIntNode(rest);
            sl->third = after > 0 ? newIntNode(-after) : NULL;
            *binds = newSeqNode(*binds, newAssignNode(name->name, sl));
            continue;
        }
        Node *elem = index_node(subj, newIntNode(rest >= 0 && i > rest ? i - count : i));
        Node *it = items[i];
        if (is_wildcard(it)) continue;
        if (is_capture(it)) { *binds = newSeqNode(*binds, newAssignNode(it->name, elem)); continue; }
        test = and_node(test, pattern_test(it, elem, binds));
    }
    return test;
}
/* One case: its patterns (a list node of them), guard and body. */
static Node *case_node(Node **pats, int npats, Node *guard, Node *body, int line) {
    Node *c = node_new(NODE_SEQ);   /* a holder; match_node takes it apart */
    c->elements = pats; c->element_count = npats; c->comp_filter = guard; c->right = body; c->line = line;
    return c;
}
static Node *match_node(Node *subject, Node *cases, Node *otherwise_body, int line) {
    char buf[48];
    snprintf(buf, sizeof buf, "__match_%d", match_count);
    const char *sv = intern_string(buf);
    snprintf(buf, sizeof buf, "__matched_%d", match_count++);
    const char *mv = intern_string(buf);
    Node *setup = node_new(NODE_LET); setup->name = sv; setup->left = subject; setup->line = line;
    Node *flag = node_new(NODE_LET); flag->name = mv; flag->left = newBoolNode(0); flag->line = line;
    Node *out = newSeqNode(setup, flag);
    for (Node *c = cases; c; c = c->third) {
        Node *test = NULL, *binds = NULL;
        int always = 0;
        for (int i = 0; i < c->element_count; i++) {
            Node *b = NULL;
            Node *t = pattern_test(c->elements[i], newVarNode(sv), &b);
            if (b && c->element_count > 1) { error_at(c->line, "A case with several patterns cannot capture names"); return NULL; }
            binds = newSeqNode(binds, b);
            if (!t) always = 1;
            else test = test ? newBinOp(NODE_OR, test, t) : t;
        }
        if (always) test = NULL;
        Node *mark = newAssignNode(mv, newBoolNode(1));
        Node *run = newSeqNode(mark, c->right);
        Node *body = newSeqNode(binds, c->comp_filter ? newIfNode(c->comp_filter, run, NULL) : run);
        Node *not_done = newBinOp(NODE_NOT, newVarNode(mv), NULL);
        out = newSeqNode(out, newIfNode(and_node(not_done, test), body, NULL));
    }
    if (otherwise_body) out = newSeqNode(out, newIfNode(newBinOp(NODE_NOT, newVarNode(mv), NULL), otherwise_body, NULL));
    return out;
}
/* Adds a case at the end of the chain (linked through third). */
static Node *add_case(Node *chain, Node *c) {
    if (!chain) return c;
    Node *last = chain;
    while (last->third) last = last->third;
    last->third = c;
    return chain;
}

/* enum name: members (chained through third, each with its value or NULL
   in left). The names must differ. */
static Node *enum_node(const char *name, Node *members) {
    for (Node *a = members; a; a = a->third)
        for (Node *b = a->third; b; b = b->third)
            if (strcmp(a->name, b->name) == 0) {
                char msg[160];
                snprintf(msg, sizeof msg, "enum %.60s has %.60s twice", name, a->name);
                error_at(a->line, msg);
                return NULL;
            }
    Node *e = node_new(NODE_ENUM);
    e->name = intern_string(name); e->left = members; e->line = members ? members->line : line_num;
    return e;
}
/* target op= value: target = target op value. For a field or item
   (x.name op= v, x[i] op= v) x and i are worked out once, as in Python: a
   NODE_COMPOUND_INDEX computes them into registers, then reads the old
   value, computes the new one and stores it. op is a binary node type.
   Errors name the statement's own line (yyerror
   would name the next one: the lexer has already read the newline). */
static Node *compound_assign(Node *target, NodeType op, Node *value) {
    if (target->type == NODE_VAR) {
        Node *a = newAssignNode(target->name, newBinOp(op, newVarNode(target->name), value));
        a->line = target->line;
        return a;
    }
    if (target->type != NODE_INDEX) {
        error_at(target->line, "Compound assignment target must be a variable, a field or an item (x, x.name or x[i])");
        return NULL;
    }
    Node *obj = node_new(NODE_REG), *key = target->name ? NULL : node_new(NODE_REG);
    obj->line = target->line;
    if (key) key->line = target->line;
    Node *old = node_new(NODE_INDEX);
    old->left = obj; old->right = key; old->name = target->name; old->line = target->line;
    Node *store = node_new(NODE_INDEX_ASSIGN);
    store->left = obj; store->right = key; store->name = target->name; store->line = target->line;
    store->third = newBinOp(op, old, value);
    Node *c = node_new(NODE_COMPOUND_INDEX);
    c->left = target->left; c->right = target->name ? NULL : target->right;
    c->third = store; c->comp_expr = obj; c->comp_filter = key;
    c->line = target->line;
    return c;
}
/* `a, b = values` and `let a, b = values`. Each target becomes an ordinary
   assignment (or let, or a[i] / obj.x store) of a value the compiler has
   already placed in a register (NODE_REG), so names follow the usual
   local/global rules. One value must be a list of exactly that many items;
   several values (`a, b = b, a`) are all evaluated before any is stored and
   need no list at run time. */
static Node *list_node(Node **items, int count, int line);
static Node *unpack_node(Node **targets, int count, Node **values, int nvalues, int is_let, int line) {
    char msg[96];
    if (count > 255) { error_at(line, "Too many names to unpack (at most 255)"); return NULL; }
    /* One name may be ...rest: it gets the items the others leave. */
    int rest = -1;
    for (int i = 0; i < count; i++) {
        if (targets[i]->type != NODE_SPREAD) continue;
        if (rest >= 0) { error_at(line, "Only one name can be ...rest"); return NULL; }
        rest = i;
        targets[i] = targets[i]->left;
    }
    if (rest >= 0 && nvalues > 1) {
        /* a, ...b = 1, 2, 3: the values become one list (made from a copy:
           the list must not hold itself). */
        Node **items = arena_alloc(sizeof(Node*) * nvalues);
        for (int i = 0; i < nvalues; i++) items[i] = values[i];
        Node *whole = list_node(items, nvalues, line);
        if (!whole) return NULL;
        values = arena_alloc(sizeof(Node*));
        values[0] = whole;
        nvalues = 1;
    }
    if (nvalues > 1 && nvalues != count) {
        snprintf(msg, sizeof msg, "%d names but %d values", count, nvalues);
        error_at(line, msg); return NULL;
    }
    Node *u = node_new(NODE_UNPACK);
    u->line = line;
    u->elements = arena_alloc(sizeof(Node*) * count);
    u->element_count = count;
    for (int i = 0; i < count; i++) {
        Node *t = targets[i], *ph = node_new(NODE_REG), *s;
        ph->line = line;
        if (is_let || t->type == NODE_VAR) {
            s = node_new(is_let ? NODE_LET : NODE_ASSIGN);
            s->name = t->name; s->left = ph;
        } else if (t->type == NODE_INDEX) {
            s = t; s->type = NODE_INDEX_ASSIGN; s->third = ph;
        } else {
            error_at(line, "Can only unpack into names, list items and fields"); return NULL;
        }
        s->line = line;
        u->elements[i] = s;
    }
    if (nvalues == 1) u->left = values[0];
    else { u->call_args = values; u->call_arg_count = nvalues; }
    u->has_rest = rest + 1;
    return u;
}
static void list_push_node(Node ***nodes, int *count, Node *n);
/* Room for one more item in an array of the arena that has count items. It
   doubles when count is a power of two: the arena keeps every old copy, so a
   copy for each item would take the square of the length. */
static void *arena_grow(void *items, int count, size_t size) {
    if (count & (count - 1)) return items;
    return arena_realloc(items, size * (size_t)count, size * (count ? (size_t)count * 2 : 1));
}
/* A call of runtime helper fn with the given arguments. */
static Node *helper_call(const char *fn, Node **args, int count, int line) {
    Node *n = node_new(NODE_CALL);
    n->name = intern_string(fn);
    n->call_args = args; n->call_arg_count = count; n->line = line;
    return n;
}
/* A list literal whose items may include ...spread: [a, ...b, c] becomes
   __glow_concat([a], b, [c]), which checks that b is a list. Without a
   spread it is an ordinary list literal. */
static Node *list_node(Node **items, int count, int line) {
    int spreads = 0;
    for (int i = 0; i < count; i++) {
        if (items[i]->type == NODE_KWARG) { error_at(items[i]->line, "name = value only works in a call's arguments"); return NULL; }
        if (items[i]->type == NODE_SPREAD) spreads++;
    }
    if (!spreads) {
        Node *l = node_new(NODE_LIST_LITERAL);
        l->elements = items; l->element_count = count; l->line = line;
        return l;
    }
    Node **parts = NULL; int nparts = 0;
    for (int i = 0; i < count; ) {
        if (items[i]->type == NODE_SPREAD) { list_push_node(&parts, &nparts, items[i]->left); i++; continue; }
        Node **chunk = NULL; int nchunk = 0;
        while (i < count && items[i]->type != NODE_SPREAD) list_push_node(&chunk, &nchunk, items[i++]);
        Node *l = node_new(NODE_LIST_LITERAL);
        l->elements = chunk; l->element_count = nchunk; l->line = line;
        list_push_node(&parts, &nparts, l);
    }
    Node *c = helper_call("__glow_concat", parts, nparts, line);
    c->elements = items; c->element_count = count;   /* for a `case [a, ...rest]` pattern */
    return c;
}
/* [expr for each var in coll when filter] (filter may be NULL). */
static Node *comp_node(Node *expr, const char *var, Node *coll, Node *filter) {
    Node *c = node_new(NODE_LIST_COMP);
    c->comp_expr = expr; c->comp_var = var; c->left = coll; c->comp_filter = filter;
    return c;
}
/* {k: v for each var in coll when filter}: __glow_dict_from_pairs of the
   list comprehension of [k, v] pairs. */
static Node *dict_comp(Node *k, Node *v, const char *var, Node *coll, Node *filter) {
    Node **kv = arena_alloc(sizeof(Node*) * 2);
    kv[0] = k; kv[1] = v;
    Node *pair = node_new(NODE_LIST_LITERAL);
    pair->elements = kv; pair->element_count = 2; pair->line = k->line;
    Node **a = arena_alloc(sizeof(Node*));
    a[0] = comp_node(pair, var, coll, filter);
    return helper_call("__glow_dict_from_pairs", a, 1, k->line);
}
/* {x for each var in coll} and {a, b, ...more}: a set from a list. */
static Node *set_of(Node *list, int line) {
    if (!list) return NULL;
    Node **a = arena_alloc(sizeof(Node*));
    a[0] = list;
    return helper_call("__glow_set_from", a, 1, line);
}
/* callee(items): with a ...spread or name = value argument the call becomes
   __glow_callv(callee, kinds, arguments...), which matches names to
   parameters at run time; otherwise it is an ordinary call. kinds has a
   letter per argument: p (positional), s (...spread), k (name = value,
   passed as two arguments: the name, then the value) or d (**dict, whose
   entries are name = value arguments). Nothing is packed
   into lists, so the call allocates nothing of its own. A call with very
   many arguments uses __glow_call(callee, positional list, [names],
   [values]) instead. Positional arguments come first, and a name can be
   given only once. */
static Node *call_node(Node *callee, Node **items, int count) {
    int special = 0, seen_kw = 0, spread_dict = 0, line = callee->line;
    Node **pos = NULL, **names = NULL, **vals = NULL; int npos = 0, nkw = 0, nvals = 0;
    for (int i = 0; i < count; i++) {
        Node *it = items[i];
        if (it->type == NODE_KWARG) {
            special = seen_kw = 1;
            if (!it->name) {   /* **dict: its names are checked when it runs */
                spread_dict = 1;
                list_push_node(&names, &nkw, NULL);
                list_push_node(&vals, &nvals, it->left);
                continue;
            }
            for (int j = 0; j < nkw; j++) {
                if (names[j] && strcmp(names[j]->name, it->name) == 0) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "Argument '%.80s' is given twice", it->name);
                    error_at(it->line, msg); return NULL;
                }
            }
            list_push_node(&names, &nkw, newStringNode(it->name));
            list_push_node(&vals, &nvals, it->left);
            continue;
        }
        if (seen_kw) { error_at(it->line, "A positional argument cannot come after a name = value or **dict argument"); return NULL; }
        if (it->type == NODE_SPREAD) special = 1;
        list_push_node(&pos, &npos, it);
    }
    if (!special) return newCallExprNode(callee, items, count);
    if (spread_dict && npos + 2 * nkw + 2 > 250) { error_at(line, "Too many arguments in a call with a **dict"); return NULL; }
    if (npos + 2 * nkw + 2 <= 250) {
        int nargs = 2 + npos + 2 * nkw, a = 2;
        Node **args = arena_alloc(sizeof(Node*) * nargs);
        char *kinds = arena_alloc((size_t)(npos + nkw) + 1);
        args[0] = callee;
        for (int i = 0; i < npos; i++) {
            kinds[i] = pos[i]->type == NODE_SPREAD ? 's' : 'p';
            args[a++] = pos[i]->type == NODE_SPREAD ? pos[i]->left : pos[i];
        }
        for (int k = 0; k < nkw; k++) {
            if (!names[k]) { kinds[npos + k] = 'd'; args[a++] = vals[k]; continue; }
            kinds[npos + k] = 'k';
            args[a++] = names[k];
            args[a++] = vals[k];
        }
        kinds[npos + nkw] = 0;
        nargs = a;
        args[1] = newStringNode(kinds);
        return helper_call("__glow_callv", args, nargs, line);
    }
    Node **args = arena_alloc(sizeof(Node*) * 4);
    args[0] = callee;
    args[1] = list_node(pos, npos, line);
    if (!args[1]) return NULL;
    Node *nl = node_new(NODE_LIST_LITERAL); nl->elements = names; nl->element_count = nkw; nl->line = line;
    Node *vl = node_new(NODE_LIST_LITERAL); vl->elements = vals; vl->element_count = nkw; vl->line = line;
    args[2] = nl; args[3] = vl;
    return helper_call("__glow_call", args, 4, line);
}
/* for each [a, b] in items: each item is unpacked into a and b. */
/* with m as name: body end. Written with what the language already has:
       __with_N = m
       name = __glow_with_enter(__with_N)
       __with_done_N = false
       try:
           body
       catch __with_err_N:
           __with_where_N = __glow_caught()
           __with_done_N = true
           when not __glow_with_exit(__with_N, __with_err_N):
               __glow_rethrow(__with_err_N, __with_where_N)
       finally:
           when not __with_done_N: __glow_with_exit(__with_N, none)
           __with_N = none
       end
   so the exit runs however the body is left (an error, return, stop, skip:
   finally sees to those), once; a true result from exit(error) swallows
   the error. Several items nest, the first outermost. */
static Node *helper_call(const char *fn, Node **args, int count, int line);
static Node *at_line(Node *n, int line) { if (n) n->line = line; return n; }
static Node *with_one(Node *item, Node *body) {
    static int with_count = 0;
    int line = item->line, k = with_count++;
    char b1[32], b2[32], b3[32], b4[32];
    snprintf(b1, sizeof b1, "__with_%d", k);
    snprintf(b2, sizeof b2, "__with_done_%d", k);
    snprintf(b3, sizeof b3, "__with_err_%d", k);
    snprintf(b4, sizeof b4, "__with_where_%d", k);
    const char *mgr = intern_string(b1), *done = intern_string(b2), *err = intern_string(b3), *where = intern_string(b4);
    Node *none = at_line(newVarNode(intern_string("none")), line);

    Node **ea = arena_alloc(sizeof(Node*));
    ea[0] = at_line(newVarNode(mgr), line);
    Node *enter = helper_call("__glow_with_enter", ea, 1, line);
    Node *head = at_line(newAssignNode(mgr, item->left), line);
    head = newSeqNode(head, at_line(item->name ? newAssignNode(item->name, enter) : newExprStmtNode(enter), line));
    head = newSeqNode(head, at_line(newAssignNode(done, at_line(newBoolNode(0), line)), line));

    Node **xa = arena_alloc(sizeof(Node*) * 2);
    xa[0] = at_line(newVarNode(mgr), line); xa[1] = at_line(newVarNode(err), line);
    Node *exit_err = helper_call("__glow_with_exit", xa, 2, line);
    /* Raised again from where it happened (the with line would mislead). */
    Node **ra = arena_alloc(sizeof(Node*) * 2);
    ra[0] = at_line(newVarNode(err), line); ra[1] = at_line(newVarNode(where), line);
    Node *rethrow = at_line(newExprStmtNode(helper_call("__glow_rethrow", ra, 2, line)), line);
    Node *caught = at_line(newAssignNode(where, helper_call("__glow_caught", NULL, 0, line)), line);
    Node *on_error = newSeqNode(newSeqNode(caught, at_line(newAssignNode(done, at_line(newBoolNode(1), line)), line)),
                                at_line(newIfNode(at_line(newBinOp(NODE_NOT, exit_err, NULL), line), rethrow, NULL), line));

    Node **na = arena_alloc(sizeof(Node*) * 2);
    na[0] = at_line(newVarNode(mgr), line); na[1] = none;
    Node *exit_ok = at_line(newExprStmtNode(helper_call("__glow_with_exit", na, 2, line)), line);
    Node *fin = newSeqNode(at_line(newIfNode(at_line(newBinOp(NODE_NOT, at_line(newVarNode(done), line), NULL), line), exit_ok, NULL), line),
                           at_line(newAssignNode(mgr, at_line(newVarNode(intern_string("none")), line)), line));

    Node *t = node_new(NODE_TRY_CATCH);
    t->left = body; t->name = err; t->right = on_error; t->third = fin; t->line = line;
    return newSeqNode(head, t);
}
static Node *with_node(Node **items, int count, Node *body) {
    for (int i = count - 1; i >= 0; i--) body = with_one(items[i], body);
    return body;
}

/* @d1 @d2 ... func name(...): the decorators are worked out top to bottom
   before the function is made, then applied bottom up, as in Python:
       __deco_K_0 = d1
       __deco_K_1 = d2
       func @name(...): ...            (the function, under a hidden name)
       name = __deco_K_0(__deco_K_1(@name))
   Calls by name find a function before a variable, so the function itself
   gets a name no program can write ("@name"), and `name` is only the
   variable holding what the decorators return: calls to it, recursive ones
   too, go through them. Messages show "@name" as "name". */
static Node *decorate(Node *dexpr, Node *target) {
    static int deco_count = 0;
    Node *f = target;
    Node **decos;
    int count;
    if (target->type == NODE_FUNC_DEF) {
        decos = arena_alloc(sizeof(Node*));
        decos[0] = dexpr;
        count = 1;
    } else if (target->type == NODE_DECORATED) {
        /* Another decorator above an already decorated function: it comes
           first. */
        f = target->third;
        count = target->call_arg_count + 1;
        decos = arena_alloc(sizeof(Node*) * (size_t)count);
        decos[0] = dexpr;
        for (int i = 1; i < count; i++) decos[i] = target->call_args[i - 1];
    } else {
        error_at(dexpr->line, "A decorator (@...) must come right before a func");
        return NULL;
    }
    int line = dexpr->line, k = deco_count++;
    const char *name = target->type == NODE_DECORATED ? target->name : f->name;
    char hidden[200];
    snprintf(hidden, sizeof hidden, "@%.190s", name);
    f->name = intern_string(hidden);
    Node *seq = NULL;
    const char **tmp = arena_alloc(sizeof(char*) * (size_t)count);
    for (int i = 0; i < count; i++) {
        char b[48];
        snprintf(b, sizeof b, "__deco_%d_%d", k, i);
        tmp[i] = intern_string(b);
        Node *a = newAssignNode(tmp[i], decos[i]);
        a->line = decos[i]->line;
        seq = newSeqNode(seq, a);
    }
    seq = newSeqNode(seq, f);
    Node *v = newVarNode(f->name);
    v->line = line;
    for (int i = count - 1; i >= 0; i--) {
        Node **args = arena_alloc(sizeof(Node*));
        args[0] = v;
        Node *callee = newVarNode(tmp[i]);
        callee->line = decos[i]->line;
        v = newCallExprNode(callee, args, 1);
        v->line = decos[i]->line;
    }
    Node *bind = newAssignNode(name, v);
    bind->line = line;
    seq = newSeqNode(seq, bind);
    Node *d = node_new(NODE_DECORATED);
    d->left = seq; d->name = name; d->third = f;
    d->call_args = decos; d->call_arg_count = count;
    d->line = line;
    return d;
}

/* yield from x: yield each item of x in turn (a list, a set, a string or
   another generator). */
static Node *yield_from(Node *coll) {
    static int yf_count = 0;
    char buf[32];
    snprintf(buf, sizeof buf, "__yf_%d", yf_count++);
    const char *item = intern_string(buf);
    Node *y = node_new(NODE_YIELD);
    y->left = newVarNode(item);
    y->line = y->left->line = coll->line;
    Node *loop = node_new(NODE_FOR_EACH);
    loop->name = item; loop->left = coll; loop->right = y;
    loop->line = coll->line;
    return loop;
}
static Node *unpack_loop(Node **names, int count, Node *coll, Node *body) {
    static int each_count = 0;
    char buf[32];
    snprintf(buf, sizeof buf, "__each_%d", each_count++);
    const char *item = intern_string(buf);
    Node **vals = arena_alloc(sizeof(Node*));
    vals[0] = newVarNode(item);
    vals[0]->line = coll->line;
    Node *u = unpack_node(names, count, vals, 1, 0, coll->line);
    if (!u) return NULL;
    Node *loop = node_new(NODE_FOR_EACH);
    loop->name = item; loop->left = coll;
    loop->right = body ? newSeqNode(u, body) : u;
    return loop;
}
/* A list of two or more names or places, from `a, b` or `x, y, z`. */
static void list_push_node(Node ***nodes, int *count, Node *n) {
    *nodes = arena_grow(*nodes, *count, sizeof(Node*));
    (*nodes)[(*count)++] = n;
}
%}

%union {
    int64_t int_val;
    double float_val;
    const char *str_val;
    struct Node *node;
    struct { struct Node **nodes; int count; } node_list;
    struct { struct Node **keys; struct Node **values; int count; } dict_list;
    struct { char **names; struct Node **defaults; GlowType *types; int count; int rest; } str_list;
    GlowType type_val;
}

%token <str_val> INT_LIT
/* The line of the `use`: the parser reads past the end of it to look for a `with`. */
%token <int_val> USE
%token BAD_TOKEN
%token <float_val> FLOAT_LIT
%token <str_val> ID STRING FSTRING
%token YIELD WITH AS AT GIVES ARROW LOOP
%token SHOW WRITE WHEN WHENEVER EIF OTHERWISE WHILE UNTIL REPEAT FOR EACH IN_KW FUNC LAMBDA RETURN STOP SKIP END LET TRY CATCH FINALLY THROW IMPORT CLASS TRAIT EXTENDS SPAWN TRUE_KW FALSE_KW TIMES_KW INPUT_KW IS IS_NOT FROM TO NEWLINE COMMA ASSIGN PLUS_ASSIGN MINUS_ASSIGN MUL_ASSIGN DIV_ASSIGN FLOORDIV_ASSIGN MOD_ASSIGN EQ NEQ LT GT LTE GTE PLUS MINUS MUL DIV FLOORDIV MOD POW COLON AND_OP OR_OP NOT_OP
%token ELLIPSIS NULLISH NULLISH_ASSIGN QDOT QDOT_INDEX MATCH CASE ENUM
%token BITAND BITOR BITXOR BITNOT SHL SHR BITAND_ASSIGN BITOR_ASSIGN BITXOR_ASSIGN SHL_ASSIGN SHR_ASSIGN

%type <node> program lines stmt expr term power postfix primary condition eif_chain otherwise_part unary
%type <node_list> expr_list arg_list target_list name_list item_list case_pats with_items
%type <node> item target name_item match_cases case_clause enum_members enum_member case_pat enum_inline with_item
%type <dict_list> dict_elements
%type <str_list> param_list param
%type <type_val> type_name param_type return_type
%type <str_val> member_name

%right WHEN OTHERWISE
%right NULLISH
%left OR_OP
%left AND_OP
%left EQ NEQ IS IS_NOT IN_KW
%left LT GT LTE GTE
%left BITOR
%left BITXOR
%left BITAND
%left SHL SHR
%left PLUS MINUS
%left MUL DIV FLOORDIV MOD
%right POW
%nonassoc NOT_OP

/* Brackets left open by an earlier, failed parse must not swallow newlines. */
%initial-action { extern int lexer_bracket_depth, lexer_at_stmt_start; lexer_bracket_depth = 0; lexer_at_stmt_start = 1; lexer_block_reset(); }

%%

program: lines { root = $1; };
lines: lines NEWLINE stmt { $$ = newSeqNode($1, $3); } | lines NEWLINE { $$ = $1; } | stmt { $$ = $1; } | { $$ = NULL; };
stmt: postfix ASSIGN expr { $$ = assign_node($1, $3); if (!$$) YYERROR; }
    | IMPORT STRING { $$ = node_new(NODE_IMPORT); $$->name = $2; }
    | USE STRING { $$ = at_line(node_new(NODE_IMPORT), (int)$1); $$->name = $2; }
    | USE STRING WITH expr { $$ = at_line(node_new(NODE_IMPORT), (int)$1); $$->name = $2; $$->left = $4; }
    | RETURN expr { $$ = newReturnNode($2); }
    | RETURN { $$ = newReturnNode(newVarNode(intern_string("none"))); }
    | YIELD expr { $$ = node_new(NODE_YIELD); $$->left = $2; $$->line = $2->line; }
    | YIELD { $$ = node_new(NODE_YIELD); }
    | YIELD FROM expr { $$ = yield_from($3); }
    | WITH with_items COLON NEWLINE lines END { $$ = with_node($2.nodes, $2.count, $5); }
    | AT expr NEWLINE stmt { $$ = decorate($2, $4); if (!$$) YYERROR; }
    | STOP { $$ = node_new(NODE_STOP); }
    | SKIP { $$ = node_new(NODE_SKIP); }
    | FOR EACH ID IN_KW expr COLON NEWLINE lines END { $$ = node_new(NODE_FOR_EACH); $$->name = $3; $$->left = $5; $$->right = $8; }
    | FOR EACH ID COMMA ID IN_KW expr COLON NEWLINE lines END { $$ = newPairLoopNode($3, $5, $7, $10); }
    | FOR ID COMMA ID IN_KW expr COLON NEWLINE lines END { $$ = newPairLoopNode($2, $4, $6, $9); }
    | FOR ID IN_KW expr COLON NEWLINE lines END { $$ = node_new(NODE_FOR_EACH); $$->name = $2; $$->left = $4; $$->right = $7; }
    | FOR ID FROM expr TO expr COLON NEWLINE lines END { $$ = node_new(NODE_FOR_RANGE); $$->name = $2; $$->left = $4; $$->right = $6; $$->third = $9; }
    | FOR ID IN_KW FROM expr TO expr COLON NEWLINE lines END { $$ = node_new(NODE_FOR_RANGE); $$->name = $2; $$->left = $5; $$->right = $7; $$->third = $10; }
    | FOR EACH ID IN_KW FROM expr TO expr COLON NEWLINE lines END { $$ = node_new(NODE_FOR_RANGE); $$->name = $3; $$->left = $6; $$->right = $8; $$->third = $11; }
    | FUNC member_name '(' param_list ')' return_type COLON NEWLINE lines END { $$ = newFuncNode($2, $4.count, $4.names, PARAM_BODY($2, $4, $9)); $$->has_rest = $4.rest; $$->param_types = $4.types; $$->decl_type = $6; }
    | FUNC member_name '(' ')' return_type COLON NEWLINE lines END { $$ = newFuncNode($2, 0, NULL, $8); $$->decl_type = $5; }
    | CLASS ID COLON NEWLINE lines END { $$ = node_new(NODE_CLASS); $$->name = $2; $$->left = $5; }
    | CLASS ID EXTENDS ID COLON NEWLINE lines END { $$ = node_new(NODE_CLASS); $$->name = $2; $$->parent_name = $4; $$->left = $7; }
    | TRAIT ID COLON NEWLINE lines END { $$ = node_new(NODE_TRAIT); $$->name = $2; $$->left = $5; }
    | USE ID { $$ = node_new(NODE_USE_TRAIT); $$->name = $2; }
    | WHENEVER condition COLON NEWLINE lines END { $$ = node_new(NODE_WHENEVER); $$->left = $2; $$->right = $5; }
    | WHEN condition COLON NEWLINE lines eif_chain otherwise_part END { $$ = newIfNode($2, $5, attach_else($6, $7)); }
    | WHILE condition COLON NEWLINE lines END { $$ = newWhileNode($2, $5); }
    | LOOP WHEN condition COLON NEWLINE lines END { $$ = newWhileNode($3, $6); }
    | UNTIL condition COLON NEWLINE lines END { $$ = newUntilNode($2, $5); }
    | REPEAT expr TIMES_KW COLON NEWLINE lines END { $$ = newRepeatNode($2, $6); }
    | postfix PLUS_ASSIGN expr { if ($1->type == NODE_VAR) $$ = newCompoundAssignNode(NODE_COMPOUND_ADD, $1->name, $3); else { $$ = compound_assign($1, NODE_ADD, $3); if (!$$) YYERROR; } }
    | postfix MINUS_ASSIGN expr { if ($1->type == NODE_VAR) $$ = newCompoundAssignNode(NODE_COMPOUND_SUB, $1->name, $3); else { $$ = compound_assign($1, NODE_SUB, $3); if (!$$) YYERROR; } }
    | postfix MUL_ASSIGN expr { if ($1->type == NODE_VAR) $$ = newCompoundAssignNode(NODE_COMPOUND_MUL, $1->name, $3); else { $$ = compound_assign($1, NODE_MUL, $3); if (!$$) YYERROR; } }
    | postfix DIV_ASSIGN expr { if ($1->type == NODE_VAR) $$ = newCompoundAssignNode(NODE_COMPOUND_DIV, $1->name, $3); else { $$ = compound_assign($1, NODE_DIV, $3); if (!$$) YYERROR; } }
    | postfix FLOORDIV_ASSIGN expr { $$ = compound_assign($1, NODE_FLOORDIV, $3); if (!$$) YYERROR; }
    | postfix MOD_ASSIGN expr { if ($1->type == NODE_VAR) $$ = newCompoundAssignNode(NODE_COMPOUND_MOD, $1->name, $3); else { $$ = compound_assign($1, NODE_MOD, $3); if (!$$) YYERROR; } }
    | postfix BITAND_ASSIGN expr { $$ = compound_assign($1, NODE_BITAND, $3); if (!$$) YYERROR; }
    | postfix BITOR_ASSIGN expr { $$ = compound_assign($1, NODE_BITOR, $3); if (!$$) YYERROR; }
    | postfix BITXOR_ASSIGN expr { $$ = compound_assign($1, NODE_BITXOR, $3); if (!$$) YYERROR; }
    | postfix SHL_ASSIGN expr { $$ = compound_assign($1, NODE_SHL, $3); if (!$$) YYERROR; }
    | postfix SHR_ASSIGN expr { $$ = compound_assign($1, NODE_SHR, $3); if (!$$) YYERROR; }
    | postfix NULLISH_ASSIGN expr { $$ = compound_assign($1, NODE_NULLISH, $3); if (!$$) YYERROR; }
    | target_list ASSIGN expr_list { $$ = unpack_node($1.nodes, $1.count, $3.nodes, $3.count, 0, $1.nodes[0]->line); if (!$$) YYERROR; }
    | LET name_list ASSIGN expr_list { $$ = unpack_node($2.nodes, $2.count, $4.nodes, $4.count, 1, $2.nodes[0]->line); if (!$$) YYERROR; }
    | FOR EACH '[' name_list ']' IN_KW expr COLON NEWLINE lines END { $$ = unpack_loop($4.nodes, $4.count, $7, $10); if (!$$) YYERROR; }
    | FOR '[' name_list ']' IN_KW expr COLON NEWLINE lines END { $$ = unpack_loop($3.nodes, $3.count, $6, $9); if (!$$) YYERROR; }
    | MATCH expr COLON NEWLINE opt_newlines match_cases otherwise_part END { $$ = match_node($2, $6, $7, $2->line); if (!$$) YYERROR; }
    | ENUM ID COLON NEWLINE opt_newlines enum_members END { $$ = enum_node($2, $6); if (!$$) YYERROR; }
    | ENUM ID COLON enum_inline { $$ = enum_node($2, $4); if (!$$) YYERROR; }
    | TRY COLON NEWLINE lines CATCH ID COLON NEWLINE lines END { $$ = node_new(NODE_TRY_CATCH); $$->left = $4; $$->name = $6; $$->right = $9; }
    | TRY COLON NEWLINE lines CATCH ID COLON NEWLINE lines FINALLY COLON NEWLINE lines END { $$ = node_new(NODE_TRY_CATCH); $$->left = $4; $$->name = $6; $$->right = $9; $$->third = $13; }
    | TRY COLON NEWLINE lines FINALLY COLON NEWLINE lines END { $$ = node_new(NODE_TRY_CATCH); $$->left = $4; $$->name = NULL; $$->right = NULL; $$->third = $8; }
    | THROW expr { $$ = node_new(NODE_THROW); $$->left = $2; }
    | SPAWN expr { $$ = node_new(NODE_SPAWN); $$->left = $2; }
    | LET ID ASSIGN expr { $$ = node_new(NODE_LET); $$->name = $2; $$->left = $4; }
    | LET ID COLON type_name ASSIGN expr { $$ = node_new(NODE_LET); $$->name = $2; $$->decl_type = $4; $$->left = $6; }
    | LET ID AS type_name ASSIGN expr { $$ = node_new(NODE_LET); $$->name = $2; $$->decl_type = $4; $$->left = $6; }
    | SHOW expr_list { $$ = newShowNode($2.nodes, $2.count); }
    | WRITE expr_list { $$ = newWriteNode($2.nodes, $2.count); }
    | expr { $$ = newExprStmtNode($1); };

expr_list: expr { $$.count = 1; $$.nodes = arena_alloc(sizeof(Node*)); $$.nodes[0] = $1; } | expr_list COMMA expr { $$.nodes = arena_grow($1.nodes, $1.count, sizeof(Node*)); $$.nodes[$1.count] = $3; $$.count = $1.count + 1; };
arg_list: item_list { $$ = $1; };
/* Call arguments and list items: an expression, ...spread, or (only in a
   call) name = value. */
/* with a as x, b: each item is a NODE_KWARG holding the expression (left)
   and the name it binds (name, or NULL). */
with_items: with_item { $$.nodes = NULL; $$.count = 0; list_push_node(&$$.nodes, &$$.count, $1); }
    | with_items COMMA with_item { $$ = $1; list_push_node(&$$.nodes, &$$.count, $3); };
with_item: expr AS ID { $$ = node_new(NODE_KWARG); $$->left = $1; $$->name = $3; $$->line = $1->line; }
    | expr { $$ = node_new(NODE_KWARG); $$->left = $1; $$->name = NULL; $$->line = $1->line; };
item_list: item { $$.nodes = NULL; $$.count = 0; list_push_node(&$$.nodes, &$$.count, $1); }
    | item_list COMMA item { $$ = $1; list_push_node(&$$.nodes, &$$.count, $3); };
item: expr { $$ = $1; }
    | ELLIPSIS expr { $$ = node_new(NODE_SPREAD); $$->left = $2; $$->line = $2->line; }
    | ID ASSIGN expr { $$ = node_new(NODE_KWARG); $$->name = intern_string($1); $$->left = $3; $$->line = $3->line; }
    /* **d: d's entries as name = value arguments (a KWARG without a name). */
    | POW expr { $$ = node_new(NODE_KWARG); $$->name = NULL; $$->left = $2; $$->line = $2->line; };
target: postfix { $$ = $1; }
    | ELLIPSIS postfix { $$ = node_new(NODE_SPREAD); $$->left = $2; $$->line = $2->line; };
target_list: target COMMA target { $$.nodes = NULL; $$.count = 0; list_push_node(&$$.nodes, &$$.count, $1); list_push_node(&$$.nodes, &$$.count, $3); }
    | target_list COMMA target { $$ = $1; list_push_node(&$$.nodes, &$$.count, $3); };
name_item: ID { $$ = newVarNode($1); }
    | ELLIPSIS ID { $$ = node_new(NODE_SPREAD); $$->left = newVarNode($2); $$->line = $$->left->line; };
name_list: name_item COMMA name_item { $$.nodes = NULL; $$.count = 0; list_push_node(&$$.nodes, &$$.count, $1); list_push_node(&$$.nodes, &$$.count, $3); }
    | name_list COMMA name_item { $$ = $1; list_push_node(&$$.nodes, &$$.count, $3); };
param_list: param { $$ = $1; }
    | param_list COMMA param {
        if ($1.rest & REST_KW) { error_at(line_num, "The **name parameter must be the last one"); YYERROR; }
        if (($1.rest & REST_LIST) && !($3.rest & REST_KW)) { error_at(line_num, "The ...rest parameter must be the last one (only a **name parameter can follow it)"); YYERROR; }
        int n = $1.count;
        $$.names = arena_grow($1.names, n, sizeof(char*)); $$.names[n] = $3.names[0];
        $$.defaults = arena_grow($1.defaults, n, sizeof(Node*)); $$.defaults[n] = $3.defaults[0];
        $$.types = arena_grow($1.types, n, sizeof(GlowType)); $$.types[n] = $3.types[0];
        $$.count = n + 1;
        $$.rest = $1.rest | $3.rest;
    };
param: ID { ONE_PARAM($$, $1, NULL, 0, 0); }
    | ID ASSIGN expr { ONE_PARAM($$, $1, $3, 0, 0); }
    /* n: int, or n as int */
    | ID COLON param_type { ONE_PARAM($$, $1, NULL, 0, $3); }
    | ID AS param_type { ONE_PARAM($$, $1, NULL, 0, $3); }
    | ID COLON param_type ASSIGN expr { ONE_PARAM($$, $1, $5, 0, $3); }
    | ID AS param_type ASSIGN expr { ONE_PARAM($$, $1, $5, 0, $3); }
    /* ...rest: the extra arguments, as a list (empty when there are none,
       which the default gives: a call with no extras leaves it none). */
    | ELLIPSIS ID { ONE_PARAM($$, $2, node_new(NODE_LIST_LITERAL), REST_LIST, 0); }
    /* **opts: the name = value arguments no other parameter takes, as a
       dict (a fresh empty one when there are none). */
    | POW ID { ONE_PARAM($$, $2, node_new(NODE_DICT_LITERAL), REST_KW, 0); };
param_type: type_name { $$ = $1; }
    | ID '[' ID ']' {
        int dtype = glow_buffer_dtype_find($3, strlen($3));
        if (strcmp($1, "buffer") != 0 || dtype < 0) {
            error_at(line_num, "Expected buffer[float32], buffer[float16], buffer[int32], buffer[int8] or buffer[uint8]");
            YYERROR;
        }
        $$ = (GlowType)(GT_BUFFER + dtype);
    };
type_name: ID {
        $$ = glow_type_by_name($1);
        if (!$$) {
            char msg[160];
            snprintf(msg, sizeof msg, "Unknown type '%.60s' (the types are int, float, bool, string, list, dict and set)", $1);
            error_at(line_num, msg); YYERROR;
        }
    };
/* -> int, or gives int */
return_type: { $$ = 0; } | ARROW type_name { $$ = $2; } | GIVES type_name { $$ = $2; };
condition: expr;
opt_newlines: opt_newlines NEWLINE | ;
match_cases: case_clause { $$ = $1; } | match_cases case_clause { $$ = add_case($1, $2); };
case_clause: CASE case_pats COLON NEWLINE lines { $$ = case_node($2.nodes, $2.count, NULL, $5, $2.nodes[0]->line); }
    | CASE case_pats WHEN expr COLON NEWLINE lines { $$ = case_node($2.nodes, $2.count, $4, $7, $2.nodes[0]->line); };
case_pats: case_pat { $$.nodes = NULL; $$.count = 0; list_push_node(&$$.nodes, &$$.count, $1); }
    | case_pats COMMA case_pat { $$ = $1; list_push_node(&$$.nodes, &$$.count, $3); };
/* In a case, `when` after a pattern starts the guard, not a
   `value when condition otherwise other` expression: the reduction
   outranks WHEN. */
case_pat: expr %prec NULLISH { $$ = $1; };
/* Members, one per line or separated by commas; NAME or NAME = value. */
enum_members: enum_member { $$ = $1; }
    | enum_members NEWLINE enum_member { $$ = add_case($1, $3); }
    | enum_members COMMA enum_member { $$ = add_case($1, $3); }
    | enum_members NEWLINE { $$ = $1; };
/* enum Dir: UP, DOWN on one line */
enum_inline: enum_member { $$ = $1; } | enum_inline COMMA enum_member { $$ = add_case($1, $3); };
enum_member: ID { $$ = node_new(NODE_VAR); $$->name = intern_string($1); }
    | ID ASSIGN expr { $$ = node_new(NODE_VAR); $$->name = intern_string($1); $$->left = $3; };
/* Each eif is the else branch of the one before it, so only the first
   true branch runs (they used to run as separate ifs, and the otherwise
   block ran even when an eif matched). */
eif_chain: eif_chain EIF condition COLON NEWLINE lines { $$ = attach_else($1, newIfNode($3, $6, NULL)); } | { $$ = NULL; };
otherwise_part: OTHERWISE COLON NEWLINE lines { $$ = $4; } | { $$ = NULL; };

expr: term | expr PLUS expr { $$ = newBinOp(NODE_ADD, $1, $3); } | expr MINUS expr { $$ = newBinOp(NODE_SUB, $1, $3); } | expr EQ expr { $$ = newBinOp(NODE_EQ, $1, $3); } | expr NEQ expr { $$ = newBinOp(NODE_NEQ, $1, $3); } | expr IS expr { $$ = newBinOp(NODE_EQ, $1, $3); } | expr IS_NOT expr { $$ = newBinOp(NODE_NEQ, $1, $3); } | expr IS IN_KW expr { $$ = newBinOp(NODE_IN, $1, $4); } | expr IS_NOT IN_KW expr { $$ = newBinOp(NODE_NOT, newBinOp(NODE_IN, $1, $4), NULL); } | expr IN_KW expr { $$ = newBinOp(NODE_IN, $1, $3); } | expr NOT_OP IN_KW expr { $$ = newBinOp(NODE_NOT, newBinOp(NODE_IN, $1, $4), NULL); } | expr LT expr { $$ = newBinOp(NODE_LT, $1, $3); } | expr GT expr { $$ = newBinOp(NODE_GT, $1, $3); } | expr LTE expr { $$ = newBinOp(NODE_LTE, $1, $3); } | expr GTE expr { $$ = newBinOp(NODE_GTE, $1, $3); } | expr AND_OP expr { $$ = newBinOp(NODE_AND, $1, $3); } | expr OR_OP expr { $$ = newBinOp(NODE_OR, $1, $3); } | expr NULLISH expr { $$ = newBinOp(NODE_NULLISH, $1, $3); } | expr BITOR expr { $$ = newBinOp(NODE_BITOR, $1, $3); } | expr BITXOR expr { $$ = newBinOp(NODE_BITXOR, $1, $3); } | expr BITAND expr { $$ = newBinOp(NODE_BITAND, $1, $3); } | expr SHL expr { $$ = newBinOp(NODE_SHL, $1, $3); } | expr SHR expr { $$ = newBinOp(NODE_SHR, $1, $3); } | NOT_OP expr { $$ = newBinOp(NODE_NOT, $2, NULL); } | expr WHEN expr OTHERWISE expr %prec WHEN { $$ = node_new(NODE_COND); $$->left = $3; $$->right = $1; $$->third = $5; };
term: unary | term MUL unary { $$ = newBinOp(NODE_MUL, $1, $3); } | term DIV unary { $$ = newBinOp(NODE_DIV, $1, $3); } | term FLOORDIV unary { $$ = newBinOp(NODE_FLOORDIV, $1, $3); } | term MOD unary { $$ = newBinOp(NODE_MOD, $1, $3); };
unary: power | MINUS unary { $$ = newBinOp(NODE_NEG, $2, NULL); } | BITNOT unary { $$ = newBinOp(NODE_BITNOT, $2, NULL); };
power: postfix | postfix POW unary { $$ = newBinOp(NODE_POW, $1, $3); };
postfix: primary
       | postfix '.' member_name { $$ = node_new(NODE_INDEX); $$->left = chain_base($1); $$->name = $3; $$ = chain_put($1, $$); }
       | postfix '(' arg_list ')' { $$ = call_node(chain_base($1), $3.nodes, $3.count); if (!$$) YYERROR; $$ = chain_put($1, $$); }
       | postfix '(' ')' { $$ = newCallExprNode(chain_base($1), NULL, 0); $$ = chain_put($1, $$); }
       | postfix '[' expr ']' { $$ = node_new(NODE_INDEX); $$->left = chain_base($1); $$->right = $3; $$ = chain_put($1, $$); }
       | postfix QDOT member_name { Node *a = node_new(NODE_INDEX); a->left = node_new(NODE_REG); a->name = $3; $$ = opt_start($1, a); }
       /* a?.[...]: a chain whose access so far is a itself; the [i] or slice
          that follows extends it like any other. */
       | postfix QDOT_INDEX { Node *ph = node_new(NODE_REG); $$ = node_new(NODE_OPTCHAIN); $$->left = $1; $$->right = ph; $$->third = ph; $$->line = $1->line; }
       | postfix '[' expr COLON expr ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = $3; $$->third = $5; $$ = chain_put($1, $$); }
       | postfix '[' expr COLON ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = $3; $$->third = NULL; $$ = chain_put($1, $$); }
       | postfix '[' COLON expr ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = NULL; $$->third = $4; $$ = chain_put($1, $$); }
       | postfix '[' COLON ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = NULL; $$->third = NULL; $$ = chain_put($1, $$); }
       | postfix '[' expr COLON expr COLON expr ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = $3; $$->third = $5; $$->comp_expr = $7; $$ = chain_put($1, $$); }
       | postfix '[' expr COLON COLON expr ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = $3; $$->third = NULL; $$->comp_expr = $6; $$ = chain_put($1, $$); }
       | postfix '[' COLON expr COLON expr ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = NULL; $$->third = $4; $$->comp_expr = $6; $$ = chain_put($1, $$); }
       | postfix '[' COLON COLON expr ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = NULL; $$->third = NULL; $$->comp_expr = $5; $$ = chain_put($1, $$); }
       | postfix '[' expr COLON expr COLON ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = $3; $$->third = $5; $$ = chain_put($1, $$); }
       | postfix '[' expr COLON COLON ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = $3; $$->third = NULL; $$ = chain_put($1, $$); }
       | postfix '[' COLON expr COLON ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = NULL; $$->third = $4; $$ = chain_put($1, $$); }
       | postfix '[' COLON COLON ']' { $$ = node_new(NODE_SLICE); $$->left = chain_base($1); $$->right = NULL; $$->third = NULL; $$ = chain_put($1, $$); };
member_name: ID { $$ = $1; }
           | WRITE { $$ = intern_string("write"); }
           | SHOW { $$ = intern_string("show"); }
           | STOP { $$ = intern_string("stop"); }
           | SKIP { $$ = intern_string("skip"); }
           ;
primary: ID { $$ = newVarNode($1); } | INT_LIT { $$ = newIntNodeStr($1); } | STRING { $$ = newStringNode($1); } | FSTRING { $$ = node_new(NODE_FSTRING); $$->name = $1; } | FLOAT_LIT { $$ = newFloatNode($1); } | TRUE_KW { $$ = newBoolNode(1); } | FALSE_KW { $$ = newBoolNode(0); } | '(' expr ')' { $$ = $2; if ($$->type == NODE_OPTCHAIN) $$->closed = 1; } | '[' expr FOR EACH ID IN_KW expr ']' {
    $$ = node_new(NODE_LIST_COMP);
    $$->comp_expr = $2;
    $$->comp_var = $5;
    $$->left = $7;
    $$->comp_filter = NULL;
} | '[' expr FOR EACH ID IN_KW expr WHEN expr ']' {
    $$ = node_new(NODE_LIST_COMP);
    $$->comp_expr = $2;
    $$->comp_var = $5;
    $$->left = $7;
    $$->comp_filter = $9;
} | '[' expr FOR ID IN_KW expr ']' {
    $$ = node_new(NODE_LIST_COMP);
    $$->comp_expr = $2;
    $$->comp_var = $4;
    $$->left = $6;
    $$->comp_filter = NULL;
} | '[' expr FOR ID IN_KW expr WHEN expr ']' {
    $$ = node_new(NODE_LIST_COMP);
    $$->comp_expr = $2;
    $$->comp_var = $4;
    $$->left = $6;
    $$->comp_filter = $8;
} | '[' item_list ']' { $$ = list_node($2.nodes, $2.count, line_num); if (!$$) YYERROR; } | '[' ']' { $$ = node_new(NODE_LIST_LITERAL); $$->elements = NULL; $$->element_count = 0; } | '{' item_list '}' { $$ = set_of(list_node($2.nodes, $2.count, line_num), line_num); if (!$$) YYERROR; }
    | '{' expr COLON expr FOR EACH ID IN_KW expr '}' { $$ = dict_comp($2, $4, intern_string($7), $9, NULL); }
    | '{' expr COLON expr FOR EACH ID IN_KW expr WHEN expr '}' { $$ = dict_comp($2, $4, intern_string($7), $9, $11); }
    | '{' expr COLON expr FOR ID IN_KW expr '}' { $$ = dict_comp($2, $4, intern_string($6), $8, NULL); }
    | '{' expr COLON expr FOR ID IN_KW expr WHEN expr '}' { $$ = dict_comp($2, $4, intern_string($6), $8, $10); }
    | '{' expr FOR EACH ID IN_KW expr '}' { $$ = set_of(comp_node($2, intern_string($5), $7, NULL), line_num); }
    | '{' expr FOR EACH ID IN_KW expr WHEN expr '}' { $$ = set_of(comp_node($2, intern_string($5), $7, $9), line_num); }
    | '{' expr FOR ID IN_KW expr '}' { $$ = set_of(comp_node($2, intern_string($4), $6, NULL), line_num); }
    | '{' expr FOR ID IN_KW expr WHEN expr '}' { $$ = set_of(comp_node($2, intern_string($4), $6, $8), line_num); }
    | '{' dict_elements '}' { $$ = node_new(NODE_DICT_LITERAL); $$->dict_keys = $2.keys; $$->dict_values = $2.values; $$->dict_count = $2.count; } | '{' '}' { $$ = node_new(NODE_DICT_LITERAL); $$->dict_keys = NULL; $$->dict_values = NULL; $$->dict_count = 0; } | LAMBDA '(' param_list ')' return_type COLON expr { char buf[32]; snprintf(buf, 32, "lambda_%d", global_lambda_count++); Node *n = newFuncNode(intern_string(buf), $3.count, $3.names, PARAM_BODY("lambda", $3, newReturnNode($7))); n->type = NODE_LAMBDA; n->has_rest = $3.rest; n->param_types = $3.types; n->decl_type = $5; $$ = n; } | LAMBDA '(' ')' return_type COLON expr { char buf[32]; snprintf(buf, 32, "lambda_%d", global_lambda_count++); Node *n = newFuncNode(intern_string(buf), 0, NULL, newReturnNode($6)); n->type = NODE_LAMBDA; n->decl_type = $4; $$ = n; } | LAMBDA '(' param_list ')' return_type COLON NEWLINE lines block_end END { char buf[32]; snprintf(buf, 32, "lambda_%d", global_lambda_count++); Node *n = newFuncNode(intern_string(buf), $3.count, $3.names, PARAM_BODY("lambda", $3, $8)); n->type = NODE_LAMBDA; n->has_rest = $3.rest; n->param_types = $3.types; n->decl_type = $5; $$ = n; } | LAMBDA '(' ')' return_type COLON NEWLINE lines block_end END { char buf[32]; snprintf(buf, 32, "lambda_%d", global_lambda_count++); Node *n = newFuncNode(intern_string(buf), 0, NULL, $7); n->type = NODE_LAMBDA; n->decl_type = $4; $$ = n; };
/* Just before a block lambda's `end`: give the lexer back the bracket depth
   it set aside at the lambda's `:` (see lexer_block_pop in glowlang.l), so
   xs.map(lambda(x): ... end) keeps counting its `(`. */
block_end: { lexer_block_pop(); };

dict_elements: expr COLON expr { $$.count = 1; $$.keys = arena_alloc(sizeof(Node*)); $$.keys[0] = $1; $$.values = arena_alloc(sizeof(Node*)); $$.values[0] = $3; } | dict_elements COMMA expr COLON expr { $$.keys = arena_grow($1.keys, $1.count, sizeof(Node*)); $$.keys[$1.count] = $3; $$.values = arena_grow($1.values, $1.count, sizeof(Node*)); $$.values[$1.count] = $5; $$.count = $1.count + 1; };


%%
Node *root = NULL;
/* A program file: name.glow, or any file that starts with #! (a script
   run as ./deploy through "#!/usr/bin/env glowlang"). */
static int glow_source_ok(const char *filename) {
    const char *ext = strrchr(filename, '.');
    if (ext && strcmp(ext, ".glow") == 0) return 1;
    FILE *f = fopen(filename, "rb");
    if (!f) return 0;
    char head[2] = { 0, 0 };
    size_t n = fread(head, 1, 2, f);
    fclose(f);
    return n == 2 && head[0] == '#' && head[1] == '!';
}

/* os.args: the arguments after the program file on the command line. */
static void glow_pass_script_args(const char *filename, int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (argv[i] == filename) { glow_set_script_args(filename, argc - i - 1, argv + i + 1); return; }
    }
    glow_set_script_args(filename, 0, NULL);
}

/* glowlang package: a copy of this executable with the program and every
   module it uses appended, so it runs on a machine without GlowLang or the
   program's files. Layout at the end of the file:
     entries [u32 name length][name][u64 size][bytes], the program first,
     then [u64 total size of the entries]["GLOW_ARCHIVE"].
   Modules are found as `use` finds them (the program's own files, .glow_pkg
   packages, the standard library) and are packed by the path written in
   the use/import, which is how the packaged program looks them up.
   shortcut: modules are found by scanning for lines that start with
   use/import "..."; one loaded by a path built at run time is not packed. */
typedef struct { char *key; char *path; char *data; long size; } PackFile;

#ifndef _WIN32
#include <termios.h>
/* ---- Line editing for the REPL in a terminal (Linux, macOS) ------------
   The Windows console edits a line and keeps a history by itself; fgets on
   a Unix terminal does neither (the arrow keys print ^[[A). This is a small
   readline: Left/Right, Home/End, Backspace/Delete, Tab (4 spaces),
   Ctrl+A/E (start/end), Ctrl+U/K (delete to start/end), Ctrl+L (clear the
   screen), Ctrl+C (drop what was typed), Ctrl+D on an empty line (quit),
   and Up/Down through the history, kept in ~/.glowlang_history.
   shortcut: the cursor is placed by counting characters, so a line wider
   than the terminal or with double-width characters is redrawn wrongly;
   good enough for typing statements, a full terminal library would fix it. */
#define REPL_HIST_MAX 500
static char *repl_hist[REPL_HIST_MAX];
static int repl_hist_len = 0;
static char repl_hist_path[1024];

static void repl_hist_add(const char *s) {
    if (!*s || (repl_hist_len && strcmp(repl_hist[repl_hist_len - 1], s) == 0)) return;
    if (repl_hist_len == REPL_HIST_MAX) {
        free(repl_hist[0]);
        memmove(repl_hist, repl_hist + 1, sizeof(char *) * (REPL_HIST_MAX - 1));
        repl_hist_len--;
    }
    repl_hist[repl_hist_len++] = strdup(s);
}

/* History can contain private commands. Check the open file before
   changing its mode or truncating it, including history from older releases. */
static FILE *repl_hist_open(int append) {
    int fd = open(repl_hist_path, O_WRONLY | O_CREAT | (append ? O_APPEND : 0), 0600);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_uid == geteuid() &&
        (!(st.st_mode & 077) || fchmod(fd, 0600) == 0) &&
        (append || ftruncate(fd, 0) == 0)) {
        FILE *f = fdopen(fd, append ? "a" : "w");
        if (f) return f;
    }
    close(fd);
    return NULL;
}

static void repl_hist_load(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    int n = snprintf(repl_hist_path, sizeof repl_hist_path, "%s/.glowlang_history", home);
    if (n < 0 || (size_t)n >= sizeof repl_hist_path) {
        repl_hist_path[0] = 0;
        return;
    }
    FILE *f = fopen(repl_hist_path, "r");
    if (!f) return;
    char b[4096];
    int lines = 0;
    while (fgets(b, sizeof b, f)) { b[strcspn(b, "\r\n")] = 0; repl_hist_add(b); lines++; }
    fclose(f);
    /* Appending forever would grow the file: keep the last REPL_HIST_MAX. */
    if (lines > 2 * REPL_HIST_MAX && (f = repl_hist_open(0))) {
        for (int i = 0; i < repl_hist_len; i++) fprintf(f, "%s\n", repl_hist[i]);
        fclose(f);
    }
}

static void repl_hist_save(const char *s) {
    if (!repl_hist_path[0] || !*s) return;
    FILE *f = repl_hist_open(1);
    if (f) { fprintf(f, "%s\n", s); fclose(f); }
}

static void repl_redraw(const char *prompt, const char *buf, size_t len, size_t pos) {
    size_t cols = strlen(prompt);
    for (size_t i = 0; i < pos; i++) if ((buf[i] & 0xC0) != 0x80) cols++;
    printf("\r%s%.*s\x1b[K\r", prompt, (int)len, buf);
    if (cols) printf("\x1b[%zuC", cols);
    fflush(stdout);
}

/* Reads a line into out, ending in '\n'. Returns 1 for a line, 0 at the end
   of input (Ctrl+D on an empty line) and 2 when Ctrl+C dropped it. */
static int repl_read_line(const char *prompt, char *out, size_t cap) {
    struct termios old, raw;
    if (tcgetattr(0, &old) != 0) {
        fputs(prompt, stdout); fflush(stdout);
        return fgets(out, (int)cap, stdin) ? 1 : 0;
    }
    raw = old;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &raw);   /* not TCSAFLUSH: that drops pasted lines still to come */
    char buf[4096], saved[4096] = "";
    size_t len = 0, pos = 0, max = cap - 2 < sizeof buf - 1 ? cap - 2 : sizeof buf - 1;
    int h = repl_hist_len, result = 1;
    for (;;) {
        repl_redraw(prompt, buf, len, pos);
        unsigned char c;
        if (read(0, &c, 1) != 1) { result = 0; break; }
        if (c == '\r' || c == '\n') break;
        if (c == 4) {                                    /* Ctrl+D */
            if (len == 0) { result = 0; break; }
            if (pos < len) { size_t e = pos + 1; while (e < len && (buf[e] & 0xC0) == 0x80) e++; memmove(buf + pos, buf + e, len - e); len -= e - pos; }
        } else if (c == 3) { result = 2; break; }        /* Ctrl+C */
        else if (c == 127 || c == 8) {                   /* Backspace */
            if (pos > 0) { size_t s = pos - 1; while (s > 0 && (buf[s] & 0xC0) == 0x80) s--; memmove(buf + s, buf + pos, len - pos); len -= pos - s; pos = s; }
        } else if (c == 1) pos = 0;
        else if (c == 5) pos = len;
        else if (c == 21) { memmove(buf, buf + pos, len - pos); len -= pos; pos = 0; }
        else if (c == 11) len = pos;
        else if (c == 12) { printf("\x1b[H\x1b[2J"); }
        else if (c == 27) {                              /* escape sequences */
            unsigned char s[3] = {0, 0, 0};
            if (read(0, &s[0], 1) != 1 || read(0, &s[1], 1) != 1) continue;
            if (s[0] == '[' && s[1] >= '0' && s[1] <= '9') {
                if (read(0, &s[2], 1) != 1) continue;
                if (s[2] == '~') {
                    if (s[1] == '3' && pos < len) { size_t e = pos + 1; while (e < len && (buf[e] & 0xC0) == 0x80) e++; memmove(buf + pos, buf + e, len - e); len -= e - pos; }
                    else if (s[1] == '1' || s[1] == '7') pos = 0;
                    else if (s[1] == '4' || s[1] == '8') pos = len;
                }
            } else if (s[0] == '[' || s[0] == 'O') {
                if (s[1] == 'C' && pos < len) { pos++; while (pos < len && (buf[pos] & 0xC0) == 0x80) pos++; }
                else if (s[1] == 'D' && pos > 0) { pos--; while (pos > 0 && (buf[pos] & 0xC0) == 0x80) pos--; }
                else if (s[1] == 'H') pos = 0;
                else if (s[1] == 'F') pos = len;
                else if ((s[1] == 'A' && h > 0) || (s[1] == 'B' && h < repl_hist_len)) {
                    if (h == repl_hist_len) { memcpy(saved, buf, len); saved[len] = 0; }
                    h += s[1] == 'A' ? -1 : 1;
                    const char *line = h == repl_hist_len ? saved : repl_hist[h];
                    len = strlen(line);
                    if (len > max) len = max;
                    memcpy(buf, line, len);
                    pos = len;
                }
            }
        } else if (c == '\t' || c >= 32) {
            const char *ins = c == '\t' ? "    " : (const char *)&c;
            size_t n = c == '\t' ? 4 : 1;
            if (len + n <= max) { memmove(buf + pos + n, buf + pos, len - pos); memcpy(buf + pos, ins, n); len += n; pos += n; }
        }
    }
    pos = len;
    repl_redraw(prompt, buf, len, pos);
    printf(result == 2 ? "^C\r\n" : "\r\n");
    fflush(stdout);
    tcsetattr(0, TCSANOW, &old);
    if (result != 1) return result;
    buf[len] = 0;
    repl_hist_add(buf);
    repl_hist_save(buf);
    memcpy(out, buf, len);
    out[len] = '\n'; out[len + 1] = 0;
    return 1;
}
#endif

static char *pack_read(const char *path, long *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *d = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    if (d) { d[n] = '\0'; *size = n; }
    return d;
}

static int pack_word(const char *s, long n, long j, const char *w) {
    long k = (long)strlen(w);
    return n - j > k && strncmp(s + j, w, (size_t)k) == 0 && (s[j + k] == ' ' || s[j + k] == '\t');
}

/* Add the modules files[idx] uses that are not packed yet. */
static void pack_scan(PackFile **files, int *count, int idx) {
    const char *s = (*files)[idx].data, *importer = (*files)[idx].path;
    long n = (*files)[idx].size;
    for (long i = 0; i < n; i++) {
        long j = i;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        int kw = pack_word(s, n, j, "use") ? 3 : pack_word(s, n, j, "import") ? 6 : 0;
        if (kw) {
            j += kw;
            while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
            long k = j + 1;
            while (k < n && s[k] != '"' && s[k] != '\n') k++;
            if (j < n && s[j] == '"' && k < n && s[k] == '"' && k - j - 1 < 512) {
                char lit[512];
                memcpy(lit, s + j + 1, (size_t)(k - j - 1)); lit[k - j - 1] = '\0';
                int seen = 0;
                for (int q = 1; q < *count; q++) if (strcmp((*files)[q].key, lit) == 0) seen = 1;
                const char *found = NULL;
                FILE *f = seen ? NULL : glow_find_module(lit, importer, &found);
                if (f) {
                    fclose(f);
                    long sz = 0;
                    char *d = pack_read(found, &sz);
                    if (d) {
                        *files = glow_must(realloc(*files, sizeof(PackFile) * (size_t)(*count + 1)));
                        (*files)[*count] = (PackFile){ strdup(lit), strdup(found), d, sz };
                        (*count)++;
                        printf("  + %s (%s)\n", lit, found);
                    }
                } else if (!seen) {
                    fprintf(stderr, "note: %s not found; the program needs it on disk when it runs\n", lit);
                }
            }
        }
        while (i < n && s[i] != '\n') i++;
    }
}

/* runtime: the GlowLang binary to put the program on (NULL: this one);
   exe_suffix: whether the default output name ends in .exe. */
static int glow_package(const char *src_file, const char *out_file, const char *runtime, int exe_suffix) {
    PackFile *files = malloc(sizeof(PackFile));
    long src_size = 0;
    char *src = pack_read(src_file, &src_size);
    if (!src) { fprintf(stderr, "Error: Could not open source '%s'\n", src_file); free(files); return 1; }
    const char *base = strrchr(src_file, '/');
    const char *bs = strrchr(src_file, '\\');
    if (bs && (!base || bs > base)) base = bs;
    base = base ? base + 1 : src_file;
    files[0] = (PackFile){ strdup(base), strdup(src_file), src, src_size };
    int count = 1;
    for (int i = 0; i < count; i++) pack_scan(&files, &count, i);

    /* The output is named after the program unless -o says otherwise. */
    char out_buf[1024];
    if (!out_file) {
        snprintf(out_buf, sizeof(out_buf), "%s", base);
        size_t bl = strlen(out_buf);
        if (bl > 5 && strcmp(out_buf + bl - 5, ".glow") == 0) out_buf[bl - 5] = '\0';
        if (exe_suffix) strncat(out_buf, ".exe", sizeof(out_buf) - strlen(out_buf) - 1);
        out_file = out_buf;
    }

    char self_path[1024];
    FILE *fself = NULL;
    if (runtime) {
        fself = fopen(runtime, "rb");
        if (!fself) { fprintf(stderr, "Error: Could not open the runtime '%s'\n", runtime); return 1; }
    } else {
        int self_len = get_self_exe_path(self_path, sizeof(self_path) - 1);
        fself = self_len == -1 ? NULL : (self_path[self_len] = '\0', fopen(self_path, "rb"));
    }
    FILE *fout = fself ? fopen(out_file, "wb") : NULL;
    if (!fout) {
        fprintf(stderr, "Error: Could not write '%s'\n", out_file);
        if (fself) fclose(fself);
        return 1;
    }
    /* The runtime may itself be a package: copy only the runtime part. */
    fseek(fself, 0, SEEK_END);
    long runtime_size = ftell(fself);
    if (runtime_size >= 20) {
        char marker[12];
        fseek(fself, -12, SEEK_END);
        uint64_t old = 0;
        if (fread(marker, 1, 12, fself) == 12 && memcmp(marker, "GLOW_ARCHIVE", 12) == 0) {
            fseek(fself, -20, SEEK_END);
            if (fread(&old, sizeof old, 1, fself) == 1 && old <= (uint64_t)runtime_size - 20) runtime_size -= (long)old + 20;
        }
    }
    fseek(fself, 0, SEEK_SET);
    char buf[8192];
    long left = runtime_size;
    while (left > 0) {
        size_t n = fread(buf, 1, left < (long)sizeof(buf) ? (size_t)left : sizeof(buf), fself);
        if (n == 0) break;
        fwrite(buf, 1, n, fout);
        left -= (long)n;
    }
    fclose(fself);

    uint64_t total = 0;
    for (int i = 0; i < count; i++) {
        uint32_t nl = (uint32_t)strlen(files[i].key);
        uint64_t sz = (uint64_t)files[i].size;
        fwrite(&nl, sizeof nl, 1, fout); fwrite(files[i].key, 1, nl, fout);
        fwrite(&sz, sizeof sz, 1, fout); fwrite(files[i].data, 1, (size_t)sz, fout);
        total += sizeof nl + nl + sizeof sz + sz;
        free(files[i].key); free(files[i].path); free(files[i].data);
    }
    free(files);
    fwrite(&total, sizeof total, 1, fout);
    fwrite("GLOW_ARCHIVE", 1, 12, fout);
    int bad = ferror(fout);
    fclose(fout);
    if (bad) { fprintf(stderr, "Error: Could not write '%s'\n", out_file); return 1; }
#ifndef _WIN32
    chmod(out_file, 0755);
#endif
    printf("Package created: %s (%d file%s)\n", out_file, count, count == 1 ? "" : "s");
    return 0;
}

/* If this executable is a package, register its modules and run its
   program: returns 1 with the exit code in *rc. */
static int glow_run_package(int argc, char **argv, int *rc) {
    char self_path[1024];
    int len = get_self_exe_path(self_path, sizeof(self_path) - 1);
    if (len == -1) return 0;
    self_path[len] = '\0';
    FILE *f = fopen(self_path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    char marker[12];
    uint64_t total = 0;
    char *payload = NULL;
    if (fsize >= 20 && fseek(f, -12, SEEK_END) == 0 && fread(marker, 1, 12, f) == 12 &&
        memcmp(marker, "GLOW_ARCHIVE", 12) == 0 && fseek(f, -20, SEEK_END) == 0 &&
        fread(&total, sizeof total, 1, f) == 1 && total <= (uint64_t)fsize - 20 &&
        (payload = malloc((size_t)total + 1)) != NULL) {
        fseek(f, fsize - 20 - (long)total, SEEK_SET);
        if (fread(payload, 1, (size_t)total, f) != (size_t)total) { free(payload); payload = NULL; }
    }
    fclose(f);
    if (!payload) return 0;

    /* Entries; the payload stays allocated, since modules point into it. */
    const char *main_name = NULL, *main_src = NULL;
    size_t main_len = 0;
    uint64_t at = 0;
    while (at + 12 <= total) {
        uint32_t nl; uint64_t sz;
        memcpy(&nl, payload + at, sizeof nl); at += sizeof nl;
        if (at + nl + 8 > total) break;
        char *name = malloc(nl + 1);
        memcpy(name, payload + at, nl); name[nl] = '\0'; at += nl;
        memcpy(&sz, payload + at, sizeof sz); at += sizeof sz;
        if (sz > total - at) { free(name); break; }   /* at + sz could wrap */
        if (!main_src) { main_name = name; main_src = payload + at; main_len = (size_t)sz; }
        else glow_embed_module(name, payload + at, (size_t)sz);
        at += sz;
    }
    if (!main_src) return 0;

    glow_set_script_args(self_path, argc - 1, argv + 1);
    char *script = malloc(main_len + 1);
    memcpy(script, main_src, main_len); script[main_len] = '\0';
    glow_compile_begin();
    glow_pack_main_source(main_name, main_src, main_len);
    compiling_file = main_name;
    root = NULL;
    YY_BUFFER_STATE bp = yy_scan_string(script);
    int parse_res = yyparse(); yy_delete_buffer(bp);
    free(script);
    *rc = 0;
    if (parse_res != 0) { glow_compile_end(); std_cleanup(); *rc = 1; return 1; }
    if (!root) glow_compile_end();
    if (root) {
        Bytecode *main_bc = bc_new(&glow_vm->main_fe); compiling_bc = main_bc;
        glow_vm->main_fe.body = main_bc; compile(root);
        if (glow_compile_failed()) { glow_compile_end(); std_cleanup(); *rc = 1; return 1; }
        main_bc->local_count = compiler_reg_peak();
        bc_emit(main_bc, OP_RETURN, 0, 0);
        optimize_bytecode(main_bc);
        glow_compile_end();
        glow_run_main(main_bc);
        if (runtime_error_thrown) { fflush(stdout); *rc = 1; return 1; }
    }
    glow_threads_join_all();
    glow_gen_close_all();
    std_cleanup();
    return 1;
}

#ifndef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
void dump_all_bc() {
    printf("Main:\n");
    if (glow_vm->main_fe.body) {
        print_bytecode(glow_vm->main_fe.body);
    }
    for (int i = 0; glow_vm->funcs && i < glow_vm->func_cap; i++) {
        if (glow_vm->funcs[i] && glow_vm->funcs[i]->body) {
            printf("\nFunction '%s':\n", glow_vm->funcs[i]->name);
            print_bytecode(glow_vm->funcs[i]->body);
        }
    }
}
#endif

/* At the end of every program: output that did not reach its file (the disk
   is full) is an error. A pipe whose reader left early (`| head`) is not, and
   neither is a program started without an output. */
static void report_lost_output(void) {
    struct stat st;
    if (fflush(stdout) == 0 && !ferror(stdout)) return;
    if (fstat(fileno(stdout), &st) != 0) return;
    int kind = st.st_mode & S_IFMT;
    if (kind != S_IFREG && kind != S_IFCHR) return;
    fprintf(stderr, "Error: some output could not be written. Is the disk full?\n");
    _exit(1);
}

int glow_main(int argc, char **argv) {
    int packaged_rc = 0;
    atexit(report_lost_output);   /* first, so it runs after the others */
    /* The main thread owns the GIL for its whole life except while parked in a
       blocking native or yielding to a spawned thread. */
    glow_gil_acquire();
    var_table_init(); func_table_init(); vm_stack_init(); intern_table_init(); std_init();
    next_free_reg = 0;

    // 1. A packaged program (glowlang package) runs what was packed into it.
    if (glow_run_package(argc, argv, &packaged_rc)) return packaged_rc;

    if (argc == 1) {
        // Default to REPL
        goto l_REPL;
    }

    const char *subcommand = argv[1];
    if (strcmp(subcommand, "--version") == 0 || strcmp(subcommand, "-v") == 0 || strcmp(subcommand, "version") == 0) {
        printf("GlowLang %s\n", GLOWLANG_VERSION);
        return 0;
    }
    if (strcmp(subcommand, "--help") == 0 || strcmp(subcommand, "-h") == 0 || strcmp(subcommand, "help") == 0) {
        printf("GlowLang %s\n", GLOWLANG_VERSION);
        printf("Usage: glowlang <subcommand> [args]\n\n");
        printf("Subcommands:\n");
        printf("  run <file.glow>   Execute a GlowLang script (default)\n");
        printf("  run --allow ENTRY ... <file.glow>\n");
        printf("                    Run it with only these permissions (read:PATH, write:PATH,\n");
        printf("                    net:HOST, env:NAME, listen, run, ffi); Linux enforces them\n");
        printf("                    for the whole process\n");
        printf("  repl              Launch the interactive development shell\n");
        printf("  check <file.glow> Find syntax errors and undefined names without running\n");
        printf("  trace <file.glow> Execute with frame-by-frame VM tracing\n");
        printf("  profile <file.glow> Execute, then list the busiest lines and the time per function\n");
        printf("  profile --energy <file.glow>\n");
        printf("                    Execute at full speed, then show the energy the CPU used\n");
        printf("  debug <file.glow> Execute with interactive step-by-step debugger\n");
        printf("  package <src>     Create a standalone executable binary\n");
        printf("  build --c <src>   Package it with its typed int/float/bool functions compiled to C\n");
        printf("  new <name>        Start a web API project (login, database, tests)\n");
        printf("  watch <file.glow> Run a program, and again each time a .glow file changes\n");
        printf("  test [paths]      Run the test_ functions in test_*.glow files\n");
        printf("  fmt [--check] [paths] Re-indent .glow files the same way everywhere\n");
        printf("  --dump-bc <file>  Dump compiled bytecode for debugging\n");
        printf("  --lsp             Start the Language Server Protocol (LSP) mode\n");
        printf("  --version         Print the GlowLang version\n\n");
        printf("Options:\n");
        printf("  -o <output>       Specify output file for 'package' subcommand\n");
        printf("  --target <os-cpu> 'package' for linux-x64, macos-arm64, macos-x64 or windows-x64\n");
        printf("  --runtime <file>  'package' onto this GlowLang binary instead of this one\n");
        return 0;
    }

    /* Commands written in GlowLang: `glowlang new <name>` runs
       lib/new_project.glow and `glowlang watch <file>` lib/watch.glow, as
       `glowlang run <that file> <args>`. */
    int for_target = 0;   /* glowlang package ... --target T: lib/package_target.glow */
    for (int i = 2; strcmp(subcommand, "package") == 0 && i < argc; i++) if (strcmp(argv[i], "--target") == 0) for_target = 1;
    const char *lib_cmd = strcmp(subcommand, "new") == 0 ? "lib/new_project.glow"
                        : strcmp(subcommand, "watch") == 0 ? "lib/watch.glow"
                        : strcmp(subcommand, "test") == 0 ? "lib/testrunner.glow"
                        : strcmp(subcommand, "fmt") == 0 ? "lib/fmt.glow"
                        : for_target ? "lib/package_target.glow" : NULL;
    if (lib_cmd) {
        const char *found = NULL;
        FILE *nf = glow_find_module(lib_cmd, "", &found);
        if (!nf) { fprintf(stderr, "glowlang %s: the standard library (%s) is missing\n", subcommand, lib_cmd); return 1; }
        fclose(nf);
        char **nargv = malloc(sizeof(char *) * (size_t)(argc + 2));
        nargv[0] = argv[0]; nargv[1] = "run"; nargv[2] = (char *)found;
        for (int i = 2; i < argc; i++) nargv[i + 1] = argv[i];
        nargv[argc + 1] = NULL;
        argc = argc + 1; argv = nargv; subcommand = "run";
    }

    if (strcmp(subcommand, "build") == 0) {
        const char *usage = "Usage: glowlang build --c <file.glow> [-o output]\n";
        const char *src = NULL, *out_file = NULL;
        int to_c = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--c") == 0) to_c = 1;
            else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out_file = argv[++i];
            else if (!src) src = argv[i];
            else { fprintf(stderr, "glowlang build: unexpected '%s'\n%s", argv[i], usage); return 1; }
        }
        if (!src || !to_c) { fprintf(stderr, "%s", usage); return 1; }
        FILE *program = fopen(src, "r");
        if (!program) { fprintf(stderr, "Error: Could not open source '%s'\n", src); return 1; }
        glow_compile_begin();
        compiling_file = src;
        root = NULL;
        int parse_res = glow_parse_file(program);
        if (parse_res != 0) { glow_compile_end(); return 1; }
        /* The C file and the runtime built from it go next to the output
           (or the program) and are removed once the package is written. */
        char c_path[1100], runtime[1100], lib_dir[1024];
        snprintf(c_path, sizeof c_path, "%s.c", out_file ? out_file : src);
        snprintf(runtime, sizeof runtime, "%s.runtime", out_file ? out_file : src);
        printf("Compiling %s to C:\n", src);
        int n_c = glow_cgen_write(root, c_path);
        glow_compile_end();
        if (n_c < 0) return 1;
        int len = get_self_exe_path(lib_dir, sizeof(lib_dir) - 1);
        if (len == -1) { fprintf(stderr, "glowlang build: cannot find this glowlang's folder\n"); remove(c_path); return 1; }
        lib_dir[len] = '\0';
        char *slash = strrchr(lib_dir, '/');
#ifdef _WIN32
        char *bslash = strrchr(lib_dir, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
        int exe_suffix = 1;
#else
        int exe_suffix = 0;
#endif
        if (slash) *slash = '\0';
        int rc = glow_cgen_link(c_path, lib_dir, runtime);
        remove(c_path);
        if (rc == 0) rc = glow_package(src, out_file, runtime, exe_suffix);
        remove(runtime);
        return rc;
    }

    if (strcmp(subcommand, "package") == 0) {
        const char *usage = "Usage: glowlang package <file.glow> [-o output] [--target linux-x64|macos-arm64|macos-x64|windows-x64] [--runtime glowlang-binary]\n";
        if (argc < 3) { fprintf(stderr, "%s", usage); return 1; }
        const char *out_file = NULL, *runtime = NULL;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out_file = argv[++i];
            else if (strcmp(argv[i], "--runtime") == 0 && i + 1 < argc) runtime = argv[++i];
            else { fprintf(stderr, "glowlang package: unexpected '%s'\n%s", argv[i], usage); return 1; }
        }
#ifdef _WIN32
        int exe_suffix = 1;
#else
        int exe_suffix = 0;
#endif
        return glow_package(argv[2], out_file, runtime, runtime ? 0 : exe_suffix);
    }

    if (strcmp(subcommand, "repl") == 0) {
        goto l_REPL;
    } else if (strcmp(subcommand, "check") == 0 || strcmp(subcommand, "run") == 0 || strcmp(subcommand, "trace") == 0 || strcmp(subcommand, "debug") == 0 || strcmp(subcommand, "profile") == 0 || strcmp(subcommand, "--dump-bc") == 0) {
        int dump_bc = 0;
        int check_only = (strcmp(subcommand, "check") == 0);
        int profile_mode = (strcmp(subcommand, "profile") == 0);
        if (strcmp(subcommand, "trace") == 0) trace_mode = 1;
        if (strcmp(subcommand, "debug") == 0) debug_mode = 1;
        const char *filename = NULL;
        /* glowlang run --allow ENTRY ... file.glow: the program gets the
           limits a `with` list gives a module. */
        const char *allow[64];
        int n_allow = 0, first = 2;
        while (strcmp(subcommand, "run") == 0 && first + 1 < argc && strcmp(argv[first], "--allow") == 0) {
            if (n_allow == 64) { fprintf(stderr, "glowlang run: at most 64 --allow entries\n"); return 1; }
            allow[n_allow++] = argv[first + 1];
            first += 2;
        }
        int energy_mode = profile_mode && argc > 2 && strcmp(argv[2], "--energy") == 0;
        if (energy_mode) { profile_mode = 0; first = 3; }
        if (energy_mode && argc < 4) { fprintf(stderr, "Usage: glowlang profile --energy <file.glow>\n"); return 1; }

        if (strcmp(subcommand, "--dump-bc") == 0) {
            dump_bc = 1;
            filename = (argc > 2) ? argv[2] : NULL;
        } else {
            filename = (argc > first) ? argv[first] : NULL;
        }

        if (!filename && !check_only) {
            // If 'run' was used without filename, maybe it was 'glow file.glow' (old style)
            filename = subcommand;
        }

        if (filename) {
            if (!glow_source_ok(filename)) {
                fprintf(stderr, "Error: GlowLang source files must have the '.glow' extension (or start with a #! line).\n");
                return 1;
            }
            glow_pass_script_args(filename, argc, argv);
            if (n_allow) {
                char err[600];
                const GlowPerms *limits = glow_perms_parse(allow, n_allow, filename, NULL, err, sizeof(err));
                int os = limits ? glow_perms_enforce_os(limits, filename, err, sizeof(err)) : -1;
                if (os < 0) { fprintf(stderr, "glowlang run --allow: %s\n", err); return 1; }
                if (os == 0)
#ifdef __linux__
                    /* The seccomp rules for run and ffi still hold without Landlock. */
                    fprintf(stderr, "Note: this system cannot enforce the file and network limits of --allow for the whole process "
                                    "(Landlock needs Linux 5.13 or later); GlowLang checks them in its own code.\n");
#else
                    fprintf(stderr, "Note: this system cannot enforce --allow for the whole process; "
                                    "GlowLang checks it in its own code.\n");
#endif
                glow_compiling_perms = limits;
            }
            FILE *program = fopen(filename, "r");
            if (program) {
                glow_compile_begin();
                compiling_file = filename;
                root = NULL;
                int parse_res = glow_parse_file(program);
                if (parse_res != 0) {
                    glow_compile_end();
                    std_cleanup();
                    return 1;
                }
                if (!root) glow_compile_end();
                if (root) {
                    if (glow_vm->main_fe.body) bc_free(glow_vm->main_fe.body);
                    Bytecode *main_bc = bc_new(&glow_vm->main_fe); compiling_bc = main_bc; next_free_reg = 0;
                    glow_vm->main_fe.body = main_bc;
                    compile(root);
                    if (glow_compile_failed()) { glow_compile_end(); std_cleanup(); return 1; }
                    main_bc->local_count = compiler_reg_peak();
                    bc_emit(main_bc, OP_RETURN, 0, 0);
                    optimize_bytecode(main_bc);
                    glow_compile_end();

                    if (dump_bc) {
                        for (int i=0; i<glow_vm->func_cap; i++) {
                            if (glow_vm->funcs[i] && glow_vm->funcs[i]->body) {
                                printf("Function: %s\n", glow_vm->funcs[i]->name);
                                print_bytecode(glow_vm->funcs[i]->body);
                            }
                        }
                        printf("Main:\n");
                        print_bytecode(main_bc);
                    }

                    if (!check_only) {
                        if (energy_mode && !glow_energy_begin()) return 1;
                        if (profile_mode) glow_profile_begin();
                        glow_run_main(main_bc);
                        if (profile_mode) { fflush(stdout); glow_profile_report(); }
                        if (runtime_error_thrown) {
                            /* Spawned threads may still be parked on the GIL, so
                               leave the heap alone and just exit. */
                            fflush(stdout);
                            return 1;
                        }
                        glow_threads_join_all();
                        if (energy_mode) { fflush(stdout); if (!glow_energy_report()) return 1; }
                        glow_gen_close_all();
                    } else {
                        glow_check_names(main_bc);
                        printf("Syntax Check: OK\n");
                    }
                }
            } else {
                fprintf(stderr, "Error: Could not open file '%s'\n", filename);
                return 1;
            }
        }
    } else if (strcmp(subcommand, "--lsp") == 0) {
        handle_client(0);
        return 0;
    } else {
        // Old style: glow file.glow
        const char *filename = subcommand;
        if (!glow_source_ok(filename)) {
            fprintf(stderr, "Error: GlowLang source files must have the '.glow' extension (or start with a #! line).\n");
            return 1;
        }
        glow_pass_script_args(filename, argc, argv);
        FILE *program = fopen(filename, "r");
        if (program) {
            glow_compile_begin();
            compiling_file = filename;
            root = NULL;
            int parse_res = glow_parse_file(program);
            if (parse_res != 0) {
                glow_compile_end();
                std_cleanup();
                return 1;
            }
            if (!root) glow_compile_end();
            if (root) {
                if (glow_vm->main_fe.body) bc_free(glow_vm->main_fe.body);
                Bytecode *main_bc = bc_new(&glow_vm->main_fe); compiling_bc = main_bc; next_free_reg = 0;
                glow_vm->main_fe.body = main_bc;
                compile(root);
                if (glow_compile_failed()) { glow_compile_end(); std_cleanup(); return 1; }
                main_bc->local_count = compiler_reg_peak();
                bc_emit(main_bc, OP_RETURN, 0, 0);
                optimize_bytecode(main_bc);
                glow_compile_end();
                glow_run_main(main_bc);
                if (runtime_error_thrown) {
                    fflush(stdout);
                    return 1;
                }
                glow_threads_join_all();
                glow_gen_close_all();
            }
        } else {
            fprintf(stderr, "Usage: glow [run|repl|check] <file>\n");
            return 1;
        }
    }

    std_cleanup();
    return 0;

l_REPL:;
    /* Input from a file or a pipe (glowlang repl < session.glow) gets no
       banner or prompts, only what the statements print. */
#ifdef _WIN32
    int interactive = _isatty(_fileno(stdin));
#else
    int interactive = isatty(fileno(stdin));
#endif
    if (interactive) printf("GlowLang %s Interactive REPL\nType 'exit' to quit.\n", GLOWLANG_VERSION);
#ifndef _WIN32
    const char *term = getenv("TERM");
    int line_editing = interactive && isatty(fileno(stdout)) && !(term && strcmp(term, "dumb") == 0);
    if (line_editing) repl_hist_load();
#endif
    /* What has been typed so far: a statement can take several lines (a
       block up to its `end`, or brackets left open), so lines are added
       here, with a "...." prompt, until the parser no longer stops short.
       Two empty lines in a row give up on an unfinished statement. */
    char line_buf[4096];
    char *src = NULL; size_t src_len = 0, src_cap = 0;
    int first_line = 1, src_lines = 0, blank_run = 0;
    compiling_file = "<stdin>";
    while (1) {
        int at_eof;
#ifndef _WIN32
        if (line_editing) {
            int got = repl_read_line(src_len ? "....  " : "glow> ", line_buf, sizeof(line_buf));
            if (got == 2) { src_len = 0; src_lines = 0; blank_run = 0; continue; }   /* Ctrl+C */
            at_eof = got == 0;
        } else
#endif
        {
            if (interactive) printf(src_len ? "....  " : "glow> ");
            fflush(stdout);
            at_eof = !fgets(line_buf, sizeof(line_buf), stdin);
        }
        if (at_eof && !src_len) break;
        if (!at_eof) {
            if (!src_len) {
                const char *w = line_buf;
                while (*w == ' ' || *w == '\t') w++;
                if (strncmp(w, "exit", 4) == 0 && (w[4] == '\n' || w[4] == '\r' || w[4] == 0 || w[4] == ' ')) break;
            }
            size_t n = strlen(line_buf);
            if (src_len + n + 2 > src_cap) { src_cap = (src_len + n + 2) * 2; src = glow_must(realloc(src, src_cap)); }
            memcpy(src + src_len, line_buf, n + 1); src_len += n;
            /* A line longer than the buffer comes in pieces: wait for its end. */
            if (n && line_buf[n - 1] != '\n' && !feof(stdin)) continue;
            src_lines++;
            const char *p = line_buf;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            blank_run = *p ? 0 : blank_run + 1;
            if (src_lines == 1 && !*p) { src_len = 0; src_lines = 0; first_line++; continue; }
        }
        if (src_len && src[src_len - 1] != '\n') { src[src_len++] = '\n'; src[src_len] = 0; }
        glow_clear_errors();
        glow_compile_begin();
        int pr = glow_repl_parse(src, first_line, at_eof || blank_run >= 2);
        if (pr != 0 || !root) glow_compile_end();
        if (pr == 1) continue;
        first_line += src_lines;
        src_len = 0; src_lines = 0; blank_run = 0;
        if (pr == 0 && root) {
            if (!glow_vm->main_fe.body) glow_vm->main_fe.body = bc_new(&glow_vm->main_fe);
            Bytecode *main_bc = glow_vm->main_fe.body; compiling_bc = main_bc;
            int old_count = main_bc->count;
            /* An expression on its own shows its value (unless none). */
            int value_reg = -1;
            if (root->type == NODE_EXPR_STMT && root->left) value_reg = compile_repl_value(root->left);
            else compile(root);
            int reg_peak = compiler_reg_peak();
            if (glow_compile_failed()) main_bc->count = old_count;
            glow_compile_end();
            if (main_bc->count > old_count) {
                main_bc->local_count = reg_peak;
                int ret_idx = bc_emit(main_bc, OP_RETURN, 0, 0);
                if (value_reg >= 0) main_bc->code[ret_idx].r0 = value_reg;
                Instruction *start_pc = &main_bc->code[old_count];
                runtime_error_thrown = 0;
                Value res = run_bytecode(main_bc, start_pc, NULL, 0);
                if (has_exception) { print_error_trace(pending_exception); has_exception = 0; }
                else if (runtime_error_thrown) runtime_error_thrown = 0;   /* already reported */
                else if (value_reg >= 0 && GET_TYPE(res) != VAL_NONE) { print_value(res); printf("\n"); }
                main_bc->count = ret_idx;
            }
        }
        if (at_eof) break;
    }
    free(src);
    glow_threads_join_all();
    std_cleanup();
    return 0;
}
