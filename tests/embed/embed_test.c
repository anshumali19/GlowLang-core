/* Verification suite for src/glowlang_embed.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glowlang_embed.h"
#ifdef _WIN32
#include <windows.h>
#endif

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

/* C bodies for typed functions. Each GlowLang body below answers
   differently, so a check can tell which one ran. */
static int twice_calls = 0, plain_calls = 0;
static int c_twice(const GlowCValue *a, GlowCValue *r) {
    twice_calls++;
    if (a[0].i > 1000) return 1;   /* declined: the GlowLang body answers */
    r->i = a[0].i * 2;
    return 0;
}
static int c_half(const GlowCValue *a, GlowCValue *r) { r->f = a[0].f / 2; return 0; }
static int c_huge(const GlowCValue *a, GlowCValue *r) { (void)a; r->i = (int64_t)1 << 50; return 0; }
static int c_both(const GlowCValue *a, GlowCValue *r) { r->b = a[0].b && a[1].i > 0; return 0; }
static int c_plain(const GlowCValue *a, GlowCValue *r) { (void)a; (void)r; plain_calls++; return 0; }

int main(void) {
    glow_embed_init();

#ifdef _WIN32
    /* A leftover file named with this process and thread used to block export. */
    char collision[1024];
    snprintf(collision, sizeof collision,
        "let xdir = fs.join(os.temp_dir(), crypto.random_hex(16))\n"
        "let xdest = fs.join(xdir, \"test.xlsx\")\n"
        "let stale = xdest + \".%lu.%lu.tmp\"\n"
        "when not fs.mkdir(xdir):\n    throw \"mkdir failed\"\nend\n"
        "try:\n"
        "    fs.write(stale, \"keep\")\n"
        "    excel.write(xdest, [[42]])\n"
        "    when fs.read(stale) != \"keep\" or not fs.exists(xdest):\n"
        "        throw \"file collision\"\n    end\n"
        "finally:\n"
        "    fs.remove(stale)\n    fs.remove(xdest)\n    fs.remove(xdir)\nend\n",
        GetCurrentProcessId(), GetCurrentThreadId());
    GlowValue collision_result;
    CHECK(glow_embed_eval(collision, "<xlsx>", &collision_result) == 0, "XLSX staging collision");
#endif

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

    /* 7. C bodies for typed functions, set before the definitions. */
    glow_embed_set_c_body("twice", c_twice);
    glow_embed_set_c_body("half", c_half);
    glow_embed_set_c_body("huge", c_huge);
    glow_embed_set_c_body("both", c_both);
    glow_embed_set_c_body("plain", c_plain);
    CHECK(glow_embed_eval(
        "func twice(n: int) -> int:\n    when n > 1000:\n        return n * 2 + 1\n    end\n    return n * 2\nend\n"
        "func half(x: float) -> float:\n    return x\nend\n"
        "func huge() -> int:\n    return 0\nend\n"
        "func both(b: bool, n: int) -> bool:\n    return false\nend\n"
        "func plain(n):\n    return n\nend\n", "<c-bodies>", &out) == 0, "define typed functions");
    CHECK(glow_embed_eval("twice(21)", "<c>", &out) == 0 && glow_to_int(out) == 42, "C body answers");
    CHECK(twice_calls == 1, "C body ran once");
    CHECK(glow_embed_eval("twice(5000)", "<c>", &out) == 0 && glow_to_int(out) == 10001, "declined call runs the GlowLang body");
    CHECK(glow_embed_eval("twice(\"x\")", "<c>", &out) != 0, "wrong argument type raises");
    CHECK(strstr(glow_embed_last_error(), "twice: n must be int, not string") != NULL, "GlowLang body's check message");
    CHECK(twice_calls == 2, "C body not called for a string");
    CHECK(glow_embed_eval("let f = twice\nf(3)", "<c>", &out) == 0 && glow_to_int(out) == 6 && twice_calls == 3, "call through a value");
    CHECK(glow_embed_eval("let t = 0\nfor i from 1 to 2000:\n    t = t + twice(i)\nend\nt", "<c>", &out) == 0 && glow_to_int(out) == 4003000,
          "hot loop mixes C and GlowLang answers");
    CHECK(twice_calls == 2003, "every call in the loop tried the C body");
    CHECK(glow_embed_eval("half(3)", "<c>", &out) == 0 && glow_to_double(out) == 1.5, "an int passes for a float");
    CHECK(glow_embed_eval("huge() == 2 ** 50", "<c>", &out) == 0 && glow_to_bool(out), "int result past 47 bits");
    CHECK(glow_embed_eval("both(true, 1) and not both(true, 0)", "<c>", &out) == 0 && glow_to_bool(out), "bool arguments and result");
    CHECK(glow_embed_eval("plain(4)", "<c>", &out) == 0 && glow_to_int(out) == 4 && plain_calls == 0, "untyped function keeps its GlowLang body");

    /* A compiled loop has the small function it calls written in, and must see a new one. */
    CHECK(glow_embed_eval("func step(x):\n    return x + 1\nend\nfunc walk(n):\n    let at = 0\n    let i = 0\n    while i < n:\n        at = step(at)\n        i = i + 1\n    end\n    return at\nend\n"
                          "let w = 0\nfor i from 1 to 100:\n    w = walk(200)\nend\nw", "<step>", &out) == 0 && glow_to_int(out) == 200, "small function in a hot loop");
    CHECK(glow_embed_eval("func step(x):\n    return x + 2\nend\nwalk(200)", "<step>", &out) == 0 && glow_to_int(out) == 400, "the loop sees the new function");

    glow_embed_cleanup();
    printf("embed_test: all checks passed\n");
    return 0;
}
