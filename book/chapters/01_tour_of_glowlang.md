# Chapter 1: A Tour of GlowLang

GlowLang is designed around a straightforward premise: a scripting language should read clearly at a glance, start in milliseconds, carry its essential libraries inside one executable, and run numerical and data-heavy loops at native machine speeds without forcing the programmer to manage memory or configure a build toolchain.

This first chapter walks through the shape of the language from end to end. Every construct introduced here is covered in full technical detail in later chapters; the goal now is to build an accurate mental model of how GlowLang source files look, how the command-line tool operates, and how the pieces fit together.

---

## 1.1 Design Choices You Will Notice Immediately

Three design decisions shape almost every line of GlowLang code:

1. **Explicit `end`-closed blocks.**
   Blocks open with a colon (`:`) at the end of a header line and close with the keyword `end`. Indentation makes programs readable — and `glowlang fmt` formats every block to four spaces — but indentation never changes what a program means. Moving code across files, pasting into a terminal, or generating code from templates cannot silently attach a statement to the wrong branch.

2. **Readable primary keywords with familiar aliases.**
   GlowLang provides plain-English keywords (`show`, `when`, `eif`, `otherwise`, `every`, `blueprint`, `action`, `skip`, `stop`) alongside traditional spellings (`print`, `if`, `else`, `for`, `class`, `func`, `continue`, `break`). In the lexer (`src/glowlang.l`), an alias produces the exact same token as its primary keyword. There is zero runtime or bytecode difference between `when x > 0:` and `if x > 0:`.

3. **One runtime binary with batteries compiled in.**
   A standard GlowLang installation is the `glowlang` binary plus its standard library directory (`lib/`). SQLite, PostgreSQL v3 wire networking, HTTP/1.1 + TLS, RFC 6455 WebSockets, OpenSSL and BLAKE3 cryptography, linear-time regular expressions, SIMD tensor operations, a C foreign-function interface, a language server (`--lsp`), a deterministic profiler (`profile`), and an executable bundler (`package`) ship inside that binary.

---

## 1.2 Running Programs and Using the Toolchain

A GlowLang source file uses the `.glow` extension (or begins with a Unix `#!` shebang line). Your first program needs no boilerplate, entry-point function, or imports:

```glow
show "Hello from GlowLang!"
```

Save those four words as `hello.glow` and run it with `glowlang run`:

```bash
glowlang run hello.glow
```

The `run` word is optional when passing a filename directly (`glowlang hello.glow`), though `glowlang run file.glow` is preferred in scripts because it unambiguously separates `glowlang`'s own subcommands from your filename. Any arguments placed after `hello.glow` are collected into the list `os.args`.

### The Built-in Subcommands

The `glowlang` binary includes the complete day-to-day development workflow:

| Command | Purpose |
|---|---|
| `glowlang` or `glowlang repl` | Starts the interactive Read-Eval-Print Loop (`glow> `). Bare expressions print their value automatically unless that value is `none`. Multi-line blocks prompt with `....  `; entering two consecutive blank lines cancels an unfinished block, and `exit` or `Ctrl+D` quits. |
| `glowlang run <file.glow> [args...]` | Parses, compiles to register bytecode, runs the eight-pass bytecode optimizer, and executes the program with the native JIT enabled. |
| `glowlang check <file.glow>` | Runs the lexer, parser, compiler, and bytecode optimizer without executing the code. Prints `Syntax Check: OK` and exits `0`, or prints a diagnostic with line context and exits `1`. |
| `glowlang fmt [--check] [- \| paths...]` | Formats `.glow` files in place using canonical 4-space indentation, verifying that the formatted output still passes `glowlang check`. Passing `-` reads source from standard input and writes formatted code to standard output. |
| `glowlang test [paths...]` | Discovers `test_*.glow` and `*_test.glow` files, executes each file in an isolated child process, runs every zero-argument `func test_*():`, and reports pass/fail counts with timings. |
| `glowlang watch <file.glow> [args...]` | Runs `<file.glow>` and restarts it automatically whenever any `.glow` file in the same directory tree changes (polled every 500 ms). |
| `glowlang profile <file.glow> [args...]` | Runs the program in deterministic interpreter mode, counting every bytecode instruction per source line and wall-clock self/total milliseconds per function. |
| `glowlang debug <file.glow> [args...]` | Opens the interactive `(glowdb)` step debugger (`step`, `continue`, `regs`, `b <line>`, `quit`). |
| `glowlang --dump-bc <file.glow>` | Prints the optimized register bytecode for every function and top-level `Main`, then executes the program. |
| `glowlang package <file.glow> [-o out]` | Bundles `<file.glow>` and every local/library module it imports onto a copy of the runtime binary, producing a single standalone executable. |
| `glowlang new <name> [--cli]` | Scaffolds a new web/app project (or CLI project with `--cli`) complete with starter code and tests. |

---

## 1.3 Variables, Output, and Formatted Strings

Variables are introduced with `let`. `show` prints one or more comma-separated values separated by spaces and followed by a newline; `write` prints without adding a trailing newline.

Double-quoted strings prefixed with `f` (`f"..."`) evaluate expressions inside `{...}` braces and support format specifiers after a colon:

```glow
let language = "GlowLang"
let release = 15
let speedup = 7.591

show "Language:", language
show f"Release 1.{release}.0 — peak loop speedup: {speedup:.2f}x"
```

Notice that GlowLang requires no type annotations. Values carry their type at runtime inside a 64-bit NaN-boxed word (covered in Chapter 11), and you can inspect any value's runtime type name with `type(x)`:

```glow
show type(42), type(3.14), type("hi"), type(true), type(none)
```

---

## 1.4 Decisions and Loops

Conditional branches use `when`, `eif` (else-if), and `otherwise` — or `if`, `eif`, and `else`:

```glow
let latency_ms = 18

when latency_ms < 10:
    show "tier: instant"
eif latency_ms < 50:
    show "tier: fast"
otherwise:
    show "tier: slow"
end
```

GlowLang has four loop constructs, each suited to a distinct job:

- `every` (or `for`) iterates over collections, strings, generators, or inclusive integer ranges (`from a to b`).
- `repeat N times:` runs a body a fixed number of times without needing a dummy counter variable.
- `while cond:` repeats as long as `cond` is truthy.
- `until cond:` repeats while `cond` is falsy and stops as soon as `cond` becomes truthy.

Inside any loop, `skip` (alias `continue`) jumps to the next iteration and `stop` (alias `break`) exits the loop immediately:

```glow
let primes = []

every candidate from 2 to 20:
    let divisor = 2
    let prime = true
    while divisor * divisor <= candidate:
        when candidate % divisor == 0:
            prime = false
            stop
        end
        divisor += 1
    end
    when not prime:
        skip
    end
    primes.push(candidate)
end

show "Primes up to 20:", primes
```

When iterating a list or string with two loop variables (`every i, item in list:`), GlowLang automatically supplies the zero-based index and the element — no `enumerate()` wrapper is required:

```glow
let targets = ["linux-x64", "macos-arm64", "windows-x64"]
every i, target in targets:
    show f"{i + 1}. {target}"
end
```

---

## 1.5 Functions and Exact Arithmetic

Functions are defined with `func` (or its aliases `action` and `can`). Parameters can specify default values, and integers never silently wrap around on overflow: small integers live unboxed inside 64-bit registers and promote automatically to arbitrary-precision `BigInt` values when results exceed hardware word sizes.

```glow
func factorial(n, acc = 1):
    every k from 2 to n:
        acc = acc * k
    end
    return acc
end

show "10! =", factorial(10)
show "35! =", factorial(35)
```

Because `factorial` above is tail-friendly and arithmetic promotes transparently, `factorial(35)` produces the exact 41-digit integer `10333147966386144929666651337523200000000` with `type(factorial(35)) == "int"`.

Functions are first-class values. You can pass them as arguments, return closures that retain state across calls, or write concise anonymous functions with `lambda`:

```glow
let nums = [1, 2, 3, 4, 5, 6]
let evens_squared = nums.filter(lambda(x): x % 2 == 0).map(lambda(x): x * x)
show evens_squared
```

---

## 1.6 Lists, Dicts, Sets, and Comprehensions

GlowLang builds three core collection types directly into the syntax:

- **Lists (`[1, 2, 3]`)** — ordered, resizable arrays supporting negative indexes, step slices (`xs[::-1]`), unpacking, and chainable methods.
- **Dicts (`{"host": "localhost", "port": 8080}`)** — insertion-ordered hash maps backed by interned string keys. Note that `{}` is always an empty dict.
- **Sets (`{"read", "write"}` or `set()`)** — insertion-ordered unique collections supporting union (`|`), intersection (`&`), difference (`-`), and symmetric difference (`^`).

All three support comprehensions with optional `when` filters:

```glow
let words = ["compiler", "vm", "jit", "gc", "optimizer", "vm"]

let lengths = {w: len(w) for each w in words when len(w) > 2}
let unique_short = {w for each w in words when len(w) <= 3}

show "Lengths:", lengths
show "Short set:", sorted(unique_short)
```

---

## 1.7 Blueprints, Enums, and Pattern Matching

Object-oriented types are declared with `blueprint` (or `class`), and their methods are written with `action` (or `func`). Inside every method, `self` refers to the receiver automatically — you do not list `self` in the method parameters. Defining `init(...)` initializes new instances, and defining `to_string()` controls how `show`, `str()`, and `f"..."` format the object:

```glow
blueprint Counter:
    action init(label, start = 0):
        self.label = label
        self.count = start
    end

    action bump(step = 1):
        self.count += step
        return self
    end

    action to_string():
        return f"{self.label}={self.count}"
    end
end

let hits = Counter("requests", 10).bump().bump(5)
show hits
```

For structured data dispatch, `enum` defines named constants and `match` / `case` destructures values and lists with optional `when` guards:

```glow
enum Severity: INFO, WARN, ERROR

func format_event(ev):
    match ev:
        case [Severity.ERROR, code, msg] when code >= 500:
            return f"CRITICAL ({code}): {msg}"
        case [Severity.WARN, msg]:
            return f"WARNING: {msg}"
        case [Severity.INFO, msg]:
            return f"INFO: {msg}"
        otherwise:
            return "UNKNOWN EVENT"
    end
end

show format_event([Severity.ERROR, 503, "upstream timeout"])
show format_event([Severity.INFO, "listening on 8080"])
```

---

## 1.8 Safe Resource Management and Built-in SQLite

Files, SQLite handles, generators, locks, and custom context objects work with the `with` statement, which guarantees cleanup even if an exception is thrown or a function returns early. Because SQLite is linked directly into the runtime, structured persistence requires zero external packages:

```glow
with sqlite.open(":memory:") as db:
    sqlite.exec(db, "CREATE TABLE releases (ver TEXT PRIMARY KEY, year INTEGER)")
    sqlite.exec(db, "INSERT INTO releases VALUES (?, ?)", ["1.14.0", 2026])
    sqlite.exec(db, "INSERT INTO releases VALUES (?, ?)", ["1.15.0", 2026])

    let rows = sqlite.query(db, "SELECT ver, year FROM releases ORDER BY ver")
    every row in rows:
        show f"GlowLang {row['ver']} ({row['year']})"
    end
end
```

Always pass user values in the parameter list (`[ver, year]`) rather than concatenating strings into SQL. `sqlite.exec` and `sqlite.query` bind `?` placeholders through `sqlite3_prepare_v2`, making SQL injection structurally impossible.

---

## 1.9 Threads and Concurrent I/O

Prefixing a function call with `spawn` runs that call on a background OS thread drawn from the runtime's worker pool. While a thread performs blocking I/O, sleeps (`os.sleep`), hashes a password (`crypto.password_hash`), or runs a subprocess (`process.run`), it releases the Global Interpreter Lock so other threads continue executing concurrently. `threads.join_all()` waits for all spawned tasks to finish:

```glow
use "lib/sync.glow"

let lock = Mutex()
let completed = []

func worker(id):
    os.sleep(5)
    with lock:
        completed.push(f"task-{id}")
    end
end

every id from 1 to 4:
    spawn worker(id)
end

threads.join_all()
show "Completed:", sorted(completed)
```

---

## 1.10 Summary

In less than two hundred lines of examples, you have seen the core surface of GlowLang: explicit `end` blocks, `let` bindings, `f"..."` formatting, `when`/`eif`/`otherwise`, `every` and `while` loops, arbitrary-precision math, closures, comprehensions, `blueprint` classes, `enum` and `match`, `with` context blocks, built-in parameterized SQLite, and `spawn` threads.

Starting in Chapter 2, we strip away the tour pacing and examine the exact lexical, syntactic, and runtime rules of every construct in the language.
