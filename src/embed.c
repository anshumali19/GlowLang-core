/* Public C embedding interface (declared in glowlang_embed.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glowlang.h"
#include "glowlang_embed.h"

extern Node *root;
extern int yyparse(void);

typedef struct {
    GlowHostFn fn;
} EmbedHostBox;

static THREAD_LOCAL char embed_err_buf[512];
static THREAD_LOCAL int embed_has_err = 0;
static int embed_initialized = 0;

static void embed_clear_err(void) {
    embed_err_buf[0] = '\0';
    embed_has_err = 0;
}

static void embed_set_err(const char *msg) {
    snprintf(embed_err_buf, sizeof(embed_err_buf), "%s", msg ? msg : "error");
    embed_has_err = 1;
}

static void embed_capture_vm_err(void) {
    if (pending_exception) {
        char *s = value_to_new_cstring(pending_exception);
        embed_set_err(s ? s : "runtime error");
        free(s);
    } else if (!embed_has_err) {
        embed_set_err("runtime error");
    }
    has_exception = 0;
    runtime_error_thrown = 0;
    pending_exception = 0;
    free(exception_stack_trace);
    exception_stack_trace = NULL;
}

/* The code did not compile: keeps the first message for the caller and ends
   the compilation. */
static int embed_syntax_error(const char *file_tag, int prev_quiet) {
    if (glow_error_count > 0 && glow_errors[0].message) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s:%d: %s", file_tag, glow_errors[0].line, glow_errors[0].message);
        embed_set_err(msg);
    } else {
        embed_set_err("syntax error");
    }
    glow_clear_errors();
    glow_compile_end();
    glow_quiet_errors = prev_quiet;
    return 1;
}

static int compile_embed_chunk(Node *n) {
    if (!n) return -1;
    if (n->type == NODE_EXPR_STMT && n->left) return compile_repl_value(n->left);
    if (n->type == NODE_SEQ) {
        compile(n->left);
        return compile_embed_chunk(n->right);
    }
    compile(n);
    return -1;
}

static Value embed_host_trampoline(int argc, Value *args) {
    EmbedHostBox *box = glow_current_native ? (EmbedHostBox *)glow_current_native->data : NULL;
    if (!box || !box->fn) return value_none();
    return (Value)box->fn(argc, (const GlowValue *)args);
}

static char *embed_read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    char *buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) buf[n] = '\0';
    return buf;
}

void glow_embed_init(void) {
    if (embed_initialized) return;
    embed_initialized = 1;
    embed_clear_err();
    glow_gil_acquire();
    var_table_init();
    func_table_init();
    vm_stack_init();
    intern_table_init();
    std_init();
    next_free_reg = 0;
}

void glow_embed_cleanup(void) {
    if (!embed_initialized) return;
    glow_threads_join_all();
    glow_gen_close_all();
    std_cleanup();
    embed_initialized = 0;
}

int glow_embed_eval(const char *source, const char *filename, GlowValue *out) {
    if (out) *out = value_none();
    embed_clear_err();
    if (!source) { embed_set_err("source is NULL"); return 1; }

    size_t n = strlen(source);
    char *buf = malloc(n + 2);
    if (!buf) { embed_set_err("out of memory"); return 1; }
    memcpy(buf, source, n);
    if (n > 0 && buf[n - 1] != '\n') buf[n++] = '\n';
    buf[n] = '\0';

    int prev_quiet = glow_quiet_errors;
    glow_quiet_errors = 1;

    glow_compile_begin();
    const char *file_tag = filename ? intern_string(filename) : "<embed>";
    compiling_file = file_tag;
    glow_clear_errors();
    root = NULL;
    line_num = 1;
    lexer_block_reset();
    YY_BUFFER_STATE bp = yy_scan_string(buf);
    int pr = yyparse();
    yy_delete_buffer(bp);
    lexer_block_reset();
    free(buf);

    if (pr != 0 || glow_error_count > 0) return embed_syntax_error(file_tag, prev_quiet);
    if (!root) {
        glow_compile_end();
        glow_quiet_errors = prev_quiet;
        return 0;
    }

    if (!glow_vm->main_fe.body) {
        /* A new interpreter: no registers are in use (the last compile may
           have been another interpreter's). */
        glow_vm->main_fe.body = bc_new(&glow_vm->main_fe);
        next_free_reg = 0;
    }
    Bytecode *main_bc = glow_vm->main_fe.body;
    compiling_bc = main_bc;
    int old_count = main_bc->count;
    int value_reg = compile_embed_chunk(root);
    if (glow_compile_failed()) {
        main_bc->count = old_count;
        return embed_syntax_error(file_tag, prev_quiet);
    }
    if (main_bc->count > old_count) {
        main_bc->local_count = compiler_reg_peak();
        int ret_idx = bc_emit(main_bc, OP_RETURN, 0, 0);
        if (value_reg >= 0) main_bc->code[ret_idx].r0 = value_reg;
        glow_compile_end();
        Instruction *start_pc = &main_bc->code[old_count];
        has_exception = 0;
        runtime_error_thrown = 0;
        Value res = run_bytecode(main_bc, start_pc, NULL, 0);
        main_bc->count = ret_idx;
        if (has_exception || runtime_error_thrown) {
            embed_capture_vm_err();
            glow_quiet_errors = prev_quiet;
            return 1;
        }
        if (out && value_reg >= 0) *out = (GlowValue)res;
    } else {
        glow_compile_end();
    }
    glow_quiet_errors = prev_quiet;
    return 0;
}

int glow_embed_eval_file(const char *path, GlowValue *out) {
    if (out) *out = value_none();
    embed_clear_err();
    if (!path) { embed_set_err("path is NULL"); return 1; }
    char *src = embed_read_file(path);
    if (!src) {
        char msg[320];
        snprintf(msg, sizeof(msg), "could not open '%s'", path);
        embed_set_err(msg);
        return 1;
    }
    int rc = glow_embed_eval(src, path, out);
    free(src);
    return rc;
}

void glow_embed_set_global(const char *name, GlowValue val) {
    if (name) var_set(name, (Value)val);
}

GlowValue glow_embed_get_global(const char *name) {
    if (!name) return value_none();
    int slot = global_find_slot(name);
    if (slot >= 0 && GET_TYPE(glow_vm->globals.values[slot]) != VAL_NONE)
        return (GlowValue)glow_vm->globals.values[slot];
    FuncEntry *fe = func_get(intern_string(name));
    if (fe) return (GlowValue)bound_method_new(value_none(), fe);
    return value_none();
}

/* C bodies by function name, for the whole process (every VM compiles
   with them), so they can be set before glow_embed_init or glow_main. The
   compiler looks a top-level function up here when it compiles its
   definition (OP_C_BODY). */
static struct { char *name; GlowCBody fn; } *c_bodies;
static int c_body_count;

void glow_embed_set_c_body(const char *name, GlowCBody fn) {
    if (!name || !fn) return;
    for (int i = 0; i < c_body_count; i++)
        if (strcmp(c_bodies[i].name, name) == 0) { c_bodies[i].fn = fn; return; }
    c_bodies = glow_must(realloc(c_bodies, sizeof(*c_bodies) * (size_t)(c_body_count + 1)));
    c_bodies[c_body_count].name = strdup(name);
    c_bodies[c_body_count].fn = fn;
    c_body_count++;
}

GlowCBody glow_c_body_find(const char *name) {
    for (int i = 0; i < c_body_count; i++)
        if (strcmp(c_bodies[i].name, name) == 0) return c_bodies[i].fn;
    return NULL;
}

void glow_embed_register_fn(const char *name, GlowHostFn fn) {
    if (!name || !fn) return;
    EmbedHostBox *box = malloc(sizeof(EmbedHostBox));
    if (!box) return;
    box->fn = fn;
    const char *iname = intern_string(name);
    var_set(iname, native_func_new_data(iname, embed_host_trampoline, box, free));
}

int glow_embed_call(GlowValue callable, int argc, const GlowValue *argv, GlowValue *out) {
    if (out) *out = value_none();
    embed_clear_err();
    if (argc < 0 || argc > 255) { embed_set_err("argc must be between 0 and 255"); return 1; }
    Value args_copy[256];
    for (int i = 0; i < argc; i++) args_copy[i] = argv ? (Value)argv[i] : value_none();

    int prev_quiet = glow_quiet_errors;
    glow_quiet_errors = 1;
    has_exception = 0;
    runtime_error_thrown = 0;
    Value r = glow_call_value((Value)callable, argc, args_copy);
    glow_quiet_errors = prev_quiet;

    if (IS_DEOPT(r)) { embed_set_err("value is not callable"); return 1; }
    if (has_exception || runtime_error_thrown) {
        embed_capture_vm_err();
        return 1;
    }
    if (out) *out = (GlowValue)r;
    return 0;
}

GlowValue glow_embed_raise(const char *message) {
    pending_exception = value_string_copy(message ? message : "host error");
    has_exception = 1;
    return value_none();
}

const char *glow_embed_last_error(void) {
    return embed_has_err ? embed_err_buf : NULL;
}

GlowValue glow_val_none(void) { return value_none(); }
GlowValue glow_val_bool(int b) { return value_bool(b ? 1 : 0); }
GlowValue glow_val_int(int64_t n) {
    if (fits_int48(n)) return value_int(n);
    return value_bigint(bigint_from_int64(n));
}
GlowValue glow_val_double(double d) { return value_float(d); }
GlowValue glow_val_string(const char *s) { return value_string_copy(s ? s : ""); }
GlowValue glow_val_string_len(const char *s, size_t len) { return value_string_copy_len(s ? s : "", len); }

int glow_is_none(GlowValue v) { return GET_TYPE((Value)v) == VAL_NONE; }
int glow_is_bool(GlowValue v) { return GET_TYPE((Value)v) == VAL_BOOL; }
int glow_is_int(GlowValue v) {
    Value x = (Value)v;
    return GET_TYPE(x) == VAL_INT || ((x & MASK_PAYLOAD) && is_bigint(x));
}
int glow_is_double(GlowValue v) { return GET_TYPE((Value)v) == VAL_FLOAT; }
int glow_is_string(GlowValue v) { return GET_TYPE((Value)v) == VAL_STRING && (v & MASK_PAYLOAD); }

int glow_to_bool(GlowValue v) { return GET_TYPE((Value)v) == VAL_BOOL ? AS_BOOL((Value)v) : 0; }
int64_t glow_to_int(GlowValue v) {
    Value x = (Value)v;
    if (GET_TYPE(x) == VAL_INT) return AS_INT(x);
    if ((x & MASK_PAYLOAD) && is_bigint(x)) {
        int64_t out = 0;
        if (bigint_fits_int64(AS_BIGINT(x), &out)) return out;
    }
    if (GET_TYPE(x) == VAL_FLOAT) return (int64_t)AS_FLOAT(x);
    return 0;
}
double glow_to_double(GlowValue v) {
    Value x = (Value)v;
    if ((x & MASK_PAYLOAD) && is_bigint(x)) return bigint_to_double(AS_BIGINT(x));
    return val_to_double(x);
}
const char *glow_to_cstring(GlowValue v, size_t *len_out) {
    Value x = (Value)v;
    if (GET_TYPE(x) != VAL_STRING || !(x & MASK_PAYLOAD)) {
        if (len_out) *len_out = 0;
        return NULL;
    }
    if (len_out) *len_out = rope_length(x);
    return AS_STRING(x);
}
