# GlowLang 1.16.5

## Security

**`glowlang run --allow`.** `glowlang run --allow read:data/ --allow
net:api.example.com app.glow` runs a whole program with the limits a `with`
list gives a module. On Linux 5.13 or later the kernel also holds the
process to them through Landlock, which covers C code loaded with `ffi` and
the programs it starts. On macOS and Windows, GlowLang checks the limits
itself and prints a note to stderr that the system does not enforce them.
See [module permissions](module_permissions.md#the-whole-program-glowlang-run---allow).

**A connect that fails at once is a failure.** `http.request`,
`tcp.connect`, Postgres and Redis treated a connection the system
refused at once (no route, or blocked) as one that was open.

**Fuzzing the file formats.** `make fuzz-formats` feeds changed TOML, YAML,
CSV and INI files to their readers. It found six bugs, fixed here:

* TOML: a file ending in `[`, `[[` or `{` crashed the reader, and a word
  with a `:` such as `07:3` was read as a time.
* YAML: `._`, `0x_` and `0o_` crashed the reader instead of staying text.
* CSV: a row with one empty cell was lost when written and read back, and
  a `\r\n` inside quotes came back as `\n`.
* INI: `[]` was taken as a section name.

CI runs this fuzzer for 2 minutes on every change.

## GlowWeb: one loop for every connection

A connection used to hold a thread from the moment it was accepted until it
closed, and at most 100 were open. 100 clients that connected and sent
nothing, or sat idle between keep-alive requests, kept every new client
waiting for up to 10 seconds. Now one loop waits on every open connection,
and a request is answered in a thread only once it has begun to arrive. In
a test with 150 clients that sent nothing, the next client was answered in
1.3 ms instead of 9.8 seconds. Requests per second, with a new connection
for each, measured the same as before within the noise.

* `max_connections` counts idle connections too, and defaults to 500.
* `shutdown()` stops the server: it answers what is open, then closes its
  port, so a client that connects after that is refused.
* New `http.wait(sockets, ms)` waits until one of several sockets can be
  read, and `http.pair()` gives two connected sockets. See
  [the language reference](language_reference.md).

## Faster

**Parallel workers fault in less memory.** The collector kept at most 64
freed blocks for reuse, so with four workers the rest went back to the
system and were faulted in again on every round. It now keeps up to the
heaps' recent peak, which halves each second. 150 rounds of four workers
building 20,000 dicts took 45,000 to 50,000 page faults instead of about
404,000, and 0.63 to 0.70 seconds instead of 0.86 to 0.95. Freed memory is
held until idle workers end, about 10 seconds after the last task.

## Benchmarks

`benchmarks/run-benchmarks.ps1` also reports the energy each run takes,
read from the CPU's RAPL counter on Windows. The first results are in
[RESULTS-energy-windows.md](../benchmarks/RESULTS-energy-windows.md).

## Behaviour changes

* CSV keeps a `\r\n` inside quotes as written.
* INI raises an error for `[]`.
* GlowWeb's `max_connections` defaults to 500, and counts idle
  connections. After the server stops, new clients are refused instead of
  waiting.
