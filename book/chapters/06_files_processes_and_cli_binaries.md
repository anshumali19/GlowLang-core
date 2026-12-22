# Chapter 6: Files, Regular Expressions, Subprocesses, and CLI Binaries

Shell scripts start out convenient and fall apart as soon as filenames contain spaces, regular expressions grow subtle, JSON or TOML files enter the picture, or the script needs to run identically on Linux, macOS, and Windows. GlowLang's `fs`, `os`, `re`, `cli`, `process`, and format libraries replace fragile shell pipelines with cross-platform code that packages into a single native executable via `glowlang package`.

---

## 6.1 Filesystem and Path Operations (`fs`)

`fs` is a built-in global module implemented in C (`src/stdlib.c` and `src/process.c`, using wide UTF-16 Win32 APIs on Windows so Unicode paths work identically across platforms).

### Path Manipulation Without String Surgery

Never glue paths together with `"/"` by hand. Use `fs.join`, `fs.dirname`, `fs.basename`, `fs.extension`, and `fs.abspath`:

```glow
let p = fs.join("var", "log", "glowlang", "access.2026.log")
show "Joined:   ", p
show "Dirname:  ", fs.dirname(p)
show "Basename: ", fs.basename(p)
show "Extension:", fs.extension(p)
```

- `fs.join(...parts)` joins any number of segments; if a later segment is an absolute path, earlier segments are discarded just as in POSIX/Python `path.join`.
- `fs.abspath(path)` resolves `.` and `..` lexically against `os.cwd()` without requiring the target to exist on disk.

### Reading, Writing, Walking, and Safe Cleanup

- `fs.read(path)` returns the file's contents as a `string`, or **`none` if the file does not exist or cannot be opened**. Always check `content is none` when reading user-supplied paths!
- `fs.write(path, text)` and `fs.append(path, text)` create or update files and throw an error if the directory does not exist or permissions fail.
- `fs.mkdir(path)` creates one directory; `fs.mkdirs(path)` creates all missing parent directories (`mkdir -p`).
- `fs.list(path)` (alias `fs.readdir`) returns non-hidden entry names in `path`; `fs.walk(dir)` returns a sorted list of every file path recursively under `dir`; `fs.glob(pattern)` expands `*`, `?`, `[abc]`, `[!abc]`, and recursive `**` globs.
- `fs.remove(path)` deletes one file or empty directory; `fs.remove_all(path)` recursively deletes a directory tree without following symlinks or Windows junctions, and explicitly refuses dangerous roots (`/`, `.`, `..`, `C:\`).

Always clean up temporary directories inside a `finally` block:

```glow
let work = fs.join(os.temp_dir(), f"glow_ch6_{os.pid()}")
fs.mkdirs(fs.join(work, "logs", "archive"))

try:
    fs.write(fs.join(work, "logs", "app.log"), "INFO boot\nERROR disk full\n")
    fs.write(fs.join(work, "logs", "archive", "old.log"), "INFO ok\n")

    let found = fs.walk(work)
    show "Files walked:", len(found)

    let info = fs.stat(fs.join(work, "logs", "app.log"))
    show "Is dir:", info["is_dir"], "Bytes:", info["size"] > 0
finally:
    when fs.exists(work):
        fs.remove_all(work)
    end
end
```

---

## 6.2 Operating System Environment, Time, and Streams (`os`)

The built-in `os` module exposes process metadata, environment variables, standard streams, and timers:

- **Arguments & Platform:** `os.args` (list of CLI strings passed after `<script.glow>`), `os.script` (path of the running script), `os.platform` (`"linux"`, `"macos"`, `"windows"`, or `"unix"`), `os.pid()`, `os.cpu_count()`.
- **Environment:** `os.getenv(name, default = none)` reads one variable; `os.env()` with no arguments returns a `dict` copy of the entire process environment; `os.setenv(name, val)` and `os.unsetenv(name)` mutate the environment.
- **Streams:** `os.isatty(fd)` (`0` stdin, `1` stdout, `2` stderr), `os.read_stdin()` (reads stdin until EOF, releasing the GIL), `os.write(...)` (stdout without newline), `os.eprint(...)` (stderr with newline), `os.ewrite(...)` (stderr without newline).
- **Clocks & Sleeping:**
  - `os.time()` returns Unix epoch **seconds** as a microsecond-precision `float`.
  - `os.format_time(fmt, timestamp)` formats a Unix timestamp in local time, with the format codes of `datetime` (an unknown code raises an error) *(note the parameter order: format string first, timestamp second!)*.
  - `os.sleep(ms)` sleeps for `ms` **milliseconds** (integer or float), releasing the GIL so other threads keep running.

```glow
show "Platform valid:", os.platform in ["linux", "macos", "windows", "unix"]
show "CPU cores >= 1:", os.cpu_count() >= 1
show "Fallback env:  ", os.getenv("GLOW_NONEXISTENT_VAR_99", "default_val")
```

---

## 6.3 Linear-Time Regular Expressions (`lib/re.glow`)

The matcher in `src/regex.c` backtracks. It remembers which pairs of
split instruction and text position already failed. This bounds the
worst-case matching time by O(pattern length times text length).

### Supported Pattern Syntax

- Character classes (`[a-z0-9_]`, `[^...]`, POSIX `[:digit:]`), shorthand escapes (`\d`, `\D`, `\w`, `\W`, `\s`, `\S`), word boundaries (`\b`, `\B`), anchors (`^`, `$`), dot (`.`).
- Alternation (`|`), greedy and lazy quantifiers (`*`, `+`, `?`, `{m,n}`, `*?`, `+?`, `??`, `{m,n}?`).
- Numbered capturing groups `(...)`, named groups `(?<name>...)` or `(?P<name>...)`, non-capturing `(?:...)`, and leading `(?i)` for case-insensitive matching.

*(Remember from Chapter 2: because `"..."` preserves unknown `\x` escapes verbatim, you write `"\d+"`, not `"\\d+"`, except `\\` when matching a literal backslash!)*

### `RegexMatch` and Replacement Callbacks

`re.find(pattern, text)` and `re.fullmatch(pattern, text)` return either `none` or a `RegexMatch` object:

- `m.text` — the entire matched substring (`== m.group(0)`).
- `m.start` and **`m.stop`** — byte offsets into `text` *(named `.stop` rather than `.end` because `end` is a GlowLang keyword!)*.
- `m.groups` — list of captured strings (`none` for an unmatched optional group).
- `m.named` — dict of named captures (`m.group("year")`).

`re.replace(pattern, text, replacement, count = 0)` accepts either a template string (`"\1"`, `"\g<name>"`) **or a callback function `func(match)`**:

```glow
import "re"

let line = "2026-12-05T14:22:09Z status=502 latency=184ms"
let m = re.find("(?<date>\\d{4}-\\d{2}-\\d{2})T\\S+ status=(\\d+) latency=(\\d+)ms", line)

when m is not none:
    show "Date:", m.group("date"), "Status:", m.group(2), "Span:", m.start, m.stop
end

# Redact hex tokens or double embedded integers with a callback:
let doubled = re.replace("\\d+", "ports 80 and 443", lambda(hit):
    return str(int(hit.text) * 2)
end)
show doubled
```

When a pattern runs inside a hot loop, compile it once outside the loop with `let pat = re.compile(...)` and call `pat.find(line)` / `pat.replace(line, ...)`.

---

## 6.4 Structured Data: JSON, CSV, TOML, YAML, and `.env`

GlowLang ships native C JSON parsing alongside pure-GlowLang RFC-compliant readers and writers for CSV, TOML 1.0, YAML, INI, and `.env` files:

```glow
import "csv"
import "toml"
import "yaml"
import "dotenv"

# 1. RFC 8259 JSON (built-in C parser & serializer)
let j = json.parse("{\"service\": \"billing\", \"retries\": 3}")
show "JSON:", j["service"], j["retries"]

# 2. CSV (handles quoted commas and header-mapped dicts)
let rows = csv.parse_dicts("sku,name,qty\nA1,\"Cable, USB-C\",25\nB2,Adapter,10\n")
show "CSV row 0:", rows[0]["name"], rows[0]["qty"]

# 3. TOML 1.0 (tables, inline tables, arrays of tables)
let t_cfg = toml.parse("""
[server]
host = '127.0.0.1'
ports = [8080, 8081]
""")
show "TOML:", t_cfg["server"]["host"], t_cfg["server"]["ports"]

# 4. YAML (anchors & aliases, block scalars, mappings)
let y_cfg = yaml.parse("""
defaults: &base
  timeout: 5
worker:
  <<: *base
  concurrency: 4
""")
show "YAML:", y_cfg["worker"]["timeout"], y_cfg["worker"]["concurrency"]

# 5. Dotenv (.env key=value text)
let env_map = dotenv.parse("DB_HOST=localhost\nDB_PORT=5432\n# comment\n")
show "Dotenv:", env_map["DB_HOST"], env_map["DB_PORT"]
```

> **TOML serialization rule:** The TOML 1.0 specification has no `null` type. Passing a dict containing `none` to `toml.stringify(cfg)` raises an error rather than inventing non-standard syntax; omit keys whose value is `none` or use JSON/YAML when `null` is required.

---

## 6.5 Command-Line Argument Parsing and Tables (`lib/cli.glow`)

`lib/cli.glow` provides `ArgParser`, `TextTable`, `ColorOutput`, `ProgressBar`, and `Prompt`:

- `ArgParser(name, description)` declares boolean `.flag("--verbose", help, "-v")`, valued `.option("--limit", help, default, "-n")` (accepting both `--limit 10` and `--limit=10`), `.positional(name, help, default)`, and `.subcommand(name, help)`.
- `.parse(arg_list)` returns a parsed `dict` (or throws on invalid flags, ideal for unit tests); `.parse_or_exit()` reads `os.args`, prints `--help` and exits `0`, or prints an error with usage to `stderr` and exits `2`.

```glow
use "lib/cli.glow"

let parser = ArgParser("logsum", "Summarize service log files")
parser.flag("--json", "Emit JSON summary", "-j")
parser.option("--top", "Number of top errors", "5", "-t")
parser.positional("logfile", "Path to log file")

let parsed = parser.parse(["-j", "--top=3", "/var/log/app.log"])
show parsed["--json"], parsed["--top"], parsed["logfile"]

let tbl = TextTable()
tbl.set_headers(["Level", "Count"])
tbl.add_row(["ERROR", "12"])
tbl.add_row(["INFO", "940"])
show tbl.to_string().trim()
```

---

## 6.6 Subprocesses and Pipes (`process`)

The native `process` module (`src/process.c`) runs external programs safely across POSIX and Windows.

### Security Rule: Always Pass an Argument List, Never a Shell String

When `process.run(cmd, opts)` receives a **`list` of strings** (`[prog, arg1, arg2]`), it executes `prog` directly (`execvp` on Unix, safely escaped `CreateProcessW` on Windows with `.bat`/`.cmd` metacharacter validation) **without invoking `/bin/sh` or `cmd.exe`**. Spaces, quotes, semicolons, `$()`, and backticks in user-supplied arguments are passed literally and can never cause shell command injection!

`process.run` returns a result dict with five keys:

- `"code"` — integer exit status
- `"ok"` — `true` iff `"code" == 0` and not timed out
- `"timed_out"` — `true` if killed after `opts["timeout"]` seconds (kills the **entire process tree** via Windows Job Objects or POSIX process groups!)
- `"stdout"` and `"stderr"` — captured output strings

```glow
let r = process.run(
    [process.executable, "--version"],
    {"timeout": 5.0}
)
show r["ok"], r["timed_out"], r["stdout"].trim().starts_with("GlowLang")
```

### Interactive Bidirectional Processes (`process.start`)

For long-lived worker processes or streaming protocols (such as `glowlang --lsp`), `process.start(cmd, opts)` spawns the child asynchronously and returns an integer handle:

- `process.send(h, text)` writes to child `stdin`; `process.close_input(h)` closes `stdin` (sending EOF).
- `process.read_line(h, timeout_sec)` reads one line without `\r\n`; `process.read_all(h, timeout_sec)` reads until EOF.
- `process.wait(h, timeout_sec)` waits for exit (`timeout = 0` polls without blocking); `process.close(h)` kills if still alive and frees the handle.
- Note that `process.start` allows `stderr` to be `"inherit"` (default) or `"null"`, and intentionally rejects `stderr: "pipe"` so a child filling an unread `stderr` buffer can never deadlock `stdout` reads.

---

## 6.7 Compiling Standalone Executables (`glowlang package`)

Save the `ArgParser` and `TextTable` listing above as `tools/logsum.glow`
in a core checkout. Create the output directory before packaging.

```bash
mkdir -p dist
glowlang package tools/logsum.glow -o dist/logsum
./dist/logsum
```

The sample passes a fixed list to `parser.parse`. It prints
`true 3 /var/log/app.log` followed by the table. To read arguments
from the command line, pass `os.args` to the parser instead.

### How `glowlang package` Works Internally

`glow_package()` (`src/glowlang.y`) recursively scans your entry `.glow` file and every `use "..."` / `import "..."` module it references (both your own local `.glow` files and standard `lib/*.glow` modules). It copies a clean runtime binary, appends each source module as `[key_len][key][size][bytes]`, writes the total archive byte count plus the 12-byte magic footer `"GLOW_ARCHIVE"`, and marks the output executable.

When a user runs `./dist/logsum --top 5 app.log`, `glow_main` detects the `"GLOW_ARCHIVE"` trailer at startup, mounts the embedded modules in memory, sets `os.args` to `["--top", "5", "app.log"]`, and runs your entry module directly.

To cross-package for another operating system or CPU architecture from any machine (Linux, macOS, or Windows), pass `--target`:

```bash
glowlang package tools/logsum.glow --target linux-x64 -o dist/logsum-linux
glowlang package tools/logsum.glow --target macos-arm64 -o dist/logsum-macos
glowlang package tools/logsum.glow --target windows-x64 -o dist/logsum.exe
```

`--target` downloads and caches the matching release runtime under `~/.glowlang/runtimes/<version>/<target>/` and bundles your bytecode-ready sources onto it without needing a cross-C compiler.

---

## 6.8 Summary

- Use `fs.join`, `fs.dirname`, `fs.basename`, `fs.walk`, and `fs.glob` for cross-platform paths, check `fs.read(p) is none` for missing files, and remove temp folders inside `finally:`.
- `re` guarantees linear-time matching; `RegexMatch` uses `.stop` (not `.end`), and `re.replace` accepts both string templates and transformation functions.
- Pass arguments separately in a list to `process.run` or `process.start`. Check the executable and its options before running it.
- `glowlang package` bundles your script and its imported `.glow` modules onto the runtime binary for distribution. External data files and native libraries still need to be available.
