# GlowLang 1.16.4

## Security

**Signed downloads.** Each release now has `SHA256SUMS.sig`, an Ed25519
signature of its `SHA256SUMS`, and the package registry has one too.
`gdu install glowlang` unpacks the archive only when the signature and the
archive's checksum match. `gdu install <package>` installs a registry
package only when it matches the registry's signed `SHA256SUMS`. A package
already pinned in `Glow.lock` is still checked against `Glow.lock`.
[SECURITY.md](../SECURITY.md#how-releases-are-signed) has the public key
and shows how to check a download by hand.

**`http.request` and chunked replies.** A server could crash a program
that called `http.request` on it by sending a chunk size near 2^64. Chunk
sizes are now read as hex with an overflow check, and are checked against
the bytes that are left.

**Redis client.** `redis.set` with a value over about 1 KB wrote past a
buffer on the stack, and `redis.get` trusted the length the server sent.
The client is rewritten on `tcp.connect` (below): commands of any size,
replies read whole and checked, and a time limit on every reply.

**Slow and oversized web clients.** `http.read(client, seconds, max_body)`
limits how long the headers may take and how large a body may be. GlowWeb's
`Server` has `timeout` (10 seconds), `max_body` (10 MB) and
`max_connections` (100). A body that is too large gets 413, and headers that
are too large get 431.

**Hardened builds.** Release builds ask for stack canaries,
`_FORTIFY_SOURCE`, a position-independent executable with full RELRO on
Linux, and Control Flow Guard on Windows, whatever the compiler does by
default.

**Fuzzing.** New fuzzers feed `http.read`, `http.request`, WebSocket
handshakes and frames, `crypto.unbase64` and `crypto.verify`. CI runs the
network fuzzer on every change.

## New: `tcp.connect`

`tcp.connect(host, port, seconds)` opens a plain TCP connection, with
`send`, `recv` and `close`. See
[the language reference](language_reference.md).

## Fixed

**`fs.read` and `fs.write` keep a file's bytes exactly.** They stopped at
the first zero byte, so GlowWeb served images and archives cut short. On
Windows they also changed line ends. They now read and write every byte
unchanged, on every system, like `fs.append` and `fs.copy`.

**`gdu install glowlang` adds GlowLang to PATH once.** On Windows it used
`setx`, which copied the system PATH into the user PATH and cut values over
1024 characters. It now changes only the user PATH, with no length limit.
On every system, running it again no longer adds the folder a second time.

## Faster

`json.parse` reads whole numbers in one pass: 2.4 million of them took
28.3 ms instead of 58.6 ms. The collector finds free space from marks it
already sets, instead of reading every live object. In one test, 16 rounds
of 20,000 dicts on one core took 140 ms, down from 181 ms in 1.16.3.

## Behaviour changes

* `fs.read` on Windows returns `\r\n` line ends as they are in the file.
  `lines()` drops the `\r`. `fs.write` writes `\n` as `\n`.
* `redis.connect` raises an error when there is no server, instead of
  returning `none`. `redis.set` and `redis.get` raise an error when the
  connection fails or the server answers with an error. `redis.get` still
  returns `none` for a key that is not set.
* `http.read` returns `none` for a request that was cut short. It used to
  return the part that had arrived.
