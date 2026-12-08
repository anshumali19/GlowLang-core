# GlowLang 1.16.0

## New

- **Declared types.** A parameter, a return value and a variable can be
  given a type, either `n: int` and `-> int` or `n as int` and `gives int`.
  The value is checked on every call, return and assignment, in the
  interpreter and in compiled code alike
  ([language reference](language_reference.md#declared-types)).

  ```glow
  func fib(n: int) -> int:
      when n < 2:
          return n
      end
      return fib(n - 1) + fib(n - 2)
  end

  let count: int = 0
  count += 1
  fib("5")      # fib: n must be int, not string
  ```

- **`glowlang build --c`** makes the same one-file executable as
  `glowlang package`, with the program's typed int, float and bool
  functions compiled to C. It lists which functions went to C and why the
  others did not. When the C code cannot go on (an int past 64 bits, a
  division by zero, very deep recursion) the GlowLang body runs the call,
  so the program prints what `glowlang run` prints. It works on Linux and
  Windows; the downloads for both now include the runtime library and
  `glowlang_embed.h` it links with
  ([language reference](language_reference.md#compiling-typed-functions-to-c)).
  macOS has not been tried, and the Microsoft Store install does not
  include the library.
- **C bodies for embedding hosts.** `glow_embed_set_c_body(name, fn)` gives
  a typed top-level function a body written in C
  ([embedding guide](embedding_guide.md)).
- **Module permissions.** `use "report.glow" with ["read:data/",
  "net:api.example.com"]` limits what a module, and what it imports, can
  reach: files, hosts, environment variables, listening, running programs
  and FFI ([module permissions](module_permissions.md)).
- **`threads.lock()`**, a lock type with `acquire(ms)`, `release()`,
  `wait(ms)`, `notify()`, `notify_all()` and `locked()`. `lib/sync.glow`
  and `lib/async.glow` now wait on locks instead of polling with sleeps.
- **`parallel.map` and `Pool` run workers as threads,** each with its own
  interpreter, heap and GIL, so they run at the same time as the program
  without starting a process per worker. Floats stay floats on the way.
- **`fs.watch` and `fs.changes`** report file changes from the system
  (inotify, FSEvents, ReadDirectoryChangesW). `glowlang watch` uses them
  and sleeps until a file changes instead of looking twice a second.
- **`http.port(server)`** returns the port a listener is bound to, so
  `http.listen(0)` can pick a free one. GlowWeb's `Server` has `bind()`.
- **The playground runs in the browser.** `make wasm` builds a
  WebAssembly runtime, and the Playground Studio has a static build that
  runs programs in the visitor's browser, with a guided tour and a phone
  layout.
- **gdu** searches the registry's index, checks the version asked for,
  verifies every download against `Glow.lock`, and no longer passes
  package names through a shell.
- **`GLOW_GC_STATS=1`** also prints the longest minor and full GC pause.
- **The book "Programming in GlowLang"** is in `book/`, with a reader
  written in GlowLang; all of its 92 code listings are tested.

## Faster

- `json.stringify` of a million integers: 38-40 ms to 17-19 ms (one
  integer-to-text function for every place that prints integers).
- A one-item `pool.map`: about 1.2 ms to about 75 microseconds.
- Printing floats no longer tries every precision; the output is the same
  for 24 million doubles tested.
- `process.wait` and `process.run` with a timeout sleep until the child
  exits instead of waking every 20 ms.

## Fixed

- Wrong results after a `for each` loop and in `catch` blocks, from the
  optimizer.
- `skip` did nothing in a loop at the start of a function.
- `self` in a plain function returned the instance of the last method
  call.
- A string built by 300,000 appends crashed when read; joining a string to
  itself past the size limit now raises instead of aborting.
- Programs with more than 1024 functions crashed while compiling.
- Defining a function again in the REPL while a thread ran it, or typing
  two long loops into the REPL, could crash it.
- Programs with about 1000 files and sockets open overflowed `select()`;
  sockets are waited on with `poll()`.
- A failed `listen` leaked its socket, and on Windows a second server could
  take a port that was in use.
- Timed waits used the date clock, so changing the date stretched or ended
  them; they now use a monotonic clock.
- `process.wait` and `process.kill` in two threads could both reap the
  child.
- `os.verify_gc()` aborted in programs that used sets or generators.
- `format()` cut long strings and big integers to about 1,200 characters
  without an error; postgres error messages were cut short too.
- An unexpected character in a program, such as `;` at the end of a line,
  now gives a syntax error with its line instead of being printed and
  skipped.
- `redis.connect` now supports IPv6 and has a connect timeout.
- The builds on Linux, macOS and Windows print no compiler warnings; the
  Windows build no longer links the Debug SQLite library.

## Removed

- The loop vectorize pass and `OP_SIMD_ADD`, which never ran.
- The hand-typed benchmark report; every speed figure now comes from
  `benchmarks/run-benchmarks.sh`, which also times Node.js.
