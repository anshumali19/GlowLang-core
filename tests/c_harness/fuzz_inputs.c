/*
 * fuzz_inputs.c — Untrusted-Input Fuzzer for GlowLang
 *
 * Exercises C parsers and codecs that handle external network/file data under
 * AddressSanitizer without intercepting SIGSEGV/SIGABRT, so ASan prints a full
 * symbolized backtrace on any memory error:
 *   - json.parse, json.stringify, json.scan_fast
 *   - http.url_decode and http.url_encode (including round-trip invariance)
 *   - re_native.match, search, find, all, replace, split, escape
 *   - crypto.unbase64, and crypto.verify with a fuzzed signature for every
 *     algorithm family (HMAC, RSA, ECDSA with its r || s to DER step)
 *   - datetime_native.parse, as ISO 8601 and with a fuzzed format
 *
 * Standalone mode (default, `make fuzz-inputs`):
 *   FUZZ_SEED=0x1234 FUZZ_ITERS=1000 ./bin/fuzz_inputs
 *
 * libFuzzer mode (`clang -fsanitize=fuzzer,address -DGLOW_LIBFUZZER ...`):
 *   Implements LLVMFuzzerTestOneInput(data, size).
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "../../src/glowlang.h"

typedef struct {
    NativeFuncPtr j_parse;
    NativeFuncPtr j_stringify;
    NativeFuncPtr j_scan;
    NativeFuncPtr u_enc;
    NativeFuncPtr u_dec;
    NativeFuncPtr r_match;
    NativeFuncPtr r_search;
    NativeFuncPtr r_find;
    NativeFuncPtr r_all;
    NativeFuncPtr r_replace;
    NativeFuncPtr r_split;
    NativeFuncPtr r_escape;
    NativeFuncPtr c_unb64;
    NativeFuncPtr c_verify;
    NativeFuncPtr dt_parse;
} FuzzTargets;

/* Public keys made at start, one per algorithm crypto.verify is fuzzed
   with. They are kept in a global variable, which the collector scans. */
static const char *verify_algs[] = { "HS256", "RS256", "ES256", "ES384" };
#define N_VERIFY_ALGS 4

static FuzzTargets targets;
static int targets_ready = 0;

static NativeFuncPtr lookup_mod_fn(const char *mod_name, const char *fn_name) {
    Value m = var_get(mod_name);
    if (GET_TYPE(m) != VAL_DICT) return NULL;
    Value f = dict_get(AS_DICT(m), fn_name);
    if (GET_TYPE(f) == VAL_OBJECT && (f & MASK_PAYLOAD) && GET_OBJ_TYPE(f) == OBJ_NATIVE_FUNC)
        return AS_NATIVE_FUNC(f)->func;
    return NULL;
}

static void clear_exc(void) {
    has_exception = 0;
    runtime_error_thrown = 0;
    pending_exception = 0;
    free(exception_stack_trace);
    exception_stack_trace = NULL;
}

static int init_targets(void) {
    if (targets_ready) return 1;
    glow_gil_acquire();
    glow_quiet_errors = 1;
    intern_table_init();
    var_table_init();
    func_table_init();
    vm_stack_init();
    std_init();

    targets.j_parse     = lookup_mod_fn("json", "parse");
    targets.j_stringify = lookup_mod_fn("json", "stringify");
    targets.j_scan      = lookup_mod_fn("json", "scan_fast");
    targets.u_enc       = lookup_mod_fn("http", "url_encode");
    targets.u_dec       = lookup_mod_fn("http", "url_decode");
    targets.r_match     = lookup_mod_fn("re_native", "match");
    targets.r_search    = lookup_mod_fn("re_native", "search");
    targets.r_find      = lookup_mod_fn("re_native", "find");
    targets.r_all       = lookup_mod_fn("re_native", "all");
    targets.r_replace   = lookup_mod_fn("re_native", "replace");
    targets.r_split     = lookup_mod_fn("re_native", "split");
    targets.r_escape    = lookup_mod_fn("re_native", "escape");
    targets.c_unb64     = lookup_mod_fn("crypto", "unbase64");
    targets.c_verify    = lookup_mod_fn("crypto", "verify");
    targets.dt_parse    = lookup_mod_fn("datetime_native", "parse");
    NativeFuncPtr genkey = lookup_mod_fn("crypto", "generate_keypair");
    if (!targets.c_unb64 || !targets.c_verify || !targets.dt_parse || !genkey) return 0;

    Value keys = value_list(list_new(N_VERIFY_ALGS));
    list_push(AS_LIST(keys), value_string_copy("a shared secret"));
    for (int i = 1; i < N_VERIFY_ALGS; i++) {
        Value alg = value_string_copy(verify_algs[i]);
        Value pair = genkey(1, &alg);
        if (has_exception || GET_TYPE(pair) != VAL_DICT) return 0;
        list_push(AS_LIST(keys), dict_get(AS_DICT(pair), "public"));
    }
    var_set("__fuzz_verify_keys", keys);

    if (!targets.j_parse || !targets.j_stringify || !targets.u_enc || !targets.u_dec ||
        !targets.r_match || !targets.r_search || !targets.r_find || !targets.r_all ||
        !targets.r_replace || !targets.r_split || !targets.r_escape) {
        return 0;
    }
    targets_ready = 1;
    return 1;
}

static int exercise_one_buffer(const uint8_t *data, size_t size) {
    Value s = value_string_copy_len((const char *)data, size);

    /* 1. JSON parse + stringify round-trip + fast scanner */
    Value parsed = targets.j_parse(1, &s);
    if (!has_exception) {
        Value dumped = targets.j_stringify(1, &parsed);
        if (!has_exception && GET_TYPE(dumped) == VAL_STRING) {
            (void)targets.j_parse(1, &dumped);
        }
    }
    clear_exc();
    if (targets.j_scan) {
        (void)targets.j_scan(1, &s);
        clear_exc();
    }

    /* 2. URL decode (both query-plus modes) and encode->decode round-trip */
    Value dec_a[2] = { s, value_bool(0) };
    Value dec_b[2] = { s, value_bool(1) };
    (void)targets.u_dec(2, dec_a); clear_exc();
    (void)targets.u_dec(2, dec_b); clear_exc();

    /* Check valid ASCII slice round-trip invariance */
    int ascii_only = 1;
    for (size_t i = 0; i < size; i++) {
        if (data[i] == 0 || data[i] >= 0x80) { ascii_only = 0; break; }
    }
    if (ascii_only) {
        Value enc = targets.u_enc(1, &s);
        if (has_exception || GET_TYPE(enc) != VAL_STRING) { clear_exc(); return 1; }
        Value dec = targets.u_dec(1, &enc);
        if (has_exception || GET_TYPE(dec) != VAL_STRING) { clear_exc(); return 1; }
        if (rope_length(s) != rope_length(dec) ||
            memcmp(AS_STRING(s), AS_STRING(dec), rope_length(s)) != 0) {
            fprintf(stderr, "FAIL: url_decode(url_encode(s)) mismatch (len=%zu)\n", size);
            return 1;
        }
    }

    /* 3. Regex engine: split buffer into pattern + subject */
    size_t pat_len = size / 3;
    if (pat_len > 32) pat_len = 32;
    Value pat = value_string_copy_len((const char *)data, pat_len);
    Value subj = value_string_copy_len((const char *)(data + pat_len), size - pat_len);
    Value rep = value_string_copy("$0-$1-$$");
    Value a2[2] = { pat, subj };
    Value a3[3] = { pat, subj, rep };

    (void)targets.r_match(2, a2);   clear_exc();
    (void)targets.r_search(2, a2);  clear_exc();
    (void)targets.r_find(2, a2);    clear_exc();
    (void)targets.r_all(2, a2);     clear_exc();
    (void)targets.r_replace(3, a3); clear_exc();
    (void)targets.r_split(2, a2);   clear_exc();

    Value esc = targets.r_escape(1, &subj);
    if (!has_exception && GET_TYPE(esc) == VAL_STRING) {
        Value lit[2] = { esc, subj };
        (void)targets.r_search(2, lit);
    }
    clear_exc();

    /* 4. Base64 and signatures: the input as the signature of fixed data. */
    (void)targets.c_unb64(1, &s); clear_exc();
    Value keys = var_get("__fuzz_verify_keys");
    for (int i = 0; i < N_VERIFY_ALGS; i++) {
        Value va[4] = { value_string_copy(verify_algs[i]), AS_LIST(keys)->items[i],
                        value_string_copy("header.payload"), s };
        (void)targets.c_verify(4, va);
        clear_exc();
    }

    /* 5. Dates: ISO 8601, then the pattern part as a strftime-style format. */
    (void)targets.dt_parse(1, &s); clear_exc();
    Value dt_args[2] = { subj, pat };
    (void)targets.dt_parse(2, dt_args); clear_exc();
    return 0;
}

#ifdef GLOW_LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static size_t calls = 0;
    if (!init_targets()) abort();
    if (size > 4096) return 0;
    if (exercise_one_buffer(data, size) != 0) abort();
    if ((++calls & 255) == 0) gc_full_collect();
    return 0;
}
#else
static uint32_t rng_state = 0xC0FFEE42u;
static uint32_t next_u32(void) {
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x ? x : 1u;
    return rng_state;
}

int main(void) {
    const char *seed_env = getenv("FUZZ_SEED");
    const char *iters_env = getenv("FUZZ_ITERS");
    if (seed_env && *seed_env) rng_state = (uint32_t)strtoul(seed_env, NULL, 0);
    if (rng_state == 0) rng_state = 0xC0FFEE42u;
    int iters = (iters_env && *iters_env) ? atoi(iters_env) : 600;
    if (iters < 1) iters = 1;

    printf("=== GlowLang Untrusted-Input Fuzzer (seed=0x%08x, iters=%d) ===\n", rng_state, iters);
    if (!init_targets()) {
        fprintf(stderr, "FAIL: missing required native functions for fuzz_inputs\n");
        return 1;
    }

    static const char *seeds[] = {
        "", " ", "null", "true", "false", "0", "-0", "1e309", "-1e-400",
        "999999999999999999999999999999",
        "\"\"", "\"\\u0000\"", "\"\\uD83D\\uDE00\"", "\"\\uD800\"", "\"\\uDC00\"",
        "\"\\uD800\\u0041\"", "\"\\u12\"", "\"\\x\"", "\"unterminated", "\"trailing\\",
        "\xEF\xBB\xBF{\"a\":[1,true,null,\"ok\"]}",
        "{\"a\":1,\"a\":2,\"\":[]}", "[1,2,3,]", "{\"k\":}", "{1:2}",
        "%", "%2", "%GG", "%00", "%%20%", "+a+b+c+", "%FF%FE%FD", "%C3%28",
        "[abc", "[]abc", "[^]abc", "[z-a]abc", "((a)abc", "*abc", "+abc", "\\abc",
        "(?i)Abc", "(?:a|b)*abb", "\\d+\\w*\\s?123_x",
        "aGVsbG8=", "aGVsbG8", "aGV sbG8=", "-_-_", "====", "a===", "/+/+",
        "2024-02-29T23:59:60.123456+05:30", "2024-13-40", "9999-12-31T24:00:00Z",
        "%Y-%m-%d2024-01-02", "%H:%M:%S %z12:00:00 +9999", "%b %d %YFeb 30 2024"
    };
    int nseeds = (int)(sizeof(seeds) / sizeof(seeds[0]));
    for (int i = 0; i < nseeds; i++) {
        if (exercise_one_buffer((const uint8_t *)seeds[i], strlen(seeds[i])) != 0) return 1;
    }

    /* Deeply nested JSON brackets (tests recursion guard). */
    uint8_t deep[2048];
    memset(deep, '[', 1024);
    memset(deep + 1024, ']', 1024);
    if (exercise_one_buffer(deep, sizeof(deep)) != 0) return 1;

    static const char *alphabet = "{}[],:\"\\0129truefalsn+-eE \t\r\nuD800%+.^$*+?()|-dws";
    size_t alen = strlen(alphabet);
    uint8_t buf[256];
    for (int iter = 0; iter < iters; iter++) {
        size_t len = next_u32() % sizeof(buf);
        for (size_t j = 0; j < len; j++) {
            uint32_t r = next_u32();
            buf[j] = ((r & 15) == 0) ? (uint8_t)(r & 0xFF) : (uint8_t)alphabet[r % alen];
        }
        if (exercise_one_buffer(buf, len) != 0) {
            fprintf(stderr, "Reproduce with: FUZZ_SEED=0x%08x\n", rng_state);
            return 1;
        }
        if ((iter & 63) == 0) gc_full_collect();
    }

    std_cleanup();
    vm_stack_cleanup();
    printf("--- Input Fuzzing Passed (0 crashes, 0 mismatches) ---\n");
    return 0;
}
#endif
