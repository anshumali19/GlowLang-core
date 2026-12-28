# Embedding GlowLang in C and C++

GlowLang can be linked as a static library (`libglowlang`) so a C or C++ program
can run `.glow` scripts, exchange values, and expose native C functions to
GlowLang code.

The public header is [`src/glowlang_embed.h`](../src/glowlang_embed.h). It
depends only on `<stddef.h>` and `<stdint.h>`.

## Building the static library

On Linux and macOS:

```bash
make lib          # writes bin/libglowlang.a
make test-embed   # builds and runs tests/embed/embed_test.c
```

With CMake (Linux, macOS, Windows):

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target glowlang_embed
```

When linking your host program against `libglowlang`, link the same system
libraries as `glowlang` itself:
- Linux: `-lm -lpthread -lssl -lcrypto -lsqlite3 -ldl` (the library holds zlib)
- macOS: `-lm -lpthread -lsqlite3 -lz -framework CoreServices`, with the
  `bin/libglowlang.a` the full build (`cmake --build build`) makes, which
  holds OpenSSL
- Windows (MSVC / `clang-cl` with static vcpkg OpenSSL, SQLite and zlib):
  `libssl.lib libcrypto.lib sqlite3.lib libzs.lib ws2_32.lib crypt32.lib advapi32.lib user32.lib shell32.lib dbghelp.lib`
  (older vcpkg versions call `libzs.lib` `zs.lib` or `zlib.lib`)

## Example

```c
#include <stdio.h>
#include "glowlang_embed.h"

static GlowValue host_add_tax(int argc, const GlowValue *argv) {
    if (argc < 1) return glow_embed_raise("add_tax expects 1 number");
    return glow_val_double(glow_to_double(argv[0]) * 1.18);
}

int main(void) {
    glow_embed_init();
    glow_embed_register_fn("add_tax", host_add_tax);

    GlowValue total = glow_val_none();
    const char *code =
        "func invoice(unit_price, qty):\n"
        "    return add_tax(unit_price * qty)\n"
        "end\n"
        "invoice(250, 4)";

    if (glow_embed_eval(code, "invoice.glow", &total) != 0) {
        fprintf(stderr, "error: %s\n", glow_embed_last_error());
        glow_embed_cleanup();
        return 1;
    }
    printf("total = %.2f\n", glow_to_double(total));

    GlowValue fn = glow_embed_get_global("invoice");
    GlowValue args[2] = { glow_val_int(100), glow_val_int(3) };
    if (glow_embed_call(fn, 2, args, &total) == 0) {
        printf("second total = %.2f\n", glow_to_double(total));
    }

    glow_embed_cleanup();
    return 0;
}
```

## C bodies for typed functions

A function whose parameters and return value are all declared `int`,
`float` or `bool` can get a body written in C. Set it before the code that
defines the function is evaluated:

```c
/* fib(n: int) -> int; returning non-zero hands the call to the GlowLang body */
static int c_fib(const GlowCValue *args, GlowCValue *ret) {
    int64_t a = 0, b = 1;
    if (args[0].i < 0 || args[0].i > 92) return 1;   /* past int64: let GlowLang do it */
    for (int64_t i = 0; i < args[0].i; i++) { int64_t t = a + b; a = b; b = t; }
    ret->i = a;
    return 0;
}

glow_embed_set_c_body("fib", c_fib);
glow_embed_eval("func fib(n: int) -> int:\n"
                "    when n < 2:\n        return n\n    end\n"
                "    return fib(n - 1) + fib(n - 2)\n"
                "end\n"
                "show fib(90)\n", "<fib>", NULL);
```

Arguments arrive unboxed by their declared type (`.i`, `.f`, `.b`), and an
int passes for a float. Every call goes to the C body first, from GlowLang
code, from the JIT and from `glow_embed_call`. When an argument has another
type, or a default must be filled in, or the C body returns non-zero, the
GlowLang body runs instead, with its usual checks and errors. So a C body
must return non-zero only before it has done anything the GlowLang body
would do again. An int result too large for a small int becomes a big
integer. A top-level function with a rest parameter, more than 15
parameters, a `yield`, or a parameter or return value of another type keeps
only its GlowLang body.

## Rules and limits

- **One runtime per process.** GlowLang stores its globals, function table and
  garbage-collected heap in process state; call `glow_embed_init()` once on the
  host thread before any other `glow_*` call, and `glow_embed_cleanup()` when
  done.
- **Strings from `glow_to_cstring`.** The returned `const char *` points into
  the GlowLang heap (flattening a rope if needed). Copy it if you need to keep
  it across subsequent `glow_embed_eval` or `glow_embed_call` invocations that
  may trigger garbage collection.
- **Errors.** `glow_embed_eval`, `glow_embed_eval_file` and `glow_embed_call`
  return `0` on success and non-zero on syntax or runtime errors, storing the
  error text for `glow_embed_last_error()`. Inside a `GlowHostFn`, return
  `glow_embed_raise("message")` to throw a catchable GlowLang exception.
