/*
 * fuzz_inputs.c — Untrusted-Input Fuzzer for GlowLang
 *
 * Exercises native parsers and codecs that process external network/file data
 * under AddressSanitizer:
 *   - json.parse, json.stringify, json.scan_fast (deep nesting, invalid UTF-8,
 *     lone surrogates, embedded NULs, truncated escapes, huge numbers)
 *   - http.url_decode and http.url_encode (truncated %XX, NULs, invalid UTF-8,
 *     plus-decoding, round-trip invariance)
 *   - re_native.match, search, find, all, replace, split, escape (malformed
 *     character classes, unbalanced groups, empty-match quantifiers, backrefs)
 *
 * Exits non-zero if any crash, signal or round-trip corruption occurs.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include "../../src/glowlang.h"

static sigjmp_buf fuzz_jmp;
static volatile sig_atomic_t in_fuzz = 0;

static void fuzz_signal_handler(int sig) {
    if (in_fuzz) siglongjmp(fuzz_jmp, sig);
    signal(sig, SIG_DFL);
    raise(sig);
}

static uint32_t rng_state = 0xC0FFEE42u;
static uint32_t next_u32(void) {
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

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
    pending_exception = 0;
}

static Value random_bytes_string(size_t max_len, int allow_high_bytes) {
    size_t len = next_u32() % (max_len + 1);
    char *buf = malloc(len + 1);
    for (size_t i = 0; i < len; i++) {
        uint32_t r = next_u32();
        if (allow_high_bytes && (r & 7) == 0) buf[i] = (char)(r & 0xFF);
        else buf[i] = (char)(32 + (r % 95));
    }
    buf[len] = '\0';
    Value v = value_string_copy_len(buf, len);
    free(buf);
    return v;
}

static int fuzz_json_corpus_and_mutations(NativeFuncPtr j_parse, NativeFuncPtr j_stringify, NativeFuncPtr j_scan) {
    static const char *seeds[] = {
        "", " ", "null", "true", "false", "0", "-0", "1e309", "-1e-400", "999999999999999999999999999999",
        "\"\"", "\"\\u0000\"", "\"\\uD83D\\uDE00\"", "\"\\uD800\"", "\"\\uDC00\"", "\"\\uD800\\u0041\"",
        "\"\\u12\"", "\"\\x\"", "\"unterminated", "\"trailing\\",
        "\xEF\xBB\xBF{\"a\":[1,true,null,\"ok\"]}",
        "{\"a\":1,\"a\":2,\"\":[]}", "[1,2,3,]", "{\"k\":}", "{1:2}",
        "[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]]"
    };
    int nseeds = (int)(sizeof(seeds) / sizeof(seeds[0]));
    for (int i = 0; i < nseeds; i++) {
        Value s = value_string_copy_len(seeds[i], strlen(seeds[i]));
        Value parsed = j_parse(1, &s);
        if (!has_exception) {
            Value dumped = j_stringify(1, &parsed);
            if (!has_exception && GET_TYPE(dumped) == VAL_STRING) {
                (void)j_parse(1, &dumped);
            }
        }
        clear_exc();
        if (j_scan) { (void)j_scan(1, &s); clear_exc(); }
    }

    /* Deeply nested open brackets (tests parser depth limit). */
    char deep[2048];
    for (int i = 0; i < 1024; i++) deep[i] = '[';
    for (int i = 1024; i < 2048; i++) deep[i] = ']';
    Value dv = value_string_copy_len(deep, sizeof(deep));
    (void)j_parse(1, &dv);
    clear_exc();

    /* Mutated JSON-like token streams. */
    static const char *alphabet = "{}[],:\"\\0129truefalsn+-eE \t\r\nuD800";
    size_t alen = strlen(alphabet);
    for (int iter = 0; iter < 400; iter++) {
        size_t len = next_u32() % 192;
        char buf[193];
        for (size_t j = 0; j < len; j++) {
            uint32_t r = next_u32();
            buf[j] = ((r & 15) == 0) ? (char)(r & 0xFF) : alphabet[r % alen];
        }
        buf[len] = '\0';
        Value in = value_string_copy_len(buf, len);
        Value out = j_parse(1, &in);
        if (!has_exception) {
            Value enc = j_stringify(1, &out);
            if (!has_exception && GET_TYPE(enc) == VAL_STRING) {
                (void)j_parse(1, &enc);
            }
        }
        clear_exc();
    }
    return 0;
}

static int fuzz_url_codecs(NativeFuncPtr u_enc, NativeFuncPtr u_dec) {
    static const char *tricky[] = {
        "", "%", "%2", "%GG", "%00", "%%20%", "+a+b+c+",
        "%FF%FE%FD", "%C3%28", "%E2%28%A1", "%F0%28%8C%BC",
        "hello%20world%3D1%26x%3D%E2%9C%93"
    };
    int n = (int)(sizeof(tricky) / sizeof(tricky[0]));
    for (int i = 0; i < n; i++) {
        Value s = value_string_copy_len(tricky[i], strlen(tricky[i]));
        Value args_false[2] = { s, value_bool(0) };
        Value args_true[2]  = { s, value_bool(1) };
        (void)u_dec(2, args_false); clear_exc();
        (void)u_dec(2, args_true);  clear_exc();
    }

    /* Round-trip valid ASCII/UTF-8 strings through url_encode -> url_decode. */
    for (int iter = 0; iter < 300; iter++) {
        Value orig = random_bytes_string(160, 0);
        Value enc = u_enc(1, &orig);
        if (has_exception || GET_TYPE(enc) != VAL_STRING) { clear_exc(); return 1; }
        Value dec = u_dec(1, &enc);
        if (has_exception || GET_TYPE(dec) != VAL_STRING) { clear_exc(); return 1; }
        if (rope_length(orig) != rope_length(dec) ||
            memcmp(AS_STRING(orig), AS_STRING(dec), rope_length(orig)) != 0) {
            fprintf(stderr, "FAIL: url_decode(url_encode(s)) mismatch on iter %d\n", iter);
            return 1;
        }

        /* Also feed arbitrary raw bytes (including % and high bytes) to url_decode. */
        Value raw = random_bytes_string(160, 1);
        Value raw_args[2] = { raw, value_bool((int)(iter & 1)) };
        (void)u_dec(2, raw_args);
        clear_exc();
    }
    return 0;
}

static int fuzz_regex_engine(NativeFuncPtr r_match, NativeFuncPtr r_search,
                             NativeFuncPtr r_find, NativeFuncPtr r_all,
                             NativeFuncPtr r_replace, NativeFuncPtr r_split,
                             NativeFuncPtr r_escape) {
    static const char *bad_patterns[] = {
        "", "[", "[]", "[^]", "[z-a]", "[a-", "(", ")", "((a)", "*abc", "+abc",
        "\\", "(?i)", "(?:)", "((((((a))))))", "^$", "a*", ".*", "(a|b|)",
        "\\d+\\w*\\s?", "[^0-9A-Za-z_]+"
    };
    int np = (int)(sizeof(bad_patterns) / sizeof(bad_patterns[0]));
    for (int i = 0; i < np; i++) {
        Value pat = value_string_copy(bad_patterns[i]);
        Value subj = value_string_copy("abc 123_XYZ\nline2");
        Value rep = value_string_copy("$0-$1-$9-$$");
        Value a2[2] = { pat, subj };
        Value a3[3] = { pat, subj, rep };
        (void)r_match(2, a2);   clear_exc();
        (void)r_search(2, a2);  clear_exc();
        (void)r_find(2, a2);    clear_exc();
        (void)r_all(2, a2);     clear_exc();
        (void)r_replace(3, a3); clear_exc();
        (void)r_split(2, a2);   clear_exc();
    }

    static const char *pat_chars = "ab01.^$*+?()[]|-\\dws";
    size_t plen_alpha = strlen(pat_chars);
    for (int iter = 0; iter < 250; iter++) {
        size_t plen = next_u32() % 24;
        char pbuf[25];
        for (size_t i = 0; i < plen; i++) pbuf[i] = pat_chars[next_u32() % plen_alpha];
        pbuf[plen] = '\0';

        Value pat = value_string_copy_len(pbuf, plen);
        Value subj = random_bytes_string(48, 0);
        Value rep = value_string_copy("$1_x");
        Value a2[2] = { pat, subj };
        Value a3[3] = { pat, subj, rep };

        (void)r_match(2, a2);   clear_exc();
        (void)r_find(2, a2);    clear_exc();
        (void)r_replace(3, a3); clear_exc();
        (void)r_split(2, a2);   clear_exc();

        /* Escaped literal must always match itself cleanly. */
        Value esc = r_escape(1, &subj);
        if (!has_exception && GET_TYPE(esc) == VAL_STRING) {
            Value lit_args[2] = { esc, subj };
            (void)r_search(2, lit_args);
        }
        clear_exc();

        if (iter % 50 == 0) gc_full_collect();
    }
    return 0;
}

int main(void) {
    printf("=== GlowLang Untrusted-Input Fuzzer ===\n");
    signal(SIGSEGV, fuzz_signal_handler);
    signal(SIGFPE,  fuzz_signal_handler);
    signal(SIGABRT, fuzz_signal_handler);

    glow_gil_acquire();
    intern_table_init();
    var_table_init();
    func_table_init();
    vm_stack_init();
    std_init();

    NativeFuncPtr j_parse     = lookup_mod_fn("json", "parse");
    NativeFuncPtr j_stringify = lookup_mod_fn("json", "stringify");
    NativeFuncPtr j_scan      = lookup_mod_fn("json", "scan_fast");
    NativeFuncPtr u_enc       = lookup_mod_fn("http", "url_encode");
    NativeFuncPtr u_dec       = lookup_mod_fn("http", "url_decode");
    NativeFuncPtr r_match     = lookup_mod_fn("re_native", "match");
    NativeFuncPtr r_search    = lookup_mod_fn("re_native", "search");
    NativeFuncPtr r_find      = lookup_mod_fn("re_native", "find");
    NativeFuncPtr r_all       = lookup_mod_fn("re_native", "all");
    NativeFuncPtr r_replace   = lookup_mod_fn("re_native", "replace");
    NativeFuncPtr r_split     = lookup_mod_fn("re_native", "split");
    NativeFuncPtr r_escape    = lookup_mod_fn("re_native", "escape");

    if (!j_parse || !j_stringify || !u_enc || !u_dec ||
        !r_match || !r_search || !r_find || !r_all || !r_replace || !r_split || !r_escape) {
        fprintf(stderr, "FAIL: missing required native functions for fuzz_inputs\n");
        return 1;
    }

    int failures = 0;
    int sig = sigsetjmp(fuzz_jmp, 1);
    if (sig == 0) {
        in_fuzz = 1;
        failures += fuzz_json_corpus_and_mutations(j_parse, j_stringify, j_scan);
        failures += fuzz_url_codecs(u_enc, u_dec);
        failures += fuzz_regex_engine(r_match, r_search, r_find, r_all, r_replace, r_split, r_escape);
        in_fuzz = 0;
    } else {
        in_fuzz = 0;
        fprintf(stderr, "FAIL: caught fatal signal %d during input fuzzing\n", sig);
        failures = 1;
    }

    std_cleanup();
    vm_stack_cleanup();

    if (failures == 0) printf("--- Input Fuzzing Passed (0 crashes, 0 mismatches) ---\n");
    return failures ? 1 : 0;
}
