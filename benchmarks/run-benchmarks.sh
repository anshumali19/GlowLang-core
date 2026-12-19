#!/usr/bin/env bash
# Time GlowLang against other languages on the cross-language benchmarks
# (Linux and macOS; benchmarks/run-benchmarks.ps1 is the Windows version).
#
# Runs each benchmark RUNS times with GlowLang and with every other language
# found on PATH (Python, Node.js, PyPy, Lua, LuaJIT, Ruby, PHP, Go, Rust, C)
# and reports the median wall time of the whole process (startup + compile +
# run). C, Go and Rust programs are built first, and the build is not timed.
# Each program must print the same output as GlowLang, otherwise its ratio
# says MISMATCH: a fast wrong answer is not a result. Writes a Markdown table
# to REPORT, so the numbers in the docs always come from this script, never
# from hand edits. A language that is not installed is left out.
#
#   benchmarks/run-benchmarks.sh [glowlang binary] [python] [runs] [report] [node]
#   benchmarks/run-benchmarks.sh bin/glowlang python3 7 benchmarks/RESULTS-linux.md node
#
# GLOW_COMMIT names the commit in the report when the tree is not a git
# checkout (an exported archive, for example).
set -euo pipefail
cd "$(dirname "$0")/.."
BIN=${1:-bin/glowlang}
PY=${2:-python3}
RUNS=${3:-7}
REPORT=${4:-benchmarks/RESULTS-linux.md}
NODE=${5:-node}

cases=(
  "Fibonacci (sum fib 0..29)|benchmarks/cross/fib"
  "Loop (1M additions)|benchmarks/cross/loop"
  "Ackermann(3, 8)|benchmarks/cross/ack"
  "N-Queens (N=10, objects)|benchmarks/cross/nq"
  "Dijkstra (1000 nodes)|benchmarks/cross/dijkstra"
  "Lists + dict (1M push, 200k keys)|benchmarks/workloads/collections"
  "Strings (200k concat + split)|benchmarks/workloads/strings"
)

# Name|source extension|tool. Only the languages whose tool is installed run.
langs=()
for l in "Python|py|$PY" "Node.js|js|$NODE" "PyPy|py|pypy3" "Lua|lua|lua5.4" \
         "LuaJIT|lua|luajit" "Ruby|rb|ruby" "PHP|php|php" "Go|go|go" \
         "Rust|rs|rustc" "C|c|gcc"; do
  command -v "${l##*|}" > /dev/null && langs+=("$l")
done

now_ms() { date +%s%N | awk '{ printf "%.3f", $1 / 1000000 }'; }

# median_ms OUTFILE CMD...: run CMD $RUNS times; print the median in ms and
# leave the last run's output in OUTFILE.
median_ms() {
  local out=$1; shift
  local times=()
  for ((i = 0; i < RUNS; i++)); do
    local s e
    s=$(now_ms)
    "$@" > "$out" 2>&1
    e=$(now_ms)
    times+=("$(awk -v a="$s" -v b="$e" 'BEGIN { printf "%.3f", b - a }')")
  done
  printf '%s\n' "${times[@]}" | sort -g | awk -v n="$RUNS" 'NR == int(n / 2) + 1 { print; exit }'
}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# prepare TOOL EXT FILE: set RUN to the command that runs FILE, building it
# first for C, Go and Rust. Fails when the build fails.
prepare() {
  local exe="$tmp/prog"
  case $2 in
    c)  gcc -O2 -o "$exe" "$3" -lm > "$tmp/build.txt" 2>&1 && RUN=("$exe") ;;
    go) go build -o "$exe" "$3" > "$tmp/build.txt" 2>&1 && RUN=("$exe") ;;
    rs) rustc -O -o "$exe" "$3" > "$tmp/build.txt" 2>&1 && RUN=("$exe") ;;
    *)  RUN=("$1" "$3") ;;
  esac
}

# ratio OUTFILE MS GLOW_MS: MS / GLOW_MS when OUTFILE matches GlowLang's output.
ratio() {
  if diff -q <(tr -d '\r' < "$tmp/g.txt") <(tr -d '\r' < "$1") > /dev/null; then
    awk -v o="$2" -v g="$3" 'BEGIN { printf "%.2fx", o / g }'
  else
    echo MISMATCH
  fi
}

times=(); ratios=()
for c in "${cases[@]}"; do
  name=${c%%|*}; base=${c##*|}
  [ -f "$base.glow" ] || continue
  g=$(median_ms "$tmp/g.txt" "$BIN" run "$base.glow")
  trow="| $name | $(awk -v g="$g" 'BEGIN { printf "%.0f ms", g }') |"
  rrow="| $name |"
  for l in "${langs[@]}"; do
    IFS='|' read -r _ ext tool <<< "$l"
    if [ -f "$base.$ext" ] && prepare "$tool" "$ext" "$base.$ext"; then
      t=$(median_ms "$tmp/o.txt" "${RUN[@]}")
      trow="$trow $(awk -v t="$t" 'BEGIN { printf "%.0f ms", t }') |"
      rrow="$rrow $(ratio "$tmp/o.txt" "$t" "$g") |"
    else
      trow="$trow - |"; rrow="$rrow - |"
    fi
  done
  echo "$trow"
  times+=("$trow"); ratios+=("$rrow")
done

# Start-up alone: on programs this short it is a large part of each time.
printf 'show 1\n' > "$tmp/e.glow"
printf 'print(1)\n' > "$tmp/e.py"
printf 'console.log(1)\n' > "$tmp/e.js"
printf 'print(1)\n' > "$tmp/e.lua"
printf 'puts 1\n' > "$tmp/e.rb"
printf '<?php echo 1, "\\n";\n' > "$tmp/e.php"
printf 'package main\n\nimport "fmt"\n\nfunc main() { fmt.Println(1) }\n' > "$tmp/e.go"
printf 'fn main() { println!("1"); }\n' > "$tmp/e.rs"
printf '#include <stdio.h>\nint main(void) { puts("1"); return 0; }\n' > "$tmp/e.c"
start="GlowLang $(median_ms "$tmp/o.txt" "$BIN" run "$tmp/e.glow" | awk '{ printf "%.0f", $1 }') ms"
versions=""
header="| Benchmark | GlowLang |"; rule="|---|---:|"
rheader="| Benchmark |"; rrule="|---|"
for l in "${langs[@]}"; do
  IFS='|' read -r lname ext tool <<< "$l"
  if prepare "$tool" "$ext" "$tmp/e.$ext"; then
    start="$start, $lname $(median_ms "$tmp/o.txt" "${RUN[@]}" | awk '{ printf "%.0f", $1 }') ms"
  fi
  case $tool in
    lua*|luajit) v=$("$tool" -v 2>&1 | head -1) ;;
    go) v=$(go version) ;;
    *) v=$("$tool" --version 2>&1 | head -1) ;;
  esac
  versions="$versions"$'\n'"- $lname: $v"
  header="$header $lname |"; rule="$rule---:|"
  rheader="$rheader $lname |"; rrule="$rrule---:|"
done

cpu=$(awk -F': ' '/model name/ { print $2; exit }' /proc/cpuinfo 2>/dev/null || sysctl -n machdep.cpu.brand_string 2>/dev/null || echo unknown)
{
  echo "# Benchmark results (Linux)"
  echo
  echo "Generated by \`benchmarks/run-benchmarks.sh\` (median of $RUNS runs, whole-process wall time including startup; C, Go and Rust are built first and the build is not timed)."
  echo
  echo "- Machine: $cpu, $(uname -sr)"
  echo "- GlowLang: \`$BIN\` ($("$BIN" --version 2>/dev/null | head -1), commit ${GLOW_COMMIT:-$(git rev-parse --short HEAD 2>/dev/null || echo unknown)})$versions"
  echo "- Start-up alone (a program that prints 1): $start. These programs run for well under a second, so start-up is a large part of each time below."
  echo
  echo "Time:"
  echo
  echo "$header"
  echo "$rule"
  printf '%s\n' "${times[@]}"
  echo
  echo "Each language's time divided by GlowLang's (above 1 means GlowLang finished faster):"
  echo
  echo "$rheader"
  echo "$rrule"
  printf '%s\n' "${ratios[@]}"
  echo
  echo "A program must print the same output as GlowLang for its ratio to count."
} > "$REPORT"
echo "Wrote $REPORT"
