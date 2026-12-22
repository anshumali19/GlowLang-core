# Chapter 12: Native JIT Compilation, Profiling, and Performance

The interpreter dispatches one bytecode instruction at a time. The JIT
can translate frequently executed functions and loops to native code.
A counter tells the VM when to try. Compilation can still decline.

## 12.1 When the JIT tries to compile a function

In `src/vm.c`, the function entry path checks `exec_count > 5` for
baseline compilation. Other call paths use `exec_count > 10`. The
optimizing tier checks `exec_count > 50`. These are internal counters.
A particular source call need not switch tiers at a given invocation.

On a backward branch, the interpreter increments `bc->loop_iterations`.
Above 1,000 it can try on-stack replacement (OSR). This lets a loop
enter compiled code while its enclosing function is still running.
The counter belongs to the bytecode body, so several loops can
contribute. A failed attempt or disabled JIT changes the outcome.

## 12.2 The Three Native Backends (`x86-64 SysV`, `x86-64 Win64`, `ARM64`)

The following table compares the calling conventions used in `src/jit.c`. The two x86-64 columns describe different ABIs. The baseline and optimizing tiers are a separate distinction.

| Architectural Detail | x86-64 System V (Linux, macOS Intel) | x86-64 Windows (`Win64` ABI) | ARM64 / AArch64 (Apple Silicon, Linux ARM64) |
|---|---|---|---|
| **Compiled C Signature** | `Value fn(Value *R, int *pc_idx)` (`rdi`, `rsi`) | `Value fn(Value *R, int *pc_idx)` (`rcx`, `rdx`) | `Value fn(Value *R, int *pc_idx)` (`x0`, `x1`) |
| **Pinned VM Frame Base** | `r12 = R`, `r13 = pc_idx` | `r12 = R`, `r13 = pc_idx` | `x19 = R`, `x20 = pc_idx` |
| **Pinned NaN-Box Masks** | In loops: `r15 = MASK_NAN`, `r14 = MASK_PAYLOAD`, `rbx = bool_tag` | Same (`r15`, `r14`, `rbx`), plus preserves `rsi`/`rdi` & 32-byte shadow space | Materialized in 1 instruction via `movz xN, #0x7FF8, lsl #48` (never touches reserved `x18`) |
| **Floating-Point Scratch** | `xmm0 .. xmm2` (SSE2 + CPUID-gated SSE4.1 `roundsd`) | `xmm0 .. xmm2` (`xmm6..15` callee-saved untouched) | `d0 .. d2` (`scvtf`, `fadd`, `fmul`, `fdiv`, `fcmp`) |
| **W^X Executable Pages** | `mmap(RW)` -> `mprotect(RX)` | `VirtualAlloc(RW)` -> `VirtualProtect(RX)` + `FlushInstructionCache` | Apple Silicon: `MAP_JIT` + `pthread_jit_write_protect_np` + `sys_icache_invalidate`; Linux: `mprotect` + `__builtin___clear_cache` |

### Inside Native Arithmetic, Fused Branches, and Inline Caches

For example, in a loop that reads a buffer, the compiler can save the
data pointer and length before the loop if the buffer register stays
unchanged. The indexed operation still checks the position against the
saved length. See `tests/test_buffer_loop_once.glow` for examples.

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
| `GLOW_NO_SIMD=1` | Disables the AVX2+FMA SIMD kernels in `tensor`. |
| `GLOW_GC_STATS=1` | Prints minor/major GC counts, pause times, and reclaimed object totals on exit. |
| `GLOWLANG_GC_STRESS=1` | Forces GC every 64 KB (every 4th major) and overwrites freed blocks with `0xDB` poison bytes. |
| `GLOW_GC_VERIFY=1` | Verifies every reachable young object and remembered-set invariant after every minor GC. |
| `GLOW_VM_STACK=<slots>` | Overrides per-thread VM register stack capacity (default `1048576` slots = 8 MB). |

---

## 12.5 Reading benchmark results

The [Linux results](../../benchmarks/RESULTS-linux.md) record the machine,
versions and workloads for a specific run. Use the accompanying
[`run-benchmarks.sh`](../../benchmarks/run-benchmarks.sh) to repeat the
comparison. Whole-process timings include startup and compilation.
They cannot tell you how long one iteration took.

For your own program, hold the input and output constant. Measure several
runs and compare the median with and without `GLOW_NOJITEXEC=1`. Use the
profiler to locate work, then measure again without profiling.

- Compile a reused regular expression outside the loop.
- For large results, try `sqlite.step_query` to process one row at a time.
- For dense numeric data, compare a list with a typed buffer. Check the
  element range and precision before converting.
- For independent CPU tasks, include the cost of starting workers and
  sending data when measuring `parallel.Pool`.
