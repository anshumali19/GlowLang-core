#!/bin/bash
# Builds tests/compile_c/typed.glow with `glowlang build --c` and checks which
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
if ! "$glow" build --c tests/compile_c/typed.glow -o "$tmp/typed$exe" > "$tmp/build.txt" 2>&1; then
    cat "$tmp/build.txt"; echo "FAIL: glowlang build --c"; exit 1
fi
# Windows prints CRLF and may check the expected file out with CRLF.
grep '^  ' "$tmp/build.txt" | tr -d '\r' | diff <(tr -d '\r' < tests/compile_c/expected_build.txt) - || { echo "FAIL: which functions went to C"; exit 1; }
"$glow" run tests/compile_c/typed.glow > "$tmp/run.txt" 2>&1
for mode in "" GLOW_NOJITEXEC=1 GLOWLANG_GC_STRESS=1; do
    env $mode "$tmp/typed$exe" > "$tmp/built.txt" 2>&1
    diff "$tmp/run.txt" "$tmp/built.txt" || { echo "FAIL: the built program prints something else (${mode:-JIT})"; exit 1; }
done
echo "build --c: ok"
