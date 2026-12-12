# GlowLang 1.16.2

## Changed: servers listen on this computer only

A server started without a host (`Server(8080)`, `http.listen(port)`,
`net.listen`, `ssl.listen`, the WebSocket server) now accepts connections
only from this computer. Before, anyone on the same network could reach
it. To let other machines in, as a server in a container or one that
others reach directly must, give a host: `Server(8080, "0.0.0.0")`
([GlowWeb tutorial](glowweb_tutorial.md)). A server behind a reverse
proxy on the same machine needs no change.

## New

- **`time()`** gives the seconds since 1970 as a float, from the same clock
  as `os.time()`, so `let start = time()` ... `time() - start` times a
  piece of code without importing anything.

## Security

- **A response header that holds a line break is not sent.** A redirect to
  a URL taken from the request could add its own headers or a second
  response. `web` and `middleware` now send a 500 error instead and print
  why.
- **A static folder does not serve hidden files.** `/.env`, `/.git/config`
  and other names starting with a dot get 404; `.well-known` is still
  served for certificate checks.
- **`os.format_time` checks its arguments.** A number as the format or a
  NaN time crashed the program, and on Windows an unknown format code
  stopped it. It now uses the format codes of `datetime`, which work the
  same on every platform and raise a clear error for a bad code. `%Z`
  prints the offset (`+05:30`), as `datetime` does.

## Fixed

- A method call site cached the method it found under the class's memory
  address. A class created where a freed class had been could get the
  freed class's method. Each class now has an id that is never reused.
- A few floats that need only 16 digits printed with 17; they now print
  as Python prints them.
- Keys from `json.parse` were kept for the life of the program; they are
  now freed once nothing uses them.

## Faster

- Long floats print about five times faster: 1 million of them through
  `json.stringify` took 588 ms and now take about 120 ms (Linux).
- `parallel` copies a list of plain numbers, `true`, `false` and `none` to a
  worker and back as one block. With a Pool on 4 cores, 24 lists of 100,000
  numbers went from 29 ms to 13 ms. Results of 64 KB or more are moved to
  the program's heap instead of rebuilt: 16 results of 20,000 dicts went
  from 195 ms to 154 ms.
- The collector fills gaps in blocks that still hold a few live objects,
  and heaps share their empty blocks, so memory stays lower.
- Unrolled loops reuse their temporary registers.
- On Windows, three system DLLs load only when first used, which shortens
  start-up.
