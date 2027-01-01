# Making programs faster

Most GlowLang programs are fast enough as they are written. When one is not,
measure first, then change the part that takes the time.

The timings on this page were measured on 2026-12-23 with the code that became
1.16.10, on an Intel i7-14650HX, Linux under WSL 2, best of 7 runs. They compare
two ways to do the same thing; other computers give other numbers.

## Find the slow part

```bash
glowlang profile app.glow             # the busiest lines, and the time per function
glowlang profile --energy app.glow    # the energy used, where the processor counts it
```

The [profiler guide](profiler_guide.md) explains the output. To time one piece
of code yourself:

```glow
let start = time()
let total = 0
every i from 1 to 1000000:
    total = total + i
end
show total, "in", round((time() - start) * 1000, 1), "ms"
```

Repeat a measurement a few times and take the smallest: other programs on the
computer only ever make a run longer.

## How code gets fast

Functions and loops that run often are compiled to machine code while the
program runs, on x86-64 and ARM64. There is nothing to turn on and no need to
"warm up" a function.

| | Interpreter only | Compiled |
|---|---:|---:|
| adding numbers in a loop | 593 ms | 89 ms |
| `fib(32)`, recursive | 268 ms | 58 ms |
| adding up a list | 109 ms | 25 ms |

`GLOW_NOJITEXEC=1` runs a program in the interpreter. Profiling also uses the
interpreter, including for callbacks such as the function passed to `list.map`
that may already have compiled code. [Runtime internals](runtime_internals.md)
describes when and how GlowLang compiles.

## Use the built-in that does the whole job

| Task, 1,000,000 items | Slower | Faster |
|---|---|---|
| add up a list | a `for each` loop: 3.3 ms | `sum(xs)`: 1.0 ms |
| fill a list | `append(xs, v)`: 12.9 ms | `xs.push(v)`: 6.8 ms |
| build a text from pieces | `s = s + "x"`: 44 ms | `parts.push("x")`, then `"".join(parts)`: 14 ms |
| add two arrays of decimals | a list comprehension: 18 ms | `tensor.add(a, b)`: 1.9 ms |

Appending to a text with `+` is not a mistake: its cost grows in step with the
length, not with its square.

## Pick the right container

- **Looking things up:** a dict or a set, not a list. 10,000 searches for the
  last of 1,000 texts took 44 ms with `in` on a list and 0.4 ms with a dict,
  including the time to fill it.
- **Many numbers of one type:** a [buffer](language_reference.md#buffers-buffer).
  A `float32` takes 4 bytes there and 8 in a list, and C libraries can use the
  memory directly. Loops over a buffer are fastest when it is in a function's
  own variable: copying one `float32` number to another buffer took 2.3 ns, and
  4.0 ns when both buffers were global variables.
- **Arithmetic on whole arrays:** a [tensor](tensor_guide.md).
- **A queue:** `Deque` from `lib/collections.glow`. Taking the first item off a
  long list copies all the others.

## Do less inside the loop

- Reuse a list instead of making a new one on every pass, when it does not make
  the code harder to read: 1,000,000 passes took 5.7 ms with one list and 15.2 ms
  with a new one each time.
- Compile a template or a regular expression once, before the loop.
- `len(xs)` in a loop's condition is cheap: 5.6 ms for 1,000,000 passes against
  4.1 ms with the length kept in a variable.
- Put many inserts into SQLite between `BEGIN` and `COMMIT`. Without a
  transaction it waits for the disk after every one: 200 inserts took 548 ms
  one by one and 3 ms in a transaction.

## Recursion

A call in the last position (`return f(...)`) reuses the caller's frame, so it
can go as deep as you like:

```glow
func factorial(n, result = 1):
    when n <= 1:
        give back result
    end
    give back factorial(n - 1, n * result)
end

show len(string(factorial(1000)))     # 2568 digits
```

## Use more than one core

Threads (`spawn`) overlap waiting, not computing. To compute on every core, use
`parallel.map` or a `parallel.Pool`: see
[threads, tasks and parallel work](async_guide.md).

## Compile typed functions to C

`glowlang build --c app.glow` turns functions with declared types into C and
makes one executable. It needs a C compiler on the computer that builds, and it
helps functions that compute with numbers. The
[language reference](language_reference.md#compiling-typed-functions-to-c) says
which functions qualify.

## More measurements

- [Against other languages](../benchmarks/RESULTS-linux.md)
- [The standard library's modules](../benchmarks/libs/README.md)
- [The web server](../benchmarks/web/README.md)
