# Fuzzing and usage numbers

## Whole programs: `make fuzz-program`

`tests/c_harness/fuzz_program.c` is a coverage-guided fuzzer built with
clang's libFuzzer and AddressSanitizer. Each input is a GlowLang program
that is parsed, compiled, optimized and run, JIT included, through the
embedding API (`glowlang_embed.h`). The tests in `tests/*.glow` are the
first inputs; libFuzzer changes them and keeps every change that reaches
code no earlier input reached.

```bash
make fuzz-program                   # 5 minutes
make fuzz-program FUZZ_SECONDS=3600 # longer
```

New inputs are kept in `fuzz-corpus/`, so the next run starts from them.
A crash or a sanitizer report stops the run and saves the input as
`crash-<hash>`; to replay it, run `bin/fuzz_program crash-<hash>`. A program
that loops forever only times out (after 5 seconds), and runs go on. Before
each program the harness sets `fs`, `os`, `process`, `http`, `net`,
`net_fast`, `ssl`, `sqlite`, `pg`, `redis`, `ffi`, `gui`, `media` and
`ws_native` to `none`, so a changed test cannot delete files, start
programs or end the fuzzer with `os.exit`. CI runs it for 5 minutes on
every push.

## Other C harnesses

`make fuzz-all` also runs these, all under AddressSanitizer. CI runs all
four.

| Target | What it feeds |
|---|---|
| `make fuzz-parser` | random source text to the lexer and parser |
| `make fuzz-string` | the string engine |
| `make fuzz-inputs` | `json`, URL decoding, regular expressions, `crypto.unbase64`, `crypto.verify` (a fuzzed signature for HS256, RS256, ES256 and ES384) and `datetime_native.parse` |
| `make fuzz-net` | what the other side of a connection sends: requests to `http.read`, responses to `http.request`, WebSocket upgrades and handshakes, and WebSocket frames in both directions |

`fuzz_net` talks over real sockets (a socketpair, or a server thread on
127.0.0.1), so the data goes through the same reads as in a program. It
is built without `FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION`, which leaves
the network modules out; it runs no program text, so this opens nothing a
fuzzed program could reach. It needs socketpair and pthreads, so it does not
build on Windows; CI runs it on Linux. Its first run found
a chunk size that overflowed in `http.request` (#308); that input is now
one of its seeds.

`fuzz_inputs` reads `FUZZ_SEED` and `FUZZ_ITERS` from the environment, to
replay a run or make it longer. It and `fuzz_net` also build as libFuzzer targets with
`clang -fsanitize=fuzzer,address -DGLOW_LIBFUZZER`. For a long run, set
`ASAN_OPTIONS=malloc_context_size=5`: AddressSanitizer keeps every distinct
allocation stack it sees, 30 frames deep by default, and on `fuzz_inputs`
that store passed libFuzzer's 2 GB limit after about 622,000 inputs. With
5 frames, a 10-minute run (about 690,000 inputs) stayed under 600 MB.
Without a sanitizer, the same inputs leave GlowLang's own memory flat.

## File formats: `make fuzz-formats`

`tools/fuzz/formats.glow` fuzzes the TOML, YAML, CSV, INI and XML readers in
`lib/`, which are written in GlowLang. It takes valid files and changes
them at random: it inserts syntax characters, deletes, repeats and cuts
pieces, and splices in parts of other files. For each input the reader
must return a value or raise its own error (`toml: line 3: ...`). Any
other error is a bug in the reader. A value it returns must come back the
same through `stringify` and `parse`. An input that takes more than 10
seconds stops the run.

```bash
make fuzz-formats                     # 2 minutes
glowlang tools/fuzz/formats.glow 600  # 10 minutes
glowlang tools/fuzz/formats.glow 1 42 # replay the inputs from seed 42
```

A failing input is printed and saved as `fuzz-formats-<format>.txt`,
along with the seed that replays it. CI runs it for 2 minutes on every
push, and `tests/test_formats_fuzz.glow` runs a short run from a fixed
seed. Its first runs, about 24 million inputs, found six bugs, now fixed:

- TOML: input ending in `[`, `[[` or `{` read past the end.
- TOML: any word with a `:` was taken as a time.
- YAML: `._`, `0x_` and `0o_` failed to convert to a number.
- CSV: a row with one empty cell was written as an empty line, which is
  read as no row; a `\r\n` inside quotes came back as `\n`.
- INI: `[]` named the section that holds the keys before the first
  section.

## Built-in functions: `make fuzz-builtins`

`tools/fuzz/builtins.py` calls every built-in function, and every method on
28 kinds of value, with random odd arguments: huge numbers, `nan`, lists
that contain themselves, functions that throw. It runs on a build with
AddressSanitizer and UndefinedBehaviorSanitizer. A call may return a value
or raise an error; a crash or undefined behaviour fails the run, and the
call that caused it is printed.

```bash
make fuzz-builtins                      # a new seed each time; it is printed
make fuzz-builtins BUILTINS_SEED=1234   # the same calls again
```

The programs run with [module permissions](module_permissions.md): they can
write only in a temporary folder, connect only to 127.0.0.1 and start no
process. CI runs it on every push. Its first runs found five crashes, now
fixed.

## Compiled against interpreted: `make fuzz-jit`

`tools/fuzz/jit.py` writes random programs and runs each one compiled and
with the interpreter only. The output must be the same. Their loops mix whole
numbers, numbers with a fraction, texts, bools, `none`, lists, dicts, buffers,
objects, methods and small functions. Each function is first called with the
usual kinds of values, so that the JIT compiles it for these, and then with
surprises: another kind, a number at the limit, a joined text, an object of
another class. One program in ten has a function with 80 to 400 more
statements, so that the compiler's arrays grow while it works.

```bash
make fuzz-jit                   # one minute
make fuzz-jit JIT_SECONDS=3600  # longer
python3 tools/fuzz/jit.py --glow bin/glowlang_ubsan --seed 1234 --count 1  # one program again
```

The build under test reports memory errors and undefined behaviour, and makes
the fast copy of a loop at once instead of after 10,000 rounds. A third of the
programs also run under GC stress with the heap checked at each collection. A
program that crashes, or whose outputs differ, fails the run and is saved as
`fuzz-jit-SEED.glow`, without the lines that are not needed to show it. CI runs it for 2 minutes on every push.

To see how much it notices, it was run on older versions with known bugs and
on builds with one check of the x86-64 fast loops removed. It found the wrong
method that 1.17.0 could call, and 18 of the 28 removed checks, some only
after thousands of programs. `tests/` covers 7 of the other 10, and the last 3 are
backups of other checks.

## Differential fuzzer: `tools/fuzz/difffuzz.py`

The C harnesses look for crashes and memory errors. Many of GlowLang's
serious bugs, though, gave a wrong answer without crashing: a stale constant
in the optimizer, leftover values in missing arguments, a tail call that
corrupted the stack. `difffuzz.py` is built to catch that kind of bug.

Each round it writes one random program twice, in GlowLang and in Python,
with the same meaning, and runs it three ways:

| Run | Command |
|---|---|
| reference | `python3` |
| VM only | `glowlang` with `GLOW_NOJITEXEC=1` |
| VM and JIT | `glowlang` |

All three outputs must match. The programs use integers (kept small by a
helper `m()`), floats cut to integers, bit operations, texts, lists, dicts,
typed buffers, list comprehensions, generators, lambdas, `if`/`eif`/`else`,
`while` with `skip` and `stop`, `every`, `for each`, functions (some
recursive, some ending in a tail call), a class with methods, and
`try`/`throw`. The main loop runs up to 1,200
times, which is enough to make the JIT compile both the functions and the
loop.

```bash
make
python3 tools/fuzz/difffuzz.py --glow bin/glowlang --rounds 500
```

| Option | Meaning |
|---|---|
| `--rounds N` | number of programs (default 200) |
| `--seed S` | first seed; program *i* uses seed S + *i*, so any run can be repeated |
| `--out DIR` | where failures are saved (default `fuzz-out/`) |
| `--keep` | keep every program, not only the failing ones |

A failure is saved as `SEED.glow`, `SEED.py` and `SEED.txt`, where the
`.txt` file says which run crashed, hung or printed something different. To
replay one: `--seed SEED --rounds 1 --keep`.

The script exits with 1 if any program failed. A round is counted as
*skipped* when the Python version itself fails or takes over 20 seconds. That
means the generator went wrong, not GlowLang.

Before adding a new kind of statement to the generator, make sure it means
the same in both languages. One example: assigning to the variable of an
`every` loop changes how many times the loop runs, while Python's `for`
ignores such an assignment. So the generator never assigns to a loop
variable.

## Usage numbers: `tools/stats.sh`

```bash
tools/stats.sh              # print today's numbers
tools/stats.sh stats.csv    # also add a row to stats.csv
```

It uses the GitHub CLI (`gh`, signed in with push access) to report:

- stars, forks and watchers
- unique cloners and visitors over the last 14 days
- release downloads
- issues and pull requests opened by other people
- public `.glow` files that use `eif`, written by people other than the owner

A number it cannot fetch, for example because of a rate limit, prints as
`?`. Microsoft Store installs are only shown in Partner Center (Analytics,
then Acquisitions); copy that number into the `store_installs` column by hand.
