# GlowLang 1.17.0

Workers on several cores can now read and write one large buffer without
copying it. This version also fixes seven bugs that gave wrong results or stopped a program, and
compiles more of the language.

## New

**Shared buffers.** Workers read `buffer.shared(count, dtype)` and
`fs.mmap_buffer(path, dtype)` in place. Other buffers, which used to arrive in
a worker as `none`, are copied. A worker can only read a shared buffer that it
gets as an argument.

**`parallel.fill`: several workers write one buffer.** Each writes its own part
in place, and nothing is copied back:

```glow
# work.glow
func scale(part, start, src, k):
    every i from 0 to len(part) - 1:
        part[i] = src[start + i] * k
    end
end
```

```glow
import "parallel"
let src = buffer.shared(4000000, "float32")
let out = buffer.shared(4000000, "float32")
parallel.fill("work.glow", "scale", out, [src, 2.5])
```

On one 24-thread laptop (Linux in WSL) this took 26.2 ms with one worker and
4.4 ms with eight, with 1,121 mJ and 485 mJ of processor energy. Small work gets
slower: 10,000 numbers took 0.14 ms with one worker and 0.76 ms with eight. The
[process guide](process_guide.md#several-workers-on-one-buffer) has the whole
table and the rules.

**`b.fill(x)` and `b.copy_from(other)`** set or copy a whole buffer. For a
million `float32` numbers `fill` took 0.5 ms and a loop 5.2 ms (Linux).

## Fixed

All of these are in 1.16.10 too.

- **A tail call kept old values.** After `return f(...)`, a variable that `f`
  had not set yet still held a value of the calling function. It is now `none`,
  as in any other call.
- **Nested functions calling each other** lost the variables of the function
  around them: "name 'k' is not defined".
- **`let v = f(p)` followed by `v + v`** could lose the assignment, so `v` was
  `none` or an old value.
- **A lambda called where it is written** could be freed while it ran.
- **A sort whose key function removes items** put freed items back into the
  list. It is now an error.
- **Sorting with a key function that returns long joined texts** could free
  items still in the list when a garbage collection started during the sort.
- **`try` in a `parallel.map` function** could miss an error once the function
  was compiled, and the whole map stopped.

## Faster

Median of 7 to 15 runs on one laptop, Linux x86-64 (WSL):

| | 1.16.10 | 1.17.0 |
|---|---:|---:|
| `s = s + i // 7`, per round | 27.6 ns | 5.0 ns |
| loop that reads a variable of the function around it, per round | 15.8 ns | 4.0 ns |
| call of a lambda that reads one | 19.8 ns | 14.6 ns |
| making a lambda | 110 ns | 92 ns |
| `a != b` with whole numbers, per round | 6.2 ns | 3.1 ns |
| `a == none` with a text, per round | 5.7 ns | 2.7 ns |
| the Dijkstra benchmark, 1,000 nodes | 33.9 ms | 27.2 ms |
| list comprehension, 1,000 lists of 1,000 numbers | 16.3 ms | 12.0 ms |
| sort 100,000 whole numbers | 10.1 ms | 9.4 ms |
| sort 100,000 numbers already in order | 3.7 ms | 2.3 ms |
| sort 10 whole numbers | 277 ns | 192 ns |

Lambdas and nested functions that use a variable of the function around them
used to run in the interpreter only. They are now compiled like any other.
Sorting with a key function takes as long as before.

**Slower:** `==` and `!=` between two texts, lists, dicts or whole numbers
beyond 48 bits take 1 to 4 ns longer than in 1.16.10 on the same laptop. A
benchmark that makes a million method calls takes 29.3 ms instead of 28.1 ms.
