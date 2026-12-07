/* Coverage-guided fuzzer for the whole pipeline: each input is a GlowLang
 * program that is parsed, compiled, optimized and run (JIT included)
 * through the public embedding API, so internal changes do not break it.
 *
 * Build and run with `make fuzz-program` (clang, libFuzzer, ASan). The
 * tests are the seed corpus. A crash or a sanitizer report fails the run;
 * programs that loop forever only time out, which -ignore_timeouts skips.
 *
 * Modules that reach outside the process (files, processes, network, FFI,
 * databases, windows) and os, whose exit() would end the fuzzer, are set
 * to none before each program, so a mutated test cannot delete files.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/glowlang_embed.h"

static const char *outside[] = {
    "fs", "os", "process", "http", "net", "net_fast", "ssl", "sqlite", "pg",
    "redis", "ffi", "gui", "media", "ws_native",
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static int ready = 0;
    if (!ready) { glow_embed_init(); ready = 1; }
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); i++)
        glow_embed_set_global(outside[i], glow_val_none());
    char *src = malloc(size + 1);
    if (!src) return 0;
    memcpy(src, data, size);
    src[size] = '\0';
    glow_embed_eval(src, "fuzz.glow", NULL);
    free(src);
    return 0;
}
