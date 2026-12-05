# Chapter 5: Errors, Context Managers, Modules, and Testing

Reliable software depends on three guarantees: failures carry exact context and cannot skip cleanup code, external resources close deterministically even when an exception unwinds the call stack, and automated tests verify every branch in isolation. This chapter covers GlowLang's exception machinery, the `with` context protocol, the module loader and `gdu` package manager, and the built-in test runner.

---

## 5.1 Exceptions: `try`, `catch`, `finally`, and `throw`

### Throwing Any Value

`throw expr` raises an exception immediately and begins unwinding VM frames until an enclosing `try` handler catches it (or, if uncaught, prints a formatted stack trace to `stderr` and exits with code `1`).

While built-in runtime errors throw descriptive strings (such as `"division by zero"` or `"sqlite: UNIQUE constraint failed"`), `throw` accepts **any GlowLang value** — strings, structured dicts, enums, or custom blueprint instances:

```glow
blueprint ApiError:
    action init(status, code, message):
        self.status = status
        self.code = code
        self.message = message
    end

    action to_string():
        return f"ApiError({self.status} {self.code}: {self.message})"
    end
end

func require_positive(name, val):
    when val <= 0:
        throw ApiError(400, "INVALID_AMOUNT", f"{name} must be > 0, got {val}")
    end
    return val
end

try:
    require_positive("quantity", -3)
catch err:
    when is_a(err, ApiError):
        show err.status, err.code, err.message
    otherwise:
        show "Unexpected:", err
    end
end
```

### The Three Valid `try` Block Forms

GlowLang's grammar (`src/glowlang.y:720-723`) accepts three `try` structures:

1. **`try: ... catch err: ... end`** *(note: `catch` always requires a variable name `err`; bare `catch:` is a syntax error)*
2. **`try: ... catch err: ... finally: ... end`**
3. **`try: ... finally: ... end`** *(cleanup without catching)*

### `finally` Unwinding Guarantees

The compiler maintains an exception table and an unwind stack (`try_unwind` in `src/compiler.c:1664-1765`) so a `finally` block runs under **every** exit path:

- Normal completion of the `try` or `catch` block;
- An uncaught exception (after `finally` finishes, the original exception and its original source line/stack trace continue propagating automatically);
- A new exception thrown inside `catch`;
- An early `return`, `stop`, or `skip` inside `try` or `catch`!

```glow
let events = []

func compute_with_audit(divisor):
    try:
        events.push("try")
        return 100 / divisor
    catch err:
        events.push("catch: " + str(err))
        return -1
    finally:
        events.push("finally")
    end
end

show compute_with_audit(4), events
events.clear()
show compute_with_audit(0), events
```

---

## 5.2 Deterministic Cleanup with `with`

Writing `try: ... finally:` by hand every time you open a database, acquire a mutex, or consume a generator is repetitive. The `with` statement automates acquisition and teardown (`with_one` in `src/glowlang.y:455-517`):

```
with resource_expr as name:
    ...
end
```

The `as name` part is optional (`with lock:`), and multiple comma-separated items (`with r1 as a, r2 as b:`) nest from left to right, entering `r1` then `r2` and exiting `r2` then `r1`.

### The Exact `with` Protocol (`enter`, `exit`, `close`)

GlowLang does **not** use Python's `__enter__` / `__exit__` double-underscore names. Instead, `__glow_with_enter` and `__glow_with_exit` (`src/stdlib.c:7490-7559`) check three tiers in order:

1. **Built-in `SQLiteHandle` and `Generator` objects:**
   `enter` yields the handle or generator itself; `exit` calls `sqlite.close(db)` or `gen.close()` and never suppresses exceptions.
2. **Blueprint instances defining `exit(error)` (or zero-argument `exit()`), plus optional `enter()`:**
   - If `enter()` exists on the instance, `with` calls `inst.enter()` and binds its return value to the `as` variable; if `enter()` is omitted, the instance itself is bound. *(If `enter()` throws, neither the body nor `exit` runs.)*
   - When the block finishes normally (or via `return` / `stop` / `skip`), `exit(none)` (or `exit()`) runs.
   - When the body throws an exception `err`, `exit(err)` runs. If `exit(err)` returns a **truthy** value (`true`), the exception is **suppressed**; if it returns `false` or `none`, the original exception is rethrown with its original stack trace!
3. **Blueprint instances defining `close()` (without `exit`):**
   `with` binds the instance (or `inst.enter()` if present) and calls `inst.close()` on exit without suppressing exceptions.

Here is a complete custom SQLite savepoint context manager demonstrating `enter()` and `exit(error)` rollback on failure:

```glow
blueprint Savepoint:
    action init(db, name):
        self.db = db
        self.name = name
    end

    action enter():
        sqlite.exec(self.db, "SAVEPOINT " + self.name)
        return self.db
    end

    action exit(err):
        when err is none:
            sqlite.exec(self.db, "RELEASE SAVEPOINT " + self.name)
        otherwise:
            sqlite.exec(self.db, "ROLLBACK TO SAVEPOINT " + self.name)
            sqlite.exec(self.db, "RELEASE SAVEPOINT " + self.name)
        end
        return false   # Propagate any exception after rolling back
    end
end

with sqlite.open(":memory:") as db:
    sqlite.exec(db, "CREATE TABLE ledger (item TEXT, amount INTEGER)")
    sqlite.exec(db, "INSERT INTO ledger VALUES (?, ?)", ["opening", 500])

    try:
        with Savepoint(db, "sp_batch"):
            sqlite.exec(db, "INSERT INTO ledger VALUES (?, ?)", ["debit", -200])
            throw "payment gateway rejected charge"
        end
    catch err:
        show "Rolled back batch:", err
    end

    show "Surviving rows:", sqlite.query(db, "SELECT item, amount FROM ledger")
end
```

---

## 5.3 Modules (`use` / `import`) and Package Management (`gdu`)

### How `use "..."` and `import "..."` Work

In GlowLang, `use "path"` and `import "path"` compile to the **exact same `OP_USE_FILE` instruction** (`src/glowlang.y:672-673`). *(Remember: `use TraitName` without quotes mixes a trait into a `blueprint`, whereas `use "module"` or `import "module"` loads a file.)*

When `use "foo"` executes, `glow_open_module_path` (`src/vm.c:1699`) searches in a deterministic order (appending `.glow` automatically when omitted):

1. **Relative to the importing `.glow` file's directory** (so helper files next to an application script resolve regardless of the process's current working directory);
2. **Relative to the current working directory**;
3. **Installed project packages** in `.glow_pkg/<name>.glow`;
4. **The GlowLang standard library** (`lib/<name>.glow`, located relative to the `glowlang` binary or `./lib`).

Each resolved module path is loaded **at most once** per run (subsequent `use` / `import` statements for an already-loaded module return immediately). Top-level definitions (`func`, `blueprint`, `trait`, `enum`, `let`) in an imported module execute in the shared module/global environment. Well-structured library modules follow two conventions seen throughout `lib/*.glow`:

- **Namespace dict modules** (such as `lib/formatter.glow`, `lib/url.glow`, `lib/markdown.glow`, `lib/retry.glow`) prefix internal helpers with `_` (`func _url_split(...)`) and export a single clean dictionary (`let url = {"parse": url_parse, "build": url_build, ...}`).
- **Blueprint modules** (such as `lib/web.glow` and `lib/cli.glow`) export PascalCase blueprints (`Server`, `Router`, `ArgParser`, `TextTable`).

### Managing Dependencies with `gdu`

GlowLang ships with `gdu` (`tools/gdu/gdu.c`), a native package manager with semantic version resolution, lockfiles, and SHA-256 integrity checks:

| Command | Action |
|---|---|
| `gdu init` | Creates a starter `Glow.deps` manifest in the current folder |
| `gdu add <pkg>[@constraint]` | Adds a dependency (`^1.2.0`, `~1.2.0`, `>=1.0.0`, or `latest`) and installs it into `.glow_pkg/` |
| `gdu install` (alias `gdu i`) | Resolves `Glow.deps`, verifies checksums against `Glow.lock`, and populates `.glow_pkg/` |
| `gdu verify` | Recomputes SHA-256 digests of every file in `.glow_pkg/` against `Glow.lock` |
| `gdu list` / `gdu outdated` / `gdu info <pkg>` | Inspects installed and locked package versions |
| `gdu remove <pkg>` | Removes a package from `Glow.deps` and `.glow_pkg/` |

---

## 5.4 Writing and Running Automated Tests

GlowLang provides three levels of testing support, from lightweight inline assertions up to isolated multi-file test suites.

### 1. Built-in `assert(condition, message = none)`

Available globally without imports, `assert` checks `value_truthy(condition)` and throws `"Assertion failed"` (or your custom `message`) when falsy:

```glow
func gcd(a, b):
    a = abs(a)
    b = abs(b)
    while b != 0:
        a, b = [b, a % b]
    end
    return a
end

assert(gcd(54, 24) == 6, "gcd of 54 and 24 must be 6")
assert(gcd(0, 13) == 13, "gcd with 0 must return other operand")
show "gcd assertions passed"
```

### 2. Project Test Suites with `glowlang test`

Running `glowlang test` (implemented in `lib/testrunner.glow`) recursively discovers every `test_*.glow` and `*_test.glow` file in your project (skipping hidden directories) and runs each file in its **own isolated child process**:

1. Top-level setup code in the test file runs once.
2. Every zero-argument top-level function whose name starts with `test_` (`func test_empty_input():`, `func test_invalid_signature():`) is called in turn and timed in milliseconds.
3. A `test_*` function passes if it returns normally and fails (without aborting sibling `test_*` functions!) if an `assert` or `throw` escapes it.

### 3. Structured Suites with `lib/testing.glow`

When you want explicit assertion helpers (`assert_equal`, `assert_not_equal`, `assert_true`, `assert_false`, `assert_throws`) inside a standalone script, import `lib/testing.glow`:

```glow
use "lib/testing.glow"

func parse_percentage(text):
    let cleaned = text.trim().remove_suffix("%")
    when not cleaned.is_number():
        throw "not a percentage: " + text
    end
    let v = float(cleaned)
    when v < 0 or v > 100:
        throw "out of range: " + str(v)
    end
    return v
end

assert_equal(parse_percentage(" 42.5% "), 42.5, "trims spaces and %")
assert_equal(parse_percentage("0%"), 0, "accepts zero")
assert_throws(lambda(): parse_percentage("abc"), "rejects non-numeric text")
assert_throws(lambda(): parse_percentage("140%"), "rejects > 100")
show "All 4 percentage checks passed"
```

### Diagnostic Stack Inspection (`debug`)

Inside tricky error paths or custom test helpers, `debug.stacktrace()` returns the active call stack as a formatted string without throwing an error, while `os.gc_info()` reports live heap bytes (`{"allocated": int, "threshold": int}`).

---

## 5.5 Summary

- `throw` accepts strings, dicts, or custom blueprint instances; `try` supports `catch err:`, `finally:`, or both, and `finally` always runs even across `return`, `stop`, `skip`, and uncaught exceptions.
- `with expr as var:` manages `SQLiteHandle`, `Generator`, `close()` objects, and `enter()` / `exit(error)` context managers cleanly.
- `use "mod"` and `import "mod"` execute once per resolved file, searching relative to the importer first, then CWD, `.glow_pkg/`, and `lib/`.
- `glowlang test` runs every `test_*.glow` / `*_test.glow` file in an isolated process and executes every zero-argument `func test_*():`.

With the entire core language under your belt, Part II moves into building production software: single-binary CLI tools, SQLite and PostgreSQL databases, GlowWeb HTTP/WebSocket servers, concurrent worker pools, native C FFI, and C host embedding.
