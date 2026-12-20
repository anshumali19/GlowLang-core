# GlowLang Runtime Internals

A deep-dive into the architecture and implementation of GlowLang's runtime — covering the compiler pipeline, virtual machine, JIT compiler, garbage collector, memory management, and native module system.

---

## Architecture Overview

```
┌─────────────────────────────────────────────────────────┐
│                    GlowLang Pipeline                     │
│                                                         │
│  Source Code                                            │
│      │                                                  │
│      ▼                                                  │
│  ┌──────────┐    ┌──────────┐    ┌────────────────┐    │
│  │  Lexer   │───▶│  Parser  │───▶│   Compiler     │    │
│  │  (flex)  │    │  (bison) │    │  (AST→Bytecode)│    │
│  └──────────┘    └──────────┘    └───────┬────────┘    │
│                                          │              │
│                                          ▼              │
│                                  ┌───────────────┐      │
│                                  │  AOT Optimizer│      │
│                                  │  (4 passes)   │      │
│                                  └───────┬───────┘      │
│                                          │              │
│                                          ▼              │
│  ┌──────────┐    ┌──────────┐    ┌───────────────┐      │
│  │  Native  │◀───│  JIT     │◀───│  Register VM  │      │
│  │  Code    │    │  Compiler│    │  (dispatch)   │      │
│  └──────────┘    └──────────┘    └───────────────┘      │
│                                          │              │
│                                          ▼              │
│                                  ┌───────────────┐      │
│                                  │ Generational  │      │
│                                  │     GC        │      │
│                                  └───────────────┘      │
└─────────────────────────────────────────────────────────┘
```

---

## 1. Frontend: Lexer and Parser

### Lexer (flex)
**File:** `src/glowlang.l`

The lexer tokenizes GlowLang source code using a flex-generated scanner. Key responsibilities:
- Recognizing keywords (`let`, `func`, `class`, `show`, `when`, `spawn`, etc.)
- Tokenizing string literals (including f-string interpolation)
- Handling comments (`#` single-line, `/* */` multi-line)
- Number literal parsing (integers and floating-point)
- Operator recognition

### Parser (bison)
**File:** `src/glowlang.y`

The parser transforms tokens into an Abstract Syntax Tree (AST). GlowLang uses a bison-generated LALR(1) parser with:
- **447 lines** of grammar rules covering all language constructs
- Precedence and associativity declarations for all operators
- Error handling productions for syntax reporting
- Inline compilation: AST nodes are constructed on an arena allocator and compiled to bytecode

### AST Construction & Arena Allocation
**Files:** `src/compiler.c`, `src/arena.c`

The AST represents program structure as a tree of nodes (`ASTNode`). Node memory is allocated using bump-pointer allocation in `src/arena.c`. The bytecode compiler (`src/compiler.c`) walks this tree to emit register bytecode and frees the arena in bulk upon compilation completion.

---

## 2. Bytecode Compiler

The compiler translates AST nodes into a flat array of bytecode instructions for the register-based VM. Key design decisions:

### Register Allocation
GlowLang uses a register-based (not stack-based) architecture:
- Every name a function assigns is a local for the whole function and gets a register before any temporary
- Temporaries are allocated above the locals and released after each expression
- A frame's size (`local_count`) is the highest register any instruction of the function uses

### Opcode Design
The full instruction set is the `OpCode` enum in `src/glowlang.h` (for example `OP_ADD`, `OP_LT`,
`OP_JUMP_IF_FALSE`, `OP_CALL`, `OP_CALL_SELF_FAST`, `OP_TAIL_CALL`, `OP_RETURN`, `OP_GET_PROPERTY`,
`OP_INDEX`, `OP_SPAWN`, `OP_THROW`).

---

## 3. AOT Optimizer

**File:** `src/opt.c`, `src/opt.h`

Before execution, bytecode passes through these optimizer passes (`optimize_bytecode`):

### Pass 1: Jump Targets
Marks every instruction a jump lands on. Later passes forget what they know about registers at
these points, since the code can arrive there from more than one place. No control flow graph is
built.

### Pass 2: Constant Folding
Evaluates constant expressions at compile time:
```glow
# Before optimization
let x = 3 + 4 * 2     # Emits: CONST 3, CONST 4, CONST 2, MUL, ADD

# After optimization
let x = 11             # Emits: CONST 11
```

### Pass 3: Scalar Replacement
A list literal of up to 4 items that the compiler found does not escape is never built: its items
stay in registers, `xs[1]` with a constant index becomes a register move, and `len(xs)` a constant.

---

## 4. Register-Based Virtual Machine

**File:** `src/vm.c`

The VM is the primary execution engine.

### Dispatch
Built with GCC or Clang, the loop dispatches with computed `goto` (`goto *dt[pc->op]`). MSVC has no
computed `goto`, so the MSVC build (the default on Windows) uses a `switch`. Each dispatch checks one
combined flag for the slow paths (pending exception, profiler, tracing, debugger).

### Tiering
A function is compiled by the baseline JIT after more than 10 calls and by the optimizing JIT after
more than 50. After more than 10 calls, each new combination of argument types also gets its own
compiled version, up to 8 per function (see Type Specialization). A loop is compiled
mid-execution (on-stack replacement) after 1,000 back-edge iterations.

### Call Frame Management
Each function call pushes a frame onto the call stack:
- Return address (instruction pointer)
- Base register offset
- Closure environment pointer
- Exception handler chain

### Tail Call Optimization (TCO)
The VM detects tail-call patterns and reuses the current frame, preventing stack overflow in recursive algorithms:
```glow
func factorial(n, acc):
    if n <= 1:
        return acc
    end
    return factorial(n - 1, n * acc)   # TCO kicks in
end
```

---

## 5. Adaptive JIT Compiler

**File:** `src/jit.c`, `src/jit.h`

GlowLang's JIT compiler translates hot bytecode functions into native machine code at runtime.

### JIT Pipeline

```
Hot Function Detected
        │
        ▼
┌───────────────┐
│ Type Profiling│  Record argument types from execution history
└───────┬───────┘
        │
        ▼
┌───────────────┐
│ Type           │  Generate specialized code for observed types
│ Specialization │  (e.g., int+int vs float+float vs string+string)
└───────┬───────┘
        │
        ▼
┌───────────────┐
│ Code Emission  │  Emit native x86-64 / ARM64 machine instructions
└───────┬───────┘
        │
        ▼
┌───────────────┐
│ PIC Caching   │  Cache compiled code keyed by type signature
└───────┬───────┘
        │
        ▼
  Native Execution
```

### Type Specialization
On each call the JIT records, for each of the first 16 arguments, whether it is an int, a float
or anything else. A function gets one compiled version per combination it sees, up to 8, with the
argument types filled in before compiling:

| Type Signature | Generated Code |
|----------------|----------------|
| `(int, int)` | Native integer ADD instruction |
| `(float, float)` | SSE/AVX floating-point ADD |

Strings, lists and objects all count as "anything else", so they share one version and take the
same paths as in the interpreter.

### Polymorphic Inline Caches (PICs)
Property access and method calls use PICs to cache resolved shapes:
1. First access: full lookup, cache the shape + offset
2. Subsequent accesses: compare shape, use cached offset (1-2 instructions)
3. Shape mismatch: fall back to full lookup, update cache

### Guard Checks and Deoptimization
JIT-compiled code includes **type guards** — lightweight checks that verify assumptions:
```
# Pseudocode for JIT-compiled function
guard: is arg0 an integer?
  → yes: use fast native ADD
  → no:  DEOPTIMIZE → fall back to VM interpreter
```

Compiled code keeps every value in the same VM register file the interpreter uses, so
deoptimization needs no state reconstruction: compiled code stores the index of the current
instruction and returns a sentinel, and the interpreter continues from that instruction in the same
frame. Runtime helpers that cannot complete an operation exactly decline before doing any work, and a
raised exception also leaves compiled code this way.

### Cross-Platform Backends

| Target | Status | Notes |
|--------|--------|-------|
| x86-64 (System V) | ✅ Full | Linux / macOS AMD64 ABI; SSE/AVX2 SIMD support |
| x86-64 (Microsoft x64) | ✅ Full | Windows x64 ABI; 32-byte shadow space; 16-byte stack alignment |
| ARM64 (AArch64) | ✅ Full | AAPCS64; Linux and macOS (MAP_JIT memory on Apple silicon); same opcodes and inline int/float paths as x86-64; Windows on ARM compiles but is untested |
| WASM | Interpreter only | `make wasm` (Emscripten); not built by CI, see wasm_deployment.md |

---

## 6. Memory Management

### Garbage Collector

**Architecture:** non-moving, stop-the-world, generational mark-and-sweep.

- Objects smaller than a quarter block are bump-allocated in 1 MB blocks (with a per-block bitmap of
  object starts); larger objects are allocated individually. After a sweep, the gaps that dead
  objects leave between live ones are allocated from again, so a block that keeps a few live
  objects is reused instead of held whole. A gap is a run of free 128-byte lines: the marker sets
  a bit for each line a live object covers, so the allocator finds gaps in that bitmap without
  reading any object.
- **Roots:** globals, constants, every thread's VM register stack, pending exceptions and the
  arguments of threads that have not started yet (precise), plus a conservative scan of every
  thread's native stack and saved registers. Interior pointers are recognized, so a value held only
  in a C local of a native function stays alive.
- **Generations:** an object that survives two minor collections, or any major one, becomes old
  (`generation` in its header). Its mark bit then stays set ("sticky" marks), so a minor collection
  skips it. A young object surviving its first minor collection gets `age` 1 and its mark bit is
  cleared after the sweep: what the program is building at that moment is usually garbage soon
  after and should not become old.
- **Remembered set and write barrier:** every store into an existing object goes through
  `gc_write_barrier` (lists: `gc_write_barrier_list`, which also records the lowest index written,
  so a minor collection rescans an old list only from there). An old object stored into joins the
  remembered set; after a minor collection the set keeps the old objects that still point to a
  young one (including objects just made old). The x86-64 JIT's inline `xs[i] = v` and `xs.push(v)`
  check the list's header and leave to the helper any store that needs the barrier.
- **Trigger:** a minor collection after every 32 MB of allocation (the nursery); a major one, which
  clears the marks and traces everything, once the heap's footprint (blocks with anything live in
  them plus large objects) has doubled the live data since the last major one.
  `GLOWLANG_GC_STRESS=1` collects every 64 KB (every fourth collection major) and `GLOW_FORCEFULL=1`
  fully on every allocation (testing only). `GLOW_GC_GENERATIONAL=0` makes every collection major.
- **Bitmap sweep:** each block keeps three bitmaps, one bit per 8-byte granule: object starts, objects
  marked by the current collection, and objects that own memory outside the heap (`finals`). The dead
  objects of a block are `starts & ~marks`; the sweep reads only those that also have a `finals` bit
  (to free their storage) and drops the rest by clearing bits. A list, dict or instance gets its
  `finals` bit when its storage outgrows the inline slots (`gc_note_external_storage`); closures,
  classes, tensors, string builders, natives and SQLite handles get it when allocated. Under
  `GLOWLANG_GC_STRESS=1` the sweep also checks that every dead object it skips owned nothing.
- **Marking** sets block objects' bits in the marks bitmap; large objects store the collection's
  number in their `marked` byte. Blocks left with nothing live are kept (up to 32) and reused;
  others go back to the system.
- `GLOW_GC_STATS=1` prints, at exit, the number of collections (and how many were minor), the
  time spent marking and sweeping, and the longest single pause of each kind:
  `[gc] longest pause: minor 3.87 ms, full 0.24 ms`. A pause is the time one collection takes;
  no GlowLang code of that heap runs during it. A last line gives the most 1 MB blocks the heap
  held at once: `[gc] most blocks held: 34 MB`.
- `GLOW_GC_VERIFY=1` walks everything reachable after each minor collection and stops, naming the
  objects, if a reachable object was not marked or an old object pointing to a young one is not
  remembered: a store that skipped the barrier.
- Finalizers release native resources (SQLite connections and statements, tensor buffers).

### Guard pages
`src/arena.c` defines `glow_alloc_guarded(size)` (page-aligned allocation with a trailing
`PAGE_NOACCESS` / `PROT_NONE` page), but nothing in the runtime or `lib/` calls it yet.

### Arena Allocator
**File:** `src/arena.c`, `src/arena.h`

The arena allocator provides bump-pointer allocation for AST nodes and compiler temporaries:
- Allocation: O(1) pointer bump
- Deallocation: O(1) bulk free of entire arena
- No per-object free — the entire arena is released at once after compilation

### Object Model
Each instance stores its fields in its own dictionary. `OP_GET_PROPERTY` / `OP_SET_PROPERTY` cache
the slot index of the last field they found, so repeated access to the same field skips the hash
lookup. (Classes create `Shape` objects, but instances do not use them for layout.)

Dict keys are hashed with SipHash-1-3 under a random key chosen when the process starts
(`glow_key_hash` in `src/stdlib.c`). Someone who sends a program data, such as a JSON body,
cannot pick keys that collide, so building a dict from that data stays linear in its size.

A dict key is a string object. A new key is the program's own string (`d[k] = v` keeps `k`), and
the string keeps its hash, so a key used again is not hashed again. The collector frees keys like
any other string. Instance fields are keyed by the shared string of the field name, which lives
for good, so the field caches can compare keys by address. `json.parse` gives the rows of one
document the same key strings.

---

## 7. Data Structures

### Strings
Strings are flat, length-prefixed byte arrays. `a + b` builds a flat string when the result is at most
256 bytes; longer results become a rope node (an unbalanced pair of pieces), so building a long string
by repeated appends stays linear. A rope is flattened once, the first time its bytes are needed, and
the flat copy is kept. `len` is O(1).

### Packed Arrays (Tensors)
Tensors are contiguous arrays of `double` values, allocated outside the GC heap:
- Direct memory layout for SIMD alignment
- AVX2 (+FMA for dot and matmul) kernels are selected at run time by CPUID, with scalar fallbacks
- Tensor operations bypass the object system for maximum throughput

### Iterators
GlowLang provides lazy iterators for collections:
- `for each` loops use iterator protocol internally
- `range(n)` builds a list of `n` integers
- List comprehensions build results via iterators

---

## 8. Concurrency Model

### Threads and the GIL
`spawn` starts a native OS thread (`CreateThread` on Windows, `pthread_create` on POSIX). Threads share
globals and the heap, so a global interpreter lock (a FIFO ticket lock) lets exactly one thread run
GlowLang code at a time:

- A thread releases the lock during `os.sleep`, `os.system` and HTTP/TLS socket calls.
- A running thread hands the lock to a waiting one at loop back-edges and calls (compiled loops poll
  too).
- `threads.join_all()` waits for spawned threads; program exit waits too. `whenever` monitors are
  daemon threads and are not waited for.
- There is no parallel execution of GlowLang code; use threads to overlap waiting.

### Spawn Mechanics
```glow
spawn worker(arg1, arg2)
```

1. Bytecode compiler lowers `spawn` calls into `OP_SPAWN`, capturing target function address and argument registers.
2. The runtime packages the function and arguments into a `ThreadData` bundle.
3. An OS thread is spawned (`CreateThread` / `pthread_create`), launching `thread_wrapper()`.
4. `thread_wrapper()` provisions a dedicated VM stack, aligns argument registers, and takes the GIL and runs the target function.

---

## 9. Native Module System

GlowLang's standard library modules are implemented as native C functions exposed to the bytecode VM:

| Module | Implementation | Description |
|--------|---------------|-------------|
| `tensor` | C + SIMD intrinsics | Matrix/vector operations |
| `http` | C sockets | TCP/HTTP server and client |
| `sqlite` | libsqlite3 | SQLite database bindings |
| `redis` | C sockets | Redis client protocol |
| `json` | C parser | JSON encode/decode |
| `gui` | X11 (loaded via `dlopen`) | Windowing and graphics |
| `os` | POSIX | Time, sleep, filesystem |
| `math` | C libm | Mathematical functions |
| `collision` | C | Game physics utilities |
| `crypto` | OpenSSL | Hashing and encryption |
| `fs` | POSIX I/O | File system operations |

### Extending GlowLang
Native modules follow a registration pattern:
1. Implement the C function with the GlowLang calling convention
2. Register it in the VM's function table
3. Expose it in a module dictionary (`var_set("name", value_dict(...))` in the stdlib init); `module.function()` calls go through `OP_CALL_METHOD`

---

## 10. Build System

**File:** `Makefile`

The build system compiles GlowLang in the following order:

1. `flex` generates the lexer from `src/glowlang.l`
2. `bison` generates the parser from `src/glowlang.y`
3. `gcc` compiles all C sources with optimization flags
4. Linking against `libsqlite3`, `libssl`, `libcrypto`, `libpthread`, `libdl`

### Build Targets
```bash
make              # bin/glowlang and bin/gdu (gcc -O2)
make test         # output-checked test suite
make clean        # remove build artifacts
```
On Windows, `build.bat` runs `scripts/build-windows.ps1` (MSVC `/O2`, static libraries, signed).

---

## 11. Performance Characteristics

Measured numbers, with the machine and method, are in
[benchmarks/RESULTS.md](../benchmarks/RESULTS.md) (generated by `benchmarks/run-benchmarks.ps1`).
On that machine the Windows release binary is about 11 MB (OpenSSL and SQLite are linked
statically) and starts and exits in about 13 ms.
