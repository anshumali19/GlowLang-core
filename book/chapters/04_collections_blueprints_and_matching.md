# Chapter 4: Collections, Blueprints, Traits, Enums, and Pattern Matching

Most application logic comes down to shaping data and dispatching on that shape cleanly. GlowLang provides three built-in collection types (`list`, `dict`, `set`), comprehensions for all three, single-allocation classes (`blueprint` / `class`) with inheritance and traits, first-class `enum` dictionaries, structural `match` / `case` pattern matching, and short-circuiting optional chains (`?.`).

---

## 4.1 Lists, Slices, and Functional Pipelines

A `list` is an ordered, mutable dynamic array. Small lists of up to four items (`LIST_INLINE_CAP = 4` in `src/glowlang.h`) store their elements directly inside the `List` GC allocation with zero extra heap indirection, doubling capacity on the heap only when they grow past four elements.

### Indexing, Slicing, and Slice Assignment

Lists support zero-based indexing, negative indexes from the end (`xs[-1]`), step slicing (`xs[start:stop:step]`), spread literals (`[0, ...xs, 99]`), and in-place slice replacement (`xs[start:stop] = replacement`):

```glow
let xs = [10, 20, 30, 40, 50]
show xs[0], xs[-1], xs[1:4], xs[::-1]

# Replace a 2-element slice with 3 elements in place:
xs[1:3] = [21, 22, 23]
show xs
```

### Key `list` Methods and Their Return Contracts

Several `list` methods are intentionally designed for fluent chaining and exception-free polling (`src/corelib.c:1143-1151`):

- **Chainable mutators:** `xs.push(v)` (aliases `append`, `add`), `xs.extend(other)`, `xs.reverse()`, `xs.sort(key = none, descending = false)`, and `xs.clear()` mutate `xs` in place **and return `xs`**.
- **Empty-list behavior (`pop` vs. `first` / `last`):**
  - `xs.pop()` removes and returns the last element, or returns **`none`** when `xs` is empty (it never throws).
  - `xs.first()` and `xs.last()` return `xs[0]` and `xs[-1]`, and **throw an error** when `xs` is empty.
- **Value removal:** `xs.remove(val)` deletes the first element equal to `val` and returns `true` if found or `false` if absent (never throws).
- **Joining:** `xs.join(sep = "")` converts every element with `str()` and joins them; note that `sep` defaults to `""` when omitted (`["a", "b"].join() == "ab"`), and `" - ".join(xs)` works identically.
- **Sorting (`descending`, not `reverse`):** Both `xs.sort(key, descending)` (in-place) and the global `sorted(xs, key, descending)` (returns a new list) use stable merge sort. Pass a key function as the second argument and `true` as the third for descending order:

```glow
let tasks = [
    {"name": "migrate", "prio": 2},
    {"name": "backup", "prio": 1},
    {"name": "audit", "prio": 3}
]

let by_prio = sorted(tasks, lambda(t): t["prio"], true)
show [t["name"] for each t in by_prio]

# Wrap multi-line method chains in parentheses so newlines continue the expression:
let sum_even = (
    [1, 2, 3, 4, 5, 6]
    .filter(lambda(n): n % 2 == 0)
    .map(lambda(n): n * 10)
    .reduce(lambda(acc, n): acc + n, 0)
)
show "Reduced:", sum_even
```

---

## 4.2 Insertion-Ordered Dictionaries (`dict`)

A `dict` maps string keys to arbitrary values while **preserving exact insertion order**. Like small lists, dicts of up to four entries (`DICT_INLINE_CAP = 4`) keep their `keys`, `values`, and open-addressed hash `index` inline inside the `Dict` allocation itself. Each key is a string that keeps its own hash once it has been used as a key, so a lookup compares that hash and then the text, and a key used again is not hashed again.

### Keys, Missing Lookups, and `dict` Methods

1. **Key coercion:** Dict keys are stored as strings. String, integer, float, `BigInt`, and boolean keys are accepted in literals and `d[k]`; numeric and boolean keys convert to their canonical text form, so `{1: "one"}["1"] == "one"`. Using `none`, a list, a dict, a set, or an instance as a dict key raises a runtime error.
2. **Missing-key reads return `none`:** Reading `d["missing"]` (or `d.missing`) on a `dict` returns **`none`** rather than throwing a `KeyError`! To distinguish a missing key from a key mapped to `none`, use `d.has(key)` or `key in d`, or supply a fallback with `d.get(key, default)`:

```glow
let row = {"id": 7, "deleted_at": none}

show row["missing"]                  # none
show row.has("missing")              # false
show row.has("deleted_at")           # true
show row.get("deleted_at", "never")  # none (key IS present, value is none!)
show row["deleted_at"] ?? "never"    # "never" (?? replaces none!)
```

Notice the sharp distinction between lines 6 and 7 above: `row.get("deleted_at", "never")` returns `none` because `"deleted_at"` exists in `row`, whereas `row["deleted_at"] ?? "never"` substitutes `"never"` whenever the resulting value is `none`.

3. **Method shadowing note:** If a dict stores a function under a method's own name — for example, the built-in `fs` module dict has `fs["remove"]` — calling `d.remove(...)` invokes the stored function rather than `dict`'s `.remove(key)` method.

---

## 4.3 Sets and Set Algebra (`set`)

A non-empty set literal uses curly braces without colons (`{1, 2, 3}`), while an empty set **must** be written `set()` because `{}` is always an empty `dict`.

- **Allowed elements:** Numbers (`1` and `1.0` hash to the same canonical key `"i1"` and deduplicate!), strings, booleans, `none`, and class instances/functions (keyed by identity). Mutable `list`, `dict`, and `set` values cannot be placed inside a set.
- **Insertion order:** Preserved across iteration and `.to_list()`.
- **Operators:** `a | b` (union), `a & b` (intersection), `a - b` (difference), `a ^ b` (symmetric difference), `x in a` (membership).
- **`remove` vs. `discard`:** `s.remove(x)` throws an error if `x` is absent; `s.discard(x)` silently does nothing if `x` is absent; `s.add(a, b, c)` accepts one or more items at once!

```glow
let prod_flags = {"tls", "gzip", "metrics"}
let dev_flags = {"metrics", "debug_sql"}

show "Only in prod:", (prod_flags - dev_flags).to_list()
show "Symmetric:   ", (prod_flags ^ dev_flags).to_list()

let seen = set()
seen.add(1, 1.0, 2)
seen.discard(99)   # Safe no-op
show "Deduplicated:", seen.to_list()
```

---

## 4.4 List, Dict, and Set Comprehensions

All three collection types support single-clause comprehensions with an optional `when` filter (`for` and `for each` are interchangeable; `every` is used for statement loops):

```glow
let nums = [1, 2, 3, 4, 5, 6]

let cubes = [n ** 3 for each n in nums when n % 2 == 1]
let lookup = {f"k{n}": n * n for each n in nums when n <= 4}
let mod3 = {n % 3 for n in nums}

show cubes
show lookup
show sorted(mod3)
```

For multi-dimensional combinations, nest an inner comprehension in the output expression (`[[r * c for c in [1, 2, 3]] for r in [10, 20]]`).

---

## 4.5 Blueprints (Classes), Inheritance, and `super`

Classes are declared with `blueprint` (or `class`). GlowLang optimizes object allocation aggressively: `instance_new` allocates the `Instance` struct and its embedded property table in **one contiguous GC block**, recording `Class.field_hint` from previous instances so objects with more than four fields allocate at their final capacity immediately (`src/stdlib.c:1800-1866`).

### Constructors, `self`, `to_string()`, and Property Safety

- **`self` is implicit:** Inside every method (`action` or `func`), register `0` is automatically bound to `self`. Never list `self` in the method parameter list.
- **`init(...)`:** Runs automatically on `ClassName(...)` to initialize fields on `self`. Calling `ClassName(...)` always returns the new instance regardless of what `init` returns.
- **`to_string()`:** A zero-argument method returning text; invoked automatically by `show`, `write`, `str()`, `format()`, and `f"..."` (Note: GlowLang uses `to_string()`, **not** Python's `__str__`).
- **Strict property reads:** Unlike a `dict` (where `d.unknown` returns `none`), reading an undefined property `inst.unknown` on a blueprint instance **throws `<Class> has no property or method 'unknown'`** so typos in field names fail immediately.
- **No operator overloading:** `==` and `!=` on instances always compare object identity (whether two variables point to the exact same instance).

### Inheritance (`extends`), `super`, and Type Introspection

A blueprint inherits from a parent blueprint with `extends`, overrides methods by defining a method of the same name, and invokes the parent's implementation via `super.method(...)`:

```glow
blueprint Account:
    action init(owner, balance = 0):
        self.owner = owner
        self.balance = balance
    end

    action deposit(amount):
        when amount <= 0:
            throw "deposit must be positive"
        end
        self.balance += amount
        return self
    end

    action to_string():
        return f"Account({self.owner}, ${self.balance})"
    end
end

blueprint SavingsAccount extends Account:
    action init(owner, balance = 0, rate = 0.04):
        super.init(owner, balance)
        self.rate = rate
    end

    action apply_interest():
        self.deposit(self.balance * self.rate)
        return self
    end

    action to_string():
        return f"Savings({self.owner}, ${self.balance:.2f})"
    end
end

let sav = SavingsAccount("Rohan", 1000, 0.05).apply_interest()
show sav
show type(sav), class_name(sav), is_a(sav, Account), is_a(sav, SavingsAccount)
```

Notice the three introspection built-ins on line 38:
- `type(sav)` returns `"instance"`.
- `class_name(sav)` returns `"SavingsAccount"`.
- `is_a(sav, Account)` walks the `extends` chain and returns `true` for both `SavingsAccount` and `Account`.

---

## 4.6 Traits (`trait` and `use`)

Because `extends` provides single inheritance, shared horizontal capabilities are expressed with `trait` and mixed into a blueprint with `use TraitName`:

```glow
trait JsonSerializable:
    action to_json():
        return json.stringify(self.to_dict())
    end
end

blueprint MetricPoint:
    use JsonSerializable

    action init(name, val):
        self.name = name
        self.val = val
    end

    action to_dict():
        return {"metric": self.name, "value": self.val}
    end
end

show MetricPoint("cpu_pct", 42.5).to_json()
```

> **Ordering rule for `use TraitName`:** Inside a `blueprint` body, `use TraitName` (`OP_USE_TRAIT`) and method definitions (`OP_METHOD_DEF`) execute **in top-to-bottom order**. Always place `use TraitName` **at the top** of the `blueprint` body so any method defined below it overrides the trait's default method cleanly (placing `use TraitName` at the bottom would overwrite same-named methods defined above it). Also note that `is_a()` checks the `extends` hierarchy only, not mixed-in traits.

---

## 4.7 Enumerations (`enum`)

`enum` creates a family of named singleton instances with `.name`, `.value`, and automatic `"EnumName.MEMBER"` formatting, stored in an iterable dictionary under the enum's name (`src/compiler.c:1885-1926`):

```glow
# Single-line form:
enum HttpMethod: GET, POST, PUT, DELETE

# Multi-line form with custom integer or string values:
enum ExitCode:
    OK = 0
    USAGE = 2
    UNAVAILABLE = 69
    TEMP_FAIL           # Auto-increments from 69 -> 70
end

show HttpMethod.POST, HttpMethod.POST.name, HttpMethod.POST.value
show ExitCode.TEMP_FAIL, ExitCode.TEMP_FAIL.value
show ExitCode.keys()
```

---

## 4.8 Structural Pattern Matching (`match` / `case`)

`match` evaluates its subject **once** and tests each `case` arm from top to bottom with zero fallthrough (`src/glowlang.y:103-219`):

- **Literals, `none`, and dotted constants (`ExitCode.OK`):** Compared using `==`.
- **Multi-patterns (`case 200, 201, 204:`):** Matches if any listed pattern matches (multi-patterns cannot bind capture variables).
- **Wildcard (`_`):** Matches any value without binding a name.
- **List destructuring (`[first, second, ...rest]`):** Verifies the value is a `list` of the required length, recursively matches nested patterns, and slices remaining elements into `rest` when `...rest` is present.
- **Guards (`case pattern when condition:`):** Binds pattern variables first, then checks `condition`. If `condition` is falsy, matching **continues** to the next `case` arm!
- **Fallback (`otherwise:` or `else:`):** Runs when no preceding `case` matched.

> **Critical Capture Rule (Bare Names vs. Dotted Constants):**
> Just as in Python's `match` statement, **any bare identifier `case x:` (other than `_` and `none`) is a capture pattern** that matches *anything* and assigns the subject to `x`! Never write `let expected = 42` followed by `case expected:` thinking it compares against `42` — it will overwrite `expected`! To match against a variable's value, either put constants in an `enum` (`case Status.READY:` — a dotted property access, which compares with `==`) or use a guard (`case v when v == expected:`).

```glow
enum Role: GUEST, MEMBER, ADMIN

func authorize(command, target_id):
    match command:
        case ["ping"]:
            return "pong"
        case ["read", id] when id == target_id:
            return f"allowed self-read #{id}"
        case [Role.ADMIN, action_name, ...targets] when len(targets) > 0:
            return f"admin {action_name} on {len(targets)} target(s)"
        case ["status", 200], ["status", 204]:
            return "healthy"
        otherwise:
            return "denied"
    end
end

show authorize(["ping"], 1)
show authorize(["read", 9], 9)
show authorize([Role.ADMIN, "purge", "u1", "u2"], 1)
show authorize(["status", 204], 1)
show authorize(["delete", 9], 1)
```

---

## 4.9 Optional Chaining (`?.` and `?.[`)

Deeply nested JSON payloads or optional object graphs often contain `none` partway through a lookup. Optional chaining (`a?.b`, `a?.[i]`, `a?.[start:stop]`) evaluates the receiver once; if it is `none`, the **entire unparenthesized postfix chain** (`user?.profile.addresses[0].city.upper()`) short-circuits immediately to `none` without evaluating trailing index or call arguments! Combine `?.` with `??` for clean defaults:

```glow
let payload_a = {"user": {"profile": {"tags": ["pro", "verified"]}}}
let payload_b = {"user": none}

show payload_a?.user?.profile?.tags?.[0]?.upper() ?? "FREE"
show payload_b?.user?.profile?.tags?.[0]?.upper() ?? "FREE"
```

---

## 4.10 Summary

- Lists store up to 4 items inline, support slices and slice assignment, return `none` on empty `.pop()`, and sort with `sort(key, descending)` / `sorted(xs, key, descending)`.
- Dicts preserve insertion order with string keys; `d["missing"]` returns `none`, while `d.has(key)` tests presence.
- Sets are written `{a, b}` (`set()` when empty) and support `|`, `&`, `-`, and `^`.
- Blueprints allocate instances and their fields in a single GC block, pass `self` implicitly, format via `to_string()`, inherit via `extends` + `super`, and mix in `trait` methods via `use TraitName` at the top of the class body.
- `match` / `case` destructures lists with `...rest` spreads and `when` guards; bare names capture, while dotted `Enum.MEMBER` expressions and literals compare by value.
