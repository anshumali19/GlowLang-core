# Appendix A: Lexical Rules, Keywords, and Operator Precedence

For the grammar, see `src/glowlang.y` and `src/glowlang.l`.

---

## A.1 Lexical Rules

- **Encoding:** UTF-8 (a leading `\xEF\xBB\xBF` BOM is ignored as whitespace).
- **Comments:** `#` to end of line; `/* ... */` non-nesting block comment. (`//` is floor division, never a comment.)
- **Statement Terminators:** `\n` (`\r\n` normalized) terminates a statement whenever `lexer_bracket_depth == 0`. Inside `(...)`, `[...]`, and `{...}`, newlines are ignored (except inside multi-line `lambda(...):\n ... end` bodies, where statements remain newline-delimited until `end`).
- **Identifiers:** `[A-Za-z_][A-Za-z0-9_]*`.
- **Integer Literals:**
  - Decimal: `[0-9]+(_[0-9]+)*`
  - Hexadecimal: `0[xX][0-9a-fA-F]+(_[0-9a-fA-F]+)*`
  - Binary: `0[bB][01]+(_[01]+)*`
  - Octal: `0[oO][0-7]+(_[0-7]+)*`
  - Underscores `_` may appear singly **only** between two valid digits. Arbitrary-width literals promote automatically to `BigInt`.
- **Float Literals:**
  - `[0-9]+(_[0-9]+)*\.[0-9]+(_[0-9]+)*` (digits required on **both** sides of `.`)
  - `[0-9]+(_[0-9]+)*(\.[0-9]+(_[0-9]+)*)?[eE][+-]?[0-9]+(_[0-9]+)*`
- **String Literals:**
  1. `"..."` — processes `\"`, `\'`, `\\`, `\n`, `\t`, `\r`; preserves any other `\x` verbatim as two characters `\` and `x`.
  2. `'...'` — single-line only; same escape rules as `"..."`.
  3. `"""..."""` — completely raw multi-line text; **cannot contain any `"` character** (`\"\"\"[^\"]*\"\"\"`).
  4. `f"..."` — double-quoted only (`f'...'` is invalid); evaluates `{expr}` and `{expr:spec}`; escapes braces as `{{` and `}}`.
- **Format Specifier Grammar (`f"{val:spec}"` and `format(val, spec)`):**
  `[[fill]align][sign][0][width][, or _][.precision][type]`
  - `align`: `<`, `>`, `^`, `=`
  - `sign`: `+`, `-`, `' '`
  - `type`: `d`, `f`, `F`, `e`, `E`, `g`, `G`, `%`, `x`, `X`, `o`, `b`, `s` (note: `#` prefix flag is not supported).

---

## A.2 Keywords, Aliases, and Contextual Keywords

### Unconditional Keywords

| Primary | Alias(es) | Primary | Alias(es) |
|---|---|---|---|
| `let` | — | `for` | `every` |
| `func` | `action`, `can` | `each` | — |
| `func(...)` *(no name)* | `lambda` | `in`, `from`, `to` | — |
| `give back` | `return` | `loop when` | `while` |
| `blueprint` | `class`, `Blueprint` | `until`, `repeat`, `times` | — |
| `trait` | — | `stop` | `break` |
| `extends` | — | `skip` | `continue` |
| `use` | `import` *(file paths)* | `attempt`, `always` | `try`, `finally` |
| `when` | `if` | `and`, `or`, `not` | — |
| `eif` | — | `is`, `is not` | *(same as `==`, `!=`)* |
| `otherwise` | `else` | `true`, `false` | — |
| `show` | `print` | `spawn`, `whenever` | — |
| `write` | — | `end` | — |
| `catch`, `throw` | — | | |

### Contextual Keywords & Predefined Identifiers

| Word | Where Recognized as Keyword / Special | Usable as Variable Elsewhere? |
|---|---|---|
| `choose`, `match` | Line-initial (depth `0`) when line ends with `:` | Yes |
| `option`, `case` | Line-initial (depth `0`) when line ends with `:` | Yes |
| `enum` | Line-initial (depth `0`) before `<ID> :` | Yes |
| `yield` | Statement-initial only (`yield`, `yield expr`, `yield from expr`) | Yes |
| `give back`, `hand out` | The two words side by side | Yes |
| `loop` | Line-initial before `when`, when line ends with `:` | Yes |
| `attempt`, `always` | Alone on a line before `:` | Yes |
| `using` | Line-initial (`using expr [as id]:`) when line ends with `:` | Yes |
| `with` | Statement-initial only (`with expr [as id]:`) | Yes |
| `as` | Inside `using ... :` or `with ... :` header at depth `0` only | Yes |
| `none`, `pass` | Predefined globals initialized to `VAL_NONE` | Avoid shadowing |
| `self` | Implicit register `R0` inside `blueprint` and `trait` methods | Outside methods |
| `super` | `super.method(...)` inside `extends` methods | When shadowed |

---

## A.3 Complete Operator Precedence Table

### Assignment Statements (Not Expressions)
`=`, `+=`, `-=`, `*=`, `/=`, `//=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`, `??=`

### Expression Operators (Highest = 15 down to Lowest = 1)

| Prec | Operators | Assoc | Notes |
|---:|---|---|---|
| **15** | `.name`, `?.name`, `(args)`, `[i]`, `?.[i]`, `[a:b:c]`, `?.[a:b:c]` | Left | `?.` / `?.[` short-circuits the entire unparenthesized postfix chain to `none` when receiver is `none`. |
| **14** | `**` | Right | Exact integer/BigInt power for integer base and `0 <= exp <= 65536`; float `pow()` otherwise. |
| **13** | `-x`, `~x` | Right | `-2 ** 2 == -4`; `2 ** -1 == 0.5`. Unary `+x` does not exist. |
| **12** | `*`, `/`, `//`, `%` | Left | `6 / 3` -> `int` `2`; `7 / 2` -> `float` `3.5`; `//` & `%` floor toward $-\infty$. `*` repeats strings and lists. |
| **11.5** | `not x` | Non-assoc | Binds tighter than `+`, `<`, `==`, `in`! Write `a != b`, `x not in s`, or `not (a == b)`. `not not x` is invalid. |
| **11** | `+`, `-` | Left | `+` adds numbers, concatenates lists, or converts & concatenates strings; `-` subtracts numbers or diffs sets (`set - set`). |
| **10** | `<<`, `>>` | Left | Two's-complement bit shifts (`<<` promotes to `BigInt` up to $2^{26}$). |
| **9** | `&` | Left | Bitwise AND on ints; intersection on `set & set`. |
| **8** | `^` | Left | Bitwise XOR on ints; symmetric difference on `set ^ set`. |
| **7** | `\|` | Left | Bitwise OR on ints; union on `set \| set`. |
| **6** | `<`, `>`, `<=`, `>=` | Left | Non-chaining! Combine bounds with `and` (`0 <= x and x < n`). |
| **5** | `==`, `!=`, `is`, `is not`, `in`, `not in`, `is in`, `is not in` | Left | Non-chaining! `is` is structural/value equality (`==`), not pointer identity. |
| **4** | `and` | Left | Short-circuits on falsy left operand, returning operand value. |
| **3** | `or` | Left | Short-circuits on truthy left operand, returning operand value. |
| **2** | `??` | Right | Returns left operand unless `== none`, else evaluates right operand. |
| **1** | `expr when cond otherwise expr` | Right | Conditional expression (also `expr if cond else expr`). |

---

## A.4 Truthiness Reference (`value_truthy` vs. `bool()`)

| Value | In `when` / `while` / `not` / `and` / `or` | `bool(v)` | Idiomatic Check |
|---|---|---|---|
| `true` / `false` | `true` / `false` | `true` / `false` | `when flag:` |
| `0`, `0.0` / non-zero `int` or `float` | `false` / `true` | `false` / `true` | `when count > 0:` |
| `""` / non-empty `string` | `false` / `true` | `false` / `true` | `when len(s) > 0:` |
| `[]` / non-empty `list` | `false` / `true` | `false` / `true` | `when not xs.is_empty():` |
| `none` | `false` | `false` | `when x is not none:` |
| `dict` (empty or non-empty!) | **`false`** | `len(d) > 0` | `when not d.is_empty():` |
| `set` (empty or non-empty!) | **`false`** | `false` | `when len(s) > 0:` |
| `instance`, `class`, `function`, `BigInt` | **`false`** | `false` | `when obj is not none:` |

---

## A.5 Core Statement Templates

```glow
# Function, rest, options & decorator:
func passthrough(fn):
    return fn
end

@passthrough
func compute(a, b = 10, ...rest, **opts):
    return a + b + len(rest) + len(opts)
end

# Blueprint, trait, inheritance & enum:
trait Taggable:
    action tag():
        return class_name(self).lower()
    end
end

blueprint Node:
    use Taggable
    action init(id):
        self.id = id
    end
end

enum State: IDLE, RUNNING = 10, DONE

show compute(1, 2, 3, 4, mode = "fast"), Node(7).tag(), State.DONE.value
```
