# Chapter 11: Inside the Compiler, Virtual Machine, and Garbage Collector

Part III opens the C implementation in `src/` to show how GlowLang executes a `.glow` file from raw bytes to reclaimed heap blocks. Nothing in this chapter is abstract pseudocode: every mask, struct field, register window, optimization pass, and garbage-collector bitmap described here comes directly from `src/glowlang.h`, `src/arena.c`, `src/glowlang.l`, `src/compiler.c`, `src/opt.c`, `src/vm.c`, and `src/gc.c`.

---

## 11.1 The End-to-End Execution Pipeline

When you run `glowlang run app.glow`, the runtime moves through seven stages inside a single process:

```
Source (.glow)
  ──▶ Flex Lexer (src/glowlang.l)        # Two-tier FNV-1a string interning
  ──▶ Bison Parser (src/glowlang.y)      # Builds AST in 1 MB Arena chunks
  ──▶ Compiler (src/compiler.c)          # Hoists locals; 129-op register IR
  ──▶ Optimizer (src/opt.c)              # 8 passes: types, SIMD, TCO, PICs
  ──▶ Register VM (src/vm.c)             # Computed-goto + int quickening
  ──⇄ Native JIT (src/jit.c, jit_a64.h)  # Tier 1/2 & OSR (x86-64, ARM64)
  ──▶ Generational GC (src/gc.c)         # 1 MB bitmap blocks + sticky marks
```

---

## 11.2 64-Bit NaN-Boxing (`src/glowlang.h`)

In a naive interpreter, every runtime value is a 16- or 24-byte C struct (`{ type, union { ... } }`), doubling stack traffic and pointer chasing. GlowLang instead packs **every value into a single 64-bit unsigned integer** (`typedef uint64_t Value;`) using IEEE-754 **NaN-boxing** (`src/glowlang.h:45-292`).

An IEEE-754 double-precision float uses a quiet `NaN` whenever all 11 exponent bits (`bits 52..62`) and the quiet bit (`bit 51`) are `1` (`0x7FF8_0000_0000_0000`). Hardware floating-point operations use only a single canonical NaN representation, leaving $2^{51}$ distinct bit patterns unused.

GlowLang partitions the 64-bit space cleanly using the sign bit (`bit 63`) and the 3-bit tag field in `bits 48..50`:

| Top 16 Bits (`bits 48..63`) | `ValueType` | 48-Bit Payload (`bits 0..47`) |
|---|---|---|
| Anything where `(v & 0xFFF8...) != 0x7FF8...` | `VAL_FLOAT` (`1`) | Raw IEEE-754 `double` bits (`CANON_NAN = 0xFFF8_0000_0000_0000` for NaN) |
| `0x7FF8` | `VAL_INT` (`0`) | Signed 48-bit two's-complement integer ($[-2^{47},\; 2^{47}-1]$) |
| `0x7FFA` | `VAL_BOOL` (`2`) | `0` (`false`) or `1` (`true`) |
| `0x7FFB` | `VAL_STRING` (`3`) | 48-bit pointer to `GCString` or `RopeNode` |
| `0x7FFC` | `VAL_LIST` (`4`) | 48-bit pointer to `List` |
| `0x7FFD` | `VAL_DICT` (`5`) | 48-bit pointer to `Dict` |
| `0x7FFE` | `VAL_OBJECT` (`6`) | 48-bit pointer to `GCObject` (`Instance`, `Class`, `Closure`, `BigInt`, `GlowSet`, `Generator`, ...) |
| `0x7FFF` | `VAL_NONE` (`7`) | `0` (`none`), `0xDE0F` (`VAL_DEOPT_SENTINEL`), or `0xD0E1` (`JIT_ITER_DONE`) |

Notice why the sign-bit split is so fast:
- **Checking for `double` (`IS_FLOAT_BITS`):** `(v & 0xFFF8000000000000ULL) != 0x7FF8000000000000ULL` — a single mask and compare! Because all tagged non-floats keep `bit 63 = 0` while `CANON_NAN` sets `bit 63 = 1`, even floating-point `NaN` never collides with `VAL_INT` `0`.
- **Checking for inline `int` (`IS_INT`):** `(v >> 48) == 0x7FF8` — one shift and compare.

---

## 11.3 Cache-Friendly Object Layouts, Ropes, and String Interning

Heap objects (`VAL_STRING`, `VAL_LIST`, `VAL_DICT`, `VAL_OBJECT`) begin with a 32-byte `GCObject` header (`src/glowlang.h:74-95`). Four layout optimizations eliminate secondary `malloc` traffic on common workloads:

1. **Inline Small Lists (`LIST_INLINE_CAP = 4`):**
   Allocating a list of $\le 4$ elements (`[x, y]`, `[k, v]` pairs, RGB tuples) places the 4 `Value` slots directly inside the `GCObject` block right after `struct List` (`l->items = (Value *)(l + 1)`). Zero `malloc` calls occur unless the list grows past 4 items.
2. **Inline Small Dicts (`DICT_INLINE_CAP = 4`) & Single-Allocation Instances:**
   A `Dict` stores `keys[0..used)` and `values[0..used)` contiguously in insertion order alongside an open-addressed FNV-1a `int32_t index[]` table. For dicts of $\le 4$ entries, all three arrays sit inline after `struct Dict`. Furthermore, `struct Instance` embeds `struct Dict fields` as its final member, allocating the object and its initial property table (sized to `Class.field_hint`) in **one single bump allocation**.
3. **Strings and Lazy Ropes (`GCString` + `RopeNode`):**
   Each `GCString` caches `(codepoint_count + 1)` in `nchars1` — when `nchars1 - 1 == size`, the string is pure ASCII and character indexing becomes $O(1)$ byte indexing! Concatenating strings whose combined length exceeds `CONCAT_FLAT_MAX` (`256` bytes) allocates a lightweight `RopeNode` in $O(1)$ time. When flattened later (`rope_flatten`), the root `RopeNode` mutates in place into a leaf pointing at the flat `GCString` so it is never flattened twice.
4. **Arena AST & Two-Tier FNV-1a String Interning (`src/arena.c`, `src/glowlang.l`):**
   AST nodes bump-allocate out of 1 MB `ArenaChunk` pages freed in bulk at shutdown. Every interned string is preceded by an 8-byte `InternHeader { uint32_t hash; uint8_t dynamic; uint8_t marked; }` storing its precomputed FNV-1a hash:
   - *Permanent keys* (identifiers, literals) live in the arena (`dynamic = 0`).
   - *Dynamic keys* (runtime JSON and dict keys) come from 64 KB size-segregated pools (`dynamic = 1`) and are marked and swept during major GCs (`intern_sweep`) so dynamic JSON keys never leak memory! Because keys are interned, `Dict` lookup compares two `char*` pointers (`==`) with zero `strcmp` calls.

---

## 11.4 Register Bytecode and Zero-C-Recursion Dispatch

Unlike stack VMs (CPython, JVM) that push and pop operands on every sub-expression, GlowLang compiles ASTs to a **3-address register instruction set** with 129 opcodes (`struct Instruction` in `src/glowlang.h:540-559`).

### Function Register Layout

Each compiled `Bytecode` chunk partitions its virtual registers `R0 .. R(local_count - 1)` into three contiguous bands:

```
┌─────────────────────────┬──────────────────────────┬───────────────────────────────┐
│  0 .. preserved_locals  │  preserved .. reg_floor  │  reg_floor .. local_count - 1 │
│  (`self` + parameters)  │  (hoisted local vars)    │  (expr temps & call windows)  │
└─────────────────────────┴──────────────────────────┴───────────────────────────────┘
```

You can inspect the exact instructions emitted for any script using `glowlang --dump-bc`:

```glow
let tmp = fs.join(os.temp_dir(), f"bc_demo_{os.pid()}.glow")
try:
    fs.write(tmp, """
func square_plus_one(x):
    return x * x + 1
end
show square_plus_one(6)
""")
    let r = process.run([process.executable, "--dump-bc", tmp], {"timeout": 10.0})
    show "Has Function header:", r["stdout"].contains("Function: square_plus_one")
    show "Program output 37:  ", r["stdout"].trim().ends_with("37")
finally:
    when fs.exists(tmp):
        fs.remove(tmp)
    end
end
```

### Zero-C-Recursion `VMFrame` Stack and Inline Caches (`src/vm.c`)

- **Fixed 8 MB `vm_stack`:** Each OS thread allocates a fixed, non-moving `vm_stack` of `1,048,576` `Value` slots (`8 MB`, configurable via `GLOW_VM_STACK`). Because it never `realloc`s, native JIT frames can hold raw `Value *R` pointers into `vm_stack` safely across nested calls.
- **Flat `VMFrame` pool (`65,536` frames):** Interpreter-to-interpreter calls (`DO_CALL`) never recurse on the C call stack. Instead, they record `(caller_bc, caller_pc, caller_base, dest_reg)` in `frame_pool[call_depth++]` and slide `base_reg` directly onto the caller's outgoing argument window! Deep recursion up to ~65,500 frames uses virtually zero native C stack space.
- **Computed-Goto Dispatch, Quickening, and 4-Slot Inline Caches:**
  Under GCC and Clang, `run_bytecode` dispatches via a jump table (`goto *dt[pc->op]`). Generic arithmetic and comparison instructions (`OP_ADD`, `OP_LT`, `OP_EQ`) **quicken in place** to `OP_ADD_INT`, `OP_LT_INT`, `OP_EQ_INT` on seeing inline 48-bit ints (and de-quicken automatically if types change). Each `Instruction` also carries `CacheEntry cache[4]` to cache `Instance` property slot offsets (`OP_GET_PROPERTY` / `OP_SET_PROPERTY`) and class method lookups (`OP_CALL_METHOD`).

---

## 11.5 The Eight Bytecode Optimization Passes (`src/opt.c`)

Before a `Bytecode` body ever executes, `optimize_bytecode(Bytecode *bc)` runs eight linear/dataflow passes over it:

1. **Pass 1 — Basic-Block Boundary Discovery:** Marks every place control can arrive from elsewhere (the target of a jump, a `for each` exit, `stop` or `skip`, and every catch block) so subsequent passes never propagate block-local facts illegally across control-flow merges.
2. **Pass 2 — Multi-Pass Type Inference, Specialization & Constant Folding:** Runs 3 forward iterations tracking register types (`Int`, `Float`, `String`, `Bool`) and known `VAL_INT` constants. Rewrites generic `OP_ADD`/`SUB`/`MUL`/`LT`/`GT`/`LTE`/`GTE`/`EQ` to `*_INT` when operands are provably integers, and folds constant integer arithmetic (`24 * 60 * 60`) directly into `OP_CONST_INT`.
3. **Pass 3 — Scalar Replacement:** Eliminates small non-escaping list literals (`<= 4` items) inside a basic block when indexed only by constants, mapping their slots straight to virtual registers.
4. **Pass 4 — Loop Auto-Vectorization (`OP_SIMD_ADD`):** Recognizes counted elementwise addition loops (`res[i] = a[i] + b[i]`) and collapses the loop into `OP_SIMD_ADD`, executed by CPUID-gated AVX2 (`_mm256_add_pd` / `_mm256_add_epi64`).
5. **Pass 4.5 — Call Devirtualization:** Rewrites `OP_LOAD_VAR` + `OP_CALL_VALUE` into a direct `OP_CALL` whenever the target function name is never reassigned.
6. **Pass 5 — Tail-Call Optimization & Self-Call Fast Path:** Rewrites `OP_CALL` followed by `OP_RETURN` (outside `try` blocks and without `...rest`) into `OP_TAIL_CALL` (reusing the current frame in $O(1)$ stack space!), and rewrites non-tail self-recursion into `OP_CALL_SELF_FAST`.
7. **Pass 6 — Method Superinstruction (`OP_CALL_METHOD`):** Fuses `OP_GET_PROPERTY` + `OP_CALL_VALUE` (`obj.method(x)`) into a single `OP_CALL_METHOD` opcode so calling a method never allocates a temporary `BoundMethod` object on the heap!
8. **Pass 7 — Peephole Copy Propagation:** Eliminates redundant `OP_MOVE` instructions feeding binary operators when the temporary register has no other readers.

---

## 11.6 The Non-Moving Bitmap Generational Garbage Collector (`src/gc.c`)

Moving/compacting garbage collectors complicate C extensions, FFI pointers, and JIT stack frames because every heap address can change at any allocation. GlowLang instead uses a **non-moving, sticky-mark generational mark-sweep collector** with bitmap sweeping (`src/gc.c`).

### 1 MB Block Pages and Three 2,048-Word Bitmaps

Objects smaller than ~256 KB bump-allocate in 8-byte granules (`GC_GRANULE = 8`) from **1 MB `GCBlock` pages** (`mmap`ped on Linux/macOS so freed arenas return to the OS). Each 1 MB block maintains three `uint64_t[2048]` bitmaps (131,072 bits = 1 bit per 8-byte granule):

- **`starts`** — bit set at the first granule of every live object (enables $O(1)$ bit-scan interior-pointer resolution during conservative C stack scanning!).
- **`marks`** — bit set on reachable objects (sticky across minor collections for tenured old objects).
- **`finals`** — bit set **only** on objects owning external `malloc`/OS resources (`BigInt`? No — `GCString` and `BigInt` are pure inline block bytes! Only grown `List`/`Dict` buffers, `Closure` arrays, `SQLiteHandle`, etc. set `finals`).

**Why this sweeps so fast:** During `gc_sweep_blocks`, the collector computes `uint64_t dead = b->starts[w] & ~b->marks[w]` 64 granules (512 bytes) at a time. Dead objects whose `finals` bit is `0` are **never even read from RAM** — clearing `b->starts[w]` frees all of them in a single bitwise instruction without touching cold cache lines!

### Sticky-Mark Generational Collection and `List.dirty_from`

1. **Two-survival tenuring (`age` `0 -> 1 -> old`):**
   New objects start with `generation = 0, age = 0`. Surviving one minor GC sets `age = 1` (recorded in `gc_aged` so its mark bit is cleared after sweep, giving temporary scratch objects one more chance to die young). Surviving a **second** minor GC promotes the object to `generation = 1` (`old`), leaving its mark bit **permanently set** in `b->marks`!
2. **Write barriers (`gc_remset` and `List.dirty_from`):**
   When an old object (`generation == 1`) is mutated (`gc_write_barrier`), it is added to the object remembered set `gc_remset`. For large old `List`s, `gc_write_barrier_list(list, index)` records the **lowest modified index `dirty_from`**, so a minor GC appending to a 1-million-element old list scans **only the newly appended tail** `items[dirty_from .. size - 1]` instead of all 1 million elements!
3. **Thresholds:**
   Minor GC runs every **32 MB** of new allocations (`GC_MIN_THRESHOLD = 32 MB`). A full major GC runs only when total live block footprint exceeds `gc_major_threshold` ($\max(2 \times \text{old\_bytes},\; 1.5 \times \text{footprint},\; 32\text{ MB})$), sweeping old objects and dynamic interned dict keys (`intern_sweep`).

```glow
let before = os.gc_info()
let temp_lists = [[i, i + 1] for i in range(1000)]
let after = os.gc_info()

show "Threshold >= 32MB or stress:", after["threshold"] > 0
show "Allocated bytes tracked:    ", after["allocated"] >= 0, len(temp_lists)
```

---

## 11.7 Summary

- Every GlowLang value fits in 64 bits via NaN-boxing (`0x7FF8` 48-bit ints, raw IEEE-754 floats, 48-bit heap pointers).
- Inline 4-slot lists/dicts, single-allocation instances, lazy string ropes, and pre-hashed interned dict keys keep heap churn low.
- The register VM avoids C stack recursion via `VMFrame` windowing, optimizes bytecode in 8 passes, and reclaims memory with 1 MB bitmap-swept sticky-mark generational blocks.
