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

**Idle WebSockets on Windows no longer wake once a second.** A thread
waiting in `receive` looked every second whether the connection had been
closed. Each connection now has two private loopback sockets that wake its
waiters at once when it closes. Linux and macOS already worked this way
and are unchanged.

## Not measured

The energy an idle WebSocket saves on Windows, and the speed of buffers
against lists.
