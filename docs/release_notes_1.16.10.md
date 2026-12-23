# GlowLang 1.16.10

This version makes buffers, busy web servers and sorting faster, and closes
several ways around module permissions.

## Faster

**Loops over buffers.** In 1.16.9 compiled code called a C function for every
number of a buffer, so a loop over a buffer was slower than the same loop over
a list. It now reads and writes `float32`, `int32`, `int8` and `uint8` itself,
and checks the buffer once before the loop instead of at every step.
Nanoseconds per number on Linux x86-64, 100,000 numbers, the loop itself
included, best of five runs:

| Loop | list | `float32`, 1.16.9 | `float32` | `int32`, 1.16.9 | `int32` |
|---|---:|---:|---:|---:|---:|
| `s = s + x[i]` | 3.4 | 15.7 | 4.8 | 7.5 | 2.5 |
| `y[i] = 7` | 2.6 | 8.1 | 2.2 | 9.3 | 1.9 |
| `y[i] = x[i]` | 3.5 | 13.7 | 2.3 | 15.8 | 2.3 |

The same on Windows and on an ARM Mac (both GitHub's machines), where 1.16.9
was not part of this run:

| Loop | Windows, list | `float32` | `int32` | Mac, list | `float32` | `int32` |
|---|---:|---:|---:|---:|---:|---:|
| `y[i] = 7` | 4.6 | 4.3 | 4.0 | 3.0 | 3.0 | 2.8 |
| `y[i] = x[i]` | 6.2 | 4.7 | 5.0 | 3.6 | 3.7 | 3.2 |

- Adding up whole numbers from a `float32` buffer is still slower than from a
  list, on every system: a `float32` value is a decimal, and decimal addition
  takes longer.
- The check before the loop is for innermost loops over a buffer in a
  function's own variable. A buffer in a global variable is checked at every
  step. A loop over global variables takes up to 14% longer per number with a
  buffer than with a list, `float32` sums aside.
- `float16` still calls C.

**Web servers with several busy clients, on Linux.** Reading a request and
sending a small answer made threads wait for each other when nothing had to
wait. GlowWeb with a small JSON answer, median of 9 runs under WSL:

| Busy connections | CPU time per request, before | now | Time per request, before | now |
|---|---:|---:|---:|---:|
| 1 | 69.5 us | 67.0 us | 71.3 us | 69.2 us |
| 4 | 166.0 us | 74.0 us | 125.5 us | 70.2 us |
| 32 | 148.5 us | 80.0 us | 119.8 us | 75.3 us |

On macOS only the reading changed and was not timed. Windows is as before.

**Sorting.** Sorting 100,000 whole numbers takes about 32% less time, lists
about 8% and texts about 3% less. Decimals take as long as before. Measured on
Linux.

**CSV files with some quoted fields.** 40,000 rows with one quoted field in
eleven are read in 40 ms, 74 before. Files with no quotes, or with quotes
everywhere, take as long as before.

**Lists on ARM64.** `x[i]`, `x[i] = v` and `len()` on a list called C on ARM
Macs. They are compiled now: copying a list took 8.4 ns per number in 1.16.9
and 3.4 to 4.1 after the change.

**`sum`, `min`, `max` and `in` on buffers** read the numbers in place instead of
making a list first. On Linux, `sum` of a `float32` buffer went from 5.56 to
0.47 ns per number, and `min` from 8.31 to 0.97.

**Whole decimals.** Adding, subtracting or multiplying decimals without a
fraction, such as `5.0 + 3.0`, no longer calls C in compiled code.

**Starting a program.** Since 1.16.6 every start loaded the whole OpenSSL
library for 16 random bytes. They now come from the operating system. A
one-line program on Linux: 3.29 ms before, 2.07 ms now (median). On GitHub's
Windows machine: 20.8 ms with 1.16.8, 16.6 ms now.

**Large buffers on Linux** use 2 MB memory pages. Making a buffer of 64 MB and
touching all of it took 21.5 ms before and 7.2 ms now, under WSL.

## New

**Buffers in functions compiled to C.** `glowlang build --c` takes parameters
such as `a: buffer[float32]` and compiles reads like `a[i]`:

```glow
func dot(a: buffer[float32], b: buffer[float32], n: int) -> float:
    let total = 0.0
    every i from 0 to n - 1:
        total = total + a[i] * b[i]
    end
    return total
end
```

With a million numbers, this function took 0.82 ms compiled to C and 9.7 ms
with `glowlang run` (median of 15, before the loop change above).

A single loop that writes each number of a `float32` or `uint8` buffer, such as
`y[i] = x[i] * 0.5`, is compiled too. A program that brightens a 2000 by 1500
image, blends two layers and writes two files took 54.8 ms, 121.6 before. Other
functions that write to a buffer stay in GlowLang.

**`glowlang profile --energy app.glow`** runs a program at full speed and shows
the energy the CPU used, on computers whose processor has a counter for it.
See the [profiler guide](profiler_guide.md).

## Security

Update if you load modules with `use ... with [...]`, use `glowlang run --allow`
on Windows or macOS, or send credentials with `http.request`. A module with
limits could get around them in these ways:

- **SQL.** `ATTACH` and `VACUUM INTO` opened, changed or created any file, even
  for a module with no permissions. They now need the permissions
  `sqlite.open` needs for that file.
- **Open files, on Linux and macOS.** The socket functions also worked on the
  numbers of open files, so a module could overwrite the program's database.
- **Redirects.** A request to an allowed host followed a redirect to any other
  host.
- **URLs.** `http://other.com:80@allowed.com/` was checked as `allowed.com` and
  connected to `other.com`. Such a URL is now an error.

`http.request` also sent the `Authorization` and `Cookie` headers on when a
server redirected to another one. They now stay with the first server.

## Fixes

**Crashes.** A fuzzer now calls every built-in function with odd arguments. It
and a review found crashes in the tensor functions, and in several others when
given arguments of the wrong type. They are fixed.

**`ssl.accept` can be used.** It returned a value no function accepted. It now
gives a `tcp` connection that sends and receives through TLS.

**Widths of text with broken bytes.** `pad_start`, `pad_end` and `f"{s:10}"`
counted bytes that are not valid UTF-8 differently from `len()`.

**`whenever` no longer keeps the processor awake.** A monitor whose condition
only reads variables woke about 1,000 times a second. It now waits until
GlowLang code has run.

**Lists nested more than 200 levels** compared as different even when they were
equal, and two lists that contain themselves could make a comparison run
forever.

**On Windows, a script in a folder such as `日本` did not start** on an English
system. It does now, on Windows 10 1903 and later. Programs made with
`glowlang build --c`, and programs that embed GlowLang, do not have this fix.

**`time()` on Windows** moved in steps of up to 16 ms, so short work could take
"0 seconds". It now has the full precision of the system's clock.

**`glowlang build --c` on ARM Linux** could print other last digits than
`glowlang run`, because the C compiler joined a multiplication and an addition
into one step. It no longer may.

## Not tried

- `glowlang build --c` on a real ARM Linux computer.
- `profile --energy` with a real Linux counter, and this version of it on a
  Windows computer that has one.
