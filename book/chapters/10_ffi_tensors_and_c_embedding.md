# Chapter 10: Native FFI, SIMD Tensors, Bridges, and Embedding in C

GlowLang connects to native machine code and external ecosystems in four ways: calling C shared libraries directly from `.glow` scripts via `ffi`, crunching numerical arrays with SIMD-accelerated `tensor` kernels and `glownum`/`glowframe`, driving Python 3 or Node.js packages over `lib/bridge.glow`, and embedding the GlowLang VM as a static library inside a C or C++ application (`src/glowlang_embed.h`).

---

## 10.1 Calling C Libraries with `ffi` (`src/ffi.c`)

GlowLang's Foreign Function Interface is implemented directly in assembly/ABI shims inside `src/ffi.c` for 64-bit System V x86-64 (Linux/macOS), Windows x64, and 64-bit ARM64 (Linux and Apple Silicon) — with **zero dependency on `libffi`**.

### Portable Library Names and Binding Functions

Shared libraries have platform-specific filenames (`ucrtbase.dll` on Windows, `libSystem.B.dylib` on macOS, `libc.so.6` / `libm.so.6` on Linux). Use `ffi.libc()`, `ffi.libm()`, and `ffi.lib_name("sqlite3")` (`"sqlite3.dll"` / `"libsqlite3.dylib"` / `"libsqlite3.so"`) so your FFI bindings stay cross-platform:

```glow
let libm = ffi.open(ffi.libm())

let c_cos = libm.function("cos", ["double"], "double")
let c_hypot = libm.function("hypot", ["double", "double"], "double")

show round(c_cos(0.0), 4), round(c_hypot(3.0, 4.0), 4)
```

`lib.function(symbol_name, arg_types, return_type, opts = none)` accepts up to **16 arguments** (and up to 8 floating-point arguments on System V / ARM64). Passing `{"release_gil": true}` as the fourth argument drops the Global Interpreter Lock around the C call so blocking C functions can run concurrently across `spawn` threads.

### Supported FFI Type Descriptors

| Type Descriptor(s) | C Equivalent & Marshaling |
|---|---|
| `"void"` | Valid as return type only (returns `none`) |
| `"bool"` | C `_Bool` (`true` / `false`) |
| `"int8"` / `"char"`, `"uint8"` / `"uchar"` | Signed / unsigned 8-bit integer |
| `"int16"` / `"short"`, `"uint16"` / `"ushort"` | Signed / unsigned 16-bit integer |
| `"int32"` / `"int"`, `"uint32"` / `"uint"` | Signed / unsigned 32-bit integer |
| `"int64"` / `"longlong"`, `"uint64"` / `"ulonglong"` | Signed / unsigned 64-bit integer |
| `"long"`, `"ulong"` | Platform `long` (**32-bit on Windows LLP64**, **64-bit on Unix LP64**!) |
| `"size_t"` / `"uintptr"`, `"ssize_t"` / `"intptr"` | Pointer-width integer |
| `"float"`, `"double"` | 32-bit `float` / 64-bit `double` |
| `"string"` | As argument: passes `const char*` UTF-8 bytes (`0` if `none`). As return: copies NUL-terminated UTF-8 string (or `none` if `NULL`). |
| `"pointer"` | Raw integer memory address (`ffi.null` or `none` passes `0`) |

> **Known FFI boundaries:** Structs passed by value, C variadic functions (`printf`), and C-to-GlowLang function-pointer callbacks are intentionally rejected with clear errors. Pass structs and output buffers by `"pointer"` using `ffi.alloc`, `ffi.store`, and `ffi.load`.

### Raw Memory Buffers (`alloc`, `store`, `load`, `free`)

When a C API writes into a caller-supplied struct or array pointer, allocate zero-initialized memory with `ffi.alloc(bytes)` and release it in a `finally:` block with `ffi.free(ptr)`:

```glow
let elem_size = ffi.sizeof("double")
let buf = ffi.alloc(elem_size * 4)

try:
    every i from 0 to 3:
        ffi.store(buf, "double", (i + 1) * 2.5, i * elem_size)
    end

    let read_back = [ffi.load(buf, "double", i * elem_size) for i in range(4)]
    show "FFI buffer:", read_back
finally:
    ffi.free(buf)
end
```

Immediately after any FFI call, `ffi.errno()` returns the thread-local C `errno` captured before the runtime makes any other system calls, and `ffi.last_error()` returns `GetLastError()` on Windows (`errno` on Unix).

---

## 10.2 SIMD Tensors, `glownum`, `glowframe`, and `glowgrad`

A tensor stores doubles in a contiguous array. A reshape changes how
you view those elements. In this example the product has two rows and
two columns. Its diagonal entries are at flat offsets 0 and 3.

```glow
let a = tensor.zeros(6)
let b = tensor.ones(6)
every i from 0 to 5:
    tensor.set(a, i, i + 1)
end

# Zero-copy 2x3 and 3x2 views + matrix multiply:
let m1 = tensor.reshape(a, [2, 3])
let m2 = tensor.reshape(b, [3, 2])
show "m1 shape:", m1.shape
show "Dot product:", tensor.dot(a, b)

let prod = tensor.matmul(m1, 2, 3, m2, 3, 2)
show "Matmul [0,0] and [1,1]:", tensor.get(prod, 0), tensor.get(prod, 3)   # 6 15
```

On top of `tensor`, GlowLang's standard library includes four pure-GlowLang numerical and data-science modules:

- **`lib/glownum.glow` (`gnum`)** — NumPy-style N-dimensional linear algebra (`eye`, `linspace`, `solve`, `inv`, `det`, `lstsq`, `eigh`, `cholesky`, `cov`, seeded `RandomState`).
- **`lib/glowframe.glow` (`DataFrame`)** — Immutable columnar data tables with CSV I/O, `select`, `filter`, `with_column`, `group_by`, `merge`, `describe`, and correlation matrices.
- **`lib/glowgrad.glow` (`Var`, `Sequential`, `AdamOptimizer`)** — Reverse-mode automatic differentiation and neural network layers.
- **`lib/glowlearn.glow`** — Classical ML estimators (`LinearRegression`, `Ridge`, `LogisticRegression`, `RandomForestClassifier`, `KMeans`, `PCA`, `KFold`).

```glow
use "lib/glowframe.glow"

let df = parse_csv("region,sales,units\nNorth,1200,10\nSouth,800,8\nNorth,1800,15\n")
let north = df.filter(lambda(row): row["region"] == "North")
show "North rows:", north.count_rows(), "Total sales:", north.sum("sales")
```

---

## 10.3 Calling Python and Node.js (`lib/bridge.glow`)

When a project needs a specialized external library (for instance `scipy`, `matplotlib`, or a Node.js SDK) without rewriting the rest of your service, `lib/bridge.glow` spawns a persistent Python 3 or Node.js co-process and proxies module imports, attribute reads, method calls, and object handles (`ForeignRef`) over a framing protocol:

```glow
# book: check-only
import "bridge"

let py = bridge.python()
try:
    let math_mod = py.load("math")
    show "Python math.erf(1.0):", math_mod.call("erf", [1.0])
finally:
    py.close()
end
```

---

### Typed buffers and shared slices

A buffer stores numbers of one type. Choose `float32`, `float16`, `int32`,
`int8` or `uint8`. A slice takes an offset and a count. It shares storage
with the original. Use `to_list()` when you need an independent copy.

```glow
let samples = buffer.from_list([8, 13, 21], "uint8")
let saved = samples.to_list()
let tail = samples.slice(1, 2)
tail[0] = 34
show samples.to_list()   # [8, 34, 21]
show saved               # [8, 13, 21]
```

The annotation `buffer[uint8]` checks the element type at a function call.
See the [language reference](../../docs/language_reference.md) for
`build --c` support and file-backed buffers.

---

## 10.4 Embedding GlowLang in C and C++ (`src/glowlang_embed.h`)

To script a C or C++ game engine, desktop app, or network daemon with GlowLang, build the static embedding library:

- **Linux / macOS:** `make lib` (produces `bin/libglowlang.a`)
- **Windows / CMake:** build target `glowlang_embed`

Include `src/glowlang_embed.h` in your host program. Every GlowLang value crosses the boundary as `typedef uint64_t GlowValue;` (the exact NaN-boxed 64-bit word).

### Host Lifecycle and C API Example

```c
#include "glowlang_embed.h"
#include <stdio.h>

/* Host C callback exposed to GlowLang scripts: */
static GlowValue host_clamp(int argc, const GlowValue *argv) {
    if (argc < 3 || !glow_is_int(argv[0]) || !glow_is_int(argv[1]) || !glow_is_int(argv[2])) {
        return glow_embed_raise("host_clamp(x, lo, hi) expects 3 integers");
    }
    int64_t x = glow_to_int(argv[0]);
    int64_t lo = glow_to_int(argv[1]);
    int64_t hi = glow_to_int(argv[2]);
    return glow_val_int(x < lo ? lo : (x > hi ? hi : x));
}

int main(void) {
    glow_embed_init();

    glow_embed_register_fn("host_clamp", host_clamp);
    glow_embed_set_global("APP_ENV", glow_val_string("embedded"));

    GlowValue result = glow_val_none();
    const char *script =
        "func score(raw):\n"
        "    return host_clamp(raw * 10, 0, 100)\n"
        "end\n"
        "score(7)\n";

    if (glow_embed_eval(script, "plugin.glow", &result) != 0) {
        fprintf(stderr, "Plugin error: %s\n", glow_embed_last_error());
        glow_embed_cleanup();
        return 1;
    }

    printf("Trailing expression result: %lld\n", (long long)glow_to_int(result));

    /* Look up and call a GlowLang function repeatedly from C: */
    GlowValue fn = glow_embed_get_global("score");
    GlowValue arg = glow_val_int(15);
    GlowValue call_out = glow_val_none();
    if (glow_embed_call(fn, 1, &arg, &call_out) == 0) {
        printf("score(15) = %lld\n", (long long)glow_to_int(call_out));
    }

    glow_embed_cleanup();
    return 0;
}
```

### Three Embedding Rules to Keep in Mind

1. **Single runtime per process:** Call `glow_embed_init()` once on the host thread before any other `glow_*` call, and `glow_embed_cleanup()` at shutdown.
2. **Quiet host `stderr`:** Embedded mode sets `glow_quiet_errors = 1` automatically so syntax and runtime errors inside scripts do **not** spam the host application's `stderr`; inspect failures cleanly via `glow_embed_last_error()`.
3. **`glow_to_cstring` lifetime:** `const char *glow_to_cstring(GlowValue v, size_t *len_out)` flattens rope strings if needed and returns a pointer directly into GC-managed memory. Copy the bytes (`strdup` / `memcpy`) if you need to hold them across subsequent `glow_embed_eval`, `glow_embed_call`, or `glow_val_*` allocations that might trigger a garbage collection!

---

## 10.5 Summary

- `ffi` binds native C shared libraries on x86-64 (Linux, macOS, Windows) and ARM64 without `libffi`, supporting 21 scalar/pointer/string descriptors, `release_gil`, and explicit `ffi.alloc`/`store`/`load`/`free` buffers.
- `tensor` executes SIMD-accelerated vector and matrix operations on unboxed `float64` arrays, backing `glownum`, `glowframe`, `glowgrad`, and `glowlearn`.
- `src/glowlang_embed.h` (`libglowlang.a` / `glowlang_embed`) embeds the full compiler, optimizer, JIT, and GC inside C or C++ hosts in a couple dozen lines of code.
