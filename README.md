<p align="center">
  <h1 align="center">🔥 GlowLang</h1>
  <p align="center"><strong>A fast, free programming language that reads like plain English: a JIT-compiled VM, built-in web server, PostgreSQL, SQLite, WebSockets and single-file executables, on Windows, Linux and macOS.</strong></p>
</p>

<p align="center">
  <a href="https://github.com/anshumali19/GlowLang-packages/releases/latest"><img src="https://img.shields.io/github/v/release/anshumali19/GlowLang-packages?label=release" alt="Latest release"></a>
  <a href="https://apps.microsoft.com/detail/9P2D8F466LBX"><img src="https://img.shields.io/badge/Microsoft%20Store-Get%20GlowLang-0078D4" alt="Get GlowLang from the Microsoft Store"></a>
  <img src="https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS-lightgrey" alt="Platform">
  <img src="https://img.shields.io/badge/tests-output--checked%20on%203%20OSes-brightgreen" alt="Tests">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache%202.0-blue" alt="License"></a>
</p>

---

**GlowLang** is a general-purpose programming language with a syntax close to Python and English
(`show`, `when` / `otherwise`, `every`, `blueprint`), written in C. Programs run on a register
bytecode virtual machine with JIT compilers for x86-64 and ARM64 and a generational garbage
collector, and on the benchmarks below they finish 1.9× to 14.0× faster than CPython and, where
both were measured, use less CPU energy than CPython.
It ships with what scripts, tools and web services need: an HTTP server and client, PostgreSQL and
SQLite, WebSockets, JSON, TOML, YAML, XML, JWT / OAuth logins, single-file packaging
(`glowlang package`) and its own package manager, `gdu`.

[`excel.write`](docs/language_reference.md#excel-export-excelwrite) creates XLSX reports from rows or
records without installing Office.

The current version is **1.17.8** ([what's new](docs/release_notes_1.17.8.md): security fixes for the web
server, Markdown and the ORM, fixes for crashes and wrong results found by harsh testing, and faster dicts
and big numbers).
1.17.7 ([what's new](docs/release_notes_1.17.7.md)) made running out of memory an error that can be caught,
and mathematical functions, loops over texts, sets and big numbers faster.
1.17.6 ([what's new](docs/release_notes_1.17.6.md)) brought Excel workbooks, mail and gzip, faster loops
over generators and faster dict lookups, and errors for several mistakes that used to pass without a word.
1.17.5 ([what's new](docs/release_notes_1.17.5.md)) brought faster texts, dicts, sets
and function values, libraries for XML, exact decimals, statistics, MessagePack and sign-in codes, and
a fix for wrong results of functions with default arguments.
1.17.4 ([what's new](docs/release_notes_1.17.4.md)) brought faster function calls,
small lists, `split`, sorting of numbers and `replace`, and an error instead of a crash for texts over
2 GB. 1.17.3 ([what's new](docs/release_notes_1.17.3.md)) made loops over `range`, with rounding,
`math` and linked objects faster. 1.17.2
([what's new](docs/release_notes_1.17.2.md)) made loops and method calls much faster, taught
`glowlang check` to find undefined names, and fixed a security hole in `gdu` on Windows and one in
limited modules. 1.17.1 ([what's new](docs/release_notes_1.17.1.md)) brought
GlowLang's own words such as `give back`, `loop when` and `choose`. In 1.17.0
([what's new](docs/release_notes_1.17.0.md)) workers on several cores learned to read and write one
shared buffer without copying it. 1.16.0 ([what's new](docs/release_notes_1.16.0.md)) brought
declared types for parameters, return values and variables, `glowlang build --c` to compile typed
functions to C, module permissions, `threads.lock()`, `parallel` workers as threads, `fs.watch`,
and the playground running in the browser.

## 📥 Install

### Windows

Install GlowLang from the **[Microsoft Store](https://apps.microsoft.com/detail/9P2D8F466LBX)**
(Store ID `9P2D8F466LBX`), or from a terminal:

```powershell
winget install --id 9P2D8F466LBX --source msstore
```

The Store version is signed by Microsoft, so SmartScreen and Smart App Control run it without
warnings, and it updates itself. `glowlang` and `gdu` then work in every terminal without
editing PATH, and the Start menu gets a GlowLang entry that opens the REPL.

### Linux (x64)

```bash
mkdir -p ~/glowlang
curl -fsSL https://github.com/anshumali19/GlowLang-packages/releases/latest/download/glowlang-linux-x64.tar.gz | tar -xz -C ~/glowlang
echo 'export PATH="$HOME/glowlang:$PATH"' >> ~/.bashrc && export PATH="$HOME/glowlang:$PATH"
glowlang --version
```

It needs glibc 2.35 or newer (Ubuntu 22.04+, Debian 12+, Fedora 36+) and SQLite, which most
systems already have (`sudo apt-get install libsqlite3-0` if not).

### macOS (Apple silicon and Intel)

```bash
arch=$([ "$(uname -m)" = arm64 ] && echo arm64 || echo x64)
mkdir -p ~/glowlang
curl -fsSL https://github.com/anshumali19/GlowLang-packages/releases/latest/download/glowlang-macos-$arch.tar.gz | tar -xz -C ~/glowlang
echo 'export PATH="$HOME/glowlang:$PATH"' >> ~/.zshrc && export PATH="$HOME/glowlang:$PATH"
glowlang --version
```

Every download is listed, with SHA-256 checksums, on the
[releases page](https://github.com/anshumali19/GlowLang-packages/releases/latest). Keep the
`lib/` folder next to `glowlang`: it holds the standard libraries. To update later, run
`gdu install glowlang`: it installs the latest release in `~/.glowlang/bin` and adds that folder
to your PATH in `~/.bashrc` and `~/.zshrc`, or in your user PATH on Windows, once however often
you run it (`--no-modify-path` leaves PATH alone). It unpacks
the download only when it matches the release's `SHA256SUMS` and that file carries the GlowLang
release key's signature.

## 🚀 Your first program

Save this as `hello.glow`:

```glow
show "Hello, World!"

let name = "GlowLang"
every n in [1, 2, 3]:
    show f"{name} counts {n}"
end
```

Run it:

```bash
glowlang run hello.glow
```

`glowlang` with no arguments opens the REPL. `glowlang check app.glow` finds syntax errors
and names that nothing defines without running anything, and `gdu install <package>` adds a package to the project.

| Command | What it does |
|---|---|
| `glowlang check app.glow` | Finds syntax errors and names that nothing defines, without running anything |
| `glowlang new myapi` | A working web API: sign-up, login, a database and tests (`--cli` for a command-line tool) |
| `glowlang watch app.glow` | Runs it, and again each time you save a `.glow` file |
| `glowlang test` | Runs the `test_` functions in every `test_*.glow` file ([guide](docs/testing_your_code.md)) |
| `glowlang fmt` | Re-indents every `.glow` file the same way (`--check` for CI) |
| `glowlang package app.glow` | One executable to copy anywhere; `--target linux-x64` and friends build for another system |
| `glowlang build --c app.glow` | The same executable, with its typed functions on numbers and buffers compiled to C ([how](docs/language_reference.md#compiling-typed-functions-to-c)) |
| `glowlang profile app.glow` | Runs it, then lists the lines that ran most and the time each function took; `--energy` shows the energy the CPU used instead ([where it works](docs/profiler_guide.md)) |
| `glowlang run --allow net:api.example.com app.glow` | Runs it with only the permissions you list ([how](docs/module_permissions.md)) |

## 🏗️ The language at a glance

```glow
# Variables, dicts and f-strings
let scores = {"asha": 91, "ravi": 78, "meera": 85}

# Loops and conditions read like English
every student, score in scores:
    when score >= 85:
        show f"{student}: excellent"
    otherwise:
        show f"{student}: keep going"
    end
end

# Functions with default and named arguments
func greet(person, greeting = "Hello", punctuation = "!"):
    give back greeting + ", " + person + punctuation
end
show greet("Ravi", punctuation = "?")      # Hello, Ravi?

# Classes (blueprint is another word for class; self is implicit)
blueprint Account:
    func init(owner, balance = 0):
        self.owner = owner
        self.balance = balance
    end
    func deposit(amount):
        self.balance = self.balance + amount
        give back self.balance
    end
end
let acc = Account("Meera")
acc.deposit(500)

# match / case, enums and sets
enum Size: SMALL, MEDIUM, LARGE
func describe(value):
    choose value:
        option 0:
            give back "zero"
        option [first, ...rest]:
            give back f"a list starting with {first}"
        otherwise:
            give back "something else"
    end
end
show describe([4, 5, 6]), Size.LARGE      # a list starting with 4 Size.LARGE
show {1, 2, 2, 3} | {3, 4}                # {1, 2, 3, 4}

# Generators: values made one at a time, as they are asked for
func count_up(limit):
    let i = 0
    loop when i < limit:
        hand out i
        i += 1
    end
end
show [n * n for each n in count_up(4)]   # [0, 1, 4, 9]

# with: the resource is let go of however the block ends
using sqlite.open(":memory:") as db:
    sqlite.exec(db, "CREATE TABLE notes (text TEXT)")
end                                       # db is closed here

# Decorators, and **opts to pass on every argument
import "functools"
@cache
func fib(n):
    when n < 2:
        give back n
    end
    give back fib(n - 1) + fib(n - 2)
end
show fib(90)                              # 2880067194370816120, at once
func tag(name, **attrs):
    give back name + " " + string(attrs)
end
show tag("p", id = "intro")               # p {"id": "intro"}

# Errors, none-safe access and floor division
attempt:
    let user = none
    show user?.name ?? "guest"            # guest
    show 10 // 3, -7 // 2                 # 3 -4
    throw "something went wrong"
catch e:
    show "caught:", e
always:
    show "done"
end
```

Comments start with `#` (or `/* ... */`); `//` is floor division, as in Python.
[GlowLang in 10 minutes](docs/glowlang_in_10_minutes.md) walks through the rest, and the
[language reference](docs/language_reference.md) covers everything.

### A web server

```glow
let server = http.listen(8080)
show "Server on http://localhost:8080"

loop when true:
    let client = http.accept(server)
    let req = http.read(client)
    http.send(client, "HTTP/1.1 200 OK\r\n\r\nHello from GlowLang!")
    http.close(client)
end
```

For routes, JSON APIs and middleware there is the GlowWeb framework: see the
[web guide](docs/web_guide.md) and the [GlowWeb tutorial](docs/glowweb_tutorial.md).

`glowlang new myapi` starts a whole API in one step: sign-up, login with tokens,
hashed passwords, a SQLite database and tests that call every endpoint. Nothing
else needs installing:

```bash
glowlang new myapi
cd myapi
glowlang run test_app.glow    # 16 checks
glowlang run app.glow         # http://localhost:8000
glowlang watch app.glow       # restarts it each time you save a .glow file
```

### A database

```glow
let db = sqlite.open("app.db")
sqlite.exec(db, "CREATE TABLE IF NOT EXISTS users (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)")
sqlite.exec(db, "INSERT INTO users (name, age) VALUES ('Alice', 30)")
for each row in sqlite.query(db, "SELECT * FROM users"):
    show row["name"] + " is " + row["age"]
end
sqlite.close(db)
```

PostgreSQL is built in too: see [postgres.md](docs/postgres.md).

## ⚡ Performance

GlowLang against ten other languages on the same seven programs, measured with
[`benchmarks/run-benchmarks.sh`](benchmarks/run-benchmarks.sh): whole-process wall time
(startup included), median of 15 runs, and every language must print the same answer as GlowLang.
C, Go and Rust are compiled first, and the build is not timed. GlowLang 1.17.8 on Linux (WSL 2),
Intel Core i7-14650HX.

| Benchmark | GlowLang 1.17.8 | CPython 3.14 | Node.js 22 | PyPy 3.11 | Lua 5.4 | LuaJIT 2.1 | Ruby 3.3 | PHP 8.5 | Go 1.26 | Rust 1.93 | C (gcc -O2) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Fibonacci (sum fib 0..29) | 15 ms | 83 ms | 67 ms | 48 ms | 53 ms | 12 ms | 99 ms | 43 ms | 8 ms | 5 ms | 4 ms |
| Loop (1M additions) | 4 ms | 62 ms | 64 ms | 19 ms | 8 ms | 3 ms | 49 ms | 11 ms | 3 ms | 3 ms | 2 ms |
| Ackermann(3, 8) | 29 ms | 134 ms | 76 ms | 77 ms | 33 ms | 8 ms | 85 ms | 42 ms | 13 ms | 11 ms | 4 ms |
| N-Queens (N=10, objects) | 12 ms | 59 ms | 67 ms | 49 ms | 41 ms | 11 ms | 122 ms | 32 ms | 6 ms | 5 ms | 5 ms |
| Dijkstra (1000 nodes) | 17 ms | 117 ms | 80 ms | 36 ms | 41 ms | 13 ms | 143 ms | 50 ms | 9 ms | 6 ms | 6 ms |
| Lists + dict (1M push, 200k keys) | 41 ms | 181 ms | 141 ms | 101 ms | 143 ms | 48 ms | 197 ms | 42 ms | 49 ms | 44 ms | 34 ms |
| Strings (200k concat + split) | 24 ms | 46 ms | 92 ms | 38 ms | 95 ms | 58 ms | 100 ms | 20 ms | 24 ms | 16 ms | 15 ms |

In short:

- GlowLang finished first against CPython (1.9× to 14.0×), Node.js (2.7× to 14.4×), Ruby
  (3.0× to 11.0×) and PyPy (1.6× to 4.3×) on all seven programs. Most of Node.js's time here is
  its 59 ms start-up.
- Lua 5.4 was slower on six (1.7× to 4.0×) and close on Ackermann (1.2×).
- PHP was faster on Strings (1.2×) and even on Lists + dict; GlowLang was faster on the
  other five.
- LuaJIT, Go, Rust and C were faster on nearly everything, by 1.1× to about 7×. GlowLang beat
  LuaJIT on Strings (2.4×) and Lists + dict (1.2×), and on Lists + dict also Go (1.2×) and Rust
  (1.1×). Go was even on Strings.

The report with each language's ratios and the machine details is
[benchmarks/RESULTS-linux.md](benchmarks/RESULTS-linux.md); [benchmarks/RESULTS.md](benchmarks/RESULTS.md)
has an older run on Windows (`benchmarks/run-benchmarks.ps1`). On this machine a single time can
move by 20% from one run to the next under WSL, so treat rows within that of each other as even.

### Why Windows is slower to start

The table above was measured on Linux, not Windows. On Windows, the Microsoft Store build of
GlowLang 1.17.7 takes much longer to start. On the same PC as the Linux numbers (Windows 11,
median of 41 runs):

| Program | Time |
|---|---:|
| `glowlang run` of a one-line program (Microsoft Store build) | 88 ms |
| `winget --version` (another Microsoft Store app) | 112 ms |
| Python 3.13 running a one-line program (python.org installer) | 23 ms |
| `cmd /c exit` | 9 ms |

Almost all of it passes before GlowLang runs: see below the next table. The benchmarks above run
for well under a second, so on Windows that start-up time decides most of each row. The same benchmarks with the Store build of 1.17.7, Python 3.13.15 and
Node.js 24.21, median of 21 runs (starting a Store program took anywhere from 67 to 156 ms that day,
so differences of tens of milliseconds between rows, or from the numbers of an earlier version, mean
little; [benchmarks/RESULTS-energy-windows.md](benchmarks/RESULTS-energy-windows.md)):

| Benchmark | GlowLang 1.17.7 (Store) | CPython 3.13 | Node.js 24 |
|---|---:|---:|---:|
| Fibonacci (sum fib 0..29) | 106 ms | 127 ms | 50 ms |
| Loop (1M additions) | 88 ms | 84 ms | 46 ms |
| Ackermann(3, 8) ¹ | 112 ms | 177 ms | 57 ms |
| N-Queens (N=10, objects) | 106 ms | 96 ms | 46 ms |
| Dijkstra (1000 nodes) | 96 ms | 178 ms | 57 ms |
| Lists + dict (1M push, 200k keys) | 126 ms | 238 ms | 111 ms |
| Strings (200k concat + split) | 110 ms | 72 ms | 65 ms |

¹ From a repeat made right after: in the first run GlowLang's median was 163 ms, and its energy reading
of this program was unsteady too.

The time is not GlowLang's own start-up. Of the 104 ms `glowlang --version` took (median of 13), 87 ms were
spent inside Windows' call that creates the process, before GlowLang's first instruction. `winget`,
which Microsoft signs, spent 70 ms there, and Python, which is not a Store app, 3 ms. Most of the
work in that time is done by a Windows service (Appinfo, about 63 ms of processor time for each
start), so a faster GlowLang cannot shorten it. The zip from the releases page is not started that way:
on a GitHub Actions Windows machine it runs a one-line program in 10 to 12 ms.

On two such machines 1.17.3 and the code of 1.17.4 were also run in turn: both started in the same time.
One pass of Fibonacci took 0.41 and 0.52 times as long with the newer code, Ackermann 0.73, N-Queens
0.89 and Strings 0.79 and 0.80; Loop, Dijkstra and Lists + dict took 0.98 to 1.00.

### Energy

CPU energy for one pass of each program's work, GlowLang 1.17.7 (Store), Python 3.13.15 and
Node.js 24.21 on the same Windows PC, from [`benchmarks/run-benchmarks.ps1`](benchmarks/run-benchmarks.ps1). It
reads the CPU package's RAPL energy counter and takes off the idle draw read around each batch.
Each program repeats its work until a run lasts 2 seconds, so the Store's start-up is spread over
many passes.

| Benchmark | GlowLang 1.17.7 | CPython 3.13 | Python uses | Node.js 24 | Node.js uses |
|---|---:|---:|---:|---:|---:|
| Fibonacci (sum fib 0..29) | 0.32 J | 2.81 J | 8.77× | 0.23 J | 0.70× |
| Loop (1M additions) | 0.012 J | 1.99 J | about 170× | 0.008 J | 0.70× |
| Ackermann(3, 8) ¹ | 0.58 J | 4.19 J | 7.22× | 0.30 J | 0.52× |
| N-Queens (N=10, objects) | 0.21 J | 2.07 J | 10.12× | 0.08 J | 0.40× |
| Dijkstra (1000 nodes) ¹ | 0.26 J | 4.40 J | 16.99× | 0.10 J | 0.37× |
| Lists + dict (1M push, 200k keys) | 0.90 J | 6.00 J | 6.69× | 1.12 J | 1.25× |
| Strings (200k concat + split) | 0.39 J | 1.34 J | 3.46× | 0.17 J | 0.44× |

¹ Measured twice, as one of the three readings was unsteady each time. Node.js on Ackermann, and
GlowLang and Node.js on Dijkstra, are from the first run, the rest from the second.

Python used more energy than GlowLang on all seven programs. Node.js's JIT used less than GlowLang
on six and more on Lists + dict. GlowLang 1.17.7 is level with 1.17.5: no program moved by more than 6%.

"Unsteady" means two readings of the same program differed by more than 15%, or the PC's idle draw
changed too much around them, so that number is not used. The report
is [benchmarks/RESULTS-energy-windows.md](benchmarks/RESULTS-energy-windows.md). Repeated runs on
this laptop agree within about 27%, so read the ratios as rough.

How the standard modules compare with their Python counterparts is in
[benchmarks/libs](benchmarks/libs/README.md), and web servers under load are in
[benchmarks/web](benchmarks/web/README.md). The release notes say what each version made faster.

## ✨ Features

| Category | What exists today |
|----------|-------------------|
| **Syntax** | `show`, `when` / `eif` / `otherwise`, `every`, `for each key, value in`, `is in`, `loop when`, `blueprint`, `action` / `func`, `give back`, `choose` / `option`, `enum`, `attempt` / `catch` / `always`, `using` blocks, generators (`hand out`, `hand out from`, `next`), decorators (`@cache`), unpacking (`let a, b = b, a`), named arguments, `...rest` / `**opts` and `...spread` / `**dict`, `??` and `?.`, list / dict / set comprehensions |
| **Runtime** | Register bytecode VM; JIT compilers for x86-64 (Windows and System V) and ARM64 (Apple silicon, ARM Linux) with on-stack replacement for hot loops, which keep their variables in CPU registers; generational, non-moving garbage collector |
| **Numbers** | Integers of any size (never overflow), floats, exact `**`, Python-style `//` and `%`, bitwise `& \| ^ ~ << >>`, literals like `0xff`, `0b1010` and `1_000` |
| **Collections** | Lists, dicts and sets compared by contents; slices with steps; `sort`, `map`, `filter`, `reduce`, `in_order`, `backwards`, `numbered`, `pair_up`, `min`, `max`, `sum`; a heap, a deque and counting (`collections`); a size-limited cache with expiry (`lru`) |
| **Web** | HTTP server and HTTPS client (`http.request`: certificate checks, redirects, timeouts), the GlowWeb framework, WebSocket client and server (RFC 6455); URLs (`url`), Mustache templates (`template`), Markdown to HTML (`markdown`), JSON Schema checks (`schema`) |
| **Databases** | SQLite built in; a PostgreSQL client with TLS, SCRAM logins, parameterized queries and transactions; Redis |
| **Security** | SHA-256, HMAC, BLAKE3, random tokens; JWT signing and checking (HS / RS / ES); OAuth 2.0 and OpenID Connect sign-in with Google, Microsoft and GitHub presets; [module permissions](docs/module_permissions.md): `use "m.glow" with ["read:data/", "net:api.example.com"]` limits what a module can reach |
| **Other languages** | C functions through `ffi`; Python and JavaScript packages through [`bridge`](docs/bridge_guide.md), which needs Python or Node.js installed |
| **Services** | Clients for Razorpay, WhatsApp Cloud API, SMS through Twilio and Google Sheets |
| **Data** | Typed buffers of 1, 2 or 4 bytes per number, shared between workers or read straight from a file (`buffer`, `fs.mmap_buffer`); flat numeric arrays (`tensor`, with AVX2 + FMA on x86-64); small pure-GlowLang modules on lists for statistics (`stats`), matrices (`glownum`), tables (`glowframe`), classic ML (`glowlearn`), autograd (`glowgrad`) and text (`glowtext`) |
| **Concurrency** | `spawn` on OS threads with a global interpreter lock; `parallel.map` and `parallel.Pool` on workers (threads with an interpreter and heap each) for every core; `parallel.fill` for several workers on one shared buffer; channels, tasks and timers in `lib/async.glow` |
| **Text** | Unicode strings (lengths and slices count characters), f-strings, regular expressions, JSON, CSV with quoted cells, TOML, YAML and INI config files, line diffs in `diff -u` form (`diff`), wrapping and shortening (`textwrap`) |
| **Tooling** | `check`, `trace`, `debug`, `profile` and `package` subcommands; a language server (errors, completion, hover, go-to-definition); the `gdu` package manager; C/C++ embedding (`src/glowlang_embed.h`) |
| **Apps** | Log lines with levels and fields, as text or JSON (`log`); settings from `.env` files (`dotenv`); semantic versions and npm-style ranges (`semver`); cron schedules and their next run (`cron`); calls retried with growing waits (`retry`); sizes, durations and URL slugs as people write them (`humanize`) |
| **Editors** | VS Code, Neovim, Sublime Text, Helix, JetBrains |

## 📖 Documentation

**Start here**
- [Getting Started](docs/getting_started.md): install, first program, packages
- [Programming in GlowLang (Official Book)](book/README.md): 12 chapters and 2 appendices covering the language, standard library, C FFI/embedding, and VM/JIT/GC internals, with an interactive GlowLang reader (`glowlang run book/book_app.glow`)
- [GlowLang in 10 Minutes](docs/glowlang_in_10_minutes.md): the language by example ([tour.glow](APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/systems-and-ml/tour.glow))
- [Apps, websites and softwares made in GlowLang](APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/README.md): the GlowLang Playground Studio, GlowCRM, inventory web app, churn API, GlowBot and mini-compiler
- [Tools you can ship as one file](APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/tools/README.md): a log summarizer, CSV cleaner, folder backup, API checker and bulk renamer, each a single executable with `glowlang package`
- [Language Reference](docs/language_reference.md): every statement, operator and built-in
- [Release notes 1.17.8](docs/release_notes_1.17.8.md) (and [1.17.7](docs/release_notes_1.17.7.md), [1.17.6](docs/release_notes_1.17.6.md), [1.17.5](docs/release_notes_1.17.5.md), [1.17.4](docs/release_notes_1.17.4.md), [1.17.3](docs/release_notes_1.17.3.md), [1.17.2](docs/release_notes_1.17.2.md), [1.17.1](docs/release_notes_1.17.1.md), [1.17.0](docs/release_notes_1.17.0.md), [1.16.10](docs/release_notes_1.16.10.md), [1.16.9](docs/release_notes_1.16.9.md), [1.16.8](docs/release_notes_1.16.8.md), [1.16.7](docs/release_notes_1.16.7.md), [1.16.6](docs/release_notes_1.16.6.md), [1.16.5](docs/release_notes_1.16.5.md), [1.16.4](docs/release_notes_1.16.4.md), [1.16.3](docs/release_notes_1.16.3.md), [1.16.2](docs/release_notes_1.16.2.md), [1.16.1](docs/release_notes_1.16.1.md), [1.16.0](docs/release_notes_1.16.0.md), [1.15.0](docs/release_notes_1.15.0.md), [1.14.0](docs/release_notes_1.14.0.md), [1.13.0](docs/release_notes_1.13.0.md), [1.12.0](docs/release_notes_1.12.0.md), [1.11.0](docs/release_notes_1.11.0.md), [1.10.0](docs/release_notes_1.10.0.md), [1.9.0](docs/release_notes_1.9.0.md), [1.8.0](docs/release_notes_1.8.0.md), [1.7.0](docs/release_notes_1.7.0.md))

**Building things**
- Web: [web guide](docs/web_guide.md), [GlowWeb tutorial](docs/glowweb_tutorial.md), [WebSockets](docs/websocket.md)
- Data: [PostgreSQL](docs/postgres.md), [tensors](docs/tensor_guide.md), [data and ML modules](docs/ai_libraries.md), [which one to use for machine learning](docs/ai_ml_guide.md), [a small neural network](docs/glowai_tutorial.md)
- Logins and services: [JWT and OAuth](docs/jwt_oauth.md), [Razorpay, WhatsApp, SMS, Google Sheets](docs/services.md)
- Programs and scripts: [concurrency](docs/concurrency_guide.md), [async](docs/async_guide.md), [processes](docs/process_guide.md), [shell scripting](docs/shell_scripting.md), [FFI](docs/ffi_guide.md), [Python and JavaScript](docs/bridge_guide.md), [embedding in C/C++](docs/embedding_guide.md)
- Packages: [writing a package](docs/package_authoring.md), [the ecosystem](docs/ecosystem_guide.md)
- Standard modules (CSV, TOML, YAML, `.env`, templates, Markdown, JSON Schema, URLs, logging, caches, diffs, ...): [the reference](docs/language_reference.md#18-standard-library), and their speed against Python in [benchmarks/libs](benchmarks/libs/README.md)

**Running and shipping**
- [Testing your code with `glowlang test`](docs/testing_your_code.md), [debugger](docs/debugger_guide.md), [profiler](docs/profiler_guide.md), [optimization](docs/optimization_guide.md)
- [Deployment](docs/deployment_guide.md), [production deployment](docs/production_deployment.md), [CI/CD](docs/cicd_setup.md), [WebAssembly](docs/wasm_deployment.md) (experimental)

**Inside GlowLang**
- [Architecture](ARCHITECTURE.md), [runtime internals](docs/runtime_internals.md) (VM, JIT, GC), [testing GlowLang itself](docs/integration_testing.md), [fuzzing](docs/fuzzing.md)

More guides and tutorials: [GlowLang-docs](https://github.com/anshumali19/GlowLang-docs).
Complete example programs: [GlowLang-examples](https://github.com/anshumali19/GlowLang-examples).

## ❓ FAQ

**How do I install GlowLang?**
On Windows, from the [Microsoft Store](https://apps.microsoft.com/detail/9P2D8F466LBX) or with
`winget install --id 9P2D8F466LBX --source msstore`. On Linux and macOS, with the `curl` command
under [Install](#-install).

**How do I run a `.glow` file?**
`glowlang run file.glow`. With no file, `glowlang` opens an interactive REPL.
On Linux and macOS, the REPL saves commands in `~/.glowlang_history` with access
limited to the owner.

**Is GlowLang faster than Python?**
On the benchmarks above it finishes 1.9× to 14.0× sooner than CPython 3.14, startup included. It
is not as fast as compiled languages like C, Go or Rust.

**Is GlowLang like Python?**
Close. Blocks end with `end` instead of depending on indentation, and keywords such as `show`,
`when`, `every` and `blueprint` read like English, while `if`, `else`, `for each`, `class` and
`print` work too.
`//`, `%`, slices, f-strings, comprehensions and named arguments follow Python's rules,
generators work as Python's do, and
`...rest` and `**opts` do what `*args` and `**kwargs` do, and decorators work as Python's do.

**How do I install packages?**
`gdu install <name>` inside your project, then `use "<name>"` in the code. See
[writing a package](docs/package_authoring.md) to publish your own.

**Does it run on Apple silicon and ARM Linux?**
Yes. Releases are built and tested for macOS on Apple silicon and Intel, Linux x64 and Windows
x64, and the JIT also compiles for ARM64 Linux when built from source.

**Is it free for commercial use?**
Yes. GlowLang is open source under the [Apache License 2.0](LICENSE); programs you write in it are
yours to use, distribute or sell under any terms.

**Where do I report a bug or ask a question?**
Open an [issue](https://github.com/anshumali19/GlowLang-core/issues).

## 🔨 Build from source

Needed only to work on GlowLang itself.

### Linux / macOS

```bash
# Ubuntu/Debian dependencies (macOS: brew install flex bison openssl@3 sqlite)
sudo apt-get install gcc make flex bison libsqlite3-dev libssl-dev zlib1g-dev

make                  # bin/glowlang and bin/gdu
./bin/glowlang run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/systems-and-ml/hello.glow
make test             # output-checked test suite (scripts/run-tests.sh)
```

### Windows (x64)

Requirements: Visual Studio 2022+ Build Tools (C++), `win_flex` / `win_bison`
(`winget install WinFlexBison.win_flex_bison`), and vcpkg with
`openssl:x64-windows-static sqlite3:x64-windows-static zlib:x64-windows-static`.

```powershell
.\build.bat                      # builds and signs bin\glowlang.exe (see scripts\build-windows.ps1)
.\bin\glowlang.exe run APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG\softwares\systems-and-ml\hello.glow
.\run_all_tests.bat              # the output-checked test suite
```

`build.bat -NoSign` skips signing. The build signs with a self-signed development certificate,
which other machines do not trust, so Smart App Control (when enabled) may block a fresh build.

## 🧪 Testing

Every `tests/*.glow` program runs with a timeout; the runner checks its exit code, compares its
output line by line with `tests/expected/<name>.out`, and checks listed lines in its stderr.

```bash
make test                                   # Linux/macOS
GLOW_NOJITEXEC=1 ./scripts/run-tests.sh     # the same suite with the JIT off
GLOWLANG_GC_STRESS=1 ./scripts/run-tests.sh # collect garbage constantly
make test-sanitized                         # ASan + TSan builds
make fuzz-all                               # fuzz harnesses
```

```powershell
.\scripts\run-tests.ps1                     # Windows
```

CI builds and tests every change on Linux, macOS and Windows, plus interpreter-only, GC-stress
and AddressSanitizer runs on Linux and PostgreSQL and WebSocket integration tests. Each release
is built and tested on all four release platforms, and the published downloads are tested again
after release.

## 📦 Project structure

```
GlowLang/
├── src/                    # Runtime (C)
│   ├── glowlang.y          # Parser (Bison)
│   ├── glowlang.l          # Lexer (Flex)
│   ├── compiler.c          # Bytecode compiler
│   ├── opt.c               # Bytecode optimizer
│   ├── vm.c                # Virtual machine, threads, GIL
│   ├── jit.c               # JIT compiler (x86-64 and ARM64)
│   ├── jit_loops*.h        # Its fast copies of hot loops
│   ├── gc.c                # Generational garbage collector
│   ├── stdlib.c            # Native standard library
│   ├── regex.c             # Regular expressions
│   └── lsp.c               # Language server
├── lib/                    # Libraries written in GlowLang
├── tests/                  # Test programs; expected output in tests/expected/
├── benchmarks/             # Benchmark programs, runners and results
├── book/                   # "Programming in GlowLang" official book & reader
├── APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/ # Showcase apps, webapps, tools and Playground Studio
├── editors/                # Editor integrations
├── tools/                  # gdu, debugger, profiler, inspector, fuzzers
├── docs/                   # Documentation
└── Makefile / CMakeLists.txt
```

```
Source (.glow) → Lexer → Parser → AST → Compiler → register bytecode → Optimizer
    → Interpreter ⇄ JIT (functions after 5 calls, loops after 1000 iterations,
                   fast copies of loops after 10,000)
    → generational GC
```

## 🤝 Contributing

1. Fork the repository
2. Create a branch: `git checkout -b feature/amazing`
3. Run the tests: `make test` (or `.\run_all_tests.bat` on Windows)
4. Commit, push, and open a pull request

See [CONTRIBUTING.md](CONTRIBUTING.md).

## 📄 License

GlowLang is open source under the **[Apache License, Version 2.0](LICENSE)**.

- Use, modify and distribute it for free, including in commercial work. Programs you write in GlowLang are yours to license or sell however you like.
- Read, fork and contribute back (see [CONTRIBUTING.md](CONTRIBUTING.md)).
- Under Section 6 of the license, the name "GlowLang" and its logos remain the marks of Anshumali Sharma and Anamika Mukherjee (see [NOTICE](NOTICE)).

---

<p align="center">
  Built with ❤️ by <a href="https://github.com/anshumali19">Anshumali</a> &amp; <a href="https://github.com/Anamika-codes">Anamika</a>
</p>
