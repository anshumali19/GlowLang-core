# GlowLang 1.17.2

This version fixes a security hole in `gdu` on Windows and one in limited modules, makes loops over numbers, lists,
texts and objects much faster, and lets `glowlang check` find misspelled names. Programs
written for 1.17.1 run as before.

## Security

All of these are in 1.17.1 too.

- **On Windows, `gdu` could run a program that came with a project.** It started `curl` and `tar` by
  name, and Windows looks in the current folder first. Running `gdu install` or `gdu search` inside a
  project that holds its own `curl.exe` ran that file. `gdu` now looks on PATH only. Linux and macOS
  were not affected.
- **`gdu run` passed the file name through a shell**, so a name such as `a;id` ran `id` as a command. It
  no longer uses a shell.
- **A limited module could lose its limits.** After a function and a method had called each other more
  than 65,536 deep, a module used `with [...]` could do what its limits forbid. The limit of about
  65,500 calls now holds for functions and methods together.
- **A damaged program made with `glowlang package`** could write past its memory when it started. The
  sizes in it are now checked against the bytes that are there.

## New

**`glowlang check` finds undefined names**, in the program and in the modules it uses, without running
anything:

```glow
func greet(name):
    show "Hello " + nmae
end
```

```
Warning: greet.glow:2: name 'nmae' is not defined; did you mean 'name'?
```

It also reports a module that is missing or has a syntax error. These are warnings, so the exit code
stays 0. A name that is used before it gets a value is not reported.

## Fixed

- **`gdu cache clean` did nothing on Windows** but said that the cache was cleared. It now deletes the
  files itself, and says so when it cannot delete one.
- **`gdu run` only worked inside the GlowLang source folder**, and could exit with 0 when it had failed.
  It now starts the installed `glowlang`, passes all arguments on and exits with the program's exit code.
- **On macOS, `process.wait` and `process.run` with a timeout** could keep waiting after the program had
  ended, until the timeout.
- **On ARM64 Linux, programs could print lines starting with `[CALLVAL-BAD]`** to stderr when a loop
  called a stored method, such as `let add = xs.push`. The results were right.
- **A stack trace could show the wrong line** for a function that had called a method.

## Faster

Inner loops over numbers, true and false, lists, texts and the fields of objects now keep their variables
in CPU registers. Small functions that only calculate with their arguments are written into the loop, and so are `min`,
`max` and `abs` of numbers and `len` of a list or text. A loop gets this after 10,000 rounds, so short
programs do not pay for it. Texts with characters outside ASCII, such as `é`, are read as fast as before.

On x86-64, compiled code now calls a method directly instead of looking it up each time.

1.17.1 against 1.17.2 on one laptop, Linux x86-64 (WSL):

| | 1.17.1 | 1.17.2 |
|---|---:|---:|
| `for each` that adds up a list, per item | 3.5 ns | 1.1 ns |
| a loop that calls two small functions, per round | 9.8 ns | 2.6 ns |
| a loop with `m = min(m, abs(i - 500))`, per round | 25.9 ns | 1.6 ns |
| a loop that reads a character with `t[i % 4]`, per round | 12.1 ns | 1.1 ns |
| counting the words of a long text, per character | 43.7 ns | 3.2 ns |
| a loop that reads a field, `s = s + p.x`, per round | 3.4 ns | 1.1 ns |
| a loop that changes a field, `p.n = p.n + 1`, per round | 6.6 ns | 1.3 ns |
| `bench_loop` | 29.3 ms | 7.4 ms |
| `bench_dijkstra`, shortest paths with objects | 27.3 ms | 14.4 ms |
| `prod_latency` | 27.0 ms | 8.9 ms |
| `cross/dijkstra` | 26.3 ms | 14.6 ms |
| `dsa_nqueens` | 104.5 ms | 45.5 ms |
| `bench_fib`, methods | 108.1 ms | 41.5 ms |
| `bench_object`, methods | 28.2 ms | 15.8 ms |
| `prod_ecs_sim`, a simulation with objects | 23.1 ms | 17.6 ms |
| `cross/nq`, N-Queens | 20.8 ms | 10.1 ms |
| `prod_throughput`, numbers with a fraction | 79.7 ms | 18.9 ms |
| `prod_multicore`, numbers with a fraction | 33.8 ms | 10.1 ms |

Averaged over 51 benchmarks, the time falls by about 30%. Many of them do not change: the gain is in
programs that spend their time in such loops. None was clearly slower.

On ARM64, compared with the version just before each change, on GitHub's machine with a Neoverse N2
processor: `bench_loop` 82.7 to 13.9 ms, `prod_latency` 65.3 to 19.0 ms, `dsa_nqueens` 201.3 to 110.4 ms,
`prod_throughput` 131.8 to 41.8 ms, `bench_dijkstra` 39.0 to 20.7 ms. Macs with Apple silicon get the same change.

The speed on Windows has not been measured yet.

## Packages

These are not part of this version, but matter if you installed them before 25 December 2026. The `web`,
`db` and `middleware` packages in the registry had security holes that the copies inside GlowLang did not
have. To get the fixed ones, delete the `.glow_pkg/.cache` folder in your project and run
`gdu install <name>` again.
