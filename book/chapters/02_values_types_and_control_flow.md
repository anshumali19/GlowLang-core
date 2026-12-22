# Chapter 2: Lexical Structure, Types, Operators, and Control Flow

A language feels predictable only when you know its exact boundary rules: what counts as a statement terminator, when two numbers are equal, which values count as false in an `if` check, how string escapes behave, and which operator binds tighter in an unparenthesized expression. This chapter specifies each of those rules as implemented in `src/glowlang.l`, `src/glowlang.y`, `src/compiler.c`, `src/corelib.c`, and `src/vm.c`.

---

## 2.1 Source Text, Comments, and Statement Boundaries

### Encoding and Line Endings

GlowLang source files are UTF-8 text. If a file starts with a UTF-8 Byte Order Mark (`\xEF\xBB\xBF`), the lexer skips it as whitespace. Both Unix (`\n`) and Windows (`\r\n`) line endings are accepted everywhere.

### Comments

GlowLang supports two comment forms:

- **Line comments** start with `#` and run to the end of the line.
- **Block comments** start with `/*` and end at the first `*/`. Block comments do **not** nest.

> **Important:** `//` is **not** a comment in GlowLang — it is the integer floor-division operator (`7 // 2 == 3`), just as in Python.

```glow
# A single-line comment.
let pages = 105 // 10   # Floor division: 10, not a comment!

/* A multi-line comment.
   Useful for temporarily disabling a block of statements. */
show "Pages:", pages
```

### Newlines and Implicit Line Continuation

Statements end at a newline (`NEWLINE`), not a semicolon. However, the lexer tracks open parentheses `(`, square brackets `[`, and curly braces `{` (`lexer_bracket_depth`). Whenever `lexer_bracket_depth > 0`, newlines are ignored so function calls, mathematical expressions, list literals, and dict literals can span multiple lines cleanly without trailing backslashes:

```glow
let config = {
    "host": "127.0.0.1",
    "ports": [
        8080,
        8443
    ],
    "timeout_sec": (
        10 +
        20
    )
}
show config["timeout_sec"], config["ports"]
```

### Helpful Diagnostics on Foreign Syntax

Because many programmers arrive from Python, JavaScript, Rust, or Go, the parser (`yyerror` in `src/compiler.c`) inspects common mistakes and points directly to the GlowLang spelling instead of printing a bare `"syntax error"`:

- Writing `elif`, `elseif`, or `elsif` advises using `eif`.
- Writing `def`, `fn`, `fun`, or `function` advises using `func`.
- Writing `var`, `const`, or `val` advises using `let`.
- Capitalizing keywords (`When`, `Func`, `Return`) or opening a block with `{` instead of `: ... end` reports the exact fix, and leaving off a closing `end` names the opening line whose block was left unclosed.

---

## 2.2 Keywords, Aliases, and Contextual Keywords

### Reserved Keywords and Natural Aliases

The following words are unconditional keywords. Where an alias exists, both words emit the identical parser token:

| Primary Keyword | Exact Alias(es) | Meaning |
|---|---|---|
| `let` | — | Variable declaration |
| `func` | `action`, `can` | Function or method definition |
| `lambda` | — | Anonymous function expression |
| `return` | — | Return from function or method |
| `blueprint` | `class`, `Blueprint` | Class definition |
| `trait` | — | Trait definition |
| `extends` | — | Single class inheritance |
| `use` | `import` *(for module paths)* | Load a module (`use "web"`) or mix in a trait (`use Printable`) |
| `when` | `if` | Conditional block or conditional expression |
| `eif` | — | Else-if branch |
| `otherwise` | `else` | Fallback branch in `when`, `match`, or conditional expressions |
| `for` | `every` | Collection, pair, destructuring, or range loop |
| `each` | — | Optional readability word after `for` or `every` |
| `in`, `from`, `to` | — | Iteration, range bounds, and `yield from` |
| `while`, `until` | — | Pre-condition truthy and falsy loops |
| `repeat`, `times` | — | Fixed-count loop (`repeat N times:`) |
| `stop` | `break` | Exit innermost loop (or terminate script at top level) |
| `skip` | `continue` | Advance to next loop iteration |
| `try`, `catch`, `finally`, `throw` | — | Exception handling |
| `and`, `or`, `not` | — | Logical operators (`&&`, `||`, and `!` do not exist) |
| `is`, `is not` | — | Value equality (`==`) and inequality (`!=`) |
| `true`, `false` | — | Boolean literals |
| `spawn` | — | Launch call on an OS worker thread |
| `whenever` | — | Edge-triggered reactive watcher thread |
| `show` | `print` | Print space-separated values + newline |
| `write` | — | Print space-separated values without newline |
| `end` | — | Close any block |

### Contextual Keywords

Six words act as keywords **only** in specific grammatical positions, so they remain legal variable, parameter, and property names everywhere else:

- **`match`** and **`case`** — recognized only as the first token on a line (outside brackets) when that line ends with `:`. You can freely write `let match = re.find(...)` or `let case = "upper"`.
- **`enum`** — recognized only at the start of a line when followed by `<Identifier>:`.
- **`yield`** and **`with`** — recognized only at the start of a statement (`lexer_prev_start == 1`). Because `yield` is strictly a statement, it cannot appear inside a larger expression.
- **`as`** — recognized only inside a `with ... :` header. Note that `import "x" as y` does not exist in GlowLang.

### Predefined Identifiers (`none`, `pass`, `self`, `super`)

`none` and `pass` are predefined globals bound to the singleton `VAL_NONE` at VM startup (`pass` serves as a harmless no-op statement inside an empty block). `self` is implicitly bound to register `0` inside class and trait methods, and `super` dispatches to the parent class inside `extends` methods.

---

## 2.3 Numbers and the Three-Stage Numeric Tower

### Integer and Floating-Point Literals

Integer literals may be written in decimal, hexadecimal (`0x`/`0X`), binary (`0b`/`0B`), or octal (`0o`/`0O`). Single underscores (`_`) may appear **between digits** to group long numbers:

```glow
let dec = 1_000_000
let hex = 0xDEAD_BEEF
let bits = 0b1010_0101
let perm = 0o755
let wide_hex = 0x1_0000_0000_0000_0000_0000   # Arbitrary-precision radix literal

show dec, hex, bits, perm
show wide_hex
```

Underscores at the start, at the end (`100_`), adjacent to a radix prefix (`0x_ff`), or doubled (`1__0`) are rejected at compile time with a specific diagnostic.

Floating-point literals use decimal point notation (`3.14159`), scientific notation (`6.022e23`, `2.5e-4`), or both. When a decimal point is used, **digits are required on both sides**: write `0.5` and `5.0`, never `.5` or `5.`.

### How the Three-Stage Numeric Tower Works

The arithmetic helpers in `src/vm.c` use three representations for whole numbers. A literal such as `1.0` still has type `float`.

1. **Stage 0 — Unboxed 48-bit Signed Integer (`VAL_INT`):**
   Integers in $[-2^{47},\; 2^{47} - 1]$ (`-140,737,488,355,328` to `+140,737,488,355,327`) live directly inside the 64-bit NaN-boxed `Value` word with zero heap allocation. Both the interpreter's quickened `*_INT` opcodes and the native JIT operate on these in CPU registers.
2. **Stage 1 — Exact Whole `double` (`VAL_FLOAT`):**
   When 48-bit addition, subtraction, or multiplication overflows, results within $[-2^{53},\; +2^{53}]$ (`±9,007,199,254,740,992`) are held in IEEE-754 `double` precision, which represents every integer in that range with zero rounding error. Conversely, whenever a floating-point arithmetic operation produces an exact whole number inside the 48-bit range (`num_from_double`), GlowLang demotes it back to `VAL_INT`.
3. **Stage 2 — Heap `BigInt` (`OBJ_BIGINT`):**
   Beyond $\pm 2^{53}$ (or on large literals, `<<` shifts, and `**` powers), GlowLang allocates a heap `BigInt` stored as little-endian base-$2^{32}$ limbs (`src/bigint.c`).

Observe how exact division (`/`), true division, and floor division (`//`) interact with this tower:

```glow
let exact = 6 / 3         # Exact whole quotient -> int 2
let frac = 7 / 2          # Non-integer quotient -> float 3.5
let floored = -7 // 2     # Python-style floor toward -infinity -> -4
let rem = -7 % 3          # Remainder has the sign of the divisor (3) -> 2

show exact, type(exact)
show frac, type(frac)
show floored, rem
show 2 ** 128             # Exact 39-digit BigInt
```

Notice two consequences worth remembering:

- `6 / 3` produces `2` with `type(6 / 3) == "int"`, whereas `7 / 2` produces `3.5` with `type(7 / 2) == "float"`.
- `//` and `%` follow **Python's floor semantics**, not C's truncation semantics: `-7 // 2` is `-4` (not `-3`), `-7 % 3` is `2` (not `-1`), and the identity `(a // b) * b + (a % b) == a` always holds for every non-zero `b`.
- `round(x, digits = none)` rounds halfway cases **away from zero** (`round(2.5) == 3` and `round(-2.5) == -3`), avoiding round-half-to-even surprises in financial and display calculations:

```glow
show round(2.5), round(-2.5), round(3.14159, 3), round(1284, -2)
```

---

## 2.4 Strings, Escapes, Unicode, and F-Strings

Strings in GlowLang are immutable UTF-8 sequences. Concatenating larger strings builds balanced or lazy `RopeNode` trees (`src/stdlib.c`) once lengths exceed 256 bytes, so repeated `s = s + piece` concatenation runs without quadratic copying, flattening only when indexed or passed to C APIs.

### The Four String Literal Forms

GlowLang has four string literal syntaxes, and knowing their exact escape rules prevents subtle bugs:

#### 1. Double-Quoted Strings (`"..."`)
Processes six escape sequences: `\"`, `\'`, `\\`, `\n`, `\t`, and `\r`.
**Crucial rule:** Any other backslash sequence `\x` is **kept verbatim as two characters** (`\` followed by `x`). You do not need to double-escape regular expressions in GlowLang:

```glow
let pattern = "\d+\s+\w+"
show len(pattern), pattern
```

#### 2. Single-Quoted Strings (`'...'`)
Processes the exact same escapes as `"..."`, with one lexical difference: a `'...'` literal **cannot contain an unescaped raw newline** (it must start and end on the same line). Single-quoted strings are handy when text contains `"` characters or inside `f"..."` interpolations.

#### 3. Triple-Quoted Raw Strings (`"""..."""`)
Matched by the lexer pattern `\"\"\"[^\"]*\"\"\"`:
- Completely **raw**: no escape sequences are interpreted at all (`\n` and `\\` remain literal backslashes).
- Can span any number of lines.
- **Hard lexical constraint:** Because the lexer matches `[^\"]*` between the opening and closing `"""`, a triple-quoted string **cannot contain any `"` character anywhere inside it** (not even `\"`). When embedding multi-line HTML or SQL, use single quotes inside `"""..."""` or use standard strings/concatenation when `"` is needed.

```glow
let sql = """
SELECT id, email
FROM users
WHERE status = 'active'
"""
show sql.trim().lines().len()
```

#### 4. Formatted Strings (`f"..."`)
F-strings **must use double quotes** (`f"..."`). Writing `f'...'` is a compile-time syntax error.
- `{expr}` evaluates any GlowLang expression and converts the result with `str()` (calling `.to_string()` on class instances).
- Single-quoted strings work inside `{...}` (`f"Hello {user['name']}"`), whereas nested `"` quotes terminate the outer f-string.
- Literal braces are escaped by doubling them: `{{` and `}}`.

### The Format Specifier Mini-Language (`f"{val:spec}"` and `format(val, spec)`)

Both `{expr:spec}` inside f-strings and the global `format(value, spec)` function share the same formatter (`glow_format_value` in `src/stdlib.c`):

```
[[fill]align][sign][0][width][, or _][.precision][type]
```

- **Alignment (`align`):** `<` (left, default for text), `>` (right, default for numbers), `^` (center), `=` (pad between sign and digits), optionally preceded by any single ASCII `fill` character.
- **Sign (`sign`):** `+` (always show `+`/`-`), `-` (negatives only, default), or space `' '` (leading space on non-negatives).
- **Grouping:** `,` or `_` inserts separators every three integer digits (including on `BigInt`!).
- **Precision (`.N`):** Decimal places for floats (`0..100`, default `6`), or maximum character length for strings.
- **Type:** `d` (integer), `f`/`F` (fixed-point), `e`/`E` (scientific), `g`/`G` (general), `%` (multiplies by 100 and appends `%`), `x`/`X` (hex), `o` (octal), `b` (binary), `s` (text). *(Note: `#` alternate prefixes like `#x` are not part of the specifier grammar; write `f"0x{n:x}"` instead.)*

```glow
let revenue = 12849302.5
let ratio = 0.9342
let mask = 250

show f"Revenue:   ${revenue:>14,.2f}"
show f"Hit rate:   {ratio:.1%}"
show f"Bitmask:    0b{mask:08b} (0x{mask:02X})"
show f"Centered:  |{'GlowLang':*^16}|"
```

### Unicode Code Points vs. UTF-8 Bytes

String indexing (`s[i]`), slicing (`s[a:b:step]`), `len(s)`, and `every ch in s:` all count **Unicode code points**, not UTF-8 bytes. When working with network protocols or binary payloads, use `s.byte_len()` and `s.bytes()`:

```glow
let word = "café 🚀"
show "Characters:", len(word), "UTF-8 bytes:", word.byte_len()
show "Last char:", word[-1], "Reversed:", word[::-1]
```

> **Pitfall (`s[::-1]` vs. `reversed(s)`):** Always reverse a string with `s[::-1]`, which reverses Unicode code points. The global `reversed(s)` helper reverses raw bytes and will corrupt multi-byte UTF-8 characters.

---

## 2.5 Booleans, `none`, Equality, and Truthiness

### Equality (`==`, `!=`, `is`, `is not`)

GlowLang has two spellings for equality and inequality:

- `a == b` and `a is b` compile to the **exact same `NODE_EQ` AST node**.
- `a != b` and `a is not b` (written with a single space between `is` and `not`) compile to the **exact same `NODE_NEQ` AST node**.

> **Coming from Python:** In Python, `is` checks object pointer identity (`a is b` can be `False` for two equal lists). In GlowLang, **`is` is value equality**, identical to `==`. `[1, 2] is [1, 2]` evaluates to `true`!

How `==` compares values across types:

- **Numbers:** `1 == 1.0` is `true`, and comparisons across 48-bit ints, doubles, and `BigInt` are exact. `math.nan == math.nan` is `false`.
- **Booleans vs. Numbers:** `true == 1` and `false == 0` are **`false`**! Booleans are distinct from integers under `==`.
- **Lists, Dicts, and Sets:** Compared recursively by contents (`[1, [2]] == [1, [2]]` is `true`).
- **Class Instances:** Compared by object identity (`inst1 == inst2` is `true` only when both variables refer to the exact same allocated instance).

```glow
show [1, 2] is [1, 2]       # true (structural equality)
show 42 == 42.0             # true
show 1 == true              # false (bool is distinct from int)
show none is none           # true
```

### Truthiness: `when x:` vs. `bool(x)`

Understanding which values count as truthy in conditions (`when`, `while`, `until`, `and`, `or`, `not`, `list.filter`) is essential in GlowLang because the VM's internal `value_truthy(v)` function (`src/vm.c:479-543`) is intentionally minimal and fast:

| Type | Truthy in `when x:` / `while x:`? | `bool(x)` Return Value |
|---|---|---|
| `bool` | `true` is truthy; `false` is falsy | Same |
| `int` (48-bit) | Non-zero is truthy; `0` is falsy | Same |
| `float` | Non-zero is truthy (`0.0` is falsy; `math.nan` is truthy) | Same |
| `string` | Non-empty (`len > 0`) is truthy; `""` is falsy | Same |
| `list` | Non-empty (`len > 0`) is truthy; `[]` is falsy | Same |
| `none` | Always falsy | `false` |
| `dict` | **Always falsy in `when`/`while`!** | `true` if `len(d) > 0`, else `false` |
| `set`, `instance`, `BigInt`, `function` | **Always falsy in `when`/`while`!** | `false` |

Because `value_truthy` only treats `true`, non-zero inline ints/floats, non-empty strings, and non-empty lists as truthy, **never write `when my_dict:` or `when my_obj:`** expecting a non-empty dict or an object instance to be truthy! Write what you actually mean:

- For an optional object, dict, or number: **`when obj is not none:`**
- For a dict or set: **`when not d.is_empty():`** or **`when len(d) > 0:`**

```glow
let user = {"name": "Asha"}
let cache = {10, 20}

# Explicit checks are clear and always behave as expected:
when user is not none and not user.is_empty():
    show "User loaded:", user["name"]
end

when len(cache) > 0:
    show "Cache size:", len(cache)
end
```

---

## 2.6 Operators, Precedence, and Critical Edge Cases

### Short-Circuiting `and`, `or`, and Nullish Coalescing `??`

- `a and b` evaluates `a`; if `a` is falsy, returns `a` immediately without evaluating `b`; otherwise evaluates and returns `b`.
- `a or b` evaluates `a`; if `a` is truthy, returns `a` immediately; otherwise evaluates and returns `b`.
- `a ?? b` evaluates `a`; returns `a` **unless `a == none`**, in which case it evaluates and returns `b`. Unlike `or`, `??` preserves valid falsy values like `0`, `false`, `""`, and `[]`!

```glow
let port_zero = 0
show port_zero or 8080     # 8080 (0 is falsy!)
show port_zero ?? 8080     # 0    (0 is not none!)
show none ?? 8080          # 8080
```

### Conditional Expressions (`val when cond otherwise alt`)

GlowLang does not use C's `? :` operator. Instead, `when` / `otherwise` (or `if` / `else`) forms a right-associative expression:

```glow
let temp = 34
let label = "hot" when temp >= 30 otherwise "mild" when temp >= 18 otherwise "cold"
show label
```

### Precedence Summary (Highest to Lowest)

From tightest binding to loosest binding (`src/glowlang.y`):

1. **Postfix:** `x.attr`, `x?.attr`, `f(args)`, `x[i]`, `x?.[i]`, `x[a:b:c]`
2. **Exponentiation:** `a ** b` *(right-associative: `2 ** 3 ** 2 == 512`; `-2 ** 2 == -(2 ** 2) == -4`)*
3. **Unary sign & bitwise NOT:** `-x`, `~x` *(note: unary `+x` does not exist)*
4. **Multiplicative:** `*`, `/`, `//`, `%`
5. **Logical `not` *(see precedence rule below!)***: `not x`
6. **Additive:** `+`, `-` *(note: `"count: " + 5` automatically converts `5` to `"5"` when either side of `+` is a string!)*
7. **Bitwise shifts:** `<<`, `>>`
8. **Bitwise AND / Set intersection:** `&`
9. **Bitwise XOR / Set symmetric difference:** `^`
10. **Bitwise OR / Set union:** `|`
11. **Relational ordering:** `<`, `>`, `<=`, `>=` *(non-chaining!)*
12. **Equality & Membership:** `==`, `!=`, `is`, `is not`, `in`, `not in`, `is in`, `is not in` *(non-chaining!)*
13. **Logical AND:** `and`
14. **Logical OR:** `or`
15. **Nullish coalescing:** `??` *(right-associative)*
16. **Conditional expression:** `expr when cond otherwise expr` *(right-associative)*

### Two Precedence Rules Every GlowLang Developer Must Know

1. **Comparisons do NOT chain.**
   Writing `1 < x < 10` parses left-to-right as `(1 < x) < 10`, which compares a `bool` against `10`! Always join range checks with `and`: `1 < x and x < 10`.
2. **`not` binds tighter than `+`, `<`, `==`, and `in`, and is non-associative.**
   In `src/glowlang.y`, `%nonassoc NOT_OP` sits above `+`, comparisons, and `==`. Therefore:
   - `not a == b` parses as `(not a) == b`, **not** `not (a == b)`! Write `a != b`, `a is not b`, or `not (a == b)`.
   - `not x in items` parses as `(not x) in items`! Write `x not in items` or `x is not in items`.
   - `not not x` is a compile-time syntax error (`%nonassoc`); write `not (not x)` if ever needed.

```glow
let items = ["a", "b", "c"]
let x = 5

show x != 10 and "z" not in items
show 1 <= x and x <= 10
show not (x == 99)
```

---

## 2.7 Assignments, Compound Updates, and Destructuring

Assignments (`=`, `+=`, `-=`, `*=`, `/=`, `//=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`, `??=`) are **statements**, never expressions (`when (x = 1):` is a syntax error).

- **Nullish assignment (`??=`):** `cfg["host"] ??= "127.0.0.1"` evaluates and stores the right-hand side only when the target is currently `none`.
- **Single evaluation on indexed compound assignment:** In `arr[next_idx()] += 10`, the compiler emits `NODE_COMPOUND_INDEX` so `arr` and `next_idx()` are evaluated **exactly once**.
- **Destructuring and `...rest` unpacking:** `let` and bare `=` can unpack any list, string, or generator into comma-separated variables, optionally collecting middle or trailing elements with one `...name` target:

```glow
let record = ["2026-12-05", "WARN", "disk", "88%", "full"]
let date, level, ...details = record
show date, level, details

# Swapping two variables without a temporary:
let left = "alpha"
let right = "omega"
left, right = [right, left]
show left, right

let settings = {"port": none, "workers": 4}
settings["port"] ??= 8080
settings["workers"] ??= 8
show settings
```

---

## 2.8 Control Flow in Depth

### `while` and `until`

`while cond:` runs while `cond` is truthy; `until cond:` is its exact logical mirror, running until `cond` becomes truthy:

```glow
let n = 1
until n >= 32:
    n *= 2
end
show "First power of 2 >= 32:", n
```

### `repeat N times:` and Compile-Time Unrolling

`repeat expr times:` evaluates `expr` once before the loop starts and runs the body that many times (`0` or negative counts execute `0` times). When `N` is an integer literal between `1` and `16` and the body contains no `stop` or `skip`, the compiler unrolls the loop straight into sequential bytecode with zero loop-counter overhead:

```glow
let buf = []
repeat 4 times:
    buf.push("ping")
end
show buf.join("-")
```

### All Valid `for` / `every` Loop Headers

Every `for` loop can also be written with `every`, and `each` is optional on collection and destructuring loops:

```glow
# 1. Single-variable element iteration (list, string, set, dict keys, generator):
let total = 0
for each x in [10, 20, 30]:
    total += x
end

# 2. Two-variable pair iteration ([index, value] on list/string/generator; [key, value] on dict):
let env = {" host": "db.internal", "port": 5432}
let pairs_out = []
every k, v in env:
    pairs_out.push(f"{k.trim()}={v}")
end

# 3. Destructuring each element of a list of tuples/rows:
let coords = [[1, 2, 3], [4, 5, 6]]
let sums = []
for each [x, ...rest] in coords:
    sums.push(x + sum(rest))
end

# 4. Inclusive integer range (step +1; runs 0 times when end < start):
let squares = []
every i from 1 to 5:
    squares.push(i * i)
end

show total, pairs_out, sums, squares
```

> **Grammar note on range loops:** Inclusive range headers may be written `every i from 1 to 5:`, `for i from 1 to 5:`, `for i in from 1 to 5:`, or `for each i in from 1 to 5:`. Writing `for each i from 1 to 5:` *without* `in` is not part of the grammar. For custom steps or descending ranges, iterate over `range(start, stop, step)` (note that `range(1, 5)` is half-open `[1, 2, 3, 4]`, whereas `from 1 to 5` is inclusive `[1, 2, 3, 4, 5]`).

---

## 2.9 Summary

- GlowLang files are UTF-8, `#` and `/* ... */` are comments (`//` is floor division), and newlines inside `(...)`, `[...]`, and `{...}` continue expressions automatically.
- Integers move transparently across 48-bit inline NaN-boxed ints, exact 53-bit doubles, and arbitrary-precision `BigInt`s; `6 / 3` is `int` `2` while `7 / 2` is `float` `3.5`.
- `"..."` preserves unknown `\x` escapes verbatim (ideal for regexes), `"""..."""` is completely raw and cannot contain `"`, and `f"..."` must use double quotes.
- `is` and `is not` test value equality (`==` / `!=`). In conditions, `dict`, `set`, and `instance` are falsy, so always write `x is not none` or `not d.is_empty()`.
- Always join range comparisons with `and` (`1 <= x and x <= 10`) and write `a != b` or `x not in items` rather than `not a == b` or `not x in items`.
