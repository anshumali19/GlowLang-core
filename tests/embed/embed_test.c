/* Verification suite for src/glowlang_embed.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glowlang_embed.h"

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s (last_error=%s)\n", \
                __FILE__, __LINE__, msg, \
                glow_embed_last_error() ? glow_embed_last_error() : "none"); \
        return 1; \
    } \
} while (0)

static GlowValue host_scale(int argc, const GlowValue *argv) {
    if (argc < 2 || !glow_is_int(argv[0]) || !glow_is_string(argv[1])) {
        return glow_embed_raise("host_scale expects (int, string)");
    }
    int64_t n = glow_to_int(argv[0]);
    size_t len = 0;
    const char *s = glow_to_cstring(argv[1], &len);
    char buf[128];
    snprintf(buf, sizeof(buf), "%s:%lld", s ? s : "", (long long)(n * 3));
    return glow_val_string(buf);
}

int main(void) {
    glow_embed_init();

    /* 1. Empty and comment-only input. */
    GlowValue out = glow_val_int(99);
    CHECK(glow_embed_eval("", "<empty>", &out) == 0, "empty eval");
    CHECK(glow_is_none(out), "empty returns none");
    CHECK(glow_embed_eval("# comment only\n", "<comment>", &out) == 0, "comment eval");
    CHECK(glow_is_none(out), "comment returns none");

    /* 2. Single expression without trailing newline, and multi-statement state. */
    CHECK(glow_embed_eval("40 + 2", "<expr>", &out) == 0, "expr eval");
    CHECK(glow_is_int(out) && glow_to_int(out) == 42, "40 + 2 == 42");
    CHECK(glow_embed_last_error() == NULL, "no error after success");

    CHECK(glow_embed_eval("let base = 10\nfunc compute(x):\n    return base + x * 2\nend\ncompute(6)", "<chunk>", &out) == 0, "chunk eval");
    CHECK(glow_is_int(out) && glow_to_int(out) == 22, "compute(6) == 22");

    /* 3. Calling a GlowLang function from C across interpreter and JIT tiers (>60 calls). */
    GlowValue fn = glow_embed_get_global("compute");
    CHECK(!glow_is_none(fn), "lookup compute");
    for (int i = 0; i < 65; i++) {
        GlowValue arg = glow_val_int(i);
        CHECK(glow_embed_call(fn, 1, &arg, &out) == 0, "call compute");
        CHECK(glow_to_int(out) == 10 + i * 2, "compute result");
    }

    /* 4. Globals, 64-bit integers past 48-bit inline range, floats, bools, and ropes. */
    int64_t big = 9000000000000000005LL;
    glow_embed_set_global("big_num", glow_val_int(big));
    CHECK(glow_embed_eval("big_num + 2", "<big>", &out) == 0, "big int eval");
    CHECK(glow_is_int(out) && glow_to_int(out) == big + 2, "big int roundtrip");

    glow_embed_set_global("pi_approx", glow_val_double(3.5));
    glow_embed_set_global("flag", glow_val_bool(1));
    CHECK(glow_embed_eval("let f_out = 0.0\nwhen flag:\n    f_out = pi_approx * 1.5\nend\nf_out", "<cond>", &out) == 0, "float/bool eval");
    CHECK(glow_is_double(out) && glow_to_double(out) == 5.25, "3.5 * 1.5 == 5.25");

    CHECK(glow_embed_eval("let s = \"\"\nfor i from 1 to 80:\n    s = s + \"abcd\"\nend\ns", "<rope>", &out) == 0, "rope eval");
    size_t slen = 0;
    const char *sc = glow_to_cstring(out, &slen);
    CHECK(sc != NULL && slen == 320 && strncmp(sc, "abcdabcd", 8) == 0, "rope flatten");

    /* 5. Host C function called from GlowLang, plus host error recovery. */
    glow_embed_register_fn("host_scale", host_scale);
    CHECK(glow_embed_eval("host_scale(7, \"item\")", "<host>", &out) == 0, "host fn call");
    CHECK(glow_is_string(out) && strcmp(glow_to_cstring(out, NULL), "item:21") == 0, "host fn return");

    CHECK(glow_embed_eval("host_scale(\"bad\", 1)", "<host-err>", &out) != 0, "host raise caught");
    CHECK(glow_embed_last_error() != NULL && strstr(glow_embed_last_error(), "host_scale expects") != NULL, "host error text");

    /* 6. Syntax error (with file:line location), uncaught throw, missing file, and subsequent VM recovery. */
    CHECK(glow_embed_eval("when true:\n    let x = 1", "<unclosed>", &out) != 0, "syntax error fails");
    CHECK(glow_embed_last_error() != NULL && strstr(glow_embed_last_error(), "<unclosed>:") != NULL, "syntax error location set");

    CHECK(glow_embed_eval("throw \"custom boom\"", "<throw>", &out) != 0, "uncaught throw fails");
    CHECK(glow_embed_last_error() != NULL && strstr(glow_embed_last_error(), "custom boom") != NULL, "throw message set");

    CHECK(glow_embed_eval_file("no_such_embed_script.glow", &out) != 0, "missing file fails");
    CHECK(glow_embed_last_error() != NULL, "missing file message set");

    /* VM still works cleanly after errors. */
    CHECK(glow_embed_eval("compute(10)", "<recover>", &out) == 0, "recovery eval");
    CHECK(glow_to_int(out) == 30, "compute(10) == 30 after recovery");

    glow_embed_cleanup();
    printf("embed_test: all checks passed\n");
    return 0;
}
