# GlowLang 1.17.4

This version makes function calls, small lists, `split`, sorting numbers and `replace` faster, and
refuses texts over 2 GB, which used to crash. Programs written for 1.17.3 run as before.

## Faster

- **Functions that call themselves.** Many start with a simple case, such as
  `when n < 2: return n`. Compiled code now checks it before the call and takes the result without
  one. This covers functions and methods.
- **Calls on ARM64.** Compiled code jumps straight to the function it calls, as it already did on
  x86-64. Before, every call went through a helper.
- **Small methods in hot loops**, including ones that set fields, are written into the fast copy of
  the loop instead of being called. So are `float(x)`, `ord(c)` and `chr(n)`.
- **Lists of 5 to 16 items** are one block of memory instead of two. Lists of up to 4 already were.
- **`split`** makes its list once, at the right size.
- **Sorting numbers**, with `sorted` or `sort`, with or without a key function that gives numbers.
  Texts that are already in order are sorted faster too.
- **`replace`** searches a text once instead of twice, and swaps one character for another eight at a
  time.
- **Collecting garbage.** While a program keeps little data, the collector runs sooner, so that new
  objects stay in the CPU's cache.

1.17.3 against this version's code, time compared with 1.17.3 (0.50 is half the time). Windows was
measured on two GitHub Actions machines, ARM64 on one with Linux:

| Program | Windows x86-64 | ARM64 Linux |
|---|---:|---:|
| Fibonacci, a function calling itself | 0.41 and 0.52 | 0.61 ¹ |
| Ackermann | 0.73 and 0.73 | 0.67 ¹ |
| N-Queens, with objects | 0.89 and 0.89 | 0.76 ¹ |
| Strings | 0.79 and 0.80 | - |
| Dijkstra, Lists + dict, Loop | 0.98 to 1.00 | - |
| making 6-item lists | 0.43 and 0.46 | - |
| `split` into 6 parts | 0.75 and 0.74 | - |
| `sorted` of 1,000 random numbers | 0.49 and 0.49 | - |
| `replace` of every space in a 56,000-character text | 0.22 and 0.22 | - |

¹ Only the change to calls on ARM64, against the code just before it.

Three things cost a little more memory:

- A list made with 5 to 16 items that grows later: 300,000 kept lists made with 6 items took 78 MB
  instead of 64 MB.
- Sorting numbers: 23 MB more for a million of them, while it runs.
- `replace` with more than 64 matches: 4 to 8 bytes for each match, while it runs.

## Fixed

- **Texts over 2 GB** raise an error that a program can catch. Reading a 2.5 GB file with `fs.read`, or
  getting that much output from `process.run`, crashed GlowLang, and `replace` could return a text with
  a wrong length.

## Changed

- `debug.profile_start` counts executed instructions. Compiled programs have fewer of them now, so its
  counts are lower.

## Testing

All 440 tests pass on Linux in the five test modes and with ThreadSanitizer. The random programs that are run
compiled and interpreted, and must print the same both ways, now also use the new kinds of calls. The
last run before this release was 5,085 programs, with no difference.
