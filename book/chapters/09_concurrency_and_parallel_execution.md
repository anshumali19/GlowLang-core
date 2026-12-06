# Chapter 9: Concurrency, Synchronization, and Worker Pools

GlowLang offers two complementary concurrency models, and picking the right one depends on a single question: **is your workload waiting on I/O, or saturating CPU cores with GlowLang bytecode?**

1. **`spawn` threads (`src/vm.c` + `lib/sync.glow` / `lib/async.glow`):** Lightweight OS threads sharing memory inside one process under a 1 ms preemptive Global Interpreter Lock (GIL). Ideal for concurrent network requests, HTTP/WebSocket servers, timers, subprocess orchestration, and background tasks where blocking C operations release the GIL.
2. **`parallel` worker pools (`lib/parallel.glow`):** Workers that are threads with an interpreter, a heap and a GIL of their own; items and results are copied between them, and each worker takes the next batch when it is free. Ideal when pure-GlowLang CPU computation must run across all CPU cores simultaneously.

---

## 9.1 OS Threads with `spawn` and How the GIL Works

Prefixing any function or method call with `spawn` dispatches that call onto an OS worker thread (`OP_SPAWN` in `src/vm.c:1117-1180`).

### The 10-Second Thread Pool

Creating and destroying an OS thread plus an 8 MB VM register stack on every request would waste milliseconds. Instead, when a `spawn`ed task finishes, its thread wipes its VM stack, releases the GIL, and parks in an idle pool for up to **10 seconds (`SPAWN_IDLE_MS = 10000`)** waiting for the next `spawn`. Bursting dozens of short tasks reuses existing threads in microseconds (up to 120 concurrent active spawned threads, with excess tasks queued up to 1,024).

`threads.active()` returns the count of currently running spawned threads, and `threads.join_all()` blocks (while releasing the GIL) until all spawned tasks complete. `glow_main` also calls `threads.join_all()` automatically before exiting a normal run.

### What Releases the GIL (True Parallelism Inside One Process)

GlowLang's GIL uses a **1 ms switching quantum (`GIL_SWITCH_MS = 1`)**: when another thread is waiting for the GIL, the currently running thread yields at the next loop back-edge or function call — even inside native JIT-compiled loops (`emit_gil_poll`).

More importantly, **every slow or blocking native operation releases the GIL completely** (`glow_gil_release`, spilling C registers via `setjmp` so the garbage collector can still scan parked threads safely without stopping them!):

- **Network & Web:** `http.request`, `http.accept`, `http.read`, `http.send`, `ssl.accept`, `websocket.connect`/`accept`/`send`/`receive`, `pg.connect`/`query`/`script`
- **Processes & Streams:** `process.run`, `process.send`, `process.read_line`, `process.read_all`, `process.wait`, `os.read_stdin`, `input`, `os.system`
- **Timers:** `os.sleep(ms)`
- **Heavy Cryptography:** `crypto.password_hash`, `crypto.password_check`, `crypto.generate_keypair`
- **Native C Libraries:** Any `ffi` function bound with `{"release_gil": true}`

---

## 9.2 Synchronization Primitives (`lib/sync.glow`)

Because threads switch at 1 ms boundaries and across every GIL-releasing call, read-modify-write sequences on shared GlowLang variables must be coordinated with `lib/sync.glow`:

- **`Mutex()`:** Mutual-exclusion lock supporting `.lock()`, `.unlock()`, `.try_lock()`, and `with mutex:` blocks!
- **`AtomicCounter(initial = 0)`:** Thread-safe counter with `.increment()`, `.decrement()`, `.add(n)`, `.get()`, and `.set(v)`.
- **`WaitGroup()`:** Tracks a dynamic group of tasks via `.add(n)`, `.done()`, and `.wait()` (for waiting on a specific subset of threads rather than global `threads.join_all()`).
- **`Barrier(n)`:** Blocks `n` participating threads at `.arrive()` / `.wait()` until all `n` reach the phase boundary.
- **`Channel()`:** Thread-safe FIFO message queue with `.send(val)`, `.receive()`, `.try_receive()`, `.close()`, and `.size()`.

All five are built on the `lock` type that `threads.lock()` makes: `.acquire(ms)`, `.release()`, `.wait(ms)`, `.notify()`, `.notify_all()`, `.locked()` and `with lock:`. A thread waiting on a lock, a `WaitGroup`, a `Barrier` or a `Channel` lets the other threads run and is woken as soon as it can go on.

```glow
use "lib/sync.glow"

let wg = WaitGroup()
let results_ch = Channel()
let counter = AtomicCounter(0)

func fetch_shard(shard_id):
    try:
        os.sleep(5)   # Releases GIL while waiting
        let seq = counter.increment()
        results_ch.send([shard_id, seq])
    finally:
        wg.done()
    end
end

wg.add(4)
every s from 1 to 4:
    spawn fetch_shard(s)
end

wg.wait()
show "Atomic total:", counter.get(), "Queued messages:", results_ch.size()

let seen_shards = []
while results_ch.size() > 0:
    let msg = results_ch.receive()
    seen_shards.push(msg[0])
end
show "Shards completed:", sorted(seen_shards)
```

---

## 9.3 Structured Task Groups and Timers (`lib/async.glow`)

When you want higher-level task lifecycle tracking — collecting return values or errors across named concurrent jobs — `lib/async.glow` provides `Task`, `TaskGroup`, `Timer`, and `Periodic`:

```glow
use "lib/async.glow"

let group = TaskGroup("health-checks")
group.create("db", lambda():
    os.sleep(5)
    return "db:ok"
end)
group.create("cache", lambda():
    os.sleep(5)
    return "cache:ok"
end)

group.start_all()
group.wait_all()

let res = group.results()
show len(res), sorted(res)
```

---

## 9.4 Edge-Triggered Reactive Watchers (`whenever`)

GlowLang includes a specialized reactive statement, `whenever condition: ... end`. It spawns a background daemon thread that polls `condition` every `1.0` ms (`os.sleep(1.0)`) and executes the body **on each `false -> true` rising edge** — meaning it fires once when `condition` becomes true, stays quiet while `condition` remains true, and re-arms once `condition` returns to false:

```glow
let queue_depth = 0
let alerts = []

whenever queue_depth >= 100:
    alerts.push(f"spike:{queue_depth}")
end

os.sleep(10)
queue_depth = 120    # Rising edge #1 (0 -> 120)
os.sleep(15)
queue_depth = 20     # Re-arms (drops below 100)
os.sleep(15)
queue_depth = 150    # Rising edge #2 (20 -> 150)
os.sleep(15)

show "Spike alerts:", alerts
```

*(Because `whenever` runs as a daemon watcher for the lifetime of the script, prefer explicit `Channel`s or `Condition` loops in long-lived servers where watchers must be torn down dynamically.)*

---

## 9.5 Multi-Core CPU Parallelism (`lib/parallel.glow`)

Because pure-GlowLang arithmetic and object manipulation execute under the GIL within a single process, spawning four threads to factor large numbers in pure GlowLang will time-slice on a single core.

To saturate **all CPU cores** on pure-GlowLang CPU work, use `lib/parallel.glow`:

- `parallel.map(module_path, func_name, items, workers = 0)` — runs `func_name(item)` in `workers` workers (`0` defaults to `os.cpu_count()`), each of which loads the module once; items and results are copied between the interpreters (`none`, booleans, numbers, strings, lists and dicts), and the results come back in input order. When it returns, the workers wait with the module loaded for the next call on the same module.
- `parallel.Pool(module_path, func_name, workers = 0)` — holds on to its workers across many `.map(items)` calls until `.close()` gives them back.

```glow
import "parallel"

let tmp_dir = fs.join(os.temp_dir(), f"glow_par_{os.pid()}")
fs.mkdirs(tmp_dir)
let mod_path = fs.join(tmp_dir, "prime_worker.glow")

fs.write(mod_path, """
func count_primes_below(limit):
    let count = 0
    every n from 2 to limit:
        let d = 2
        let ok = true
        while d * d <= n:
            when n % d == 0:
                ok = false
                stop
            end
            d += 1
        end
        when ok:
            count += 1
        end
    end
    return count
end
""")

let pool = parallel.Pool(mod_path, "count_primes_below", 2)
try:
    let counts = pool.map([100, 500, 1000, 2000])
    show "Prime counts:", counts
finally:
    pool.close()
    when fs.exists(tmp_dir):
        fs.remove_all(tmp_dir)
    end
end
```

---

## 9.6 Summary

- Use `spawn` + `lib/sync.glow` (`Mutex`, `WaitGroup`, `Channel`, `AtomicCounter`) for concurrent I/O, servers, timers, and GIL-releasing C operations (`http`, `pg`, `websocket`, `process`, `os.sleep`, `crypto.password_hash`).
- Use `parallel.map` or `parallel.Pool` (`lib/parallel.glow`) when pure-GlowLang CPU loops need to run simultaneously across multiple hardware cores.
