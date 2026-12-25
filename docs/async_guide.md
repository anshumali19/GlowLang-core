# Threads, tasks and parallel work

GlowLang has two ways to do several things at once. Which one helps depends on
what the program spends its time on:

| The program | Use | Why |
|---|---|---|
| waits: network, timers, other programs | threads: `spawn`, `lib/async.glow` | waiting threads let the others run |
| computes | workers: `lib/parallel.glow` | each worker has its own interpreter and runs on its own core |

Threads share one interpreter lock (the GIL): only one of them runs GlowLang
code at any moment. They do not make computing faster.

## Starting a thread

`spawn` calls a function on a new thread and goes on at once:

```glow
func greet(name):
    os.sleep(50)
    show "hello from", name
end

spawn greet("a thread")
show "main goes on"
threads.join_all()          # wait for every spawned thread
```

```
main goes on
hello from a thread
```

- `spawn` is a statement and gives nothing back. For a result, use a `Task`.
- A program waits for its threads before it ends. `threads.join_all()` waits
  earlier, when the next line needs their work to be done.
- An error in a thread is printed and ends only that thread. The program
  carries on, and its exit code stays 0: catch errors inside the function if
  they matter.

## Results: tasks

```glow
import "async"

func fetch(name):
    os.sleep(200)                   # stands for a slow request
    give back "page " + name
end

let group = TaskGroup("pages")
group.create("a", func(): fetch("a"))
group.create("b", func(): fetch("b"))
group.create("c", func(): fetch("c"))
show group.start_all()              # [page a, page b, page c], after about 0.2 s

let bad = Task("bad", func(): 1 / 0)
bad.start()
bad.wait()
show bad.status, bad.error          # failed Division by zero
```

| | |
|---|---|
| `Task(name, fn)` | `start()` runs `fn` on a thread, `run()` on this one; `wait()` gives the result; `.status` is `pending`, `running`, `done` or `failed`; `.error` holds what went wrong |
| `TaskGroup(name)` | `create(name, fn)` adds a task; `start_all()` runs all at once and returns their results in order; `run_all()` runs one after another |
| `Timer(name, ms, fn)` | `start()` calls `fn` once, after `ms` milliseconds |
| `Periodic(name, ms, fn)` | `start()` calls `fn` every `ms` milliseconds until `stop()`, or as often as `set_max(n)` says |

## Passing messages: channels

A `Channel` is a queue that threads can share. One side sends, the other
receives, and neither touches the other's variables:

```glow
import "async"

let jobs = Channel("jobs")

func worker():
    loop when true:
        let job = jobs.receive_wait(1000)      # wait up to 1 s; none if nothing came
        when job is none:
            stop
        end
        show "did", job
    end
end

spawn worker()
every i from 1 to 3:
    jobs.send(i)
end
jobs.send(none)                                # tells the worker to stop
threads.join_all()
```

`receive()` does not wait, and `drain()` takes every message at once.

## Sharing data: locks

A thread can lose its turn between any two steps, so a change that takes more
than one step needs a lock. `using` takes it and always gives it back, also
after an error:

```glow
use "lib/sync.glow"

let balance = 100
let lock = Mutex()

func withdraw(amount):
    using lock:
        when balance >= amount:
            balance = balance - amount
        end
    end
end

repeat 5 times:
    spawn withdraw(30)
end
threads.join_all()
show balance                       # 10
```

`lib/sync.glow` also has `AtomicCounter` (a shared number), `WaitGroup` (wait
until a number of jobs is done) and `Barrier` (wait until all have arrived).
They are built on `threads.lock()`: see the
[language reference](language_reference.md#threads-threads).

## What lets other threads run

While a thread is inside one of these, the others run:

- `os.sleep`, `os.system`, `input`, reading standard input;
- HTTP, TCP, TLS, WebSocket, Redis and PostgreSQL calls;
- `process` calls that run, read from or wait for another program;
- `fs.watch`, password hashing and key generation;
- waiting for a lock, a task, a worker or `threads.join_all()`;
- C functions loaded with `ffi` and marked `release_gil`.

These hold the lock until they finish: SQLite queries, `fs.read` and
`fs.write`, and the `tensor` functions. Computing GlowLang code gives the
others a turn at loops and calls.

## Computing on every core

```glow
# work.glow
func count(limit):
    let n = 0
    every i from 1 to limit:
        when i % 7 == 0:
            n = n + 1
        end
    end
    give back n
end
```

```glow
# main.glow
import "parallel"
show parallel.map("work.glow", "count", [1000000, 2000000, 3000000])     # [142857, 285714, 428571]
```

Workers do not share variables with the program: the items and results are
copied. The [process guide](process_guide.md#using-every-core-import-parallel)
explains `parallel.map` and `parallel.Pool`.

## A server

You do not need threads of your own for a web server:
[GlowWeb](glowweb_tutorial.md) answers each request on a thread, up to 100 at a
time.
