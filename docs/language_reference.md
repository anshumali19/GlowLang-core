# GlowLang Language Reference

Complete reference for the GlowLang programming language — covering every syntactic construct, keyword, type, operator, and standard library module.

---

## Table of Contents

1. [Lexical Structure](#1-lexical-structure)
2. [Types and Values](#2-types-and-values)
3. [Variables and Assignment](#3-variables-and-assignment)
4. [Operators](#4-operators)
5. [Strings](#5-strings)
6. [Lists](#6-lists)
7. [Dictionaries](#7-dictionaries)
8. [Control Flow](#8-control-flow)
9. [Functions](#9-functions)
10. [Lambdas and Closures](#10-lambdas-and-closures)
11. [Classes and Objects](#11-classes-and-objects)
12. [Traits](#12-traits)
13. [Error Handling](#13-error-handling)
14. [Modules and Imports](#14-modules-and-imports)
15. [Concurrency](#15-concurrency)
16. [Reactive Programming](#16-reactive-programming)
17. [List Comprehensions](#17-list-comprehensions)
18. [Standard Library](#18-standard-library)
19. [Keywords Reference](#19-keywords-reference)

---

## 1. Lexical Structure

### Comments
```glow
# Single-line comment

/* Multi-line
   comment */
```
`#` starts a comment that runs to the end of the line. `//` is not a
comment: it is floor division (see Arithmetic).

### Identifiers
Identifiers begin with a letter or underscore, followed by letters, digits, or underscores. GlowLang is case-sensitive.

### Statement Termination
Statements are terminated by newlines. No semicolons required. Inside open brackets `( [ {`,
newlines do not end the statement, so long literals and calls can span lines:

```glow
let people = [
    {"name": "Ada", "age": 36},
    {"name": "Alan", "age": 41}
]
```

### Blocks
All block constructs end with the `end` keyword:
```glow
if condition:
    # body
end
```

---

## 2. Types and Values

GlowLang is dynamically typed with the following value types:

| Type | Example | Description |
|------|---------|-------------|
| Integer | `42`, `-7`, `2 ** 100` | Exact integer of any size (never overflows) |
| Float | `3.14`, `-0.5`, `1e-3` | 64-bit double-precision |
| String | `"hello"`, `f"hi {x}"` | Unicode text (stored as UTF-8) |
| Boolean | `true`, `false` | Boolean value |
| List | `[1, 2, 3]` | Dynamic array |
| Dictionary | `{"a": 1}` | Hash map |
| Set | `{1, 2, 3}` | Unordered collection of distinct items |
| None | `none` | Null/absent value |
| Tensor | `tensor.zeros(10)` | SIMD-accelerated numeric array |
| Buffer | `buffer.zeros(10, "float32")` | Numbers of one type, side by side in memory (see Buffers) |
| Lambda | `func(x): x * 2` | A function without a name |
| Generator | `numbers()` (a function that uses `hand out`) | Values produced one at a time |
| Lock | `threads.lock()` | Lets one thread at a time hold it (see Threads) |
| Object | `MyClass()` | Class instance |

**Number literals.** Whole numbers can be written in hex (`0xff`), binary
(`0b1010`) or octal (`0o17`), of any size. An underscore may separate digits
anywhere for readability: `1_000_000`, `3.141_592`, `0xFF_FF`. It must sit
between two digits, so `1_`, `1__0` and `0x_1` are errors, as is a number
run into letters such as `12abc`.

**Whole numbers are integers.** A calculation whose result is a whole number
gives an integer, even from floats: `2.5 * 2` is `5`, `type(2.5 * 2)` is
`"int"`, and `3.0` prints as `3`. `7 / 2` is `3.5` and `6 / 3` is `2`.
Arithmetic, comparisons and `==` treat `1` and `1.0` as the same number, so
this only shows in `type()` and in printed text. To always show decimal
places, format the number: `format(3, ".1f")` is `"3.0"`.

### Type Checking
```glow
let t = type(value)   # "int", "float", "string", "list", "dict", "instance" (an object) ...
```

Conversions: `int(x)`, `float(x)`, `str(x)` (also `string(x)`), `bool(x)`.

---

## 3. Variables and Assignment

### Declaration
```glow
let x = 10           # Declare and initialize
let name = "Glow"    # String variable
```

### Reassignment
```glow
x = x + 1            # Reassign existing variable
x += 5               # Compound assignment
```

### Compound Assignment Operators
```glow
x += 1    # x = x + 1
x -= 2    # x = x - 2
x *= 3    # x = x * 3
x /= 4    # x = x / 4
x //= 2   # x = x // 2
x &= 3    # x = x & 3   (also |=, ^=, <<= and >>=)
x ??= 5   # x = 5 only when x is none
```

They work on fields and items too: `self.count += 1`, `counts[word] += 1`,
`grid[r][c] -= 1`. The object and the index are worked out once, as in Python,
so `next_item().total += 5` calls `next_item()` a single time.

### Unpacking
Several names can be assigned at once. With several values on the right, all
of them are worked out before any name changes, so `a, b = b, a` swaps:
```glow
let a, b = 1, 2
a, b = b, a                          # a is 2, b is 1
let name, age = ["Ada", 36]          # one list: its items, in order
xs[i], xs[j] = xs[j], xs[i]          # list items and fields work too
self.x, self.y = self.y, self.x
```
A single value on the right must be a list with exactly one item per name;
anything else raises an error (`Cannot unpack 3 items into 2 names`).
One name may be `...rest`: it gets the items the others leave, as a list:
```glow
let first, ...others = [1, 2, 3, 4]    # 1 and [2, 3, 4]
let ...init, last = [1, 2, 3]          # [1, 2] and 3
```

### Undefined Names
Reading a name that nothing declares is an error, so a typo is reported where
it happens instead of running on as `none`:
```glow
let total = 10
show totl            # error: name 'totl' is not defined; did you mean 'total'?
```
`none` and `pass` (a statement that does nothing) are predefined. A variable
that holds `none` is fine; only names that were never declared are errors. A
global declared further down the file can be used by a function that runs
after that declaration.

Error messages suggest the fix where they can: the defined name or function
closest to a misspelled one, the method closest to a misspelled one
(`"hi".uppr()`, `fs.exist(...)`), the block that has no `end` (found from how
the lines are indented), and GlowLang's word when another language's slipped
in (`def`, `var`, `When`, braces).

---

## 4. Operators

### Arithmetic
| Operator | Description | Example |
|----------|-------------|---------|
| `+` | Addition (or joining text / lists) | `3 + 4` → `7`, `"a" + 1` → `"a1"` |
| `-` | Subtraction | `10 - 3` → `7` |
| `*` | Multiplication (or repeating text / lists) | `5 * 6` → `30`, `"ab" * 2` → `"abab"` |
| `/` | Division | `15 / 4` → `3.75` |
| `//` | Floor division: the whole number at or below the quotient (exact for integers of any size) | `15 // 4` → `3`, `-7 // 2` → `-4`, `7.5 // 2` → `3` |
| `%` | Modulo (sign of the divisor) | `17 % 5` → `2`, `-7 % 3` → `2` |
| `**` | Power (exact for whole numbers up to at least 2.5 million digits; a much longer result is a float, so `inf`) | `2 ** 10` → `1024`, `2 ** -1` → `0.5`; 0 to a negative power is an error |

Arithmetic on values that are not numbers raises an error (`none * 2` →
"Cannot apply '*' to none and int"). Division and modulo by zero raise errors.

### Bitwise
| Operator | Description | Example |
|----------|-------------|---------|
| `&` | And | `6 & 3` → `2` |
| `\|` | Or | `6 \| 3` → `7` |
| `^` | Exclusive or | `6 ^ 3` → `5` |
| `~` | Not (`~x` is `-x - 1`) | `~6` → `-7` |
| `<<` | Shift left (never overflows: the result grows into a big integer) | `1 << 10` → `1024`, `1 << 100` |
| `>>` | Shift right (rounds down) | `1024 >> 3` → `128`, `-5 >> 1` → `-3` |

They work on whole numbers of any size, the way Python does (a negative
number acts as two's complement with endless sign bits). Floats, booleans
and text raise an error, and so does a negative shift count. They bind more
tightly than comparisons and less tightly than `+` and `-`, from loosest to
tightest `|`, `^`, `&`, then `<<` / `>>`: `flags & WRITE != 0` means
`(flags & WRITE) != 0`, and `1 + 2 << 1` is `6`.

### Comparison
| Operator | Description | Example |
|----------|-------------|---------|
| `==` | Equal (lists and dicts compare by contents) | `[1, 2] == [1, 2]` → `true` |
| `!=` | Not equal | `x != 5` |
| `<` `>` `<=` `>=` | Ordering of numbers, text (by character codes) and lists | `"apple" < "banana"` |

Ordering values of different kinds (`"a" < 1`) raises an error.

### Membership
| Operator | Example |
|----------|---------|
| `in`, `is in` | `2 in [1, 2, 3]`, `"x" is in letters` |
| `not in`, `is not in` | `5 not in [1, 2, 3]` |

### Logical
| Operator | Description | Example |
|----------|-------------|---------|
| `and` | Logical AND | `a and b` |
| `or` | Logical OR | `a or b` |
| `not` | Logical NOT | `not a` |

### Identity
| Operator | Description | Example |
|----------|-------------|---------|
| `is` | Same as `==` | `x is true` |
| `is not` | Same as `!=` | `x is not none` |

### None: `??` and `?.`
`a ?? b` is `a` unless `a` is `none`, then `b`. Unlike `or`, it keeps
`0`, `false` and `""`. `b` runs only when it is needed:
```glow
let port = cfg.port ?? 80          # 0 stays 0; a missing port gives 80
let name = user.nick ?? user.name ?? "guest"
```
`a?.b`, `a?.method(args)` and `a?.[i]` give `none` when `a` is `none`,
and skip the rest of the chain, arguments included, so
`user?.address.city` is `none` for a `none` user instead of an error.
Parentheses end the chain: `(user?.address).city` fails when the
inner part is `none`.
```glow
let timeout = options?.timeout ?? 30
show order?.items?.[0]?.name ?? "no items"
```
`x ??= value` sets `x` only when it is `none`. `??` binds more loosely than
`or` and more tightly than `when ... otherwise`.

### String Concatenation
```glow
let full = "Hello" + " " + "World"   # "Hello World"
```

---

## 5. Strings

### String Literals
```glow
let s1 = "Hello, World!"       # Double-quoted string
let s2 = "Line1\nLine2"        # Escape sequences: \n, \t, \r, \\, \"
let s3 = '{"ok": true}'        # Single quotes: handy for JSON
```

### F-Strings (Interpolation)
Any expression can go between braces; `{{` and `}}` are literal braces.
```glow
let name = "GlowLang"
let version = 1
show f"Welcome to {name} v{version}!"
show f"{name.upper()} has {len(name)} letters, next version {version + 1}"
```

After the expression, `:` and a format spec control how it is written, the
same mini-language as `format()` below:
```glow
let price = 1234.5
show f"Total: {price:,.2f}"     # Total: 1,234.50
show f"[{7:>3}] [{0.256:.1%}]"  # [  7] [25.6%]
```
A string literal inside the braces is not supported yet; put it in a
variable first. An expression that cannot be read raises an error saying so.

### String Operations
```glow
let s = "Hello, World"
let length = len(s)          # String length
let ch = s[0]                # Character by index (s[-1] is the last); out of range raises
let sub = s[0:5]             # Slicing: "Hello"
let parts = s.split(", ")    # Split into a list
```

### Unicode
Strings hold Unicode text (stored as UTF-8), and everything that counts or
indexes works in characters (code points), as in Python: `len`, `s[i]`,
slices, `find`, `split("")`, `for each ch in s`, `pairs(s)` and regex match
positions.
```glow
let s = "héllo 😀"
show len(s), s[1], s[-1], s[0:5]    # 7 é 😀 héllo
show s.find("😀"), s.byte_len()      # 6 11
show "straße".upper(), "ΑΒΓ".lower() # STRASSE αβγ
```
`s.byte_len()` and `s.bytes()` (a list of numbers 0-255) give the UTF-8
bytes, for protocols and binary data: an HTTP `Content-Length`, say, or
`crypto.random_bytes(n)`, which returns n raw bytes. `upper()` and `lower()`
use the full Unicode case tables (including mappings to several characters,
as `ß` to `SS`), without locale or context rules such as Greek final sigma.
A byte that is not valid UTF-8 counts as one character, so no input is lost.
Indexing pure-ASCII text is constant-time, and walking any string with
`s[i]` from start to end takes linear time.

### String Methods
| Method | Result |
|--------|--------|
| `s.upper()`, `s.lower()` | Convert Unicode case and preserve invalid bytes. Unchanged ASCII text reuses the original string. |
| `s.trim()` (`strip`), `s.trim_start()`, `s.trim_end()` | Whitespace removed; `s.trim("-=")` removes those characters instead |
| `s.replace(old, new)` | Every occurrence replaced |
| `s.contains(x)`, `s.starts_with(x)`, `s.ends_with(x)` | `true` / `false`; `s.starts_with(x, start)` looks at position `start` (from the end when negative) |
| `s.find(x)`, `s.find_last(x)` | Position of the first or last `x` (in characters), or `-1`; `s.find(x, start)` looks from position `start` on (from the end when negative) |
| `s.count(x)` | Number of non-overlapping occurrences, or zero if `x` is empty |
| `s.split(sep)`, `s.lines()` | List of parts; `s.split()` with no separator gives the words (split at any spaces, tabs and new lines, none empty) |
| `s.cut_at(sep)` | `[before, sep, after]` at the first `sep`: `"host:80".cut_at(":")` is `["host", ":", "80"]`; without a `sep` in it, `[s, "", ""]` |
| `sep.join(list)` | Items joined with `sep` |
| `s.is_number()` | Whether `float(s)` would succeed |
| `s.is_digit()`, `s.is_alpha()`, `s.is_alnum()`, `s.is_space()` | Whether `s` is not empty and every character is a digit `0`-`9`, a letter, a letter or digit, or a space, tab or new line: `"2026".is_digit()`, `"Zoë".is_alpha()`. A letter outside ASCII counts when it has an upper and lower case, so Chinese or Arabic letters do not |
| `s.is_utf8()` | Whether every byte of `s` is valid UTF-8. A text read from a file or a socket may hold other bytes; `xml.parse` and `toml.parse` refuse them |
| `s.pad_start(width, fill)`, `s.pad_end(width, fill)` | Padded to `width` characters with `fill` (one character, a space by default) in front or behind: `"7".pad_start(3, "0")` is `"007"`; longer text is unchanged |
| `s.remove_prefix(p)`, `s.remove_suffix(p)` | Without `p` at the start or end, when it is there: `"report.csv".remove_suffix(".csv")` |
| `s.capitalize()`, `s.title()` | First letter of the text, or of every word, in upper case and the rest in lower case: `"the quick fox".title()` is `"The Quick Fox"` |
| `s.backwards()`, `s.numbered(start)` | The characters in the opposite order; `[[0, first], [1, second], ...]` |
| `s.code()` | The Unicode number of the first character (`ord(s)` is the same): `"A".code()` is `65` |
| `s.byte_len()`, `s.bytes()` | Size in UTF-8 bytes; the bytes as a list of numbers |

If you come from Python, these spellings work too: `startswith`, `endswith`,
`lstrip`, `rstrip`, `rjust` (`pad_start`), `ljust` (`pad_end`),
`removeprefix`, `removesuffix`, `isspace`, and for sets `issubset`,
`issuperset` and `isdisjoint`.

---

## 6. Lists

Inside a list or dict, strings show in quotes (with `\n`, `\t`, `\"`
escaped), so different values always look different: `show ["a, b", "c"]`
prints `["a, b", "c"]`, not `[a, b, c]`. A string on its own still shows
as plain text: `show "hi"` prints `hi`.

### Creation
```glow
let empty = []
let nums = [1, 2, 3, 4, 5]
let mixed = [1, "two", 3.0, true]
let joined = [0, ...nums, 6]     # ...spreads another list's items in
```

### Access and Modification
```glow
let first = nums[0]          # Index access (0-based)
let last = nums[len(nums) - 1]
nums[0] = 100                # Index assignment

# Negative indexing
let tail = nums[-1]           # Last element
```

Indexing past either end raises "List index out of range". Looking up a missing
dictionary key gives `none` (or use `d.get(key, default)`).

### Slicing
```glow
let sub = nums[1:3]          # Elements at index 1, 2
let from2 = nums[2:]         # From index 2 to end
let to3 = nums[:3]           # From start to index 2
```

A third part is the step: `[start:stop:step]` takes every `step`-th item. A
negative step walks backwards, and start and stop then default to the far
ends. Slices work the same on strings, by characters, and follow Python's
rules exactly:
```glow
let nums = [0, 1, 2, 3, 4, 5]
show nums[::2]               # [0, 2, 4]
show nums[1::2]              # [1, 3, 5]
show nums[::-1]              # [5, 4, 3, 2, 1, 0]
show "glow"[::-1]            # wolg
```
A step of 0 is an error.

### List Operations
```glow
nums.push(6)                 # Append (also append(nums, 6))
let length = len(nums)       # Length
let r = range(10)            # [0, 1, 2, ..., 9]
```

### List Methods
| Method | Result |
|--------|--------|
| `push(x)` / `append(x)`, `pop()`, `insert(i, x)`, `extend(list)` | Change the list |
| `remove(x)` | Removes the first `x`; `true` if one was removed |
| `index(x)`, `contains(x)`, `count(x)` | Position (or `-1`), membership, how many items equal `x` |
| `sort(key, descending)`, `reverse()` | Reorder in place. The key function must not remove items from the list |
| `map(f)`, `filter(f)`, `reduce(f, start)`, `each(f)` | Functional helpers |
| `in_order(key, descending)`, `backwards()` | A new list, sorted or in the opposite order; the list itself stays as it is |
| `numbered(start)` | `[[0, first], [1, second], ...]`, counting from `start` (default 0) |
| `pair_up(other, ...)` | `[[a0, b0], [a1, b1], ...]`, as long as the shortest list |
| `join(sep)`, `copy()`, `clear()`, `first()`, `last()`, `is_empty()` | |

`sorted(list, key, descending)`, `reversed(x)`, `enumerate(list, start)` and `zip(a, b)` do the
same as `in_order`, `backwards`, `numbered` and `pair_up`. Global helpers: `min(...)`, `max(...)`,
`sum(list)`, `abs(x)`.

```glow
let scores = [72, 95, 88]
show scores.in_order(none, true)                # [95, 88, 72]
for each [place, score] in scores.in_order().numbered(1):
    show place, score                           # 1 72, then 2 88, then 3 95
end
show scores.map(func(x): x + 5)                 # [77, 100, 93]
show scores.filter(func(x): x > 80).join(", ")
```

---

## 7. Dictionaries

### Creation
```glow
let empty = {}
let user = {"name": "Alice", "age": 30}
```

Keys are text. A number or `true`/`false` used as a key is stored as its
text, so `d[1]` and `d["1"]` are the same entry and `d.keys()` gives
`["1"]`. Other values (`none`, lists, dicts, objects) cannot be keys and
raise an error.

Dictionaries keep insertion order: `keys()`, `values()`, `for each` loops,
`show` and `json.stringify` list entries in the order they were added.
Updating a key keeps its place; removing a key and adding it again moves it
to the end. `json.parse` keeps the document's order.

### Access and Modification
```glow
let name = user["name"]           # Key access
user["email"] = "alice@glow.dev"  # Add/update key
```

### Dictionary Iteration
```glow
for each key, value in user:
    show key, ":", value
end

for each i, item in ["a", "b"]:     # index and item for lists
    show i, item
end
```

### Dictionary Methods
```glow
let has = user.has("name")              # Key exists?
let city = user.get("city", "unknown")  # Value or a default
let tags = user.get_or_add("tags", [])   # The same, and keeps the default in the dict
let names = user.keys()
let entries = user.items()              # [[key, value], ...]
user.remove("email")
```

### Dot Access
`user.name` reads the key `"name"`. A missing key reads as `none` (handy for
option dictionaries such as `opts.timeout`); use `user.has("name")` to tell
a missing key from one that holds `none`. Other values are strict: reading a
property a string, list, number, object or `none` does not have is an error:
```glow
"glow".length        # error: string has no property 'length' (use len(x) for its length)
none.name            # error: cannot read property 'name' of none
```

### Sets
A set holds each item once, in the order the items were first added.
`{a, b}` makes one (`{}` is still an empty dict), and so does `set(items)`
from a list, the characters of a string, a dict's keys or another set:
```glow
let tags = {"red", "green"}
let seen = set([3, 1, 3, 2])     # {3, 1, 2}
tags.add("blue")
show "red" in tags, len(seen)    # true 3
for each t in tags:
    show t
end
```
| Operation | Result |
|-----------|--------|
| `a \| b`, `a.union(b)` | Items in either |
| `a & b`, `a.intersection(b)` | Items in both |
| `a - b`, `a.difference(b)` | Items in `a` but not `b` |
| `a ^ b`, `a.symmetric_difference(b)` | Items in exactly one |
| `add(x, ...)`, `add_all(items, ...)` / `update(items, ...)`, `remove(x)` (error if missing), `discard(x)`, `clear()` | Change the set. `add_all` takes what `set()` takes: a list, a string (its characters), a set or a dict (its keys) |
| `has(x)` / `contains(x)`, `is_subset(b)`, `is_superset(b)`, `is_disjoint(b)` | `true` / `false` |
| `copy()`, `to_list()`, `is_empty()`, `len(s)` | |

The methods also take a list where they need another set. Equal numbers
are one item (`{1, 1.0}` is `{1}`), but `1`, `"1"` and `true` are three.
Lists, dicts and sets cannot be items, because they can change; objects
can, and each object is its own item. `==` compares the items, and
`sorted`, `min`, `max`, `sum` and `...spread` accept sets.

---

## 8. Control Flow

### If / Else
```glow
if x > 0:
    show "Positive"
otherwise:
    show "Non-positive"
end
```

### When / Eif / Otherwise (Natural Style)
```glow
when temperature > 80:
    show "Hot"
eif temperature > 60:
    show "Warm"
eif temperature > 40:
    show "Cool"
otherwise:
    show "Cold"
end
```

A condition does not have to be a bool. These count as false: `false`,
`none`, `0`, `0.0`, `""`, and an empty list, dict, set, buffer or tensor.
Everything else counts as true, objects and functions included. `loop when`,
`and`, `or`, `not` and `bool(x)` use the same rule:
```glow
let cart = {"tea": 2}
when cart:
    show "ready to pay"
end
```

### Conditional Expression
`value when condition otherwise other` picks one of two values. Only the
chosen side is evaluated. It binds more loosely than every other operator, and
can be chained:

```glow
let kind = "even" when n % 2 == 0 otherwise "odd"
let size = "big" when n > 100 otherwise "medium" when n > 10 otherwise "small"

func absval(v):
    give back v when v >= 0 otherwise -v
end
```

### Choose (or `match`)
`choose` / `option` can also be written `match` / `case`:
```glow
choose size:
    option "s", "m":
        show "in stock"
    otherwise:
        show "sold out"
end
```
`choose` runs the first `option` whose pattern fits the value, or the
`otherwise` block when none does:
```glow
choose command:
    option "start", "go":            # equal to any of these
        start()
    option ["move", x, y]:           # a list of three: captures x and y
        move(x, y)
    option ["say", ...words]:        # ...words gets the rest of the list
        show " ".join(words)
    option n when type(n) == "int" and n > 100: # a bare name captures; when adds a test
        show "big number", n
    option _:                        # anything
        show "unknown"
end
```
In a pattern, a bare name captures the value and `_` matches anything.
`none`, numbers, text, dotted names such as `Color.RED`, and other expressions
are compared with `==`. To compare with a variable, use a guard:
`option v when v == limit:`. `stop`, `skip` and `give back` inside an option work as
anywhere else. `choose`, `option`, `match`, `case` and `enum` remain ordinary names outside
these statements.

### Loop When (or `while`)
```glow
let left = 3
loop when left > 0:
    left -= 1
end
```
`while` means the same:
```glow
let count = 0
while count < 10:
    show count
    count = count + 1
end
```

### For Each Loop
```glow
let items = ["apple", "banana", "cherry"]
for each item in items:
    show item
end
```

With names in brackets, each item (a list) is unpacked into them:
```glow
for each [name, score] in names.pair_up(scores):
    show name, score
end
```
`for each i, item in list` (no brackets) still gives the index and the item,
and `for each key, value in dict` the key and the value.

### Every Loop (Range-based)
`every i from a to b` counts up from `a` to `b`, both included. When `b` is
less than `a` it runs zero times (so `every i from 1 to len(items)` is safe
for an empty list); to count down, loop over `range(10, 0, -1)`.
```glow
every i from 0 to 9:
    show i
end

# Iterating over collections
every row in rows:
    show row
end
```

---

## 9. Functions

### Function Declaration
GlowLang provides three synonymous keywords for functions:

```glow
# Using 'func'
func add(a, b):
    give back a + b
end

# Using 'action'
action greet(name):
    give back "Hello, " + name
end

# Using 'can'
can process(data):
    show "Processing:", data
end
```

All three are semantically identical. Convention:
- `func` — general-purpose functions
- `action` — methods within classes/blueprints
- `can` — capability methods in blueprints

### Return Values
`give back x` and `return x` are the same.

```glow
func square(n):
    give back n * n
end

let result = square(5)   # 25
```

### Default Returns
Functions without a `give back` return `none`, and so does
a function that ends without reaching one.

### Variables in Functions
A function reads and changes a global that was declared (with `let`) before
the function. Assigning to any other name inside a function makes a local
variable, the way Python does, so declare globals a function changes above
the function:
```glow
let count = 0
func bump():
    count = count + 1     # the global, declared above
end
```

### Default Parameter Values
A parameter can have a default value, used when the caller leaves that
argument out (or passes `none`). A parameter with no default that the caller
leaves out is `none`. Passing more arguments than a function, method,
lambda or class `init` declares is an error, such as
`greet() takes 2 arguments but 3 were given`.

```glow
func greet(name, greeting = "Hello", mark = "!"):
    give back greeting + ", " + name + mark
end

greet("Ana")              # Hello, Ana!
greet("Ana", "Hi")        # Hi, Ana!
greet("Ana", none, ".")   # Hello, Ana.

let add = func(x, y = 10): x + y
add(1)                    # 11
```

The default is evaluated each time the function is called, so `items = []`
gives every call its own new list.

### Declared Types
A parameter and a function's return value can be given a type, in either of
two ways: `name: type` and `-> type`, or `name as type` and `gives type`.
The two can be mixed, and parameters without a type take anything:
```glow
func fib(n: int) -> int:
    when n < 2:
        give back n
    end
    give back fib(n - 1) + fib(n - 2)
end

func half(x as float) gives float:
    give back x / 2
end

func label(item, count: int = 1) -> string:
    give back f"{count} x {item}"
end

let square = func(x: int) -> int: x * x
```
The types are the names `type()` gives: `int`, `float`, `bool`, `string`,
`list`, `dict` and `set`. A value of another type raises an error when the
function is called or returns, in the interpreter and in compiled code
alike:
```glow
fib("5")      # fib: n must be int, not string
```
A parameter is checked after its default is applied. A `float` parameter
or return value takes an int and turns it into a float (`half(3)` is
`1.5`); nothing else is converted. An `int` stays exact at any size. A
function with a return type that ends without `give back` raises, because it
returned `none`. A generator function (one that uses `hand out`) checks its
parameters when the first value is asked for, which is also when their
defaults are applied.

A variable gets a type in its `let`, the same two ways. The value is
checked there and at every later assignment to the name: `=`, `+=` and the
other compound assignments, unpacking, and a `for` loop that uses the name.
A typed parameter keeps its type the same way:
```glow
let count: int = 0
let ratio as float = 1      # a float
count += 1
count = "two"               # count must be int, not string
```
A failed check leaves the variable as it was. A `let` without a type makes
the name untyped again; the type holds from the `let` on, in the order of
the source. A closure that changes a typed variable of the function around
it is checked too.

`as` and `gives` are keywords only in a function's first line and right
after `let name`, so variables named `as` or `gives` keep working.

### Compiling Typed Functions to C
`glowlang build --c app.glow` makes the same one-file executable as
`glowlang package`, with the program's typed functions compiled to C where
they can be. It lists what went to C and why the rest did not:
```
$ glowlang build --c fib.glow -o fib
Compiling fib.glow to C:
  fib goes to C
Package created: fib (1 file)
```
A top-level function goes to C when:
- its return type is `int`, `float` or `bool`. Parameters have one of these
  types or a typed buffer annotation, without defaults;
- it uses those scalar values and the buffer operations described below;
- it uses only `let`, `=`, the compound assignments, `when`/`eif`/`otherwise`,
  `loop when`, `for x from a to b`, `stop`, `skip`, `give back`, arithmetic,
  comparisons, `and`/`or`/`not` and `value when c otherwise d`;
- it calls only functions that also go to C.

A parameter such as `a: buffer[float32]` accepts buffers and slices of that
element type. Both `run` and `build --c` check the type at the call. The
element types are `float32`, `float16`, `int32`, `int8` and `uint8`.
Generated C reads directly from the view. It checks integer indices against
the view length and counts negative indices from the end. On an out-of-range
index the original body runs and raises the usual error. A function with one range
loop and no calls can write numbers to a float32 buffer or integers to a uint8
buffer. The only store must be the last statement of each iteration.
Every buffer access must use the loop counter as its index. Other writers
and functions that pass a buffer to a writer stay in GlowLang.

The generated function runs twice. The first pass checks the call without
writing so that a fallback cannot repeat an earlier write. The second
starts with the original arguments and performs the stores. A negative
start, a mapped or shared buffer or two views of the destination's storage with
different starting offsets send the call to GlowLang instead.

A range loop reads its upper bound once, before the first iteration.
Changing the bound variable inside the loop does not change the range.

When the C code declines a call before any writes, the GlowLang body runs
the same call instead and the program
behaves exactly as under `glowlang run`. The C code gives up when:
- an int would pass 64 bits (the GlowLang body then gives a big integer);
- a float addition, subtraction or multiplication would convert an integer
  of magnitude greater than 2^53 or give a result of magnitude at least 2^53;
- it would divide by zero (the GlowLang body raises);
- the recursion is deeper than 5,000 calls.

One difference is left: a float result of zero may print as `-0` in the built
program where `glowlang run` prints `0`. The two are equal in comparisons.

A few things keep a function GlowLang:
- `/` on two ints, whose result is an int or a float depending on the
  values;
- comparing an int with a float;
- reading a variable outside the block of its `let`.

It needs the runtime library and `glowlang_embed.h` next to `glowlang`.
The downloads include them; in a source checkout the CMake build puts them
there (on Linux, `make lib` does too). It also needs a C compiler:
- Linux: `cc` (or the one `CC` names), with the OpenSSL and SQLite
  development libraries (`libssl-dev` and `libsqlite3-dev` on Debian and
  Ubuntu). The Linux download includes zlib in the runtime archive.
  Building that archive from source needs `zlib1g-dev`.
- macOS: `cc` (or the one `CC` names) from the Xcode command line tools
  (`xcode-select --install`). The library already holds OpenSSL.
- Windows: `clang-cl` (or the one `CC` names) from LLVM, with the Visual
  Studio C++ build tools. The library already holds OpenSSL, SQLite and zlib.

The Microsoft Store install does not include the library.

### Named Arguments
An argument can be passed by its parameter's name, after the positional
ones. Parameters left out in between get their defaults:
```glow
greet("Ana", mark = ".")           # Hello, Ana.
greet(mark = "?", name = "Bo")     # Hello, Bo?
let p = Point(y = 5)               # constructors (init's parameters) too
```
A name that is not a parameter, or one that a positional argument already
filled, is an error (`greet() has no parameter named 'nope'`,
`greet() got two values for 'name'`). Built-in functions take positional
arguments only.

Calls are matched to the parameters when the program is compiled, so they
run as fast as plain calls, when the target is certain: a function or a
class (its `init`) defined once in the program, or a method whose name only
one class or trait defines (and no field or dict key uses). Other calls
(lambdas, functions with `...rest` or `**opts`, method names several classes
define) are matched when they run, with the same results.

### Any Number of Arguments: `...rest`
A last parameter written `...name` collects the extra arguments into a list
(empty when there are none). It works for functions, lambdas, methods and
`init`:
```glow
func total(first, ...rest):
    give back first + sum(rest)
end
total(1)            # 1, rest is []
total(1, 2, 3)      # 6, rest is [2, 3]
let count = func(...xs): len(xs)
```

### Spreading a List: `...list`
`...list` in a call passes the list's items as separate arguments; in a list
literal it puts them in place:
```glow
let nums = [5, 6, 7]
total(...nums)          # total(5, 6, 7)
max(...nums, 10)
let more = [0, ...nums, 8]   # [0, 5, 6, 7, 8]
let copy = [...nums]         # a new list
super.init(...parts)         # inside a method
```
Spreading anything other than a list or a set is an error.

### Name = Value Arguments as a Dict: `**opts`
A last parameter written `**name` collects the `name = value` arguments that
no other parameter takes, as a dict (a new empty one when there are none). It
may follow a `...rest` parameter. `**dict` in a call passes a dict's entries
as `name = value` arguments:
```glow
func tag(name, ...children, **attrs):
    give back name + " " + string(children) + " " + string(attrs)
end
tag("p", "hi", id = "intro")     # p ["hi"] {"id": "intro"}

let style = {"color": "red", "size": 2}
tag("span", **style)             # span [] {"color": "red", "size": 2}
```
Together they let a wrapper pass on every argument it is given:
```glow
func logged(f):
    give back func(...args, **opts):
        show "calling " + string(args) + " " + string(opts)
        give back f(...args, **opts)
    end
end
```
A name given twice (directly and in a `**dict`, or in two dicts) is an
error, and so is `**` on anything but a dict.

### Generators: `hand out` (or `yield`)
`hand out x` and `yield x` are the same, and so are `hand out from xs` and
`yield from xs`.

A function whose body contains `hand out` is a generator function. Calling it runs
none of its code yet: it returns a generator, and the body runs a piece at a
time as the generator is stepped, pausing at each `hand out` and handing over its
value. Values are made only when they are needed, so a generator can be
endless.

```glow
func count_up(limit):
    let i = 0
    loop when i < limit:
        hand out i
        i += 1
    end
end

for each n in count_up(3):
    show n                       # 0, then 1, then 2
end
show [n * n for each n in count_up(4)]   # [0, 1, 4, 9]

let g = count_up(2)
show next(g), next(g)            # 0 1
show next(g, "done")             # done: g has no more values

func naturals():
    let n = 1
    loop when true:
        hand out n
        n += 1
    end
end
for each n in naturals():
    when n > 3:
        stop                     # leaves the generator paused
    end
    show n
end

func chain(a, b):
    hand out from a              # each item of a list, set, string or generator
    hand out from b
end
show [v for each v in chain([1, 2], count_up(2))]   # [1, 2, 0, 1]
```

- `next(g)` gives the next value and raises once `g` has finished;
  `next(g, default)` returns `default` instead.
- `give back` ends a generator. A bare `yield` hands over `none`.
- Methods and lambdas can be generators. Inside a method, `self` works as
  usual.
- An error raised in the body reaches whoever is stepping the generator, and
  the generator is then finished.
- `for each i, x in g` numbers the values as they come (0, 1, 2, ...), as
  for a list, so it works on an endless generator too. Write
  `for each [a, b] in g` to take each value apart instead.
- `g.close()` finishes a generator early: the `always` blocks around the
  `hand out` it is paused at run, and `next(g)` then finds it finished. A
  `catch` in the generator does not see the close, as Python's
  `except Exception` does not see `GeneratorExit`. `using g as x:` closes
  it when the block ends.
- A generator dropped while paused inside an `attempt` still runs its `always`
  blocks: once the collector finds nothing uses it any more, or at the
  latest when the program ends. An error raised there is reported and the
  program goes on.
- `super` works inside a generator method.
- `yield` is a keyword only at the start of a statement, so a variable called
  `yield` still works.

### Decorators: `@`
`@d` on the line above a `func` makes the function's name hold `d(func)`
instead of the function itself. Calls go through it, the function's own
recursive calls included. `functools.cache` remembers results:

```glow
import "functools"

@cache
func fib(n):
    when n < 2:
        give back n
    end
    give back fib(n - 1) + fib(n - 2)
end
show fib(90)                     # 2880067194370816120, at once

func shout(f):
    give back func(...args, **opts): string(f(...args, **opts)).upper() + "!"
end
func repeated(count):            # a decorator that takes arguments
    give back func(f):
        give back func(...args): [f(...args) for each i in range(count)]
    end
end

@shout
func greet(name):
    give back "hello " + name
end
show greet("asha")               # HELLO ASHA!

@repeated(2)
@shout
func hi():
    give back "hi"
end
show hi()                        # ["HI!", "HI!"]
```

- Several decorators are worked out top to bottom, then applied bottom up
  (the one nearest the `func` first), as in Python.
- `@d` is short for writing `name = d(name)` after the function; that works
  too (`fib = cache(fib)`), and every call to the name, from anywhere, runs
  what it holds now.
- A wrapper written as `func(...args, **opts)` that calls
  `f(...args, **opts)` passes on every argument, `name = value` ones
  included (see `**opts` above).
- `cache` compares numbers, text, `true` / `false` and `none` by value and
  other objects by identity; a list, dict or set as an argument is an error.
- GlowWeb's `route`, `get`, `post`, `put` and `del` work as decorators
  when the handler is left out: `@server.get("/hello")`.
- Decorators work on functions, nested functions, generator functions and
  methods.

On a method, the decorator gets a plain function whose first argument is the
object, and `obj.m(...)` runs what it returns, from outside, through `self`
and through `super` alike:

```glow
import "functools"

func logged(f):
    give back func(obj, ...args, **opts):
        show "calling with " + string(args)
        give back f(obj, ...args, **opts)
    end
end

blueprint Account:
    func init(balance):
        self.balance = balance
    end
    @logged
    func deposit(amount):
        self.balance = self.balance + amount
        give back self.balance
    end
    @cache                       # keyed on the object and the arguments
    func fee(months):
        give back months * 2
    end
end
let a = Account(10)
show a.deposit(5)                # calling with [5], then 15
```

- A subclass inherits the decorated method; overriding it (decorated or
  not) replaces it, and `super.m(...)` runs the parent's decorated version.
- A trait's methods can be decorated too. The decorators run once, when
  the trait is made, and every class that uses the trait gets the decorated
  method; a class's own method of the same name wins.

### Recursive Functions
```glow
func fibonacci(n):
    if n <= 1:
        give back n
    end
    give back fibonacci(n - 1) + fibonacci(n - 2)
end

show fibonacci(10)   # 55
```

---

## 10. Lambdas and Closures

### Lambda Expressions
`func` without a name makes a function value. `lambda` means the same:
```glow
let triple = func(x): x * 3
show triple(5)    # 15
```

```glow
let double = func(x): x * 2
show double(5)    # 10

let add = func(x, y): x + y
show add(3, 4)    # 7
```

When the body needs more than one expression, end the header line with `:`,
write the statements, and close with `end`. This works anywhere a value goes,
including inside a call's parentheses, a list or a dict:

```glow
show [3, 1, 2].map(func(x):
    let sq = x * x
    give back sq + 1
end)              # [10, 2, 5]

let handlers = {
    "double": func(x):
        give back x * 2
    end
}
show handlers["double"](21)    # 42
```

### Closures
Lambdas and functions defined inside other functions see the enclosing
function's variables. Each closure keeps its own copy of them, taken when it is
created; assigning to one updates that copy, so the value persists across calls:

```glow
func make_counter():
    let count = 0
    func next():
        count = count + 1
        give back count
    end
    give back next
end

let counter = make_counter()
show counter()   # 1
show counter()   # 2
```

The enclosing function does not see the closure's changes, and a variable
declared with `let` inside the closure is a new local.

A nested function belongs to the function it is defined in, even when it has
the name of a top-level function or of a function it is inside: inside, the
name means the nested function; everywhere else it does not.

### Lambdas in Collections
```glow
let ops = [func(x): x * 2, func(x): x * x]
show ops[0](5)   # 10
show ops[1](5)   # 25
```

### Higher-Order Functions
```glow
func apply(fn, list):
    let result = []
    for each item in list:
        append(result, fn(item))
    end
    give back result
end

let squared = apply(func(x): x * x, [1, 2, 3, 4])
show squared   # [1, 4, 9, 16]
```

---

## 11. Classes and Objects

### Class Declaration
`blueprint` defines a class. `class` means the same:

```glow
blueprint Person:
    func init(name, age):
        self.name = name
        self.age = age
    end

    func greet():
        show f"Hi, I'm {self.name}, age {self.age}"
    end
end

let p = Person("Alice", 30)
p.greet()
```

### Blueprint Style
```glow
blueprint Server:
    action init(port):
        self.port = port
        self.running = false
    end

    action start():
        self.running = true
        show f"Server running on port {self.port}"
    end
end
```

### Self Reference
Inside methods, `self` refers to the current instance:
```glow
blueprint Counter:
    action init():
        self.count = 0
    end

    action increment():
        self.count = self.count + 1
    end

    action value():
        give back self.count
    end
end
```

### Property Access
```glow
let c = Counter()      # runs init
c.increment()
show c.count          # Direct property access
show c.value()        # Method access
```

### Showing an object: `to_string`
An object whose class has a `to_string()` method shows as the text it
returns: in `show`, `str()`, f-strings and inside lists. It must return
text.
```glow
blueprint Point:
    func init(x, y):
        self.x = x
        self.y = y
    end
    func to_string():
        give back "(" + string(self.x) + ", " + string(self.y) + ")"
    end
end
show Point(1, 2)        # (1, 2)
```

### Inheritance
`extends` makes a class inherit another's methods, `init` included. A
method defined in the child replaces the parent's, and chains of any depth
work:
```glow
blueprint Animal:
    action init(name):
        self.name = name
    end
    action speak():
        give back self.name + " makes a sound"
    end
end

blueprint Dog extends Animal:
    action speak():
        give back self.name + " barks"
    end
end

show Dog("Rex").speak()    # Rex barks (init comes from Animal)
```
Extending something that is not a class raises an error.

### Calling the parent: `super`
Inside a method, `super.name(args)` runs the parent class's version of a
method on the same object. It is how a child's `init` lets the parent set up
its part, and how an override adds to the parent's behaviour instead of
replacing it:
```glow
blueprint Puppy extends Dog:
    action init(name, age):
        super.init(name)           # Animal's init sets self.name
        self.age = age
    end
    action speak():
        give back super.speak() + " softly"
    end
end

show Puppy("Bo", 1).speak()    # Bo barks softly
```
`super` looks the method up from the parent upward, so it also finds a
method the parent itself inherited. It works only inside a method of a class
that extends another; anywhere else it raises an error saying so.

### Checking classes: `is_a` and `class_name`
`type(x)` is `"instance"` for every object. To ask about its class:
```glow
let p = Puppy("Bo", 1)
show class_name(p)          # Puppy
show is_a(p, Dog)           # true: Puppy extends Dog
show is_a(p, Animal)        # true: and Dog extends Animal
show is_a(p, "Animal")      # true: a class name works too
```

---

### Enums
```glow
enum Color:
    RED
    GREEN
    BLUE = 10        # members without a value count on from the one before
end
enum Dir: UP, DOWN   # on one line

show Color.RED, Color.GREEN.value, Color.BLUE.name    # Color.RED 1 BLUE
show Color.RED == Color.RED, Color["GREEN"]           # true Color.GREEN
for each name, member in Color:
    show name, member.value
end
```
An enum is a dict from each name to its member. Each member has a `name`
and a `value` and shows as `Color.RED`. Members are equal only to
themselves, work in `choose` (`option Color.RED:`) and in sets, and
`class_name(Color.RED)` is `"Color"`. The first member's default value is
0.

## 12. Traits

Traits define reusable behavior that can be mixed into classes:

```glow
trait Drawable:
    func draw():
        show "Drawing..."
    end
end

trait Resizable:
    func resize(w, h):
        self.width = w
        self.height = h
    end
end

blueprint Widget:
    use Drawable
    use Resizable

    func init(name):
        self.name = name
        self.width = 100
        self.height = 50
    end
end

let w = Widget("button")
w.draw()             # From Drawable trait
w.resize(200, 100)   # From Resizable trait
```

---

## 13. Error Handling

### Attempt / Catch (or `try`)
`attempt` is the same as `try`, and `always` the same as `finally`:
```glow
attempt:
    throw "no paper"
catch e:
    show "could not print:", e
always:
    show "done"
end
```

```glow
attempt:
    show "Risky operation"
    throw "Something went wrong"
catch e:
    show "Caught:", e
end
```

### Always (or `finally`)
An `always` block runs however the `attempt` is left: after the body finishes,
after `catch` handles an error, when an error is not caught (it then goes
on), and when `give back`, `stop` or `skip` leaves early. Use it for cleanup
that must always happen, such as closing a file or a connection:
```glow
let db = sqlite.open("shop.db")
attempt:
    sqlite.exec(db, "insert into orders (item) values ('pen')")
catch e:
    show "could not save: " + string(e)
always:
    sqlite.close(db)          # runs in every case
end
```
`catch` is optional (`attempt:` ... `always:` ... `end`). A `give back` value is
worked out before `always` runs, and a `give back` inside `always` replaces
it. An error raised inside `always` is not caught by its own `catch`; it
goes to the enclosing `attempt`. An error that passes through an `always` is
reported at the line where it was raised.

### Out of memory
A text, list, set or dict too big for the memory that is left raises the error
`out of memory`, which `catch` handles like any other. The value that was
being made larger stays as it was, and the program goes on:
```glow
let log = ""
attempt:
    log = fs.read("server.log")
catch e:
    show "too big to read at once:", e
end
```
Some requests still end the program with `Fatal: out of memory`: a small
object when nothing at all is left even after a collection, and a text made longer with `+=` when its
pieces are put together. On Linux the system may also promise memory
it does not have and then end the program itself, so a limit of
your own on the size of untrusted input is still needed.

### Using (or `with`)
`using a as b:` and `with a as b:` are the same. They use a resource for the
length of a block and let go of it however the block is left: when it ends,
when it raises, and on `give back`, `stop` or `skip`:
```glow
using sqlite.open("shop.db") as db:
    sqlite.exec(db, "create table if not exists orders (item text)")
    sqlite.exec(db, "insert into orders (item) values ('pen')")
end                           # db is closed here, error or not

use "lib/sync.glow"
let m = Mutex()
using m:
    show m.is_locked()        # true: held for the block
end
show m.is_locked()            # false
```
An object takes part through its methods:
- `enter()` (optional) gives the value bound by `as`; without it, `as`
  binds the object itself.
- `exit(error)` runs when the block is left, with the error or `none`. If it
  returns `true` for an error, the error is swallowed; otherwise it goes on.
  `exit()` may leave out the parameter.
- An object with no `exit()` but a `close()` method is closed instead (a
  Postgres connection, a WebSocket, a `Channel`). SQLite handles, TCP
  connections and generators are closed too.

`using a() as x, b() as y:` opens both, in order, and lets go of them in
the opposite order. If `enter()` raises, the block and `exit()` do not run.
`Mutex` (lock and unlock) and the ORM's `Transaction` (commit, or roll back
when the block raises) work with `using`. `using` a value with no
`exit()` or `close()` is an error.

### Throw
```glow
func divide(a, b):
    when b == 0:
        throw "Division by zero!"
    end
    give back a / b
end
```

### Nested Try/Catch
```glow
attempt:
    attempt:
        throw "Inner error"
    catch e1:
        show "Caught inner:", e1
        throw "Propagated"
    end
catch e2:
    show "Caught outer:", e2
end
```

### Exception in Functions
```glow
func risky():
    throw "Error from function"
end

attempt:
    risky()
catch e:
    show "Caught:", e
end
```

---

## 14. Modules and Imports

### Importing Files
```glow
import "lib/utils.glow"         # Import local file
import "lib/ai.glow"            # Import AI library
```

### Module permissions
A `with` list limits what a module, and what it imports, can reach:

```glow
use "report.glow" with ["read:data/", "net:api.example.com", "env:REPORT_KEY"]
```

The entries are `read:PATH`, `write:PATH`, `net:HOST` (`net:*` for any
host), `env:NAME` (`env:*` for all), `listen`, `run` and `ffi`. Anything else
raises `permission denied: report.glow may not ...`. Every limited module
whose code is on the call stack must allow the action, so a limited module
cannot get around its limits through the program's own functions. Modules
loaded without `with`, and the program itself, are not limited, unless it
is run as `glowlang run --allow read:data/ --allow run app.glow`: then the
whole program gets those limits, and on Linux the kernel (Landlock and seccomp) holds
the process and the programs it starts to them as well. See
[module_permissions.md](module_permissions.md) for what each entry allows
and the limits of the design.

### Packages (gdu)
`import` and `use` read local files only; they never download anything. To
use a published package, install it with `gdu` (the GlowLang package
manager), which puts it in `.glow_pkg/` next to your program:

```bash
gdu install middleware
```

```glow
use "middleware"     # found in .glow_pkg/ before the standard library
```

The packages available are the folders of
[GlowLang-packages/packages](https://github.com/anshumali19/GlowLang-packages/tree/main/packages).

A name without `.glow` is looked up next to the importing file, then in
`.glow_pkg/`, then in the standard library.

### Module Pattern
```glow
# math_utils.glow
func square(n):
    give back n * n
end

func cube(n):
    give back n * n * n
end
```

```glow
# main.glow
import "math_utils.glow"

show square(5)   # 25
show cube(3)     # 27
```

---

## 15. Concurrency

### Spawning Threads
```glow
func worker(id):
    show f"Worker {id} started"
    os.sleep(500)
    show f"Worker {id} done"
end

spawn worker(1)
spawn worker(2)
spawn worker(3)

show "Main thread continues..."
os.sleep(1000)
```

### Tasks, Channels and Timers
`lib/async.glow` provides `Channel`, `Task`, `TaskGroup`, `Timer` and `Periodic`:

```glow
use "lib/async.glow"

let results = Channel("results")
func fetch(n):
    results.send(n * n)
end

let group = TaskGroup("work")
group.create("a", func(): fetch(2))
group.create("b", func(): fetch(3))
group.start_all()                  # run on threads and wait
show results.drain()
```

### Concurrency Model
`spawn` starts an operating system thread. A global interpreter lock (GIL) lets one thread run
GlowLang code at a time. A thread gives the lock up while it waits (sleeping, network calls, child
processes, reading input), so threads overlap waiting, not computation. `threads.join_all()` waits for
all spawned threads; the program also waits for them before exiting. To compute on several cores, use
`parallel.map`, `parallel.fill` or `parallel.Pool` (`import "parallel"`), described in the
[process guide](process_guide.md).

---

## 16. Reactive Programming

### Whenever Blocks
`whenever` runs its block each time a condition changes from false to true:

```glow
let temperature = 70

whenever temperature > 100:
    show "ALERT: Overheating!"
    # Take corrective action
end
```

### Event-Driven Patterns
```glow
let event_queue = []

whenever len(event_queue) > 0:
    let event = event_queue[0]
    show "Processing event:", event
end
```

The condition is checked at most once a millisecond. If it calls no function
other than `len()` and reads no `x[i]`, it is not checked while the rest of the
program sleeps or waits.

---

## 17. List Comprehensions

### Basic Comprehension
```glow
let nums = [1, 2, 3, 4, 5]
let doubled = [x * 2 for each x in nums]
show doubled   # [2, 4, 6, 8, 10]
```

### Filtered Comprehension
```glow
let evens = [x for each x in nums when x % 2 == 0]
show evens   # [2, 4]
```

### Range Comprehension
```glow
let squares = [x * x for each x in range(10)]
show squares   # [0, 1, 4, 9, 16, 25, 36, 49, 64, 81]
```

### String Comprehension
```glow
let chars = [c for each c in "hello"]
show chars   # ["h", "e", "l", "l", "o"]
```

### Dict and Set Comprehensions
The same form in braces makes a dict (with `key: value`) or a set:
```glow
let lengths = {w: len(w) for each w in ["a", "bb", "ccc"]}   # {"a": 1, "bb": 2, "ccc": 3}
let big = {k: lengths[k] for each k in lengths.keys() when lengths[k] > 1}
let squares = {x * x for each x in [-2, -1, 0, 1, 2]}          # {4, 1, 0}
```

---

## 18. Standard Library

Every name below exists in the runtime (checked against `<module>.keys()`).

### Built-in Functions
| Function | Description |
|----------|-------------|
| `show a, b` / `print` | Print values separated by spaces |
| `len(x)` | Length of a string, list or dict |
| `time()` | Seconds since 1970 (UTC) as a float, to the microsecond; the same as `os.time()`. `let start = time()` ... `time() - start` is the seconds taken, and `os.format_time("%Y-%m-%d %H:%M:%S", t)` writes one as local date and time |
| `type(x)` | `"int"`, `"float"`, `"string"`, `"bool"`, `"list"`, `"dict"`, `"none"`, `"instance"` (an object), `"class"`, ... |
| `class_name(x)` | The class of an object (`"Dog"`), a class's own name, or `type(x)` for other values |
| `is_a(x, C)` | Whether `x` was made from class `C` or one that extends it (`C` may be a class or its name) |
| `int(x)`, `float(x)`, `str(x)` / `string(x)`, `bool(x)` | Conversions; `int("42")`, `int("ff", 16)` parse text and raise on anything that is not a whole number |
| `range(n)`, `range(start, stop)`, `range(start, stop, step)` | Whole numbers from start (default 0) up to, not including, stop: `range(0, 10, 3)` is `[0, 3, 6, 9]`, `range(5, 0, -1)` is `[5, 4, 3, 2, 1]`. A list has at most 100 million numbers. Both `for each x in range(...)` and `for each i, x in range(...)` count without building the list and have no such limit. The index `i` starts at zero even for a descending range. |
| `enumerate(items, start)` | `[[0, first], [1, second], ...]` (counting from `start`, default 0) |
| `zip(a, b, ...)` | `[[a0, b0], [a1, b1], ...]`, as long as the shortest list |
| `format(value, spec)` | Text for a value: `format(3.14159, ".2f")` is `"3.14"`. Spec: `[[fill]align][sign][0][width][,][.precision][type]` with align `<` `>` `^` `=`, sign `+` or space, type `d` `f` `e` `g` `%` `x` `X` `o` `b` `s` |
| `append(list, x)` | Add to a list |
| `pairs(x)` | `[index, item]` / `[key, value]` pairs |
| `abs`, `min`, `max`, `sum`, `round`, `floor`, `ceil` | Numbers (`min`/`max` take values or one list; `round(x, 2)` rounds to 2 decimal places, `round(x, -2)` to hundreds). Whole numbers stay exact at any size |
| `random()`, `random_int(lo, hi)`, `random_seed(n)` | A float in [0, 1); a whole number from lo to hi inclusive; restart the sequence for repeatable runs (xoshiro256\*\*; for secrets use `crypto.random_bytes`) |
| `sorted(list, key, descending)`, `reversed(x)` | New ordered list (or reversed string) |
| `input(prompt)` / `ask(prompt)` | Read a line from standard input (`none` at end of input) |
| `assert(condition, message)` | Raise an error ("Assertion failed: message") when the condition is false; `attempt`/`catch` can handle it |
| `dict()` | Empty dictionary |
| `set()`, `set(items)` | A set (see Sets) |

### Math (`math.`)
`sqrt`, `pow`, `exp`, `log(x, base)` (an error for x <= 0), `log2`, `log10`, `sin`, `cos`, `tan`,
`asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `hypot`, `abs`, `min`, `max`, `floor`,
`ceil`, `round` (halves away from zero), `trunc`, `isnan`, `isinf`, `vec2_add`, `vec2_dist`, and
the constants `pi`, `e`, `tau`, `inf`, `nan`. NaN follows IEEE 754: `math.nan == math.nan` is
false, and every ordering comparison with NaN is false.

### Caches (`import "lru"`)
```glow
import "lru"
let users = lru.Cache(1000, 60)       # 1,000 items, each kept 60 seconds
func load_user(id):
    give back users.get_or_set(string(id), func():
        give back {"id": id}              # the slow lookup goes here
    end)
end
show load_user(7), users.stats()      # {"id": 7} {"hits": 0, "misses": 1, "evictions": 0}
```
`lru.Cache(max_items, ttl)` keeps up to `max_items` values (default 1,000);
setting a new key when it is full drops the one used least recently. With
`ttl` (seconds) each item expires that long after it was set; `set(key,
value, seconds)` gives one item its own time. Also `get(key, default)`,
`has(key)`, `remove(key)`, `clear()`, `len()` (it counts expired items not
looked at since), `get_or_set(key, make)` (calls `make()` only on a miss)
and `stats()`. Keys are text, as in every dict. Threads may share a cache.

### Tensors (`tensor.`)
| Function | Description |
|----------|-------------|
| `zeros(n)`, `ones(n)`, `create(n)` | New tensor of n numbers |
| `get(t, i)`, `set(t, i, x)` | Element access; `i` is a position, or a list with one index per dimension: `get(m, [row, col])`. `get` gives `none` outside the tensor, and `set` does nothing |
| `add`, `sub`, `mul`, `dot` | Element-wise operations and dot product (AVX2/FMA when available) |
| `matmul(A, rA, cA, B, rB, cB)` | Matrix product |
| `transpose(A, rows, cols)`, `reshape(t, shape)`, `shape(t)` | Shape operations |
| `to_device(t, "cpu" / "cuda")` | Device placement (CUDA only in builds with nvcc) |

### Buffers (`buffer.`)
A buffer holds a fixed number of numbers of one type, side by side in memory. A list keeps
8 bytes for every item; a buffer keeps 1, 2 or 4.

| Function | Description |
|----------|-------------|
| `buffer.zeros(count, dtype)` | New buffer of `count` zeros |
| `buffer.from_list(items, dtype)` | New buffer with the numbers of a list |
| `buffer.shared(count, dtype)` | New buffer of zeros that workers read, and `parallel.fill` writes, without a copy (see below) |
| `fs.mmap_buffer(path, dtype)` | The numbers stored in a file, read from the disk as they are used (see below) |
| `fs.write(path, b)`, `fs.append(path, b)` | Store the buffer's bytes in a file, or add them to its end |
| `b[i]`, `b[i] = x` | Element access. A negative `i` counts from the end; one outside the buffer raises an error |
| `b.slice(offset, count)` | `count` elements from `offset` on, as a view: it shares the memory, so a write through either is seen by both |
| `b.fill(x)` | Set every element to `x` and return `none`. The same checks as for `b[i] = x` apply even when the buffer is empty. |
| `b.copy_from(other)` | Copy all elements from a buffer of the same type and length and return `none`. Overlapping slices work as if the source were copied first. |
| `b.to_list()` | The numbers, copied into a list |
| `b.dtype`, `len(b)` | The type's name and the number of elements |

| `dtype` | Holds |
|---------|-------|
| `"float32"` | 32-bit floats, about 7 digits |
| `"float16"` | 16-bit floats, about 3 digits, up to 65504 |
| `"int32"` | Whole numbers from -2147483648 to 2147483647 |
| `"int8"` | Whole numbers from -128 to 127 |
| `"uint8"` | Whole numbers from 0 to 255 |

```glow
let b = buffer.from_list([1, 2, 3, 4], "float32")
let half = b.slice(2, 2)
half[0] = 30
show b                      # [1, 2, 30, 4]
for each x in half:
    show x
end
```

A value the type cannot hold raises an error and changes nothing: `300` or `1.5` in an `int8`
buffer, text in any buffer. The two float types round to the nearest number they have, so `0.1`
reads back from `float32` as `0.10000000149011612`, and a number too large for them becomes
`inf`.

`for each`, `in`, `show`, `sum`, `min`, `max` and `json.stringify` treat a buffer like a list.
Other functions that take a list need `b.to_list()`. `==` is true only for the same buffer
object; compare contents with `a.to_list() == b.to_list()`. `parallel.map` copies buffers to its workers and
back, as it does lists, except those described next.

The numbers of a `buffer.shared` or `fs.mmap_buffer` buffer are not copied. The worker's buffer, or a
slice sent to it, reads the same memory, which stays for as long as the program or a worker uses it.
Workers may only read it: a write there raises an error, and so does passing it to a C function. The
same holds for such a buffer in a worker's result. The program itself may write to a shared buffer,
but must not do so while workers read it; what they would read then is undefined. To have workers write
one, each its own part, use [`parallel.fill`](process_guide.md#several-workers-on-one-buffer).

`fs.mmap_buffer` maps the file into memory instead of reading it, so opening a large file is quick
and only the parts a program uses take up memory:

```glow
fs.write("weights.bin", buffer.from_list([0.5, 1.5, 2.5], "float32"))
let weights = fs.mmap_buffer("weights.bin", "float32")
show len(weights), weights[0]       # 3 0.5
let last = weights.slice(1, 2)      # no copy
```

- The file must hold nothing but the numbers, lowest byte first, as `tofile` in NumPy writes them
  on a PC. Its size must be a whole number of elements. The type is not stored in the file.
- A write such as `weights[0] = 1` changes only this buffer, never the file.
  `fs.write("weights.bin", weights)` saves it.
- `fs.write` and `fs.copy` never change a file that a buffer uses. They put a new file in its
  place, and the buffer keeps its numbers. Where no new file may be made beside it, `fs.write`
  returns `false` and `fs.copy` raises an error.
- Another program must not shorten the file while the buffer is in use. Windows refuses that; on
  Linux and macOS the GlowLang program stops with a crash when it reads the missing part.
- Windows sets aside memory for the whole file, because every element may be written. A file
  larger than the free memory and page file together cannot be mapped there.

The first element of a buffer made by `zeros`, `from_list`, `shared` or `mmap_buffer` lies on a 64-byte
boundary. A slice starts wherever its first element is, and keeps the whole buffer in memory for as
long as the slice is used.

A C function gets a buffer's memory directly through a parameter such as `float32*`, without a copy; see
[Passing buffers](ffi_guide.md#passing-buffers).

### HTTP (`http.`)
Server: `listen(port, host)`, `port(server)`, `accept(server)`, `read(client, seconds, max_body)`, `send(client, data)`, `close(handle)`, `wait(sockets, ms)`, `pair()`.
`listen` returns -1 when it cannot listen: the port is taken (on Windows too) or is not
between 0 and 65535. `listen(0)` lets the system pick a free port, and
`port(server)` gives the port a listener is bound to.
Without `host`, only this computer can connect (the server listens on 127.0.0.1).
`listen(8080, "0.0.0.0")` lets every network reach it, and one of the computer's addresses
limits it to that network. `net.listen(port, host)` and `ssl.listen(port, cert, key, host)`
work the same way.
`ssl.accept(listener)` waits for a client of `ssl.listen` and gives its connection as a
[`tcp` value](#tcp-tcp), whose `send` and `recv` go through TLS. It gives `none` when the client does
not speak TLS or goes quiet for 10 seconds during the handshake. `cert` and `key` are PEM files.
`read(client)` returns one whole request (headers and the `Content-Length` body), or `none` when
the client closes the connection before the request is complete. With `seconds`, the request line
and headers must arrive within that time, and the body may pause no longer than that; otherwise
`read` gives `none`, so a client that sends a byte now and then cannot hold the connection. Without
`seconds` it waits as long as it takes. Headers over 64 KB raise an error starting
`http.read: headers`, and a `Content-Length` over `max_body` bytes (64 MB when left out) raises
one starting `http.read: body`, before the body is read. So do a `Content-Length` that is not one
plain number and a `Transfer-Encoding` header (chunked bodies are not supported). Data whose first line does not hold
`HTTP/` is returned as soon as a line of it arrives, or when the client closes the connection.
`wait(sockets, ms)` waits up to `ms` milliseconds (`none`: no limit) until one of the listed
sockets has data to read, a connection to accept, or was closed by the other side, and returns
the list of those: `[]` when the time ran out, and at once for an empty list. `pair()` returns
two sockets `[a, b]` connected to each other: what is sent on one can be read on the other, so
another thread can wake a `wait` by sending on `b`. A third argument, a list of sockets to send
on, makes `wait` also return those that take data again.
`take(client, text, want, max_body)` and `give(client, text, sent)` are `read` and `send` that
never wait. `take` adds what has arrived to `text` (`""` at first) and returns `[want, text]` to
call it with again (`want` is -1 at first), `[0, request, rest]` once the request is whole, or
`none` when the connection is closed. `give` sends what fits from byte `sent` on and returns how
many bytes are sent in all, or -1 when the connection is closed.
GlowWeb waits for all of its connections in one `wait` and answers a request in a thread of its
own once it has arrived whole, at most 100 at once; a connection that is still sending its
request, is slow to read its answer, or is idle between requests, holds no thread. It keeps a connection open for the next request (HTTP
keep-alive) and closes it after 5 idle seconds, when the client asks, or when a handler sets
`Connection: close`. Its `Server` has limits a program may change before `start()`: `timeout`
(10 seconds for a request to arrive), `max_body` (10 MB; a larger body is answered with 413) and
`max_connections` (500 open at once, idle ones included; more wait to be accepted). Headers over
64 KB are answered with 431, a length that is not one plain number with 400, and a chunked body
with 411. A client that takes nothing of its answer for 60 seconds is cut off. `shutdown()` stops taking connections; the server answers the ones
open, then closes its port, so a client that connects after that is refused.

Client: `request(method, url, options)` returns `{"status", "body", "headers", "url"}`
(`url` is where redirects ended). Options: `headers` (dict), `body`, `timeout`
(seconds, default 30), `follow_redirects` (default true), `max_redirects`
(default 10), `verify` (default true). HTTPS checks the server's certificate
and host name against the system's trusted roots; `"verify": false` turns
that off for test servers. Chunked responses are decoded. A failure raises an
error that says what went wrong (cannot resolve host, timed out, certificate
not trusted, connection closed before the end of the body, ...), and so does a control character such as a line break in the
method, the URL or a header; a space in the URL is sent as `%20`.
`lib/http_client.glow` builds on this. A redirect to
another host or port does not get the `Authorization`, `Cookie` and
`Proxy-Authorization` headers; one from `http` to `https` on the same host does.

`url_encode(text)` writes every byte but `A-Z a-z 0-9 - . _ ~` as `%XX`
(`"café"` is `"caf%C3%A9"`); `url.encode` uses it.
`url_decode(text, plus)` turns `%XX` back into the bytes they stand for
(`"caf%C3%A9"` is `"café"`); with `plus` true, `+` becomes a space as in
query strings. A `%` without two hex digits stays as it is, and text that
would not be valid UTF-8 comes back unchanged. GlowWeb decodes query
parameters and `:name` route parts with it.

```glow
let r = http.request("GET", "https://example.com/", {"timeout": 10})
show r["status"], len(r["body"])
```

The `"body"` option is text or a uint8 buffer, whose bytes are sent as they
are. This sends a compressed body:
```glow
http.request("POST", "https://example.com/", {
    "headers": {"Content-Encoding": "gzip"},
    "body": gzip.pack("a long report")})
```

### TCP (`tcp.`)
`tcp.connect(host, port, seconds)` opens a plain TCP connection, a value of
type `tcp`, and raises an error when the host cannot be found or does not
answer within `seconds` (default 10). It sends and receives text as it is,
with no protocol on top: for a protocol GlowLang has no client for, or a test
that talks to a server byte by byte.

`tcp.tls(host, port, seconds, ca_file)` connects and starts TLS before
returning a `tcp`. The connection and handshake each have their own
timeout in seconds (default 10). The certificate must be trusted and match
the host. For an IP address it must list that address. A DNS name is sent
as the TLS server name. An IP address is not sent.

`conn.start_tls(seconds, ca_file)` upgrades a plain `tcp.connect` connection
in place and returns it. It checks the original host. For STARTTLS, read
and check the complete positive reply first. Reject extra bytes in that
reply before upgrading. The connection closes if unread plaintext remains
on the socket, verification fails or the handshake times out. Do not
continue in plaintext after an error.

Both calls use system trust by default. A PEM `ca_file` replaces system
trust for this connection only. A limited module needs `net:HOST` for
both calls and read permission for a supplied file.

The connection has these methods:

| Method | What it does |
|---|---|
| `start_tls(seconds, ca_file)` | upgrade this plain connection to verified TLS |
| `send(data)` | sends all of `data`, text or a uint8 buffer, waiting while the other side is slow to take it. Changing the buffer meanwhile does not change what is sent |
| `recv(max_bytes, seconds)` | what has arrived, at most `max_bytes` (default 65536, at most 1 MB a call); `""` once the other side has closed the connection; `none` when `seconds` pass with nothing. Without `seconds` it waits as long as it takes |
| `close()` | closes it; closing it again does nothing |

Sending or receiving on a closed connection, or on one that fails, raises an
error. `with tcp.connect(...) as c:` closes it when the block ends, and the
garbage collector closes one nobody closed. A connection is for one thread
at a time. `net:HOST` allows it in a module with permissions.
```glow
let server = http.listen(0)
let c = tcp.connect("127.0.0.1", http.port(server))
let peer = http.accept(server)
c.send("ping\n")
show http.read(peer, 5).trim()   # ping
http.send(peer, "pong")
show c.recv(100, 5)              # pong
show c.recv(100, 0.1)            # none: nothing more arrived in time
http.close(peer)
show c.recv() == ""              # true: the other side closed
c.close()
```

### URLs (`import "url"`)
```glow
import "url"
let link = url.build({"scheme": "https", "host": "api.example", "path": "/search",
                      "query": {"q": "tea & cake", "page": 2}})
show link                                  # https://api.example/search?q=tea%20%26%20cake&page=2
let u = url.parse(link)
show u["host"], u["path"], u["params"]["q"]  # api.example /search tea & cake
show url.join("https://shop.example/a/b.html", "../img/logo.png")   # https://shop.example/img/logo.png
```
`url.parse(text)` gives `scheme` (lower-cased), `user`, `password`, `host`,
`port` (a number, or `none`), `path`, `query`, `fragment` (`""` when
missing) and `params`, the query decoded into a dict. `url.build(parts)`
puts such a dict back together; its `query` may be text or a dict.
`url.join(base, link)` resolves a link found on the page at `base`
(RFC 3986). `url.encode(text)` writes `%XX` for every byte except
`A-Z a-z 0-9 - . _ ~`; `url.decode(text)` reverses it. `url.query(dict)`
makes a query string (a list value repeats the key, `none` gives the key
alone), and `url.parse_query(text)` reads one (`+` is a space; a repeated
key keeps its last value).

### SQLite (`sqlite.`)
`open(path)`, `exec(db, sql, params)` (returns the number of rows changed), `query(db, sql, params)`
(a list of row dicts), `step_query(db, sql, params)` (rows one at a time for `for each`),
`last_insert_id(db)`, `changes(db)`, `close(db)`.

`open` requires a text path. A zero byte in the path or SQL text raises an
error before any statement runs. Text bound through `params` keeps zero bytes.

Put values in SQL as placeholders and pass them in `params`: a list for `?`
(`sqlite.query(db, "SELECT * FROM users WHERE name = ?", [name])`) or a dict for `:name`.
They are bound, never parsed as SQL, so they cannot inject SQL. Never build SQL by joining
strings with values. Errors raise `sqlite: <message>`. 64-bit integers come back exact,
and BLOBs come back as byte strings. `exec` without `params` may run several statements
separated by `;`.

### YAML (`import "yaml"`)
```glow
import "yaml"
let ci = yaml.parse("on: push\njobs:\n  test:\n    runs-on: ubuntu-latest\n    steps:\n      - run: make\n      - run: make test\n")
show ci["jobs"]["test"]["steps"][1]["run"]   # make test
show ci["on"]                                # push
```
`yaml.parse(text)` and `yaml.read(path)` give dicts, lists, text, numbers,
`true`/`false` and `none`. They read what configuration files use: mappings
and `- ` sequences nested by indenting, `[a, b]` and `{a: 1}` (also across
lines), plain, `'single'` and `"double"` quoted text (with `\n`, `\t`, `\u`
escapes), `|` and `>` blocks (with `-` or `+`), comments, and one document
(a `---` line at the top is allowed). Plain values follow YAML 1.2: `null`,
`~` or nothing is `none`; `true` / `false` are booleans, but `yes`, `no` and
`on` stay text; `12`, `0x1F`, `0o17`, `1.5`, `1e3`, `.inf` and `.nan` are
numbers. An anchor `&name` names a value and an alias `*name` gives that
same value again (not a copy); a `<<` key merges a mapping, or a list of
them, into its own, and the mapping's own keys win. Anchors inside `[ ]` or
`{ }` and on keys, tags (`!!str`), several documents and `? ` keys are not
supported; they, and other mistakes, raise an error that names the line.
```glow
let cfg = yaml.parse("base: &base\n  pool: 5\n  host: db\nprod:\n  <<: *base\n  pool: 20\n")
show cfg["prod"]                              # {"pool": 20, "host": "db"}
```

`yaml.stringify(value)` gives YAML text and `yaml.write(path, value)` saves
it, in block style with two spaces per level. Text is written plain when it
reads back as the same text; otherwise it is put in double quotes, as are
`yes`, `no`, `on` and `off`, which YAML 1.1 readers such as PyYAML would take
for booleans. `none` is written as `null`. A value that is not a dict, list,
text, number, boolean or `none` raises an error.
```glow
show yaml.stringify({"name": "shop", "ports": [80, 443], "debug": "no"})
# name: shop
# ports:
#   - 80
#   - 443
# debug: "no"
```

### Sending mail (`mail.`)

Use `mail.send(server, message)` or `mail.send_message(server, message)` to
submit a message over SMTP. The result is `[]` when the server accepts all
recipients. Otherwise it lists the rejected recipients, each a dict with
`email`, numeric `code` and the server's `reason`. If the server refuses
everyone, the call raises an error with the first refusal code and reason
before sending the body. Each message gets a fresh Message-ID. Acceptance
does not guarantee delivery.

```glow
use "mail"

func send_note(server):
    let note = {"from": mail.address("a@example.com", "José"),
                "to": "b@example.com", "subject": "Shopping",
                "text": "Buy tea", "html": "<b>Buy tea</b>"}
    return mail.send(server, note)
end
```

Pass a server dict with `host` and, for password login, both `user` and
`password`. Login uses PLAIN or LOGIN when advertised. The default `mode`
is `"tls"` (TLS from the start, port 465). Use `"starttls"` for port 587.
Both check the certificate and host. A failed upgrade ends the connection.
Set `port` to change the port, `timeout` for the connection, handshake and
each reply (seconds, default 10), or `ca_file` for a PEM trust file.
For a local test only, `"local"` allows plaintext on `127.0.0.1`, `::1` or
`localhost` (uses 127.0.0.1), default port 25. This includes the password.

Give `from` as an ASCII email address or `mail.address(email, name)`.
Each of `to`, `cc` and `bcc` takes one address or a list. Supply at least one
recipient. Only the envelope includes Bcc recipients. Names and `subject`
can use Unicode. Headers and file names cannot contain line breaks.
Include `text`, `html` or both. For attachments, set `files` to a list of
`mail.file(name, data)` with a uint8 buffer for each file. Files use
`application/octet-stream`. Unknown keys raise an error. The library does
not support OAuth login, reading mail, quoted mailbox addresses or SMTPUTF8.

### Redis (`redis.`)
`redis.connect(host, port, seconds)` opens a connection, a `tcp` value (so
`close()` and `using` work on it), and raises an error when the server cannot
be reached within `seconds` (default 10). After that, `seconds` is also how
long the server may go quiet while it replies.

| Function | What it does |
|---|---|
| `redis.set(conn, key, value)` | stores text `value` under text `key`; `true` once the server has stored it |
| `redis.get(conn, key)` | the value as text, or `none` when the key is not set |

Keys and values are sent with their length, so they may hold any bytes,
`\r\n` included, at any length up to Redis's limit of 512 MB. An error
reply from the server raises it, as in `redis.get: WRONGTYPE Operation
against a key holding the wrong kind of value`; the connection stays usable.
A reply that never comes, stops halfway or does not follow the protocol
raises an error and closes the connection, so no later call reads a reply
meant for another command. A connection is for one thread at a time.
`net:HOST` allows it in a module with permissions.
```glow
using redis.connect("127.0.0.1", 6379) as r:
    redis.set(r, "greeting", "hello")
    show redis.get(r, "greeting")   # hello
    show redis.get(r, "nothing")    # none
end
```

### MessagePack (`import "msgpack"`)

`msgpack.encode(value)` (also `packb`) returns a uint8 buffer.
`msgpack.decode(buffer)` (also `unpackb`) reads one value and rejects trailing
bytes. Use `fs.write` to save a buffer. The [format specification](https://github.com/msgpack/msgpack/blob/master/spec.md)
lists the byte codes.

| Value | Representation |
|---|---|
| Nil, boolean, array | `none`, a boolean, or a list |
| Integer | From -2^63 through 2^64 - 1. Other integers raise an error. |
| Float | Reads 32 and 64 bits and writes 64 bits. A whole float can become an integer. Signed zero and NaN payloads are not preserved. |
| String | UTF-8 text. Invalid sequences raise an error. |
| Binary | A uint8 buffer. Decoded binary data shares storage with the input buffer. |
| Map | A dict for distinct text keys. Otherwise `msgpack.map(pairs)` preserves keys and order in `.pairs`, a list of two-item lists. |
| Extension | `msgpack.extension(code, data)` with a signed byte `.code` and a uint8 buffer `.data`. Code -1 is reserved for timestamps. |
| Timestamp | `msgpack.timestamp(seconds, nanoseconds = 0)`. The fields are signed 64-bit `.seconds` since the Unix epoch and `.nanoseconds` from 0 through 999999999. |

Both directions allow 64 levels below the root. Before reading a container,
the decoder checks that the remaining bytes can hold at least one byte per
value, including both keys and values in maps. It rejects truncated data,
the reserved byte 0xc1 and invalid timestamps. Encoding uses a list of bytes,
so output must fit in a GlowLang list. Limit input size before decoding
untrusted files, since the resulting objects may need much more memory.

### JSON Schema (`import "schema"`)
```glow
import "schema"
let new_user = {"type": "object", "required": ["name", "age"],
    "additionalProperties": false,
    "properties": {"name": {"type": "string", "minLength": 1},
                   "age": {"type": "integer", "minimum": 0}}}
show schema.validate({"name": "", "age": -1, "admin": true}, new_user)
# ["/name: must have at least 1 character", "/age: must be at least 0", "/admin: is not an allowed key"]
show schema.is_valid({"name": "Ana", "age": 30}, new_user)   # true
```
`schema.validate(value, s)` gives every problem as `"path: problem"` (the
path is a JSON pointer such as `/tags/0`), or `[]`; `schema.is_valid` gives
true or false and `schema.check` raises the problems as one error. Keywords
of JSON Schema 2020-12: `type` (one or a list), `enum`, `const`;
`properties`, `required`, `additionalProperties`, `minProperties`,
`maxProperties`; `items`, `minItems`, `maxItems`, `uniqueItems`;
`minLength`, `maxLength`, `pattern` (GlowLang's regular expressions, found
anywhere in the text), `format`; `minimum`, `maximum`, `exclusiveMinimum`,
`exclusiveMaximum`, `multipleOf`; `allOf`, `anyOf`, `oneOf`, `not`; `$ref`
to `#` or `#/$defs/name`; and `true` / `false` as whole schemas. Other
keywords, such as `title`, are ignored, as the standard allows.

`format` checks text against `date` (`2026-11-25`, a real day), `time`
(`09:30:00Z`, `09:30:00.5+05:30`), `date-time` (the two joined by `T`),
`email`, `hostname`, `ipv4`, `ipv6`, `uri` (with a scheme, such as
`https:` or `mailto:`) and `uuid`. Other formats, and values that are not
text, pass.
```glow
show schema.validate({"when": "2026-02-30"}, {"properties": {"when": {"format": "date"}}})
# ["/when: must be a valid date"]
```

### JSON (`json.`)
`parse(text)`, `stringify(value)`.

### Markdown (`import "markdown"`)
```glow
import "markdown"
show markdown.to_html("# Notes\n\n- **buy** milk\n- see [docs](/docs)")
# <h1>Notes</h1>
# <ul>
# <li><strong>buy</strong> milk</li>
# <li>see <a href="/docs">docs</a></li>
# </ul>
```
`markdown.to_html(text)` covers headings (`#`), paragraphs, line breaks (two
spaces or `\` at a line's end), `*em*`, `**strong**`, `` `code` ``, fenced
code blocks (with a language: `class="language-glow"`), `>` quotes, `-` and
`1.` lists (nested by indenting), links, images, `<https://...>` autolinks,
horizontal rules and tables. Text is HTML-escaped and raw HTML is shown as
text, so Markdown written by users is safe to put in a page; a link to a
`javascript:`, `vbscript:` or `data:` URL gets `#` instead. Headings
underlined with `===`, code marked only by indenting, reference links and
footnotes are not supported.

### Regular Expressions (`import "re"`)
```glow
import "re"
let m = re.find("(?<year>\d{4})-(\d\d)", "due 2026-10-31")
show m.text, m.start, m.stop, m.group(1), m.group("year")   # 2026-10 4 11 2026 2026
show re.findall("(\w+)=(\d+)", "x=1, y=2")          # [[x, 1], [y, 2]]
show re.replace("(\w+)@(\w+)", "ana@glow", "\2:\1")  # glow:ana
show re.replace("\d+", "3 apples", func(m): string(int(m.text) * 2))
show re.split("[,;] *", "a, b;c")                    # [a, b, c]
```
| Function | Result |
|----------|--------|
| `re.find(pattern, text)` | First match, or `none` |
| `re.fullmatch(pattern, text)` | A match if the whole text matches, or `none` |
| `re.findall(pattern, text)` | Every match's text (or its group, or a list of its groups) |
| `re.finditer(pattern, text)` | Every match as a match object |
| `re.replace(pattern, text, replacement, count)` / `re.sub` | `\1` and `\g<name>` insert groups; the replacement can also be a function of the match |
| `re.split(pattern, text, maxsplit)` | Pieces between matches; groups in the pattern are kept |
| `re.escape(text)` | Text with the metacharacters escaped |
| `re.match(pattern, text)` / `re.search(pattern, text)` | Whether it occurs / the first matching text |
| `re.compile(pattern)` | An object with the methods above |

A match has `.text`, `.start`, `.stop` (where it ends), `.span`,
`.groups`, `.named` and `.group(n)`. Patterns support groups `( )`, named
groups `(?<name> )`, `(?: )`, `|`, greedy and lazy `* + ? {m,n}`, sets with
ranges and `[:classes:]`, `\d \w \s \b` and their negations, `^ $`,
characters by number (`\x20`, `\u00e9`), and a leading `(?i)` to ignore case.
A `\` before any other letter, or before `1` to `9`, is an error. Matching takes time linear in the text, with
no catastrophic backtracking. `.`, sets (`[é-ë]`, `[^a]`) and literals match
whole characters, and positions count characters like string indexes; `\d \w
\s`, `\b` and `(?i)` cover ASCII only (as Python's `re.ASCII`).

### Text differences (`import "diff"`)
```glow
import "diff"
show diff.lines("a\nb\nc\n", "a\nB\nc\n")   # [[" ", "a"], ["-", "b"], ["+", "B"], [" ", "c"]]
show diff.unified("a\nb\nc\n", "a\nB\nc\n", "old.txt", "new.txt")
# --- old.txt
# +++ new.txt
# @@ -1,3 +1,3 @@
#  a
# -b
# +B
#  c
```
`diff.lines(a, b)` gives `[op, line]` pairs: `" "` for a line in both,
`"-"` for one only in `a`, `"+"` for one only in `b`.
`diff.unified(a, b, from_name, to_name, context)` gives the text `diff -u`
and `git diff` print (3 lines of context unless given), or `""` when the
texts are the same. `a` and `b` are texts or lists of lines. The diff is a
shortest one (Myers' algorithm, in linear space when there are more than
200 changes); a last line without a line break differs from the same line
with one and is marked `\ No newline at end of file`. Past about 10,000
changes in one stretch, that stretch is shown as removed and added whole,
which keeps two unrelated 20,000-line texts to about a second.

### Retrying (`import "retry"`)
```glow
import "retry"
let tries = 0
func connect():
    tries = tries + 1
    when tries < 3:
        throw "connection refused"
    end
    give back "connected"
end
show retry.call(connect, {"tries": 5, "delay": 0.05}), tries   # connected 3
```
`retry.call(work, options)` calls `work()` and gives what it gives. When it
throws, it waits and calls again, up to `tries` calls in all (3); the first
wait is `delay` seconds (0.1), each one `backoff` times the last (2), none
longer than `max_delay` (30). With `jitter` (on unless false) each wait is a
random time between half of it and all of it, so many clients do not retry
at the same moment. `when` is a function of the error that says whether to
retry it, and `on_retry(error, attempt, seconds)` is called before each
wait. When the tries run out, the last error is raised as it was. An
unknown option raises an error. The waits use `os.sleep`, so other threads
run meanwhile.

### Wrapping text (`import "textwrap"`)
```glow
import "textwrap"
let text = "The quick brown fox jumps over the lazy dog."
show textwrap.wrap(text, 20)        # ["The quick brown fox", "jumps over the lazy", "dog."]
show textwrap.shorten(text, 25)     # The quick brown fox [...]
show textwrap.dedent("    a\n      b")   # a and, on the next line,   b
```
`textwrap.wrap(text, width)` gives the lines of `text`, none longer than
`width` (70 unless given); `textwrap.fill` joins them with line breaks.
Words are split at spaces, tabs and line breaks and joined with one space;
a word longer than a line fills the rest of the line and is then cut.
`textwrap.shorten(text, width, placeholder)` puts the text on one line and,
if it is too long, cuts it at a word and adds `placeholder` (` [...]`).
`textwrap.indent(text, prefix)` puts `prefix` before every line that is not
blank, and `textwrap.dedent(text)` removes the indentation all lines share.
Except for spacing, which wrap tidies, the results are those of Python's
textwrap. Widths count characters.

### Sizes, durations and slugs (`import "humanize"`)
```glow
import "humanize"
show humanize.bytes(1536000), humanize.bytes(1536000, true)   # 1.5 MB 1.5 MiB
show humanize.duration(3725)                # 1 hour 2 minutes
show humanize.ordinal(22)                   # 22nd
show humanize.slug("Héllo, World!")         # hello-world
```
`humanize.bytes(n, binary)` gives a size with one decimal in kB, MB, GB...
(powers of 1000), or KiB, MiB... with `binary` true; under 1000 it counts
bytes. `humanize.duration(seconds, parts)` gives the `parts` (2) largest
units of years, days, hours, minutes and seconds, rounded down, stopping at
the first unit that is zero. `humanize.ago(time, now)` compares two
DateTimes (`now` is the current time unless given): `"5 minutes ago"`,
`"in 3 days"`, or `"just now"` within ten seconds. `humanize.ordinal(n)`
gives `"1st"`, `"12th"`, `"23rd"`. `humanize.slug(text)` gives lower-case
`a-z` and `0-9` joined by `-`, with common accented Latin letters made
plain (`é` is `e`, `ß` is `ss`); text in other scripts gives `""`.

### OS (`os.`)

Environment names and values passed to the OS must not contain a zero byte.
`os.getenv`, `os.setenv` and `os.unsetenv` raise an error for such arguments.

`time()`, `format_time(format, t)` (local time, with the format codes of `datetime` below; an unknown code raises an error), `sleep(ms)` (fractions allowed; releases the GIL), `system(cmd)`,
`exit(code)`, `gc_info()` (a dict: this thread's heap's `allocated` bytes and the `threshold` for its next collection, `shared`, the bytes of `buffer.shared` memory its buffers use, `outside`, the bytes that the items of longer lists and dicts take, and `system_blocks`, how many 1 MB GC blocks all heaps together have taken from the system rather than reused).
Scripts: `args` (the arguments after the program file), `script` (its path),
`getenv(name, default)` / `env(name)`, `env()` (all variables as a dict),
`setenv(name, value)`, `unsetenv(name)`, `cwd()`, `chdir(dir)`, `home()`,
`temp_dir()`, `pid()`, `cpu_count()`, `platform` (`"windows"`, `"linux"`, `"macos"`),
`isatty(fd)`, `read_stdin()`, `write(values...)` (no newline),
`eprint(values...)` / `ewrite(values...)` (standard error). See the
[shell scripting guide](shell_scripting.md).

### Settings from a .env file (`import "dotenv"`)
```glow
import "dotenv"
dotenv.load()                          # reads .env next to where you run
let port = int(os.getenv("PORT", "8000"))
```
`dotenv.load(path, override)` reads `NAME=value` lines (default path
`.env`) into the environment and returns them as a dict; a missing file
gives `{}`. Variables that are already set keep their value unless
`override` is true, so a server's real environment wins over the file.
`dotenv.parse(text)` gives the dict without setting anything. Lines may start
with `export `; empty lines and `#` lines are skipped. A value in double
quotes may hold `\n`, `\t`, `\"` and `\\`; one in single quotes is taken as
written; an unquoted value ends at ` #` and loses its outer spaces. A value
cannot span several lines.

### Files (`fs.`)

A zero byte in a path or file name raises an error, including in a module
with limited permissions. File contents can contain any bytes.

`read(path)`, `write(path, data)`, `append(path, data)`, `exists(path)`,
`is_file(path)`, `is_dir(path)`, `remove(path)`, `remove_all(path)`
(a directory and everything in it), `mkdir(path)`, `mkdirs(path)` (with
parents), `copy(src, dst)`, `move(src, dst)`, `list(dir)` / `readdir(dir)`,
`walk(dir)` (every file below dir), `glob(pattern)` (`*`, `?`, `[a-z]`,
`**`), `size(path)`, `stat(path)` (`{"size", "is_dir", "modified"}`, the last in
seconds since 1970), and path pieces `join(a, b, ...)`,
`basename`, `dirname`, `extension`, `abspath`. The `data` to write is text or a
[buffer](#buffers-buffer), and `mmap_buffer(path, dtype)` opens a file of numbers as a buffer.

`read`, `write`, `append` and `copy` keep a file's bytes exactly as they
are, on every system: zero bytes, bytes that are not UTF-8, and `\r\n` line
ends all stay as they are. `read` returns `none` when the file cannot be read, and
`write` returns `false` when it cannot be written. `copy` raises an error when `src` and
`dst` are the same file, also through a link. `lines()` drops the `\r`
of a `\r\n` line end.

`watch(dir)` asks the system to report changes to files in `dir` and every
folder below it (inotify on Linux, FSEvents on macOS, ReadDirectoryChangesW
on Windows). `changes(watcher, timeout_ms = none)` returns the paths that
changed since the last call. It sleeps until the first change arrives, or
until the timeout passes, and then returns `[]`. One save can show up as
several changes, and a folder with more changes than the system kept is
reported as the folder itself. Once the watched folder is removed, `changes`
raises an error. `unwatch(watcher)` stops watching; doing it
twice is fine.

```glow
let w = fs.watch("src")
for each path in fs.changes(w, 5000):
    show path, "changed"
end
fs.unwatch(w)
```

`chr(code)` and `ord(text)` convert between characters and Unicode code
points. `chr(0)` returns one character containing a zero byte.

### Versions (`import "semver"`)
```glow
import "semver"
show semver.compare("1.10.0", "1.9.3")                    # 1
show semver.satisfies("1.5.0", "^1.2.3")                  # true
show semver.max_satisfying(["1.2.0", "1.9.1", "2.0.0"], "~1.2 || ~1.9")  # 1.9.1
show semver.sort(["1.0.0", "1.0.0-rc.1", "0.9.0"])        # ["0.9.0", "1.0.0-rc.1", "1.0.0"]
show semver.bump("1.4.2", "minor")                        # 1.5.0
```
Versions follow semver.org 2.0 (`1.4.0-beta.2+build`, a leading `v` is
allowed). `semver.parse(text)` gives `major`, `minor`, `patch`, `pre` (a list;
numbers as numbers) and `build`; `semver.valid(text)` says whether text is a
version; `semver.compare(a, b)` gives -1, 0 or 1 and ignores build data.
Ranges work as in npm: `1.2.3` or `=1.2.3`, `<` `<=` `>` `>=`, `1.2.x` / `1.2` /
`*`, `~1.2.3` (patch updates), `^1.2.3` (no new major; for `0.x`, no new
minor), `1.2.3 - 2.0.0`, parts separated by spaces that must all hold, and
`||` between alternatives. A pre-release such as `2.0.0-rc.1` is only in a
range that names a pre-release of `2.0.0`. Also `semver.sort(versions)`,
`semver.max_satisfying(versions, range)` and `semver.bump(version, part)`.

### One-time codes (`import "one_time"`)

`one_time.key()` makes a random 20-byte key and returns it as 32 Base32
characters. Keep this secret. All calls take an unpadded Base32 key
(letters and digits 2 to 7, ignoring case and spaces) or a uint8 buffer.
The decoded key must contain at least 16 bytes.

- `one_time.code(key, seconds, digits, step, hash)`, also `totp`, returns
  a [time-based code](https://www.rfc-editor.org/rfc/rfc6238.html) as text.
  Seconds default to the current Unix time. The step defaults to 30 seconds.
- `one_time.check(key, code, seconds, digits, step, hash, drift)` returns a
  boolean. Drift defaults to 1, checking the current, previous and next time
  steps. Use 0 to accept the current step only. Each candidate is compared
  with `crypto.equal` even if another already matched.
- `one_time.counter_code(key, counter, digits, hash)`, also `hotp`, uses an
  [unsigned 64-bit counter](https://www.rfc-editor.org/rfc/rfc4226.html).
  `one_time.check_counter(key, code, counter, digits, hash)` checks that counter.

Pass codes as text to keep leading zeros. Digits may be 6 (default), 7 or 8.
The hash is `"sha1"` (default), `"sha256"` or `"sha512"`.

The library stores no state. Limit attempts per account. To prevent reuse,
check each allowed step with `check_counter` and atomically record the matching
step per key before accepting. Reject steps at or below the last accepted
step. For counter codes, advance the stored counter atomically on success.


### Gzip (`gzip.`)

`gzip.pack(data, level)` returns a uint8 buffer. The optional level is an
integer from 0 (store without compression) to 9, with 6 as the default.
The header has no file name and a timestamp of zero. The same input and
level give the same bytes with the same zlib version. Use `fs.write` to
save the buffer. `gzip.compress` is another name for `gzip.pack`.

`gzip.unpack(data, limit)` returns text with the original bytes, including
zeros. Both functions accept text or a uint8 buffer. `gzip.decompress` is
another name for `gzip.unpack`. Concatenated members are read together.
Incomplete data, invalid checksums or lengths, and trailing bytes raise
an error. Empty input is invalid, but a gzip member may decode to zero bytes.

The optional limit counts output bytes across all members. It defaults to
64 MiB (67108864 bytes). A size limit error means the output is larger
than allowed. For a larger file, pass a higher integer byte limit as the
second argument, up to 2147483647. Zero allows only empty output.

### Crypto (`crypto.`)
`base64(data, url = false)` encodes text or a `uint8` buffer, including zero bytes.
A slice encodes only its selected bytes. Pass `true` for unpadded base64url.

`sha256(data)`, `hmac(key, data)` / `hmac_sha256` (HMAC-SHA256), `blake3(data)`: hex digests
of the whole string, including any zero bytes. The HMAC key and data may each
be text or a `uint8` buffer. Slices use only the selected bytes.
`hmac(key, data, hash, encoding)` takes `hash`
`"sha1"`, `"sha256"` (the default), `"sha384"` or `"sha512"` and `encoding` `"hex"` (the
default), `"base64"` or `"raw"` (the bytes themselves); Twilio's webhooks, for example, are
`crypto.hmac(token, data, "sha1", "base64")`. `random_bytes(n)` and `random_hex(n)`: n bytes
from the operating system's secure random source, for keys and tokens. `equal(a, b)`: compare
secrets in constant time. `uuid4()`: a random UUID. For signing messages, see `lib/kavach.glow`.
`password_hash(pw)`: a slow, salted hash to store instead of a password, as
`pbkdf2_sha256$600000$<salt>$<hash>` (PBKDF2-HMAC-SHA256, the format Django uses; other
threads run while it works). `password_check(pw, stored)`: whether `pw` matches such a hash,
compared in constant time; anything not in that form gives `false`. `lib/crypto.glow` has
them as `hash.password(pw)` and `hash.check_password(pw, stored)`.
Passwords may contain zero bytes. A stored record containing one never matches.
Algorithm names, HMAC encodings, JWK key types and curve names reject zero bytes.

### Threads (`threads.`)
`join_all()` waits for every spawned thread; `active()` counts the ones still running.

`lock()` makes a lock, a value of type `lock`. `with l:` holds it for the
length of a block. Its methods:

| Method | What it does |
|---|---|
| `acquire()` | waits until this thread holds the lock; returns `true` |
| `acquire(ms)` | the same, but gives up after `ms` milliseconds and returns `false` (`0` only tries) |
| `release()` | lets go of it |
| `wait()`, `wait(ms)` | lets go of the lock until another thread calls `notify()` or `notify_all()`, then takes it again; `false` if the time ran out |
| `notify()`, `notify_all()` | wakes one waiting thread, or all of them |
| `locked()` | whether any thread holds it |

A wait can also end without a notify, so check what you wait for in a loop.
Taking a lock this thread already holds, or releasing, waiting on or
notifying one it does not hold, is an error. Every wait lets other threads
run.
```glow
let l = threads.lock()
let queue = []
func consumer():
    l.acquire()
    loop when len(queue) == 0:
        l.wait()
    end
    show "got", queue.pop()
    l.release()
end
spawn consumer()
l.acquire()
queue.push("job")
l.notify()
l.release()
threads.join_all()            # got job
```
`lib/sync.glow` builds `Mutex`, `AtomicCounter`, `WaitGroup`, `Barrier` and
`Channel` on locks; see also `lib/async.glow`.

### Logging (`import "log"`)
```glow
import "log"
log.info("server started", {"port": 8080})
# 2026-11-24T09:30:00.123Z INFO server started port=8080
let req_log = log.child({"request_id": "a1"})
req_log.warn("slow answer", {"ms": 950})
# 2026-11-24T09:30:01.456Z WARN slow answer request_id=a1 ms=950
```
`log.debug`, `log.info`, `log.warn` and `log.error` take a message and a dict
of fields and write one line to standard error. `log.set_level(level)` skips
lines below `"debug"`, `"info"` (the default), `"warn"` or `"error"`, or all
with `"off"`; the `LOG_LEVEL` environment variable sets it at start.
`log.set_format("json")` writes one JSON object per line (`time`, `level`,
`msg`, then the fields; a field with one of those names replaces it), and
`log.set_output(path)` appends to a file instead (`none` goes back to
standard error). `log.child(fields)` gives a Logger that adds those fields
to every line; it has the same four methods and its own `child`. Times are
UTC with milliseconds. In text lines, values with spaces, quotes, `=` or
line breaks are written as JSON strings, so a line can always be split
again.

### Debugging (`debug.`)
`assert(condition, message)`, `stacktrace()`, `dump_stack()`, `profile_start()`, `profile_stop()`.

### Dates and Times (`import "datetime"`)
```glow
import "datetime"
let t = datetime.parse("2026-10-31T14:05:00+05:30")
show t.year, t.month, t.day, t.hour, t.weekday_name()   # 2026 10 31 14 Saturday
show t.to_utc().iso()                                   # 2026-10-31T08:35:00Z
show t.add_days(1).format("%d %B %Y")                   # 01 November 2026
let d = datetime.parse("31/10/2026 9:30 PM", "%d/%m/%Y %I:%M %p")
let deadline = datetime.create(2026, 12, 31, 23, 59)    # local time
show deadline.diff(datetime.now()) / 86400, "days left"
```
`datetime.parse(text)` reads ISO 8601 (`2026-10-31`, `2026-10-31T14:05`,
`2026-10-31 14:05:09.250Z`, `...+05:30`); `datetime.parse(text, format)`
takes strptime codes. Also `datetime.now()`, `datetime.utcnow()`,
`datetime.create(year, month, day, hour, minute, second, microsecond, offset)`,
`datetime.from_timestamp(seconds, offset)`, `datetime.days_in_month(y, m)` and
`datetime.is_leap(y)`.

A DateTime has `.timestamp` (Unix seconds), `.offset` (seconds east of UTC;
local time when none is given, daylight saving included), `.year` ...
`.microsecond`, `.weekday` (Monday 0) and `.yearday`, and the methods
`format`, `iso`, `to_string`, `weekday_name`, `month_name`, `add_seconds`,
`add_minutes`, `add_hours`, `add_days`, `add_months`, `add_years`, `diff`,
`before`, `after`, `equals`, `start_of_day`, `to_utc`, `to_local` and
`with_offset`. Adding months clamps to the month's last day (Jan 31 + 1
month is Feb 28 or 29). Format codes: `%Y %y %m %d %e %H %I %p %M %S %f %B
%b %A %a %j %z %Z %F %T %u %w %s %%`. Named time zones (`Asia/Kolkata`) are
not supported; use offsets. Parsing and formatting are built in, so they
behave the same on every platform.

### Cron schedules (`import "cron"`)
```glow
import "cron"
import "datetime"
let t = datetime.create(2026, 11, 25, 18, 7, 0, 0, 19800)
let s = cron.parse("*/15 9-17 * * mon-fri")
show s.next(t).iso()                          # 2026-11-26T09:00:00+05:30
show s.matches(t)                             # false
show cron.next("@monthly", t).iso()           # 2026-12-01T00:00:00+05:30
```
`cron.parse(text)` reads the five fields of a crontab line: minute (0-59),
hour (0-23), day of the month (1-31), month (1-12 or `jan`-`dec`) and day of
the week (0-7, where 0 and 7 are Sunday, or `sun`-`sat`). Each is `*`, a
number, a range `a-b`, a list `a,b,c`, or one of these with a step: `*/15`,
`1-30/2`, `5/10`. `@yearly`, `@annually`, `@monthly`, `@weekly`, `@daily`,
`@midnight` and `@hourly` stand for the usual lines. When both day fields
are given, a day that matches either one runs, as in cron (a field that
starts with `*`, such as `*/2`, counts as not given). A Schedule has
`matches(time)`, `next(time)` (the first minute after `time` that matches,
or `none` if none comes in eight years, as for `0 0 30 2 *`) and
`next_times(time, count)`. Times are read at the DateTime's own offset;
`cron.next(text, time)` is `cron.parse(text).next(time)`. Bad text raises an
error that names the field.

### Templates (`import "template"`)
```glow
import "template"
let page = "<h1>{{title}}</h1>\n{{#items}}\n<p>{{name}}: {{price}}</p>\n{{/items}}\n{{^items}}\n<p>Nothing yet.</p>\n{{/items}}\n"
show template.render(page, {"title": "Menu", "items": [{"name": "Tea & cake", "price": 5}]})
# <h1>Menu</h1>
# <p>Tea &amp; cake: 5</p>
let t = template.compile(page)    # parse once, render many times
show t.render({"title": "Empty", "items": []})
```
Mustache-style tags: `{{name}}` the value, HTML-escaped; `{{{name}}}` or
`{{& name}}` the value as it is; `{{a.b}}` a key of a key; `{{.}}` the
current item. `{{#name}}...{{/name}}` is shown once per item of a list, once
with a dict's keys in reach, once for any other true value, and not for
`none`, `false`, `0`, `""` or `[]`; `{{^name}}...{{/name}}` is shown only
when that section is not. `{{! note }}` is a comment, and `{{> name}}`
inserts `partials[name]` from `template.render(text, data, partials)` or
`template.compile(text, partials)`. A name missing from the current item is
looked up in the items around it, and a name found nowhere gives `""`. A
line that holds only a section, comment or partial tag is removed whole.
Values are looked up in dicts, not in objects. `template.escape(text)` is
the HTML escaping on its own.

### Heaps, Deques and Counting (`import "collections"`)
```glow
import "collections"
let jobs = collections.Heap(func(j):
    give back j["priority"]
end)
jobs.push({"priority": 2, "name": "deploy"})
jobs.push({"priority": 1, "name": "test"})
show jobs.pop()["name"], jobs.len()          # test 1

let q = collections.Deque([1, 2])
q.push_front(0)
q.push_back(3)
show q.pop_front(), q.pop_back(), q.to_list()  # 0 3 [1, 2]

let counts = collections.count("a b a c a b".split(" "))
show counts                                   # {"a": 3, "b": 2, "c": 1}
show collections.most_common(counts, 2)       # [["a", 3], ["b", 2]]
```
`collections.Heap(key, descending)` gives the smallest item first (the
largest with `descending` true), ordered by `key(item)` when a key is given;
`push` and `pop` take O(log n), and items with equal keys are never compared
with each other. It has `push`, `pop`, `peek`, `len` and `is_empty`.
`collections.Deque(items)` adds and removes at both ends in O(1): `push_back`,
`push_front`, `pop_back`, `pop_front`, `peek_back`, `peek_front`, `len`,
`is_empty` and `to_list`. Popping or peeking an empty one is an error.
`collections.count(items)` gives a dict of how often each item occurs (the
keys are text, as in every dict: `count([3, 3])` is `{"3": 2}`), and
`collections.most_common(counts, n)` the `n` most frequent as `[item, count]`
pairs, ties in the order first counted.

### Excel export (`excel.write`)

```glow
let orders = [{"ID": "0007", "Paid": true}, {"Paid": false, "ID": "0012"}]
excel.write("orders.xlsx", orders, "Orders")
excel.write("totals.xlsx", [["Item", "Total"], ["Tea", 12.5]])
```

`excel.write(path, data, sheet_name)` creates a new single-sheet XLSX workbook
and returns `none`. The sheet name defaults to `Sheet1`. No import or Office
installation is required. Existing files are never replaced.

- Supply a list of lists for literal rows. An empty list creates an empty sheet.
- For a list of dictionaries, the first record must have keys. Its key order
  sets the headers. Missing fields are blank. Extra keys raise an error.
- Cells accept text, finite numbers, booleans and `none` (blank). Text stays
  text, including leading zeros and strings beginning with `=`. Integers
  longer than 15 digits are written as text. Supply exact identifiers as text
  to avoid any rounding before export.
- Names allow 1 to 31 UTF-16 units. Avoid brackets, colon, slash, backslash,
  question mark, asterisk, control characters and leading or trailing apostrophes.
  Cell text allows 32,767 UTF-16 units. Invalid UTF-8 and forbidden XML characters
  raise an error. The row limit of 1,048,576 includes headers. The column limit
  is 16,384.

The name `History` is reserved in every letter case. Export copies one row at
a time and keeps the column headings for records. Do not change the input
during export. Changes to later rows can appear in the workbook. If the row
count changes before a row is read, the export fails without publishing it.

The ZIP archive is uncompressed
and must be smaller than 4 GiB. Allow write access to the destination folder
for the temporary workbook.
If cleanup fails, the error names the temporary file in that folder and
reports whether the workbook was saved or why the export failed.
The writer creates no separate XML files. It does not read or edit workbooks.

### CSV (`import "csv"`)
```glow
import "csv"
let rows = csv.parse("name,note\n\"Lee, Ann\",\"said \"\"hi\"\"\"\n")
show rows[1]                       # ["Lee, Ann", "said \"hi\""]
show csv.stringify([["a,b", 1]])   # "a,b",1
let people = csv.parse_dicts("id,name\n1,Ana\n")
show people[0]["name"]             # Ana
```
`csv.parse(text, sep)` gives the rows as lists of text cells;
`csv.parse_dicts(text, sep)` a dict per row, keyed by the first row (a cell
missing from a short row is `""`, cells past the header are left out).
`csv.stringify(rows, sep)` quotes the cells that hold the separator, a quote
or a line break, writes `none` as an empty cell and ends each line with `\n`.
`csv.read(path, sep)`, `csv.read_dicts(path, sep)` and
`csv.write(path, rows, sep)` do the same with files. Quoted cells may hold
the separator, `""` for a quote, and line breaks (read as `\n`); lines may
end in `\n` or `\r\n`; empty lines are skipped. `sep` is `","` unless given.

### TOML configuration (`import "toml"`)
```glow
import "toml"
let config = toml.parse("[server]\nport = 8_080\nhosts = [\"a\", \"b\"]\n\n[[users]]\nname = \"ana\"\n")
show config["server"]["port"], config["users"][0]["name"]   # 8080 ana
```
`toml.parse(text)` and `toml.read(path)` give a dict. They read TOML 1.0:
tables `[a.b]`, arrays of tables `[[a]]`, dotted and quoted keys, basic and
literal strings (with the `"""` and `'''` multi-line kinds), integers (`_`,
`0x`, `0o`, `0b`), floats (`inf`, `nan`), booleans, arrays and inline tables.
Dates and times stay text (`"1979-05-27T07:32:00Z"`); `datetime.parse`
reads them. A key or table defined twice, or any other mistake, raises an
error that names the line.

`toml.stringify(dict)` gives TOML text and `toml.write(path, dict)` saves
it. Each table lists its plain values first and its tables after; a nested
dict becomes a `[table]`, a list of dicts an array of tables `[[name]]`, and
a dict inside a list an inline table. Text that was a date when read is
written back as a quoted string. TOML has no null, so a `none` value raises
an error, as does any value that is not a dict, list, text, number or
boolean.
```glow
show toml.stringify({"name": "shop", "server": {"port": 8080}})
# name = "shop"
#
# [server]
# port = 8080
```

### INI files (`import "ini"`)
```glow
import "ini"
let config = ini.parse("[server]\nhost = 0.0.0.0\nport: 8080\n")
show int(config["server"]["port"]) + 1          # 8081
show ini.stringify({"app": {"debug": "false"}})  # [app] and debug = false
```
`ini.parse(text)` and `ini.read(path)` give a dict of sections, each a dict
of keys to text. `[name]` starts a section; `key = value` and `key: value`
set a key (outer spaces removed, a key alone gets `""`); lines starting with
`#` or `;` are comments; a line indented more than its key continues the
value, joined with a line break. Keys before the first section go in the
section `""`. A section or key given twice raises an error that names the
line. Unlike Python's configparser, keys keep their case and there is no
`%(name)s` interpolation. `ini.stringify(config)` and
`ini.write(path, config)` write it back.

### XML documents (`import "xml"`)
```glow
import "xml"
let shop = xml.parse("<shop><item id='7'>Tea &amp; milk</item><item id='8'/></shop>")
show shop.name, shop.find("item").text()        # shop Tea & milk
for each item in shop.find_all("item"):
    show item.get("id")                         # 7, then 8
end

let order = xml.element("order", {"id": 7})
order.add(xml.element("note", {}, ["2 < 3"]))
show xml.stringify(order)      # <order id="7"><note>2 &lt; 3</note></order>
```
`xml.parse(text)` and `xml.read(path)` give the document's element. An
element has `name` (as written, `svg:rect`), `space` (the address that its
prefix or `xmlns` stands for, `""` without one), `attrs` (a dict of texts) and
`children` (a list of texts and elements).

| Method | Gives |
|---|---|
| `get(name, default)` | the attribute, or `default` (`none`) |
| `text()` | all the text inside, at any depth |
| `find(path)` | the first child with that name, or `none`; `"a/b"` is a `b` inside an `a` |
| `find_all(path)` | the list of all of them |
| `search(name)` | the list of all elements with that name, at any depth |
| `add(child)` | adds a text, a number or an element at the end, and gives it back |

`xml.element(name, attrs, children)` makes an element. `xml.stringify(element,
indent)` gives its text and `xml.write(path, element, indent)` saves it; with an
`indent` above 0, elements that hold no text of their own are spread over
lines. Characters with a meaning in XML are escaped for you; `xml.escape(text)`
does the same for text you put together yourself. The names from Python's
ElementTree work too: `xml.fromstring` is `parse`, `xml.tostring` is
`stringify`, and an element's `findall` and `append` are `find_all` and `add`.

A document that is not well formed raises an error that names the line.
Comments and processing instructions are checked and left out. `xml.parse`
loads nothing from outside the text, refuses a `DOCTYPE` that declares
entities of its own, and stops at 500 levels of elements, so it can read files
from strangers. It reads UTF-8 only, and it does not check a document against
a DTD or schema.

### Statistics (`import "stats"`)

Pass lists of finite integers or floats. The functions leave the lists alone.
Empty lists, non-numbers, NaN and infinity raise an error beginning with
`stats: `. Sums and products use whole numbers on a common binary scale,
so large offsets and cancellation do not discard small differences.

| Function | Result |
|---|---|
| `mean(xs)`, `median(xs)` | Arithmetic mean or middle value. For even lengths the median averages the middle pair. |
| `mode(xs)` | Most frequent value. The first value wins a tie. |
| `quantiles(xs, n = 4, method = "exclusive")` | A list of n minus one cuts. A single value gives repeated copies. |
| `variance(xs)`, `deviation(xs)` (also `stdev`) | Sample variance and standard deviation. Both need at least two values. |
| `population_variance(xs)` (also `pvariance`), `population_deviation(xs)` (also `pstdev`) | Divide the sum of squared differences by the full count. A singleton gives zero. |
| `correlation(x, y)` | Pearson correlation. Neither list may be constant. |
| `linear_fit(x, y)` (also `linear_regression`) | A dict with `slope` and `intercept` for the least squares line predicting y from x. The x values must vary. |

Both paired functions need equal lengths of at least two. The other functions
need at least one value unless stated above. For quantiles, n must be a
positive integer. With k observations, the exclusive method places the first
at 1/(k+1) and the last at k/(k+1), so cuts can fall outside the data.
`"inclusive"` places them at zero and one. Both interpolate linearly.

### Exact decimals (`import "decimal"`)
```glow
import "decimal"
let price = decimal.of("19.99")
let total = price.multiply(3).plus("4.50")
show total, total.multiply("0.19").round(2)     # 64.47 12.25
show decimal.of("100.00").share(3)              # [33.34, 33.33, 33.33]
show total.more_than(50), total.equals("64.470")   # true true
```
For money and other amounts where `0.1 + 0.2` must be `0.3`.
`decimal.of(value)` takes a text, a whole number or a decimal, and
`decimal.sum(list)` adds a list of them. A float raises an error, because `0.1`
is already not exact in it: write the number as text. Every method gives a new
decimal and also takes a text or a whole number where it takes a decimal.
There are no operators for decimals yet: `+` and `<` do not work on them.

| Method | Gives |
|---|---|
| `plus(x)`, `minus(x)`, `multiply(x)` | the exact result; decimal places are kept, so `"1.10"` plus `"2.20"` is `3.30` |
| `divide(x, places, how)` | the quotient with that many places; without `places`, up to 28 and no zeros at the end |
| `round(places, how)` | the number with exactly that many places (0 if left out) |
| `share(parts)` | a list that adds up to the number: that many equal parts, or parts by a list of whole-number weights. What is left goes to the first parts |
| `compare(x)` | -1, 0 or 1; also `equals`, `less_than` and `more_than` |
| `trimmed()`, `negative()`, `absolute()` | without zeros at the end, with the other sign, without a sign |
| `to_string()`, `to_float()` | a text, or the nearest float |

`how` is `"half_up"` (5 goes away from 0, the default), `"half_even"`,
`"half_down"`, `"up"`, `"down"`, `"ceiling"` or `"floor"`. A text or a number of
places above 4000 is refused.

The names from Python's decimal work too: `decimal.Decimal`, `add`,
`subtract`, `quantize`, `normalize` and `decimal.ROUND_HALF_UP` and the others.
`quantize` rounds half to even unless told otherwise, as in Python. Unlike
Python, results are not cut to 28 digits, and there is no infinity or NaN.

### WebSockets (`use "websocket"`)
`websocket.connect(url, options)` opens a `ws://` or `wss://` connection;
`websocket.serve(port, handler)` runs `handler(ws)` for each connection
(GlowWeb: `app.websocket(path, handler)`). A connection has `send`,
`send_bytes`, `send_json`, `receive(seconds)` (a dict with `type` "text",
"binary" or "close"), `receive_json`, `ping`, `close(code, reason)` and
`is_open`. See [WebSockets](websocket.md).

### Other modules
`gui` (X11: `open`, `clear`, `draw_rect`, `poll`), `collision.aabb(...)`, `crypto`, `net`, `ssl`.

---

## 19. Keywords Reference

The first column is GlowLang's own word. The second is a spelling known from
other languages that means exactly the same, for people who are used to it. After a
dot, and as the name of a function or method, every word is a name:
`mail.from`, `xs.each(f)`, `action print():`.

| Keyword | Also | Meaning |
|---------|------|---------|
| `let` | | declare a variable |
| `show` | `print` | print a line |
| `write` | | print without a line break |
| `when` | `if` | condition |
| `eif` | | another condition when the first is false |
| `otherwise` | `else` | when no condition is true |
| `choose`, `option` | `match`, `case` | compare a value with patterns |
| `loop when` | `while` | loop while a condition is true |
| `until` | | loop until a condition is true |
| `repeat`, `times` | | `repeat 3 times:` |
| `every` | `for each` | loop over a collection |
| `every ... from ... to` | | loop over a range of numbers |
| `stop` | `break` | leave a loop |
| `skip` | `continue` | go on with the next round of a loop |
| `func`, `action`, `can` | | define a function or method |
| `func(x): ...` | `lambda(x): ...` | a function without a name |
| `give back` | `return` | end a function with a value |
| `hand out` | `yield` | give one value of a generator |
| `gives`, `as` | | declare a return type or a variable's type; `using ... as name` |
| `blueprint` | `class` | define a class |
| `extends` | | name the parent class |
| `trait` | | define methods that classes can share |
| `enum` | | define a set of named values |
| `use` | `import` | load a module; `use` also mixes a trait into a class |
| `using` | `with` | use a resource and let go of it at the end of the block |
| `attempt`, `catch`, `always` | `try`, `catch`, `finally` | handle errors |
| `throw` | | raise an error |
| `spawn` | | run a call on a new thread |
| `whenever` | | run a block when a condition becomes true |
| `end` | | end a block |
| `true`, `false`, `none` | | the two booleans and "no value" |
| `and`, `or`, `not` | | logic |
| `is`, `is not` | `==`, `!=` | equal, not equal |
| `in`, `is in`, `not in` | | whether a collection or text holds a value |
