#!/bin/bash
# Builds the typed test programs with `glowlang build --c` and checks which
# functions went to C, and that the built program prints what
# `glowlang run` prints, with the JIT, without it, and under GC stress.
# Needs glowlang (GLOWLANG_BIN, default bin/glowlang) with the library and
# glowlang_embed.h beside it (make lib, or the CMake build), and a C compiler.
set -u
cd "$(dirname "$0")/../.."
glow=${GLOWLANG_BIN:-./bin/glowlang}
exe=
case "$OSTYPE" in msys*|cygwin*) exe=.exe ;; esac
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
check_program() {
    local source=$1 expected=$2
    if ! "$glow" build --c "$source" -o "$tmp/typed$exe" > "$tmp/build.txt" 2>&1; then
        cat "$tmp/build.txt"; echo "FAIL: glowlang build --c"; exit 1
    fi
    # Windows prints CRLF and may check the expected file out with CRLF.
    grep '^  ' "$tmp/build.txt" | tr -d '\r' | diff <(tr -d '\r' < "$expected") - || { echo "FAIL: which functions went to C"; exit 1; }
    "$glow" run "$source" > "$tmp/run.txt" 2>&1 || exit 1
    for mode in "" GLOW_NOJITEXEC=1 GLOWLANG_GC_STRESS=1; do
        env $mode "$tmp/typed$exe" > "$tmp/built.txt" 2>&1 || exit 1
        diff "$tmp/run.txt" "$tmp/built.txt" || { echo "FAIL: the built program prints something else (${mode:-JIT})"; exit 1; }
    done
}

check_program tests/compile_c/typed.glow tests/compile_c/expected_build.txt
# The same digits also where the CPU can round a * b + c once: every ARM64 one
# does so by itself, and here an x86-64 one is told to.
# (Not on Windows: a script cannot stand in for the compiler there.)
if [ -z "$exe" ] && grep -qw fma /proc/cpuinfo 2>/dev/null; then
    printf '#!/bin/sh\nexec "%s" -mfma "$@"\n' "${CC:-cc}" > "$tmp/cc-fma"
    chmod +x "$tmp/cc-fma"
    CC="$tmp/cc-fma" "$glow" build --c tests/compile_c/typed.glow -o "$tmp/fma" > "$tmp/build.txt" 2>&1 || { cat "$tmp/build.txt"; echo "FAIL: glowlang build --c with -mfma"; exit 1; }
    "$tmp/fma" > "$tmp/built.txt" 2>&1
    diff "$tmp/run.txt" "$tmp/built.txt" || { echo "FAIL: the program built with -mfma prints something else"; exit 1; }
fi
check_program tests/test_buffer_params.glow tests/compile_c/expected_buffers.txt
check_program tests/compile_c/writes.glow tests/compile_c/expected_writes.txt
# Exchange binary data with the system gzip in both directions.
if command -v gzip >/dev/null; then
    gzip -nc tests/gdu_release/archive > "$tmp/input.gz" || exit 1
    echo 'fs.write("output.gz", gzip.pack(gzip.unpack(fs.read("input.gz"))))' > "$tmp/codec.glow"
    "$glow" build --c "$tmp/codec.glow" -o "$tmp/codec$exe" || exit 1
    (cd "$tmp" && "./codec$exe" && gzip -dc output.gz > decoded) || exit 1
    cmp tests/gdu_release/archive "$tmp/decoded" || exit 1
fi
echo "build --c: ok"
