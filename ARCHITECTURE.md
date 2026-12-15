# GlowLang Architecture

## Overview

GlowLang is implemented in C. A `.glow` file is lexed, parsed to an AST, compiled to register-based
bytecode, optimized, and run by a virtual machine that compiles hot functions and loops to x86-64
machine code. Memory is managed by a non-moving, generational mark-and-sweep garbage collector.

This document describes what the code does today. Measured performance is in
[benchmarks/RESULTS.md](benchmarks/RESULTS.md).

---

## Execution Pipeline

```
Source (.glow)
    ↓  Flex lexer            (src/glowlang.l)
  Tokens
    ↓  Bison parser          (src/glowlang.y)
  AST
    ↓  Compiler              (src/compiler.c)
  Register bytecode
    ↓  Bytecode optimizer    (src/opt.c)
  Optimized bytecode
    ↓
  Interpreter  ⇄  JIT        (src/vm.c ⇄ src/jit.c)
    ↓
  Mark-and-sweep GC          (src/gc.c)
```

---

## Core Components (`src/`)

| File | Role |
|------|------|
| `glowlang.l` | Flex lexer; also the identifier/string intern table (resizable). |
| `glowlang.y` | Bison grammar and the `main` entry point (subcommands `run`, `repl`, `check`, `trace`, `debug`, `package`). |
| `glowlang.h` | `Value` representation, object layouts, opcodes. |
| `compiler.c` | AST → register bytecode. Python-like scoping: a name assigned anywhere in a function is local to the whole function unless it is a declared global. |
| `opt.c` | Bytecode passes: constant folding and type inference, scalar replacement, tail-call and self-call marking. |
| `vm.c` | Interpreter loop, calls and frames, exceptions, threads and the GIL, imports. |
| `jit.c` | x86-64 template JIT, Microsoft x64 and System V ABIs. |
| `gc.c` | Garbage collector. |
| `stdlib.c` | Native modules (`http`, `sqlite`, `tensor`, `fs`, `json`, `os`, `crypto`, `threads`, …). |
| `regex.c` | Backtracking regular-expression engine used on every OS. |
| `bigint.c` | Arbitrary-precision integers. |
| `lsp.c` | Language Server Protocol (JSON-RPC 2.0). |
| `arena.c` | Bump allocator for AST nodes. (`glow_alloc_guarded`, a guard-page allocator, is defined here but nothing uses it yet.) |
| `win_pthread.h` | pthread mutex/condition-variable/thread shim over Win32 (SRW locks, condition variables). |
| `cuda/tensor_ops.cu` | Optional CUDA kernels, built only when `nvcc` is found. |

### Value Representation

Values are NaN-boxed into a `uint64_t`. Doubles are stored as themselves; other types carry a tag in
the high bits. Integers are 48-bit inline values. Arithmetic that leaves that range promotes to an
exact double (up to 2^53) and then to a heap big integer, so integers never wrap. A consequence:
`type()` reports `float` for integers between 2^47 and 2^53, although they print and compare as exact
integers.

### Virtual Machine

A register VM. Frames for GlowLang-to-GlowLang calls are pushed on an explicit frame array, not the C
stack. Each `run_bytecode` activation (for example a native callback) uses its own slice of that
array. Dispatch uses computed `goto` when built with GCC or Clang, and a `switch` with MSVC (the
default Windows build). Recursion is limited to 65,500 nested calls (about 61,000 when the calls
run as JIT-compiled code, which uses more machine stack per call) and also stops before the
thread's machine stack runs out; both raise a catchable "Maximum recursion depth exceeded" error.

### JIT

- A function is compiled by the **baseline JIT** after it has run 5 times and by the **optimizing
  JIT** after 50. Functions called 10+ times with stable argument types also get a type-specialized
  version.
- **Hot loops** are compiled mid-execution (on-stack replacement) after 1,000 back-edge iterations.
- Compiled code reads and writes the same VM register file as the interpreter. Anything it cannot
  handle exactly (an unsupported operation, a failed type guard, a raised exception) leaves compiled
  code at that instruction and the interpreter continues in the same frame.
- Integer arithmetic checks for overflow and falls back to the numeric tower.
- x86-64 and ARM64 (Apple Silicon, ARM Linux); on other CPUs everything runs in the interpreter.

### Garbage Collector

- Small objects are bump-allocated in 1 MB blocks, through their free tail or the runs of free
  128-byte lines between live objects (the marker records which lines hold live data); large
  ones are allocated individually. Objects never move.
- Roots: globals, every thread's VM register stack, pending exceptions and spawn arguments
  (precise), plus a conservative scan of every thread's native stack and saved registers, so values
  held only in C locals stay alive.
- Generational: an object that survives two minor collections (or a major one) becomes old. A
  minor collection runs after every 32 MB of allocation and marks only young objects, from the
  roots and the remembered set (old objects that may point to young ones, recorded by the write
  barrier on every store into an existing object). A major collection traces everything; it runs
  once the heap's footprint has doubled the live data since the last one.
- `GLOW_GC_VERIFY=1` checks after every minor collection that nothing reachable was missed (it names
  an old object whose store skipped the barrier); `GLOW_GC_GENERATIONAL=0` makes every collection a
  major one.
- Each block has bitmaps of object starts, marks and objects that own memory outside the heap. The
  sweep works on those bitmaps a word at a time: dead objects are dropped by clearing bits, and only
  the ones that own memory (a list or dict that outgrew its inline slots, a closure, ...) are read,
  to free it. Blocks with nothing live are reused.
- `GLOW_GC_STATS=1` prints the number of collections and their mark and sweep times at exit.
- Collection is stop-the-world; with the GIL, only one thread mutates the heap at a time.

### Concurrency

`spawn f(args)` starts an OS thread. All threads share globals and the heap, so a **global
interpreter lock** (a FIFO ticket lock) lets one thread run GlowLang code at a time. It is released
during `os.sleep`, `os.system` and HTTP/TLS socket calls, and handed to a waiting thread at loop
back-edges and calls. `threads.join_all()` waits for spawned threads, and so does program exit (except
`whenever` monitors, which are daemon threads). There is no parallel execution of GlowLang code.

### Strings

Strings are flat, length-prefixed byte arrays. `a + b` builds a flat string when the result is at
most 256 bytes and a rope node otherwise, so repeated appends stay linear; a rope is flattened once,
the first time its bytes are needed. `len` is constant-time.

### SIMD

Tensor add/sub/mul/dot/matmul have AVX2 (+FMA for dot and matmul) kernels compiled with per-function
target attributes and chosen at run time by CPUID, with scalar fallbacks. `GLOW_NO_SIMD=1` forces the
scalar code. The binary itself does not require AVX2.

---

## Standard Library

- **Native modules** in `src/stdlib.c`.
- **GlowLang modules** in `lib/` (`web.glow`, `db.glow`, `orm.glow`, `ai.glow`, `glowtorch*`,
  `dataframe.glow`, `testing.glow`, …), loaded with `use "lib/x.glow"` or `import "lib/x.glow"`.
  A module's top-level variables are globals, visible to its functions and to the importer.

---

## Build System

| Platform | Command | Notes |
|---|---|---|
| Windows | `build.bat` → `scripts\build-windows.ps1` | MSVC by default (`-Compiler clang` for clang-cl), static OpenSSL/SQLite from vcpkg, writes a `.pdb` for symbolized crash reports, signs with `scripts\sign-windows.ps1`. |
| Linux | `make` | GCC, Flex, Bison, libsqlite3, libssl. |
| Any | `CMakeLists.txt` | Used by CI on Linux, macOS and Windows. |

Other make targets: `make test`, `make test-sanitized` (ASan + TSan), `make fuzz-all`, `make tools`,
`make wasm` (Emscripten, interpreter only; see docs/wasm_deployment.md).

---

## Testing

- `tests/*.glow`. `scripts/run-tests.ps1` (Windows) and `scripts/run-tests.sh`
  (Linux/macOS/Git Bash) run each with a timeout and check the exit code
  (`tests/expected/exit_codes.txt`), compare stdout with `tests/expected/<name>.out` (`{{ANY}}`
  matches variable text such as timings), and check required stderr lines (`<name>.err`).
  `tests/expected/modes.txt` marks thread tests whose lines may interleave.
- Useful modes: `GLOW_NOJITEXEC=1` (interpreter only), `GLOWLANG_GC_STRESS=1` (collect every 64 KB),
  `GLOW_FORCEFULL=1` (collect on every allocation; slow), `GLOW_NO_SIMD=1`.
- `tests/c_harness/` — C fuzz harnesses.
- `benchmarks/run-benchmarks.ps1` regenerates `benchmarks/RESULTS.md`.

---

## Repository Layout

```
GlowLang/
├── src/            # C core: lexer, parser, compiler, VM, JIT, GC, stdlib, regex, LSP
├── lib/            # standard library written in GlowLang
├── tests/          # .glow tests, tests/expected/, C fuzz harnesses
├── benchmarks/     # benchmark programs, runner, RESULTS.md
├── scripts/        # Windows build/sign scripts, test runners
├── APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/ # Showcase apps, webapps, tools and Playground Studio
├── editors/        # editor integrations
├── tools/          # gdu, debugger, profiler, inspector
├── docs/           # guides and language reference
├── Makefile
└── CMakeLists.txt
```
