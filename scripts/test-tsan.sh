#!/usr/bin/env bash
# Build GlowLang with ThreadSanitizer and run the whole test suite with it.
# Any data race it reports makes that test exit with code 66, so it fails.
# Run it for every change to threads, the GIL, the GC or the JIT, on Linux
# or WSL, from a checkout with LF line endings (see AGENTS.md).
#   scripts/test-tsan.sh            prints the "Total:" line and any FAIL
# Needs gcc, flex, bison, libssl-dev, libsqlite3-dev, zlib1g-dev.
set -u
cd "$(dirname "$0")/.."
make -j8 >/dev/null 2>&1 || { echo "make failed; run make to see why" >&2; exit 2; }
flex -o src/lex.yy.c src/glowlang.l && bison -Wnone -d -o src/glowlang.tab.c src/glowlang.y
gcc src/main.c src/lex.yy.c src/glowlang.tab.c src/lsp.c src/arena.c src/jit.c src/opt.c src/compiler.c src/vm.c \
    src/gc.c src/stdlib.c src/bigint.c src/regex.c src/corelib.c src/process.c src/ffi.c src/datetime.c \
    src/blake3.c src/websocket.c src/embed.c src/worker.c src/perms.c src/fswatch.c src/cgen.c src/buffer.c src/excel.c src/xlsx.c src/xlsx_zip.c -o bin/glowlang_tsan -O1 -g -lm -pthread -lssl -lcrypto \
    -fsanitize=thread -lfl -lsqlite3 -lz -ldl 2>/dev/null \
    || { echo "the ThreadSanitizer build failed" >&2; exit 2; }
# Fixed addresses: with random ones a ThreadSanitizer program sometimes crashes
# at its start inside the sandbox that test_sandbox.glow makes.
out=$(TSAN_OPTIONS=report_signal_unsafe=0 TEST_TIMEOUT=300 GLOWLANG_BIN=./bin/glowlang_tsan setarch -R ./scripts/run-tests.sh 2>&1)
echo "$out" | grep -E "Total|FAIL"
echo "$out" | grep -q "Failed: 0"
