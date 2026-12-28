# Running other programs: the `process` module

`process` runs other programs from GlowLang: Python, Node.js, compilers, git,
shell commands, or another GlowLang program. It works the same on Windows,
Linux and macOS. No `import` is needed.

Commands, program names, arguments, working directories and environment
names and values cannot contain a zero byte. An error names the function
that received one. `os.read_stdin()`, `os.write()`, `os.ewrite()` and
`os.eprint()` preserve zero bytes in text.

| Function | What it does |
|---|---|
| `process.run(cmd, opts)` | Run a program to the end and return its output |
| `process.start(cmd, opts)` | Start a long-running program and return a handle |
| `process.send(h, text)` | Write text to its standard input |
| `process.read_line(h, timeout)` | Read the next line it prints (`none` at the end) |
| `process.read_all(h, timeout)` | Read everything it prints until it closes its output |
| `process.close_input(h)` | Close its standard input (it reads end of input) |
| `process.wait(h, timeout)` | Wait for it to exit and return the exit code (`none` on timeout) |
| `process.alive(h)` | `true` while it is running |
| `process.pid(h)` | Its process ID |
| `process.kill(h)` | Stop it and everything it started |
| `process.close(h)` | Stop it if it is still running and free the handle |
| `process.find(name)` | Full path of a program on `PATH`, or `none` |
| `process.executable` | Path of the running `glowlang` |
| `process.cwd()` | The current folder, as an absolute path |

## The command

A **list** runs the program directly, with no shell. Each item reaches the
program as exactly one argument, whatever it contains, so text from users or
files is safe to pass:

```glow
let r = process.run(["git", "log", "-1", "--format=%s"], {})
show r["stdout"].trim()
```

A **string** is run by the system shell (`/bin/sh -c` on Linux and macOS,
`cmd.exe /c` on Windows), so pipes and redirection work. Shell syntax differs
between systems, and text pasted into a shell string can run as a command,
so prefer the list form.

```glow
let r = process.run("echo hello", {})
```

On Windows, a program is found on `PATH` with the extensions in `PATHEXT`, so
`["npm", "install"]` finds `npm.cmd`. Arguments that `cmd.exe` would misread
for a `.bat` or `.cmd` file (containing `"`, `%` or a line break) are
refused with an error rather than passed on.

## `process.run`

```glow
let r = process.run(["python", "-c", "print(6 * 7)"], {"timeout": 10})
when r["ok"]:
    show "Python says", r["stdout"].trim()
otherwise:
    show "failed with code", r["code"], r["stderr"]
end
```

The result is a dict:

| Key | Value |
|---|---|
| `code` | Exit code. On Linux and macOS a program killed by a signal gives minus the signal number |
| `stdout` | Everything the program printed |
| `stderr` | Everything it printed to standard error |
| `ok` | `true` when the exit code is 0 and it did not time out |
| `timed_out` | `true` when the timeout stopped it |

Options (all optional):

| Option | Meaning |
|---|---|
| `input` | Text written to the program's standard input, which is then closed. Without it, the program shares GlowLang's standard input |
| `cwd` | Folder to run in |
| `env` | Dict of environment variables added over the current ones. A `none` value removes a variable |
| `timeout` | Seconds. When it passes, the program and everything it started are stopped and `timed_out` is `true` |
| `stdout` | `"pipe"` (default, captured), `"inherit"` (shown in the terminal) or `"null"` (discarded) |
| `stderr` | `"pipe"` (default), `"stdout"` (mixed into `stdout`), `"inherit"` or `"null"` |

Output of any size is read while the program runs, so large input and output
never block. Line endings are left as the program wrote them; use
`.lines()` to split output into lines on every system.

## Long-running programs

`process.start` keeps a program running so GlowLang can talk to it, one
request and reply at a time. Its standard input and output are pipes; its
standard error goes to the terminal by default (`"stderr": "null"` discards
it). `"stdout": "inherit"` shows its output in the terminal instead of
piping it (then `read_line` gives `none`), and `"stdout": "null"` discards
it. `cwd` and `env` work as for `run`. When GlowLang ends, including by
Ctrl+C or SIGTERM, the programs it started are stopped too.

```glow
let py = process.start(["python", "-u", "worker.py"], {})
process.send(py, "{\"op\": \"add\", \"a\": 2, \"b\": 3}\n")
let reply = json.parse(process.read_line(py, 30))
show reply["result"]
process.close(py)
```

- `read_line` returns one line without its line ending, or `none` once the
  program has closed its output. With a timeout it raises an error if no
  full line arrives in time; without one it waits as long as it takes.
- `send` returns `false` once the program has stopped reading.
- `close_input` tells the program there is no more input; many programs then
  finish and exit.
- Programs still running when GlowLang exits are stopped.
- Every handle uses system resources until `process.close`.

Blocking calls (`run`, `read_line`, `read_all`, `wait`, `send`) let other
GlowLang threads run while they wait.

## Using every core: `import "parallel"`

GlowLang code in one program runs on one core at a time, even with several
threads (they take turns holding the GIL). `parallel.map` spreads work over
several cores by running it in workers:

```glow
import "parallel"
let sizes = parallel.map("work.glow", "count_words", files)
```

It calls `count_words(f)` for every item of `files` and returns the results
in the same order. `work.glow` is a module that defines `count_words`. A
worker is a thread with an interpreter and a heap of its own, so the
workers run at the same time as each other and as the program. Each worker
loads the module once (its top level runs once per worker, and its globals
are the worker's own) and takes the next few items whenever it is free. By
default there is one worker per CPU core (`os.cpu_count()`); `workers = 4`
sets the number.

- Items and results are copied between the interpreters: `none`, booleans,
  numbers, strings, buffers, and lists and dicts of those. Other values
  (functions, objects) arrive as `none`. A write to a buffer in the worker
  changes only the worker's copy; return the buffer to get its numbers back.
  A slice arrives without the rest of its buffer. The numbers of a
  [`buffer.shared`](language_reference.md#buffers-buffer) or `fs.mmap_buffer`
  buffer are not copied; workers may only read them. A list that holds only numbers, booleans and
  `none` is copied as one block rather than item by item. A worker copies
  results of 64 KB or more on its own thread into memory the program then
  takes over whole, so big results cost the program little while the
  workers run.
- The first error the function raises is raised by `parallel.map`, naming the
  item: `parallel.map: count_words("a.txt") failed: ...`.
- When `parallel.map` returns, its workers wait, with the module loaded, for
  the next `parallel.map` on the same module, which then starts at once. A
  worker that waits 10 seconds untaken ends and its memory is freed; the
  next `parallel.map` loads the module again.
- Keep the function in a module of its own: a worker that calls
  `parallel.map` is refused.
- The workers are part of the program: the function must not read standard
  input, and `os.exit` in it ends the whole program.

A program can also hold on to its workers with a `Pool`:

```glow
import "parallel"
let pool = parallel.Pool("work.glow", "count_words", 8)
for each folder in folders:
    show pool.map(fs.list(folder))
end
pool.close()
```

The workers are taken once and given back by `pool.close()`; while the pool
is open they do not end, however long it waits between calls.

### Several workers on one buffer

`parallel.fill` lets workers write one large buffer together. Each writes its
own part in place, so nothing is copied back:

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

It cuts `out` into one part per worker and calls `scale(part, start, src, 2.5)`
for each. `start` is the place of the part's first number in `out`. The list
holds the other arguments, and a fifth argument, `workers`, sets the most
workers to use. `fill` returns `none` once every part is done, and what the
function returns is dropped.

- `out` must be made by [`buffer.shared`](language_reference.md#buffers-buffer)
  or `fs.mmap_buffer`, or be a slice of such a buffer.
- Pass large inputs as shared buffers too: those are read in place, while any
  other argument is copied for every worker.
- The function may write only to `part`, and only until it returns. A slice of
  `part` can only be read.
- An error in the function is raised by `fill` after all workers have stopped,
  and names the places in `out` that failed. Other parts may have been written
  by then.
- While `fill` runs, nothing else may use the memory of `out`. An argument in
  that memory, or a second `map` or `fill` that uses it, raises an error.
- GlowLang cannot check these cases, and the numbers are undefined if they
  happen: a thread made with `spawn` that uses `out` during `fill`, one that the
  function starts and leaves running, and a function that keeps a shared buffer
  in a global and reads it during a later `fill` that writes it.

Without `workers`, there is one per CPU core. That suits a function that computes
a lot for each number. A simple one like `scale` is held back by memory, and
fewer workers do as well with less energy. Measured on one 24-thread laptop
(Linux in WSL), per `fill`:

| Workers | 1 | 2 | 4 | 8 | 16 | 24 |
|---|---:|---:|---:|---:|---:|---:|
| `scale`, 4,000,000 numbers, ms | 26.2 | 13.4 | 7.3 | 4.4 | 4.0 | 4.5 |
| the same, processor energy in mJ | 1121 | 746 | 521 | 485 | 507 | 534 |
| `scale`, 10,000 numbers, ms | 0.14 | 0.21 | 0.41 | 0.76 | 1.51 | 2.26 |
| 200 steps for each of 200,000 numbers, ms | 334 | | 89 | 47 | 38 | 33 |

Starting the workers and waiting for them has a cost, so work that takes one core
less than a few milliseconds is faster with an ordinary loop.

Starting 8 workers took 1.5 ms on Linux; after that, each `map` call on 8
tiny items took under 1 ms. Timings against one core are in
[benchmarks/libs/README.md](../benchmarks/libs/README.md#parallel).

## Working with other languages

For Python and JavaScript, the [`bridge` library](bridge_guide.md) does this
for you: `bridge.python().call("math.sqrt", [16])`. The rest of this section
is for other languages, or for writing your own protocol.

Any language that can read and write lines can be a GlowLang worker. Sending
one JSON object per line is a simple, reliable protocol.

A Python worker (`worker.py`):

```python
import json, sys

for line in sys.stdin:
    req = json.loads(line)
    if req["op"] == "add":
        out = {"result": req["a"] + req["b"]}
    else:
        out = {"error": "unknown op " + req["op"]}
    print(json.dumps(out), flush=True)
```

A Node.js worker (`worker.js`); for TypeScript, compile it with `tsc` first
and run the `.js` file:

```js
const rl = require("readline").createInterface({ input: process.stdin });
rl.on("line", (line) => {
  const req = JSON.parse(line);
  console.log(JSON.stringify({ result: req.a + req.b }));
});
```

From GlowLang:

```glow
let node = process.start(["node", "worker.js"], {})
process.send(node, json.stringify({"op": "add", "a": 2, "b": 3}) + "\n")
show json.parse(process.read_line(node, 30))["result"]
process.close(node)
```

Tips:

- Make the worker flush after every reply (`flush=True` or `python -u` in
  Python; `console.log` already does in Node), or replies wait in its buffer.
- Keep logging in the worker on standard error, so it never mixes with
  replies on standard output.
- Use `process.find("python")` to check a language is installed before
  starting it.

## Errors

These raise an error you can catch with `try` / `catch`: the program is not
found, `cwd` is not a folder, an option has the wrong type, a handle is
closed, or `read_line` / `read_all` times out. A program that runs and fails
does not raise: check `ok` or `code`.

```glow
attempt:
    process.run(["no-such-tool"], {})
catch e:
    show e    # process.run: program not found: no-such-tool
end
```
