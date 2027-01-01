# GlowLang 1.17.7

A program can now catch running out of memory. Mathematical functions, loops over texts, sets, list
slices and big numbers are faster.

## New

- **Running out of memory is an error you can catch.** A list, dict, set or text that is too big for the
  memory left raises `out of memory`, and the program can go on after `catch`. It used to stop at once.
  Some requests still end the program; the
  [language reference](language_reference.md#out-of-memory) names them.
- **`s.add_all(items, ...)`** adds many items to a set in one call: the items of a list or a set, the
  characters of a text or the keys of a dict. `update` is its second name, as in Python.

## Fixed

- `&`, `|` and `^` on very big numbers could give a wrong number when there was no memory left. The
  program now stops with "Fatal: out of memory".
- About 30 more places did not check whether they got the memory they asked for, and could crash without
  it: in big numbers, texts, regular expressions, process output and calls of C functions.
- `fs.read` of a file too big for the memory left says `out of memory`. It said that the file was
  missing.

## Faster

Time per operation on Linux x86-64 (WSL, GCC build), 1.17.6 and this version:

| Operation | 1.17.6 | 1.17.7 |
|---|---:|---:|
| `for each c in text`, one character | 5.4 ns | 1.0 ns |
| `math.sin(x)` in a loop | 28.0 ns | 6.7 ns |
| `math.exp(x)` in a loop | 25.7 ns | 4.2 ns |
| `math.log(x)` in a loop | 27.4 ns | 4.3 ns |
| `"item " + str(i)` | 31.1 ns | 23.7 ns |
| A new object with 2 fields | 26.4 ns | 23.7 ns |
| Union of two sets of 1,000 numbers | 10.1 µs | 5.3 µs |
| `s.copy()` of 1,000 numbers | 7.6 µs | 1.3 µs |
| `set(s)` of 1,000 numbers | 14.3 µs | 1.3 µs |
| `l[a:b]`, 1,000 items | 2.1 µs | 0.7 µs |
| `d.items()`, 20 entries | 247 ns | 198 ns |
| Product of two numbers of about 6,800 and 4,300 digits | 127 µs | 36 µs |
| Text of a number of 6,761 digits | 616 µs | 243 µs |

These are the best of 21 timings of each version. `math.cos` and `math.tan` use the same new path in
loops. Texts with characters outside ASCII are not faster. The seven programs in the README take the same
time as in 1.17.6, within the variation between runs. Windows was not timed.

Objects of one class that set the same fields in the same order share one table of field names, so each
object holds only its values.

## Testing

All 505 tests pass with the JIT, in the interpreter, under GC stress, with AddressSanitizer, with GC
verification and with ThreadSanitizer. On ARM64 Linux they pass in the first five of these. 21,515 random
programs on x86-64 and 18,111 on ARM64 gave the same result compiled and interpreted.

Not tried: running out of memory on Windows and macOS. Energy use was not measured for this version.
