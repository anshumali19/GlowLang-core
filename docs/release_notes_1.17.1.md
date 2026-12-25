# GlowLang 1.17.1

GlowLang now has its own words for statements and functions that only had
names known from other languages. This version also fixes bugs that gave wrong results, among
them one that ran the wrong class's method, and makes several common operations faster.
Programs written for 1.17.0 run as before, apart from the fixes below.

## New

**GlowLang's own words.** The words known from other languages still work:

| GlowLang | also |
|---|---|
| `loop when x:` | `while x:` |
| `give back x` | `return x` |
| `hand out x`, `hand out from xs` | `yield x`, `yield from xs` |
| `func(x): ...` without a name | `lambda(x): ...` |
| `using a as b:` | `with a as b:` |
| `choose` / `option` | `match` / `case` |
| `attempt:` / `always:` | `try:` / `finally:` |

```glow
func grade(points):
    choose points // 10:
        option 10:
            give back "top"
        option 9:
            give back "great"
        otherwise:
            give back "ok"
    end
end

let n = 80
loop when n <= 100:
    show n, grade(n)
    n = n + 10
end
```

**New methods:**

| Method | What it gives | also |
|---|---|---|
| `text.find_last(part)` | where the last match starts, or -1 | `rfind` |
| `text.cut_at(separator)` | the text before the first separator, the separator and the rest | `partition` |
| `text.code()` | the number of a character | `ord(text)` |
| `dict.get_or_add(key, value)` | the value of a key, added first when it is missing | `setdefault` |
| `items.in_order(key, descending)` | a sorted copy | `sorted(items)` |
| `items.backwards()` | a reversed copy | `reversed(items)` |
| `items.numbered(start)` | each item with its number | `enumerate(items)` |
| `a.pair_up(b)` | the items of both, in pairs | `zip(a, b)` |

## Fixed

All of these are in 1.17.0 too.

- **The wrong class's method could run.** When one place in a compiled function called
  `o.m()` on objects of different classes, a later class could get the first class's method.
- **Two dict keys with a zero byte in them could be taken for one.** Keys were compared only up to
  the zero byte, so storing one could overwrite the other. Sets and `json.parse` were affected too.
- **Text after a zero byte was lost** by `join`, `find`, `contains`, `in`, `split`, `lines`,
  `text * n`, `trim(chars)`, `ord` and `reversed`.
- **`reversed` of a text with letters like é** gave broken text.
- **`%` with whole numbers beyond 48 bits** could be off by one, as in `(2 ** 90 + 1) % (2 ** 50 + 1)`.
- **Dividing by a zero that came out of a calculation with big numbers** ended the program. It now raises
  "Division by zero" like any other division by zero.
- **Deep recursion through a method, started from a compiled loop,** gave a recursion error too early.

## Faster

One laptop, Linux x86-64 (WSL). Each line compares the version before that change with the one
after it:

| | before | after |
|---|---:|---:|
| throw an error and catch it | 240 ns | 20 ns |
| read a missing dict key in a compiled loop | 52 ns | 11 ns |
| read a text one character at a time (`for each`), per character | 23.8 ns | 16.9 ns |
| `d.get(key)` | 23.6 ns | 20.6 ns |
| `for each [a, b] in rows`, per row | 23.8 ns | 6.5 ns |
| `join` of 1,000 short texts | 9.9 µs | 5.0 µs |
| count a character that comes 256 times in a row | 1,572 ns | 29 ns |
| divide a 3,170-bit number by a 1,427-bit number | 215 µs | 3.4 µs |
| turn a 955-digit number into text | 183 µs | 25 µs |

Functions that make a lambda or a nested function are now compiled too.

Whole programs against 1.17.0, same laptop: the Fibonacci benchmark, a recursive method, takes 120 ms
instead of 207, Ackermann as a method 75 ms instead of 96, and the lists and dict benchmark 7% less.
Most other benchmarks are within 2%.

**Slower:** three benchmarks that work with many objects take 2.5 to 4% longer: two versions of N-Queens
and a simulation (22.9 ms instead of 22.1).
