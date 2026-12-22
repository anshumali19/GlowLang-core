# Testing GlowLang itself

For people who change GlowLang. To test a program written in GlowLang, see
[testing your code](testing_your_code.md).

## The test suite

```bash
make test                   # Linux and macOS
.\scripts\run-tests.ps1     # Windows
```

The suite runs every program in `tests/`
and compares what it prints with `tests/expected/<name>.out`, line by line. It
also checks the exit code (`tests/expected/exit_codes.txt` lists the tests that
must fail) and that each line of `tests/expected/<name>.err` appears in the
error output.

## Adding a test

1. Write `tests/test_<feature>.glow`. It prints results; it does not have to
   judge them.

   ```glow
   # tests/test_slices.glow
   let xs = [1, 2, 3, 4]
   show xs[1:3]        # [2, 3]
   show xs[:0]         # []
   ```

2. Run it and read each line of the output. Save it only when every line is
   right:

   ```bash
   bin/glowlang run tests/test_slices.glow > tests/expected/test_slices.out
   ```

3. Break the feature on purpose and check that the test notices.

`{{ANY}}` in an expected line matches any text. `tests/expected/modes.txt`
marks tests whose lines may come in a different order each time.

## All modes

```bash
scripts/test-all-modes.sh
```

builds GlowLang and a copy with AddressSanitizer, and runs the suite five times:

| Mode | What it finds |
|---|---|
| compiled (the default) | mistakes in the compiled code |
| `GLOW_NOJITEXEC=1` | mistakes in the interpreter |
| `GLOWLANG_GC_STRESS=1` | objects freed too early: it collects every 64 KB of allocation |
| AddressSanitizer | reads and writes outside a block of memory |
| `GLOW_GC_VERIFY=1` with the two above | a store the garbage collector was not told about |

A change to threads, the garbage collector or the compiler must also pass
`scripts/test-tsan.sh`, which looks for data races with ThreadSanitizer.

## Tests that need more than the suite

| Command | What it runs |
|---|---|
| `make test-embed` | the C interface (`src/glowlang_embed.h`) from C programs |
| `make test-build-c` | programs built with `glowlang build --c`, compared with `glowlang run` |
| `tests/integration/test_postgres.glow` | the PostgreSQL client; set `PG_TEST_URL` to a server |
| `tests/websocket/run.sh` | WebSockets against Node.js, Python and the Autobahn suite |
| `make fuzz-all` | every fuzzer: see [fuzzing.md](fuzzing.md) |
