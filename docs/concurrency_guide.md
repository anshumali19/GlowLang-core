# Concurrency Guide

## Overview

`spawn` runs a function on an operating system thread. A global interpreter lock (GIL) lets one thread
run GlowLang code at a time. The [async guide](async_guide.md) covers tasks, channels and work on
several cores.

## Spawning Threads

```
func worker(name):
    show "Worker " + name + " started"
    # ... do work ...
    show "Worker " + name + " done"
end

spawn worker("A")
spawn worker("B")
```

### Important: GIL Semantics
- Only one thread runs GlowLang code at a time
- A thread releases the GIL while it waits: sleeping, network and TLS calls, child processes, reading
  input (not during SQLite calls)
- A running thread hands the GIL to a waiting one at loop back-edges and function calls, once that
  thread has waited 1 ms (the switch interval); a thread whose blocking call returns takes the GIL at
  once if it is free
- A thread whose spawned function has returned waits up to 10 seconds for the next `spawn`, which
  reuses it, so spawning per request or connection is cheap (a few microseconds instead of about 0.5 ms)
- Threads help a program that waits, not one that computes; use [`parallel.map`](process_guide.md#using-every-core-import-parallel) to compute on every core

### Waiting for threads
```
spawn worker("A")
spawn worker("B")
threads.join_all()          # returns when every spawned thread has finished
show threads.active()       # number of spawned threads still running (0 here)
```
The program also waits for its spawned threads before exiting.

## Thread Communication

### Shared Mutable State (via Lists)
```
let shared = [0]  # Use a list as a mutable shared cell

func producer():
    let i = 0
    while i < 10:
        shared[0] = shared[0] + 1
        os.sleep(100)
        i = i + 1
    end
end

spawn producer()
os.sleep(1500)
show "Counter: " + shared[0]
```

### Locks (`lib/sync.glow`)
Threads can switch at a function call or a loop, so a read and a later
write of the same value can interleave with another thread's and lose an
update. A `Mutex` keeps other threads out for the length of a `with` block:
```
use "lib/sync.glow"
let m = Mutex()
let counter = [0]

func add(n):
    let i = 0
    while i < n:
        with m:
            counter[0] = counter[0] + 1
        end
        i = i + 1
    end
end

spawn add(1000)
spawn add(1000)
threads.join_all()
show counter[0]               # 2000
```
`lib/sync.glow` also has `AtomicCounter`, `WaitGroup` (wait for a number of
`done()` calls), `Barrier` (wait until n threads arrive) and `Channel` (a
queue whose `receive()` waits for a message). They are built on the lock
that `threads.lock()` makes, with its `acquire`, `release`, `wait` and
`notify` methods (see the language reference), and a thread waiting on any
of them lets the others run.

### Message Passing (via Shared List)
```
let messages = []

func sender():
    append(messages, "hello")
    append(messages, "world")
end

func receiver():
    os.sleep(200)
    for each msg in messages:
        show "Received: " + msg
    end
end

spawn sender()
spawn receiver()
os.sleep(500)
```

## Reactive Programming

### The `whenever` Pattern
```
let sensor_value = 0

whenever sensor_value > 100:
    show "ALERT: Sensor value exceeded 100!"
end
```

`whenever` starts a background monitor thread that checks the condition at most
once a millisecond and runs the body each time the condition changes from false
to true. The monitor is a daemon thread: it does not keep the program alive.

When the condition uses only variables, their fields, `len()`, comparisons and
arithmetic, the monitor sleeps while no other thread runs, because nothing can
have changed: a waiting program uses no CPU for it. A condition that calls a
function or reads `x[i]` is checked every millisecond, whether anything runs or
not. For those, a longer interval saves power. Write the loop yourself:

```
func monitor(data, threshold):
    while true:
        when data[0] > threshold:
            show "Threshold exceeded: " + data[0]
            return
        end
        os.sleep(100)
    end
end

let data = [0]
spawn monitor(data, 50)
```

## Timer Patterns

```
func delayed_action(delay_ms, action_name):
    os.sleep(delay_ms)
    show "Executing: " + action_name
end

spawn delayed_action(2000, "send_report")
spawn delayed_action(5000, "cleanup")
```

## Best Practices

1. **Pass messages** through a `Channel` instead of changing shared variables from several threads
2. **Wait with `WaitGroup`, `Channel` or a lock's `wait()`**, not a loop around `os.sleep()`:
   a waiting thread is woken at once instead of on its next poll
3. **Hold a lock only while you use the shared data**, not while you wait for something else
4. **Stop threads with a shared flag** that they check; a thread cannot be ended from outside
5. **Give waits a time limit** when the other side may never answer

## Known Limitations

- No per-thread join handle (`threads.join_all()` waits for all of them)
- No thread cancellation (threads must check for stop flags)
- Spawned threads take turns on one core (the GIL); `parallel.map` runs on every core
- Thread-local storage not available
