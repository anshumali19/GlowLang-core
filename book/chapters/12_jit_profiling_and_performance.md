# Chapter 12: Native JIT Compilation, Profiling, and Performance

Interpreting register bytecode with computed-goto dispatch and quickened `*_INT` instructions is already much faster than AST walking or naive stack interpretation, yet every bytecode instruction still pays dispatch overhead (`goto *dt[pc->op]`) and memory-operand decoding. GlowLang's **Just-In-Time (JIT) compiler** (`src/jit.c` and `src/jit_a64.h`) eliminates that dispatch loop completely by translating hot functions and hot loops directly into native machine instructions in executable memory.

---

## 12.1 When the JIT Compiles Your Code (Exact Thresholds)

GlowLang compiles only code that actually runs often, keeping startup instantaneous for short CLI scripts:

| Trigger Point | Counter Threshold | What Happens (`src/vm.c`, `src/jit.c`) |
|---|---|---|
| **Function Entry (Tier 1)** | **`exec_count > 5`** *(6th call)* | `jit_compile_baseline(bc)` emits native machine code for the function. |
| **Call-Site / Loop Tier-Up** | **`exec_count > 10`** *(11th count)* | Compiles callees invoked inside hot loops; once `fe->used > 10`, compiles up to **8 argument-type-specialized copies** (`TypeSignature` bitmask for `int` / `float` parameters). |
| **Function Optimizing Tier (Tier 2)** | **`exec_count > 50`** *(51st call)* | `jit_compile(bc)` runs type propagation on specialized copies and installs `direct_entry` for zero-C-helper JIT-to-JIT calls. |
| **On-Stack Replacement (OSR)** | **`loop_iterations > 1000`** *(1,001st back-edge)* | Even inside `<main>` or a function called **only once**, a loop crossing 1,000 iterations compiles `jit_compile_osr(bc)` and jumps **mid-loop** from the interpreter straight into native machine code! |

That OSR rule is critical: you do **not** have to wrap top-level benchmark or data-processing loops inside a helper function just to get JIT speed. On iteration `1,001`, `BACKEDGE` enters compiled machine code in place.

---

## 12.2 The Three Native Backends (`x86-64 SysV`, `x86-64 Win64`, `ARM64`)

GlowLang maintains **three** native code generators inside the repository — with zero LLVM or external assembler dependency — and every JIT-supported opcode (64 opcode cases covering constants, moves, globals, arithmetic, bitwise, comparisons, branches, calls, tail calls, method calls, property PICs, list/dict literals, indexing, slicing, iterators, and `show`) is implemented across all three:

| Architectural Detail | x86-64 System V (Linux, macOS Intel) | x86-64 Windows (`Win64` ABI) | ARM64 / AArch64 (Apple Silicon, Linux ARM64) |
|---|---|---|---|
| **Compiled C Signature** | `Value fn(Value *R, int *pc_idx)` (`rdi`, `rsi`) | `Value fn(Value *R, int *pc_idx)` (`rcx`, `rdx`) | `Value fn(Value *R, int *pc_idx)` (`x0`, `x1`) |
| **Pinned VM Frame Base** | `r12 = R`, `r13 = pc_idx` | `r12 = R`, `r13 = pc_idx` | `x19 = R`, `x20 = pc_idx` |
| **Pinned NaN-Box Masks** | In loops: `r15 = MASK_NAN`, `r14 = MASK_PAYLOAD`, `rbx = bool_tag` | Same (`r15`, `r14`, `rbx`), plus preserves `rsi`/`rdi` & 32-byte shadow space | Materialized in 1 instruction via `movz xN, #0x7FF8, lsl #48` (never touches reserved `x18`) |
| **Floating-Point Scratch** | `xmm0 .. xmm2` (SSE2 + CPUID-gated SSE4.1 `roundsd`) | `xmm0 .. xmm2` (`xmm6..15` callee-saved untouched) | `d0 .. d2` (`scvtf`, `fadd`, `fmul`, `fdiv`, `fcmp`) |
| **W^X Executable Pages** | `mmap(RW)` -> `mprotect(RX)` | `VirtualAlloc(RW)` -> `VirtualProtect(RX)` + `FlushInstructionCache` | Apple Silicon: `MAP_JIT` + `pthread_jit_write_protect_np` + `sys_icache_invalidate`; Linux: `mprotect` + `__builtin___clear_cache` |

### Inside Native Arithmetic, Fused Branches, and Inline Caches

How does compiled machine code handle dynamic NaN-boxed values so fast?

1. **Shifted 48-Bit Overflow Detection (`(a << 16) + (b << 16)`):**
   Because an inline `VAL_INT` stores a signed 48-bit payload in bits `0..47`, shifting both operands left by 16 bits aligns bit 47 with the CPU's 64-bit sign bit (bit 63). A single hardware `add` / `adds` instruction sets the processor's **signed overflow flag (`jo` / `b.vs`)** at the exact $\pm 2^{47}$ boundary! On the common non-overflowing path, the result shifts right 16 bits and re-applies `0x7FF8` in ~4 clock cycles; on overflow, an out-of-line stub promotes seamlessly to exact IEEE-754 `double` or `BigInt`.
2. **Fused Compare-and-Branch (`jit_fusable_branch`):**
   When `i < n` is followed by `OP_JUMP_IF_FALSE` and a 48-instruction liveness scan (`jit_reg_dead_from`) proves the temporary boolean register is never read again on either branch, the JIT skips boxing `true`/`false` altogether and emits a raw `cmp` + `jge` / `b.ge`.
3. **Inline Property PICs & List Write Barriers:**
   `OP_GET_PROPERTY` inlines the bytecode instruction's `cache[0]` check (`klass` / interned field slot) in machine code, and x86-64 inlines `list[i]`, `list[i] = v`, and `list.push(v)` — including the generational GC `generation` / `dirty_from` write barrier!

---

## 12.3 Type Guards and Zero-Copy Deoptimization (`VAL_DEOPT_SENTINEL`)

Dynamic languages always face operations that shouldn't bloat native code: throwing an exception, dividing by zero, resuming a `Generator` mid-loop, or hitting an unhandled corner case inside an OSR loop.

GlowLang handles every such case with **zero-copy side exits**:

1. Because compiled code writes virtual registers directly into `R[reg]` (`vm_stack[base_reg + reg]`), `vm_stack` is **always** up to date at every instruction boundary.
2. When a runtime helper or guard needs the interpreter to take over (for instance, an exception was thrown or an OSR loop encounters `yield`), `emit_side_exit(buf, pc_index)` stores the exact bytecode index `pc_index` into `*pc_idx` (`mov [r13], eax` / `str w9, [x20]`) and returns `VAL_DEOPT_SENTINEL` (`0x7FFF00000000DE0FULL`).
3. `run_bytecode` sees `IS_DEOPT(res)`, sets `pc = &bc->code[deopt_pc]` with `resumed_mid_function = 1` (preserving all live registers), and continues interpreting from that exact instruction — unwinding `try`/`catch`/`finally` tables identically to pure interpreter execution!

---

## 12.4 Deterministic Profiling (`glowlang profile` and `debug`)

Never guess where time goes. GlowLang's built-in profiler (`glowlang profile app.glow`, or programmatic `debug.profile_start()` / `debug.profile_stop()`) intentionally turns the JIT off (`glow_nojitexec = 1`) while profiling so per-line instruction counts are **100% deterministic and repeatable**, printing two tables:

1. **`--- Performance Hot-Spots ---`** — Top 10 source lines ranked by exact bytecode instructions executed.
2. **`--- Time by Function ---`** — Top 15 functions ranked by monotonic **Self ms**, alongside **Calls** and recursion-safe **Total ms**.

You can scope profiling around a specific section of a program using `debug.profile_start()` and `debug.profile_stop()`:

```glow
let tmp = fs.join(os.temp_dir(), f"prof_demo_{os.pid()}.glow")
try:
    fs.write(tmp, """
func dot_sum(n):
    let acc = 0
    every i from 1 to n:
        acc += i * i
    end
    return acc
end
show dot_sum(200)
""")
    let r = process.run([process.executable, "profile", tmp], {"timeout": 10.0})
    show "Has Hot-Spots table:       ", r["stdout"].contains("--- Performance Hot-Spots ---")
    show "Has Time by Function table:", r["stdout"].contains("--- Time by Function ---")
finally:
    when fs.exists(tmp):
        fs.remove(tmp)
    end
end
```

### Diagnostic Runtime Environment Variables

When diagnosing performance, JIT behavior, or memory usage, the runtime recognizes these environment variables:

| Environment Variable | Effect |
|---|---|
| `GLOW_NOJITEXEC=1` | Disables executing JIT/OSR machine code (runs pure interpreter; note `GLOW_NOJIT` is unused). |
| `GLOW_JIT_DEBUG=1` | Logs every JIT-compiled or skipped function and native code size in bytes. |
| `GLOW_JIT_DUMP=<dir>` | Writes raw compiled machine code (`<func>.<tier>.bin`) to `<dir>` for `objdump` / `llvm-objdump` inspection. |
| `GLOW_NO_SIMD=1` | Disables AVX2+FMA SIMD kernels in `OP_SIMD_ADD` and `tensor`. |
| `GLOW_GC_STATS=1` | Prints minor/major GC counts, pause times, and reclaimed object totals on exit. |
| `GLOWLANG_GC_STRESS=1` | Forces GC every 64 KB (every 4th major) and overwrites freed blocks with `0xDB` poison bytes. |
| `GLOW_GC_VERIFY=1` | Verifies every reachable young object and remembered-set invariant after every minor GC. |
| `GLOW_VM_STACK=<slots>` | Overrides per-thread VM register stack capacity (default `1048576` slots = 8 MB). |

---

## 12.5 Measured Performance and Practical Fast-Path Guidelines

### Official Cross-Language Benchmarks (`benchmarks/RESULTS-linux.md`)

`benchmarks/run-benchmarks.sh` measures **whole-process wall time** (median of 7 runs, startup + parse + compile + optimize + execute included, verifying identical `stdout`) on an Intel Core i7-14650HX (`Linux 6.18`, GlowLang `1.15.0` vs. CPython `3.14.4`):

| Workload | Source Program | GlowLang 1.15.0 | CPython 3.14.4 | Speedup vs. Python |
|---|---|---:|---:|---:|
| **Loop (1M integer additions)** | `benchmarks/cross/loop.glow` | **8 ms** | 63 ms | **7.59×** |
| **Ackermann(3, 8) (deep recursion)** | `benchmarks/cross/ack.glow` | **39 ms** | 146 ms | **3.73×** |
| **Dijkstra (1,000-node shortest path)** | `benchmarks/cross/dijkstra.glow` | **41 ms** | 123 ms | **2.99×** |
| **Fibonacci (sum `fib(0..29)`)** | `benchmarks/cross/fib.glow` | **31 ms** | 87 ms | **2.76×** |
| **Collections (1M list push + 200k dict keys)** | `benchmarks/workloads/collections.glow` | **73 ms** | 196 ms | **2.70×** |
| **N-Queens (`N = 10`, object fields)** | `benchmarks/cross/nq.glow` | **27 ms** | 63 ms | **2.34×** |
| **Strings (200k concat + split)** | `benchmarks/workloads/strings.glow` | **37 ms** | 49 ms | **1.33×** |

**Honest engineering perspective:** Across integer loops, recursion, graph algorithms, object property access, and collection-heavy workloads, GlowLang finishes **1.3× to 7.6× sooner** than CPython 3.14 while starting in ~3–5 ms. At the same time, ahead-of-time compiled systems languages with unboxed static memory layouts (C, C++, Rust, Go) remain faster on raw tight CPU kernels — and when a GlowLang program needs C speed on a hot array kernel, `tensor` (AVX2+FMA) or `ffi` (`src/ffi.c`) lets you drop straight to native C without rewriting the rest of the application.

### Six Habits That Keep Your Code on GlowLang's Fast Paths

1. **Keep hot variables local (`let` inside a `func`):** Function locals live in fixed `R[k]` register offsets, whereas top-level globals go through `global_table` lookups.
2. **Keep numeric types consistent in hot loops:** Staying within 48-bit integers (or pure `float`s) lets Pass 2 (`*_INT` specialization) and the JIT's shifted-overflow fast path run with zero C helper calls.
3. **Initialize consistent fields in `blueprint.init`:** Initializing the same properties in `init` keeps `Class.field_hint` accurate (single-allocation instances) and keeps `OP_GET_PROPERTY` / `OP_SET_PROPERTY` inline caches monomorphic.
4. **Compile regexes once outside loops:** Call `let pat = re.compile(...)` once before a 100,000-line loop rather than re-compiling the pattern string per line.
5. **Use `tensor` for large numeric matrices:** A `tensor` of 1,000,000 `float64` values uses 8 MB of contiguous AVX2-ready memory and zero GC mark traffic.
6. **Stream large queries and parallelize pure-CPU batches:** Use `sqlite.step_query` for huge tables, `spawn` for concurrent I/O, and `parallel.Pool` (`lib/parallel.glow`) for multi-core pure-GlowLang CPU loops.
