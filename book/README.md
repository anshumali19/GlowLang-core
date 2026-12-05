# Programming in GlowLang

**From First Script to Production Systems — and Inside the Register VM**

*Covers GlowLang 1.15.0*

---

## Preface

GlowLang is a dynamically typed programming language implemented in C. It compiles source files to register bytecode, optimizes that bytecode in eight passes, executes it on a threaded-dispatch virtual machine, compiles hot functions and loops to native x86-64 and ARM64 machine code, and reclaims memory with a non-moving generational garbage collector. SQLite, an HTTP/TLS client and server, a PostgreSQL wire client, RFC 6455 WebSockets, OpenSSL and BLAKE3 cryptography, regular expressions, SIMD-accelerated tensors, a C foreign-function interface, and a single-file binary packager are built into the `glowlang` executable itself.

This book explains the language and its runtime as they actually exist in the source tree. Every operator precedence rule, scoping rule, numeric promotion boundary, method signature, and virtual-machine constant in these pages comes directly from the lexer, parser, compiler, standard library, and runtime. Every runnable `glow` listing in every chapter is extracted and executed automatically by `tests/test_book.glow`.

### Who This Book Is For

- **Working programmers** coming from Python, JavaScript, Go, Lua, Ruby, or C who want an accurate account of GlowLang's syntax, data model, scoping rules, and standard library without trial and error.
- **Application and tool builders** writing command-line utilities, single-file executables (`glowlang package`), SQLite or PostgreSQL services, HTTP APIs, WebSocket servers, or C host integrations.
- **Systems engineers** curious about how NaN-boxing, register allocation, inline caches, sticky-mark generational garbage collection, and multi-platform JIT compilation fit together in a compact C runtime.

### How to Read and Run This Book

You can read the Markdown chapters directly in [`book/chapters/`](chapters/), or start the interactive GlowLang Book Reader:

```bash
glowlang run book/book_app.glow
```

Then open `http://127.0.0.1:8092`. The web reader renders every chapter with a table of contents, full-text search, dark/sepia/light reading modes, and a **Run** button on runnable listings that executes the code on your local GlowLang VM.

To compile the entire book into a single standalone, print-formatted HTML volume (ready to print or save to PDF from any browser):

```bash
glowlang run book/book_app.glow --build build/Programming_in_GlowLang.html
```

### Code Listing Conventions

Every fenced `glow` code block in this book is checked by the test suite:

- Unmarked `glow` blocks are executed from top to bottom with `glowlang run` and must exit with code `0`.
- Blocks beginning with `# book: check-only` (such as long-running HTTP servers or PostgreSQL examples that need an external server) are compiled and optimized with `glowlang check`.
- Blocks beginning with `# book: check-fail` or `# book: run-fail` intentionally demonstrate a compile-time syntax error or a runtime error, and the test suite verifies that they fail as described.

---

## Contents

### Part I — The Core Language

1. **[A Tour of GlowLang](chapters/01_tour_of_glowlang.md)**
   Running files and the REPL · `end`-delimited blocks · natural keywords and classic aliases · variables, collections, functions, blueprints, SQLite, concurrency, and single-file packaging in one tour.
2. **[Lexical Structure, Types, Operators, and Control Flow](chapters/02_values_types_and_control_flow.md)**
   UTF-8 and comments · keywords vs. contextual keywords · the three-stage numeric tower (48-bit inline ints, exact doubles, `BigInt`) · string literals, raw `"""..."""` rules, and f-string format specifiers · truthiness vs. `bool()` · operator precedence and the `not` precedence rule · assignments, unpacking, `when`/`eif`/`otherwise`, `while`, `until`, `repeat`, and `for`/`every` loops.
3. **[Functions, Scoping, Closures, Decorators, and Generators](chapters/03_functions_closures_and_generators.md)**
   Function definitions (`func`, `action`, `can`) · parameter defaults, `...rest`, `**opts`, spreads, and keyword arguments · single-line vs. block `lambda` expressions · function-level local hoisting · global mutation rules · closure value capture semantics · `@decorator` evaluation order · lazy `yield` and `yield from` coroutines.
4. **[Collections, Blueprints, Traits, Enums, and Pattern Matching](chapters/04_collections_blueprints_and_matching.md)**
   Lists, slices, slice assignment, and functional methods · insertion-ordered dicts and interned keys · sets and set algebra · list, dict, and set comprehensions · classes (`blueprint` / `class`), inline instance layout, `extends`, `super`, and `to_string()` · traits (`trait` and `use`) · `enum` types · `match` / `case` destructuring, capture rules, and guards · optional chaining (`?.`, `?.[`) and `??`.
5. **[Errors, Context Managers, Modules, and Testing](chapters/05_errors_contexts_and_testing.md)**
   Runtime errors and stack traces · `try`, `catch`, `finally`, and `throw` · the `with` statement and the `enter()` / `exit(error)` / `close()` protocol · how `import` and `use` locate and execute modules · `gdu` (`Glow.deps` and `Glow.lock`) · writing and running test suites with `glowlang test` and `lib/testing.glow`.

### Part II — Building Real Software

6. **[Files, Regular Expressions, Subprocesses, and CLI Binaries](chapters/06_files_processes_and_cli_binaries.md)**
   Path handling, directory walks, and globs (`fs`) · environment, streams, and clocks (`os`) · linear-time regular expressions (`re`) · structured formats (`json`, `csv`, `toml`, `yaml`, `dotenv`) · argument parsing and terminal tables (`cli`) · safe child processes and pipes (`process`) · building standalone executables with `glowlang package`.
7. **[SQLite, PostgreSQL, ORM, and Data Integrity](chapters/07_sqlite_postgres_and_persistence.md)**
   Embedded SQLite (`sqlite`), parameterized queries, transactions, and streaming `step_query` · the native PostgreSQL v3 wire client (`pg` and `lib/postgres.glow`), TLS modes, SCRAM-SHA-256, and savepoints · schema definitions, query builders, and migrations (`lib/orm.glow`).
8. **[Web Applications, WebSockets, Authentication, and Security](chapters/08_web_servers_websockets_and_security.md)**
   HTTP client requests (`http.request`) · `GlowWeb` (`Server`, `Router`, middleware, cookies, keep-alive, and path-traversal-safe static files) · RFC 6455 WebSockets (`lib/websocket.glow`) · password hashing (`crypto.password_hash`), constant-time comparisons (`crypto.equal`), JWT (`lib/jwt.glow`), OAuth 2.0 + PKCE (`lib/oauth.glow`), and input validation (`lib/schema.glow`, `lib/glowguard.glow`).
9. **[Concurrency, Synchronization, and Multi-Process Pools](chapters/09_concurrency_and_parallel_execution.md)**
   OS threads with `spawn` and the 10-second worker pool · the Global Interpreter Lock (1 ms switching quantum and which native calls release it) · reactive edge-triggered `whenever` watchers · `Mutex`, `WaitGroup`, `Barrier`, `AtomicCounter`, and `Channel` (`lib/sync.glow`, `lib/async.glow`) · true multi-core CPU parallelism with `lib/parallel.glow`.
10. **[Native FFI, SIMD Tensors, Bridges, and Embedding in C](chapters/10_ffi_tensors_and_c_embedding.md)**
    Calling C shared libraries without `libffi` (`ffi.open`, type descriptors, raw memory, `errno`, and `release_gil`) · packed `float64` tensors, AVX2+FMA kernels, and `glowframe` / `glownum` · calling Python and Node.js via `lib/bridge.glow` · embedding `libglowlang` in C/C++ hosts with `src/glowlang_embed.h`.

### Part III — Inside the GlowLang Runtime

11. **[Inside the Compiler, Virtual Machine, and Garbage Collector](chapters/11_inside_the_compiler_vm_and_gc.md)**
    64-bit NaN-boxing bit layout · rope strings, inline-capacity lists and dicts, and single-allocation instances · arena AST allocation and two-tier FNV-1a string interning · the 129-opcode register instruction format · the eight bytecode optimization passes (`src/opt.c`) · zero-C-recursion `VMFrame` dispatch and inline caches · the non-moving bitmap generational garbage collector (`src/gc.c`).
12. **[Native JIT Compilation, Profiling, and Performance](chapters/12_jit_profiling_and_performance.md)**
    Function tier-up thresholds (6th and 51st calls) and On-Stack Replacement (1,001st loop iteration) · how the x86-64 System V, x86-64 Windows, and ARM64 backends map VM registers and ABI calls · shifted 48-bit integer overflow guards and zero-copy `VAL_DEOPT_SENTINEL` deoptimization · `glowlang profile`, `glowlang debug`, `--dump-bc`, diagnostic environment variables, and measured benchmarks against CPython 3.14.

### Appendices

- **[Appendix A — Lexical Rules, Keywords, and Operator Precedence](chapters/appendix_a_grammar_and_operators.md)**
- **[Appendix B — CLI, Built-in Functions, Type Methods, and Standard Library Reference](chapters/appendix_b_standard_library_reference.md)**
