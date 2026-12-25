# GlowLang Architecture

## Overview

GlowLang is implemented in C. A `.glow` file is lexed, parsed to an AST, compiled to register-based
bytecode, optimized, and run by a virtual machine that compiles hot functions and loops to x86-64 or
ARM64 machine code. Memory is managed by a non-moving, generational mark-and-sweep garbage collector.

This document describes what the code does today. Measured performance is in
[benchmarks/RESULTS-linux.md](benchmarks/RESULTS-linux.md).
[docs/runtime_internals.md](docs/runtime_internals.md) has more detail on the VM, the JIT and the
garbage collector.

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
| `glowlang.y` | Bison grammar and `glow_main()`, which handles the command line (`glowlang --help` lists the subcommands). |
| `main.c` | `main`; calls `glow_main()`. |
| `embed.c`, `glowlang_embed.h` | The C API for running GlowLang inside another program ([guide](docs/embedding_guide.md)). |
| `glowlang.h` | `Value` representation, object layouts, opcodes. |
| `compiler.c` | AST → register bytecode. Python-like scoping: a name assigned anywhere in a function is local to the whole function unless it is a declared global. |
| `opt.c` | Bytecode passes: constant folding and type inference, scalar replacement, tail-call and self-call marking, direct calls for known functions and methods. |
| `cgen.c` | `glowlang build --c`: typed functions as C source. |
| `vm.c` | Interpreter loop, calls and frames, exceptions, threads and the GIL, imports. |
| `jit.c`, `jit_a64.h` | The JIT: a baseline and an optimizing x86-64 back end (Microsoft x64 and System V ABIs) and an ARM64 back end. |
| `jit_loops.h`, `jit_loops_x64.h`, `jit_loops_a64.h` | The fast copy of an inner loop over whole numbers and lists, with its variables in CPU registers and the small functions it calls written in: what both back ends share, and the code of each. |
| `worker.c` | Workers: interpreters with their own heap and lock, which run in parallel. |
| `perms.c` | Permissions (`run --allow`, module permissions), enforced by the kernel on Linux (Landlock, seccomp). |
| `gc.c` | Garbage collector. |
| `stdlib.c` | Native modules (`http`, `sqlite`, `tensor`, `fs`, `json`, `os`, `crypto`, `threads`, …). |
| `corelib.c` | Methods of strings, lists, dicts and sets, locks, random numbers. |
| `buffer.c` | Typed buffers and memory-mapped files. |
| `process.c`, `fswatch.c`, `websocket.c`, `ffi.c`, `datetime.c`, `blake3.c` | Child processes, file watching, WebSocket, calls into C libraries, dates, the BLAKE3 hash. |
| `regex.c` | Backtracking regular-expression engine used on every OS. It remembers the states that failed, so nested repeats do not take exponential time. |
| `bigint.c` | Arbitrary-precision integers. |
| `lsp.c` | Language Server Protocol (JSON-RPC 2.0). |
| `arena.c` | Bump allocator for AST nodes. (`glow_alloc_guarded`, a guard-page allocator, is defined here but nothing uses it yet.) |
| `win_pthread.h` | pthread mutex/condition-variable/thread shim over Win32 (SRW locks, condition variables). |
| `cuda/tensor_ops.cu` | Optional CUDA kernels, built only when `nvcc` is found. |

### Value Representation

Values are NaN-boxed into a `uint64_t`. Doubles are stored as themselves; other types carry a tag in
the high bits. Integers are 48-bit inline values. Arithmetic that leaves that range promotes to an
exact double (up to 2^53) and then to a heap big integer, so integers never wrap. `type()` says `int`
for all of them.

### Virtual Machine

A register VM. Frames for GlowLang-to-GlowLang calls are pushed on an explicit frame array, not the C
stack. Each `run_bytecode` activation (for example a native callback) uses its own slice of that
array. Dispatch uses computed `goto` when built with GCC or Clang (the Windows releases use clang-cl)
and a `switch` when built with MSVC. Recursion is limited to 65,500 nested calls (about 61,000 when the calls
run as JIT-compiled code, which uses more machine stack per call) and also stops before the
thread's machine stack runs out; both raise a catchable "Maximum recursion depth exceeded" error.

### JIT

- A function is compiled by the **baseline JIT** after about 5 to 10 calls and by the **optimizing
  JIT** after 50; loop iterations count too. The second compile is skipped when nothing it depends on
  has changed (`jit_code_inputs` in `src/jit.c`). A function called more than 10 times also gets a version
  for each combination of argument types it sees, up to 8.
- **Hot loops** are compiled mid-execution (on-stack replacement) after 1,000 back-edge iterations.
- Compiled code reads and writes the same VM register file as the interpreter. Anything it cannot
  handle exactly (an unsupported operation, a failed type guard, a raised exception) leaves compiled
  code at that instruction and the interpreter continues in the same frame.
- Integer arithmetic checks for overflow and falls back to the numeric tower.
- An inner loop over whole numbers and lists is compiled a second time, with its variables
  in CPU registers. The kinds of the variables are checked once, on the way in. When something else
  turns up (a float, an overflow, an error, another thread waiting), the copy stores its variables
  back and goes on at the same instruction of the ordinary code.
- x86-64 and ARM64 (Apple Silicon, ARM Linux); on other CPUs everything runs in the interpreter.
- Memory for compiled code is never writable and executable at the same time.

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
interpreter lock** lets one thread run GlowLang code at a time. A thread gives it up while it waits
(sleeping, network calls, child processes, reading input, slow password hashing) and hands it over at
a loop back-edge or call when another thread has waited 1 ms. `threads.join_all()` waits for spawned
threads, and so does program exit (except `whenever` monitors, which are daemon threads).

For parallel work, **workers** (used through `lib/parallel.glow`) are separate interpreters, each on its own thread
with its own heap, collector and lock. Values passed between them are copied.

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

- **Native modules** in `src/` (see the table above).
- **GlowLang modules** in `lib/` (`web.glow`, `db.glow`, `orm.glow`, `ai.glow`, `glowtorch*`,
  `dataframe.glow`, `testing.glow`, …), loaded with `use "lib/x.glow"` or `import "lib/x.glow"`.
  A module's top-level variables are globals, visible to its functions and to the importer.

---

## Build System

| Platform | Command | Notes |
|---|---|---|
| Windows | `build.bat` → `scripts\build-windows.ps1` | clang-cl when it is installed, otherwise MSVC (`-Compiler` picks one); static OpenSSL and SQLite from vcpkg; writes a `.pdb` for readable crash reports; signs with `scripts\sign-windows.ps1`. |
| Linux | `make` | GCC, Flex, Bison, libsqlite3, libssl. |
| Any | `CMakeLists.txt` | Used by CI on macOS and Windows, and by the releases. |

Other make targets: `make test`, `make test-sanitized`, `make test-embed`, `make test-build-c`,
`make fuzz-all`, `make tools`, `make wasm` (Emscripten, interpreter only; see docs/wasm_deployment.md).

---

## Testing

- `tests/*.glow`. `scripts/run-tests.ps1` (Windows) and `scripts/run-tests.sh`
  (Linux/macOS/Git Bash) run each with a timeout and check the exit code
  (`tests/expected/exit_codes.txt`), compare stdout with `tests/expected/<name>.out` (`{{ANY}}`
  matches variable text such as timings), and check required stderr lines (`<name>.err`).
  `tests/expected/modes.txt` marks thread tests whose lines may interleave.
- Useful modes: `GLOW_NOJITEXEC=1` (interpreter only), `GLOWLANG_GC_STRESS=1` (collect every 64 KB),
  `GLOW_FORCEFULL=1` (collect on every allocation; slow), `GLOW_NO_SIMD=1`.
- `scripts/test-all-modes.sh` runs the suite with the JIT, without it, with collections every 64 KB,
  with AddressSanitizer, and with the last two plus the collector's own checks.
  `scripts/test-tsan.sh` runs it with ThreadSanitizer.
- `tests/c_harness/` and `tools/fuzz/`: fuzzers ([guide](docs/fuzzing.md)).
- `benchmarks/run-benchmarks.sh` writes `benchmarks/RESULTS-linux.md`.

---

## Repository Layout

```
GlowLang/
├── src/            # C core: lexer, parser, compiler, VM, JIT, GC, stdlib, regex, LSP
├── lib/            # standard library written in GlowLang
├── tests/          # .glow tests, tests/expected/, C fuzz harnesses
├── benchmarks/     # benchmark programs, runner, results
├── scripts/        # build and signing scripts, test runners
├── APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/ # apps, websites and tools written in GlowLang
├── editors/        # editor integrations
├── tools/          # gdu, debugger, profiler, inspector, fuzzers
├── packaging/      # Homebrew formula, Microsoft Store package
├── book/           # a book about GlowLang, with runnable examples
├── docs/           # guides and language reference
├── Makefile
└── CMakeLists.txt
```
