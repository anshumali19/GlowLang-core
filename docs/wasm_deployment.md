# GlowLang in WebAssembly

> **Experimental.** CI does not build the WebAssembly target. It was last
> checked by hand on 2026-12-06 by running the test suite against it under
> Node (see [What works](#what-works)).

`make wasm` compiles the GlowLang interpreter, its C built-ins and the
standard library in `lib/` to WebAssembly with Emscripten. The result runs
GlowLang programs in a browser or in Node, with no server.

## Building

You need [Emscripten](https://emscripten.org/docs/getting_started/downloads.html)
on `PATH`, plus `git`, `flex` and `bison`:

```bash
source ~/emsdk/emsdk_env.sh
make wasm
```

The first build also runs `scripts/build-wasm-openssl.sh`, which clones
OpenSSL 3.5.9 into `build/wasm-openssl/` and builds it for WebAssembly (a few
minutes). SQLite comes from Emscripten's own port. The output is:

| File | What it is |
|---|---|
| `bin/glowlang.js` | Loader. Defines `GlowLang()`, which returns a promise of a runtime instance. |
| `bin/glowlang.wasm` | The runtime, about 5 MB, with `lib/` embedded at `/lib`. |

## Running a program

An instance runs the same command line as the native `glowlang` binary
(`run`, `check`, `profile`, `--dump-bc`). Files live in an in-memory file
system, `FS`. `callMain` exits the runtime when the program ends, so make a
new instance for each program; the browser keeps the compiled module, so this
is quick.

```html
<script src="glowlang.js"></script>
<script>
async function runGlow(source) {
  let out = '', err = '';
  const glow = await GlowLang({
    print: line => out += line + '\n',
    printErr: line => err += line + '\n',
  });
  glow.FS.writeFile('/main.glow', source);
  let code;
  try { code = glow.callMain(['run', '/main.glow']); }
  catch (e) { code = e.status ?? 1; }   // a program that calls os.exit throws ExitStatus
  return { code, out, err };
}
runGlow('show "hello from wasm"').then(r => console.log(r.out));
</script>
```

In Node, `const GlowLang = require('./bin/glowlang.js')` works the same way.

A program that never ends blocks the thread it runs on. In a page, run it in
a Web Worker and call `worker.terminate()` after a time limit.

## What works

On 2026-12-06, the test suite was run against this build under Node: 242
of 301 tests passed. Of the 59 that failed, 58 need threads (21), child processes (25),
sockets (10) or the FFI (2). The last, `test_profiler`, compares timings: under
WebAssembly slightly more than 1% of the time fell outside any function, which
adds a line the expected output does not have.

Works: the language, the modules in `lib/`, `json`, `re`, `math`,
`datetime`, `crypto` (OpenSSL), `sqlite` (`:memory:` and files in `FS`), and
`fs` on the in-memory file system. `input()` returns `none`, because there is
no standard input.

Does not work:

- **Threads**: `spawn`, `parallel` and anything else that starts a thread
  raise "could not start thread".
- **Child processes**: `process.run` and `process.start` raise "fork:
  Function not implemented".
- **Network**: HTTP clients and servers, `net`, WebSockets and PostgreSQL
  need sockets.
- **FFI**: the `ffi` module is left out (no `dlopen`, and it needs 64-bit
  pointers).
- **JIT**: the WebAssembly build is interpreter only.

The `formatter` module checks its output with `process.run`, so
`formatter.format_checked` fails; `formatter.format` works.
