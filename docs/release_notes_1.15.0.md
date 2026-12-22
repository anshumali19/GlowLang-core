# GlowLang 1.15.0

## New

- **Apache License 2.0.** GlowLang is now licensed under the standard
  [Apache License, Version 2.0](../LICENSE), without the Commons Clause.
  Programs written in GlowLang, and modifications or hosted deployments of
  GlowLang itself, are covered by Apache 2.0. Under Section 6, the name
  "GlowLang" and its logos remain trademarks ([NOTICE](../NOTICE)).
- **`parallel.Pool` keeps worker processes alive across calls,** and
  `parallel.map` now hands worker `k` items `k, k + n, k + 2n, ...` instead
  of a contiguous slice so slow items grouped together do not stall on one
  core ([process guide](process_guide.md#using-every-core-import-parallel)).

  ```glow
  import "parallel"

  let pool = parallel.Pool("tests/modules/parallel_work.glow", "square", 2)
  show pool.map([1, 2, 3, 4])    # [1, 4, 9, 16]
  show pool.map([7, 8, 9])       # [49, 64, 81]
  pool.close()
  ```

- **`glowlang profile` lists time per function.** Below the line execution
  counts, a "Time by Function" table reports calls, self time and total time
  for the 15 functions with the highest self time ([profiler guide](profiler_guide.md)).
  When not profiling, the call-stack check is a single branch and leaves
  normal execution speed unchanged.
- **C and C++ embedding API (`src/glowlang_embed.h`).** Host applications can
  link `libglowlang` (`make lib`, or CMake target `glowlang_embed`) to create
  an interpreter, run files or source strings, read and set globals, call
  GlowLang functions and register C callbacks ([embedding guide](embedding_guide.md)).
- **On-demand `libX11` loading on Linux.** `glowlang` no longer links `-lX11`
  at startup. `libX11.so.6` is opened with `dlopen` only when a program calls
  `gui.open`, so headless servers and minimal containers run without X11
  packages installed.
- **Browser playground and local runner.** All 12 built-in examples in
  [`websites/playground/`](../APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/websites/playground/README.md) use current GlowLang
  syntax, and `examples/playground/server.glow` (now `playground.glow` there)
  serves the playground locally with `/api/run` and `/api/fmt` backed by
  `glowlang`.
- **VS Code extension, Docker build and Homebrew formula.** The
  [VS Code extension](../editors/glowlang-vscode/extension.js) finds
  `glowlang` on `PATH` (including the Microsoft Store install) as well as in
  workspace `bin/`, fixes `glowlang debug`, and adds `glowlang fmt` document
  formatting and `glowlang test`. [`deploy/Dockerfile`](../deploy/Dockerfile)
  builds `glowlang`, `gdu` and `lib/` in a multi-stage Ubuntu image, and
  [`packaging/homebrew/glowlang.rb`](../packaging/homebrew/glowlang.rb)
  installs prebuilt macOS and Linux archives.

## Faster

- **Text `<` and `==` comparisons** check flat strings directly without
  general type dispatch or `rope_flatten`. In compiled loops `<` dropped from
  18.0 to 7.6 ns and `==` from 13.8 to 7.6 ns (interpreted: 35.9 to 25.3 ns
  and 28.6 to 20.9 ns). Sorting 200,000 strings dropped from 67 to 48 ms, and
  a 100,000-string heap went from 2.05 million to 2.31 million operations a
  second.
- **Standard library speedups,** measured with
  [benchmarks/libs](../benchmarks/libs/README.md) on Linux under WSL 2:

  | | 1.14.0 | 1.15.0 | Python |
  |---|---|---|---|
  | `url.parse` (calls/s) | 235,248 | 352,284 | 330,629 (`urllib.parse`) |
  | `url.join` (calls/s) | 253,020 | 300,545 | 406,728 (`urllib.parse`) |
  | `semver.parse` (calls/s) | 365,854 | 511,401 | 670,716 (`packaging`) |
  | `semver.compare` (calls/s) | 310,259 | 563,488 | 437,527 (`packaging`) |
  | `semver.satisfies` (calls/s) | 67,692 | 143,616 | 86,152 (`packaging`) |
  | `semver` sort 1,000 (calls/s) | 561 | 980 | 580 (`packaging`) |
  | `Heap` push + pop, numbers (ops/s) | 4,100,000 | 4,300,000 | 4,903,224 (`heapq`) |
  | `Heap` push + pop, text (ops/s) | 1,840,000 | 1,930,000 | 6,100,000 (`heapq`) |
  | `parallel.map`, 64 uneven items (8 workers) | 55 ms | 16 ms | — |
  | `parallel`, 20 calls on 8 tiny items | 149 ms (`map`) | 41 ms (`Pool`) | — |

  `url.parse` reads every component with one regular expression instead of
  two, and `url.join` splits relative links without a `:` by searching for
  `#` and `?`. `semver` reads plain `1.2.3` versions and common ranges
  without regular expressions. `collections.Heap.pop` sifts the smaller child
  to a leaf before sifting the moved element up, halving comparisons.

  On the cross-language CPU suite, GlowLang 1.15.0 finishes 1.3× to 7.6×
  faster than CPython 3.14 ([benchmarks/RESULTS-linux.md](../benchmarks/RESULTS-linux.md)).

## Tests

- `make fuzz-inputs` runs `json.parse` / `json.stringify`,
  `http.url_decode` / `http.url_encode` and `re_native` under
  AddressSanitizer on edge-case and mutated inputs on every Linux CI run
  ([fuzzing.md](fuzzing.md)).
- `tests/embed/embed_test.c` tests the C embedding API on Linux, macOS and
  Windows CI.
- New tests check headless startup without `libX11`, the VS Code extension
  manifest, Docker/Compose/Homebrew files and the local playground server
  (295 `.glow` tests in total).
