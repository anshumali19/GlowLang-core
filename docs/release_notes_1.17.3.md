# GlowLang 1.17.3

This version makes more loops fast: loops over `range`, with rounding, with `math`, with large
numbers with a fraction, and walks along linked objects. Programs written for 1.17.2 run as before.

## Faster

1.17.2 kept the variables of a hot loop in CPU registers, but many everyday things made the loop go
back to the slower code. These now stay in the fast code, on x86-64 and ARM64:

- **`for each i in range(n)`** counts instead of building a list first. 50 million rounds needed 788 MB
  of memory before and need 7 MB now. The old limit of 100 million numbers is gone for these loops. List
  comprehensions over `range` count too.
- **`int`, `floor`, `ceil` and `round`** of a number, and **`math.sqrt`**, `math.floor`, `math.min` and the like.
- **Numbers of a module or a global dict**, such as `math.pi` or `config.step`.
- **Large numbers with a fraction**, from 2^47 up.
- **The last items of a list or text**: `l[-1]`, `t[-2]`.
- **Shifts by a variable**: `1 << k`, `(n >> k) & 1`.
- **Comparing with `none`**, as in `while node != none:`.

When a loop does something the fast code cannot do, it now goes back to the fast code in the next
round. Before, it stayed in the slower code until it ended.

Reading `d.name` from a dict remembers where the name is, and a negative number such as `-1` is stored
as one number instead of being negated each time. Both also help programs outside loops.

1.17.2 against 1.17.3 on one laptop, Linux x86-64 (WSL), per round:

| Loop | 1.17.2 | 1.17.3 |
|---|---:|---:|
| `for each i in range(n)` | 3.6 ns | 0.6 ns |
| `s = s + int(i / 7)` | 10.1 ns | 1.9 ns |
| `s = s + math.sqrt(i)` | 20.9 ns | 1.3 ns |
| `s = s + i * math.pi` | 16.6 ns | 1.3 ns |
| adding 0.5 to 1e15 | 3.8 ns | 0.8 ns |
| `s = s + l[-1]` | 7.4 ns | 1.1 ns |
| `s = s + ((i >> (i & 7)) & 1)` | 8.3 ns | 1.1 ns |
| `when x is none` | 3.5 ns | 0.8 ns |
| walking 100 linked objects, per object | 4.4 ns | 4.2 ns |

The 51 benchmark programs in `benchmarks/` take the same time as with 1.17.2 on average (ratio 1.001):
they hardly use these things. The gain is in programs that do.

On Windows, energy was measured after the release and is level with 1.17.2 on seven programs
([results](../benchmarks/RESULTS-energy-windows.md)); the operations above were not timed there.

## Testing

The random programs that are run compiled and interpreted, and must print the same both ways, now also use all
of the above. The last run before this release was 9,317 programs, with no difference.
