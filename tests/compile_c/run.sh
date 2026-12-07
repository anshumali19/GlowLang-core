#!/bin/bash
# Builds tests/compile_c/typed.glow with `glowlang build --c` and checks which
# functions went to C, and that the built program prints what
# `glowlang run` prints, with the JIT, without it, and under GC stress.
# Needs bin/glowlang, bin/libglowlang.a (make lib) and a C compiler.
set -u
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if ! ./bin/glowlang build --c tests/compile_c/typed.glow -o "$tmp/typed" > "$tmp/build.txt" 2>&1; then
    cat "$tmp/build.txt"; echo "FAIL: glowlang build --c"; exit 1
fi
grep '^  ' "$tmp/build.txt" | diff tests/compile_c/expected_build.txt - || { echo "FAIL: which functions went to C"; exit 1; }
./bin/glowlang run tests/compile_c/typed.glow > "$tmp/run.txt" 2>&1
for mode in "" GLOW_NOJITEXEC=1 GLOWLANG_GC_STRESS=1; do
    env $mode "$tmp/typed" > "$tmp/built.txt" 2>&1
    diff "$tmp/run.txt" "$tmp/built.txt" || { echo "FAIL: the built program prints something else (${mode:-JIT})"; exit 1; }
done
echo "build --c: ok"
