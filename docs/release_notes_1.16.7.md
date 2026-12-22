# GlowLang 1.16.7

## New

**Typed buffers.** `buffer.zeros(count, dtype)` and
`buffer.from_list(items, dtype)` hold numbers of one type side by side in
memory: `float32`, `float16`, `int32`, `int8` or `uint8`. A list keeps 8
bytes for every item; a buffer keeps 1, 2 or 4.

```glow
let b = buffer.from_list([1, 2, 3, 4], "float32")
let half = b.slice(2, 2)
half[0] = 30
show b                      # [1, 2, 30, 4]
```

A slice is a view: it shares the memory, so a write through either is seen
by both. A value the type cannot hold raises an error and changes nothing.
A buffer too big for memory raises an error the program can catch. See
[Buffers](language_reference.md#buffers-buffer) in the language reference.

Items for `parallel.map` cannot be buffers yet; pass `b.to_list()`.

## Fixes

**Conditions on values that are not bools gave wrong answers.** In a
function called more than 10 times, `when name:` was false for any text,
list, float or even number, because compiled code looked only at the lowest
bit of the value. The interpreter was right, so the answer changed while a
program ran. `while`, `and` and `or` had the same fault. The bug is in
every version from 1.7.0 to 1.16.6 that was checked, and in 1.16.6 from
the Microsoft Store. Comparisons such as `when name != "":` were not affected.

**Dicts, sets and objects in conditions.** A dict or set that is not empty,
an object, a function, a lock and a big integer other than 0 now count as
true in `when`, `while`, `and`, `or` and `not`. They counted as false
before, even when `bool(x)` said true for a dict. A program that relied on
this will behave differently. See
[When](language_reference.md#when--eif--otherwise-natural-style).

**Idle WebSockets on Windows no longer wake once a second.** A thread
waiting in `receive` looked every second whether the connection had been
closed. Each connection now has two private loopback sockets that wake its
waiters at once when it closes. Linux and macOS already worked this way
and are unchanged.

## Not measured

The energy an idle WebSocket saves on Windows, and the speed of buffers
against lists.
