# Chapter 3: Functions, Scoping, Closures, Decorators, and Generators

Functions in GlowLang are first-class values compiled to register bytecode. Under the surface, the compiler hoists local variables into fixed frame slots, rewrites default arguments and decorators into ordinary bytecode, packages lexical captures into `Closure` objects, and transforms any function containing `yield` into a resumable generator coroutine. Understanding how each of those mechanisms works makes scoping, recursion, higher-order programming, and lazy pipelines completely transparent.

---

## 3.1 Defining and Calling Functions

Named functions begin with `func` (or its aliases `action` and `can`), followed by a parameter list, a colon, the body lines, and `end`:

```glow
func clamp(val, lo, hi):
    when val < lo:
        return lo
    eif val > hi:
        return hi
    end
    return val
end

show clamp(-5, 0, 100), clamp(42, 0, 100), clamp(250, 0, 100)
```

Every function returns a value:

- `return expr` evaluates `expr` and returns it immediately.
- A bare `return` (with no expression) returns `none`.
- Reaching `end` without executing a `return` returns `none`.

---

## 3.2 Parameters, Defaults, Variadics, and Keyword Arguments

A parameter list follows a strict left-to-right order (`src/glowlang.y:755-772`):

```
func example(required, optional = default_expr, ...rest, **opts):
```

1. **Positional / default parameters** (`a`, `b = expr`)
2. **At most one rest parameter** (`...rest`), which collects extra positional arguments into a `list`
3. **At most one options parameter** (`**opts`), which must come very last and collects extra `name = value` keyword arguments into a `dict`

### How Default Values Actually Work

In Python, mutable default arguments (`def f(xs=[]):`) are evaluated once when `def` runs and famously leak state across calls. GlowLang avoids that bug by lowering parameter defaults into statements at the top of the function body (`with_param_defaults` in `src/glowlang.y:34-47`):

```glow
# What you write:
func append_tag(tag, bag = []):
    bag.push(tag)
    return bag
end

# Each call with bag omitted allocates a fresh empty list:
show append_tag("v1")
show append_tag("v2")
```

Because `b = expr` lowers to `when b == none: b = expr end`, two exact consequences follow:

1. **Fresh evaluation per call:** `bag = []` or `now = os.time()` runs fresh each time the parameter is omitted.
2. **Explicit `none` triggers the default:** Calling `append_tag("v3", none)` behaves identically to `append_tag("v3")`.
3. **Omitted parameters without defaults become `none`:** If you define `func pair(a, b):` and call `pair(10)`, `b` receives `none` (GlowLang does not raise a missing-argument error). Conversely, passing **more** positional arguments than a non-variadic function accepts raises `pair() takes 2 arguments but 3 were given` (up to 255 arguments per call).

### `...rest`, `**opts`, Spreads, and Keyword Calls

At a call site, positional arguments come first (including `...list_or_set` spreads), followed by `name = value` keyword arguments and `**dict` spreads:

```glow
func request_summary(method, path, ...middlewares, **headers):
    return {
        "route": f"{method} {path}",
        "mw_count": len(middlewares),
        "headers": headers
    }
end

let base_mw = ["auth", "cors"]
let extra_hdrs = {"Accept": "application/json"}

let info = request_summary(
    "POST",
    "/v1/orders",
    ...base_mw,
    "rate_limit",
    Host = "api.local",
    **extra_hdrs
)
show info["route"], info["mw_count"], info["headers"]["Host"]
```

> **Note on built-in C functions:** Named keyword arguments (`name = value`) work on all GlowLang functions, lambdas, methods, `super` calls, and blueprint constructors. Built-in native C functions (such as `sorted(xs, key_fn, true)` or `int("ff", 16)`) take positional arguments only.

---

## 3.3 Anonymous Functions (`lambda`)

GlowLang supports two `lambda` forms (`src/glowlang.y:863`), and confusing them is a common syntax error if you do not know the rule:

### 1. Single-Line Expression `lambda`
`lambda(params): expr` evaluates a **single expression** and returns its value implicitly. Do **not** write `return` or `end` on a single-line lambda:

```glow
let add = lambda(a, b = 10): a + b
show add(5), add(5, 20)
```

### 2. Multi-Line Block `lambda`
When a lambda needs multiple statements, loops, `let` bindings, or explicit `return`, put a newline immediately after `:` and close the block with `end`:

```glow
let normalize = [
    "  Ada Lovelace ",
    "   ",
    "Alan Turing\n"
].map(lambda(raw):
    let cleaned = raw.trim().lower()
    when cleaned == "":
        return "(empty)"
    end
    return cleaned.replace(" ", "_")
end)

show normalize
```

Notice that multi-line `lambda` blocks work cleanly even inside `(...)`, `[...]`, and `{...}`: the lexer temporarily pushes and resets its bracket-depth counter after `lambda(...):` so newlines separate statements inside the lambda until `end` restores the outer bracket depth.

---

## 3.4 Variable Scoping and Function-Level Hoisting

### Function Scope, Not Block Scope

GlowLang scopes local variables to the **enclosing function or lambda**, not to individual `when`, `while`, `for`, `try`, or `match` blocks (`hoist_locals` in `src/compiler.c:579-625`). Before compiling a function's body, the compiler scans its entire AST (stopping at nested functions, lambdas, classes, traits, and `whenever` blocks) and assigns every local variable a dedicated register slot initialized to `none`.

As a result, a variable assigned inside a `when` branch or loop remains in scope for the rest of that function, and reading a hoisted local before its assignment executes yields `none` rather than raising an undefined-variable error:

```glow
func parse_mode(flag):
    when flag == "fast":
        let workers = 8
    otherwise:
        workers = 2
    end
    return workers
end

show parse_mode("fast"), parse_mode("safe")
```

### The Exact Local vs. Global Resolution Rules

When code **inside a function, method, or lambda** writes to a variable name `x`:

1. **`let x = expr` always targets a local variable** in the current function, shadowing any outer variable or global of the same name.
2. **Bare `x = expr`** (as well as `x += expr`, loop variables, and `catch x`) resolves in four steps:
   - **Step 1:** If `x` is already a local of the current function, it updates that local register.
   - **Step 2:** Otherwise, if `x` is a local of an enclosing function (`is_outer_local`), it updates the closure's captured variable.
   - **Step 3:** Otherwise, if `x` was **declared at top level above this function** (`global_is_declared`), it mutates that global variable!
   - **Step 4:** Otherwise, it creates a **local variable** in the current function.

Let's see Steps 1, 3, and 4 side by side:

```glow
let requests_served = 0   # Declared at top level ABOVE record_hit()

func record_hit():
    requests_served += 1  # Mutates the global declared above
    let requests_local = 100
    return requests_local
end

func isolated():
    let requests_served = 999  # `let` always shadows locally; global is untouched!
    return requests_served
end

record_hit()
record_hit()
show "Shadowed:", isolated()
show "Global:  ", requests_served
```

> **Rule of thumb:** Declare module-level state at the top of the file with `let` before the functions that update it, and always write `let` inside functions when introducing a fresh local variable so it never collides with a global added higher in the file later.

---

## 3.5 Closures and Captured State

Both `lambda` expressions and nested `func` definitions create `Closure` objects (`OBJ_CLOSURE` in `src/vm.c:4091-4131`). A returned closure retains its captured variables across calls, and mutating a captured variable updates that closure's internal `captured_values` array:

```glow
func make_accumulator(initial = 0):
    let total = initial
    return lambda(delta):
        total += delta
        return total
    end
end

let acct = make_accumulator(100)
show acct(25), acct(-10), acct(5)
```

### Crucial Implementation Detail: Value-Copied Captures vs. Shared Cells

When `OP_LAMBDA` constructs a `Closure` at runtime, it **copies the current `Value`s** of the enclosing function's registers into `closure->captured_values[]`; it does **not** allocate heap indirection cells shared back with the enclosing stack frame or sibling closures.

That design makes single-closure creation and variable reads fast, with one concrete rule you must know when creating **multiple closures that need to coordinate**:

- If two closures capture a primitive (`let count = 0`) and mutate `count = count + 1`, each closure mutates **its own copy** of `count`.
- When two sibling closures (or a closure and its creator) must share mutable state, **wrap that state in a dict (`let state = {"count": 0}`), list, or blueprint instance** so both closures hold a reference to the same heap object:

```glow
func make_counter_pair(start = 0):
    let state = {"value": start}
    let inc = lambda():
        state["value"] += 1
        return state["value"]
    end
    let reset = lambda():
        state["value"] = start
        return state["value"]
    end
    return [inc, reset]
end

let inc, reset = make_counter_pair(10)
show inc(), inc(), reset(), inc()
```

---

## 3.6 Function and Method Decorators (`@`)

Any `func` (or method inside a `blueprint` / `trait`) may be preceded by one or more `@decorator` lines (`src/compiler.c:690-785`). A decorator is simply a callable that accepts a function and returns a replacement callable.

### Evaluation Order and Recursive Calls

When decorators are stacked:

```glow
func with_prefix(tag):
    return lambda(fn):
        return lambda(...args, **opts):
            return f"[{tag}] " + fn(...args, **opts)
        end
    end
end

func uppercase_result(fn):
    return lambda(...args, **opts):
        return fn(...args, **opts).upper()
    end
end

@with_prefix("AUDIT")
@uppercase_result
func greet(user):
    return f"hello {user}"
end

show greet("meera")
```

Two exact guarantees apply:

1. **Top-to-bottom evaluation, bottom-up wrapping:** `with_prefix("AUDIT")` is evaluated first, then `uppercase_result`, and the compiled function is wrapped from the inside out: `greet = with_prefix("AUDIT")(uppercase_result(@greet))`.
2. **Recursive calls go through the decorator:** Because the raw function is compiled under the hidden name `"@fib"` while `fib` holds the decorated result, recursive calls inside `fib` automatically hit the wrapper. That is why `@cache` from `lib/functools.glow` turns exponential recursion into linear memoized lookup in one line:

```glow
use "lib/functools.glow"

@cache
func fib(n):
    when n < 2:
        return n
    end
    return fib(n - 1) + fib(n - 2)
end

show fib(80)
```

### Method Decorators

When `@decorator` is placed above a method inside a `blueprint` or `trait`, the compiler (`lower_method_decorators`) passes the decorator a plain function whose **first positional argument is `self`** (`lambda(__self, ...__args, **__opts)`), and installs a forwarding method on the class. Your decorator can therefore wrap both top-level functions and methods with a single `lambda(...args, **opts)` implementation.

*(Note: `@decorator` applies only to functions and methods; placing `@decorator` directly above a `blueprint` / `class` is a compile-time error.)*

---

## 3.7 Generators (`yield` and `yield from`)

Any function, method (other than `init`), or multi-line `lambda` whose own body contains `yield` or `yield from` is compiled as a **generator function** (`make_generator` in `src/compiler.c:550-577`).

Calling a generator function executes **zero** lines of its body initially — it immediately returns a suspended `generator` object (`type(g) == "generator"`). Each step runs until the next `yield`, pauses with its entire register frame intact, and hands back the yielded value:

```glow
func fibonacci_stream():
    let a = 0
    let b = 1
    while true:
        yield a
        let next_val = a + b
        a = b
        b = next_val
    end
end

let stream = fibonacci_stream()
let first_eight = []
every idx, val in stream:
    first_eight.push(val)
    when idx == 7:
        stop
    end
end
stream.close()

show first_eight
```

### Consuming, Delegating, and Closing Generators

1. **Advancing manually with `next()`:**
   - `next(gen)` resumes `gen` and returns the next yielded value, or throws `generator <name> has no more values` once finished.
   - `next(gen, fallback)` returns `fallback` once exhausted instead of throwing.
2. **Delegating with `yield from`:**
   `yield from iterable` yields every item from another generator, list, string, set, dict, or streaming SQLite query in turn:

```glow
func flatten_rows(batches):
    for each batch in batches:
        yield from batch
    end
end

let flat = [x * 10 for each x in flatten_rows([[1, 2], [], [3, 4]])]
show flat
```

3. **Deterministic cleanup (`g.close()` and `with`):**
   If a generator opens a resource inside a `try: ... finally:` block and a caller stops consuming it early (for instance with `stop`), calling `g.close()` — or wrapping the generator in `with gen as g:` — injects an internal exit signal at the suspended `yield` point that bypasses `catch` blocks and runs every enclosing `finally` block immediately:

```glow
let log = []

func managed_numbers():
    log.push("opened")
    try:
        yield 10
        yield 20
        yield 30
    finally:
        log.push("closed")
    end
end

with managed_numbers() as g:
    show "First item:", next(g)
end

show "Lifecycle:", log
```

---

## 3.8 Summary

- Functions support positional arguments, fresh-per-call defaults (`b = expr`), `...rest` lists, `**opts` dicts, call-site `...` and `**` spreads, and `name = value` keyword arguments.
- Single-line `lambda(x): expr` takes a bare expression with no `return` or `end`; multi-line `lambda(x):\n ...\nend` supports full statement blocks anywhere.
- Locals are hoisted to function scope. `let` always binds locally; bare assignment updates an existing local, an enclosing capture, or a global declared above the function.
- Closures store per-closure `captured_values` arrays; share a mutable dict or list when multiple sibling closures must mutate common state.
- `@decorator` wraps functions and methods from bottom to top, and `yield` / `yield from` builds lazy coroutines with guaranteed `finally` cleanup under `with` or `.close()`.
