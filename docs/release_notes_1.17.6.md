# GlowLang 1.17.6

This version writes Excel workbooks and sends mail, packs and unpacks gzip, and makes common loops and
dict lookups faster. It refuses several mistakes that used to pass without a word; see "Changed".

## New

- **`excel.write(path, rows, sheet)`** writes a list of rows or records to an XLSX workbook. It needs no
  Excel and no import. By Anamika Mukherjee.
- **`mail`** sends text, HTML and attachments over SMTP. `mail.send` checks the server's certificate and
  lists every refused recipient. Load it with `use "mail"`.
- **`gzip.pack` and `gzip.unpack`**, also called `compress` and `decompress`. Unpacking stops at 64 MiB
  unless you give it another limit.
- **Raw bytes over the network:** `conn.send` and the body of `http.request` take a `uint8` buffer, and
  so does `crypto.base64`.
- **`glowlang check` warns about `use` of a module that does not exist.** By Peter Z (Nitjsefnie).

## Fixed

- An error for a missing file in `use` names the right line. By Peter Z (Nitjsefnie).
- On Windows, a C function called from compiled code could overwrite a value that was still needed.
- Error messages of a packaged program show its own source lines, not those of a file with the same
  name in the working folder.
- `fs.remove_all` can no longer be led outside its folder by a link that is swapped in while it runs.
- The REPL's history file can be read only by its owner.
- `gdu` checks the whole host and port of an address, and follows redirects only to HTTPS.
- Completion in an editor no longer fails when the documentation contains a quote.
- An HTTP request body over 2 GB is sent in pieces, because its size did not fit in one call. This was
  not tried with a real body of that size.
- When there is no memory left for a growing text or list of names, the program stops with "Fatal: out
  of memory". In many built-ins it wrote to a bad address before.
- GlowLang builds with Microsoft's compiler again.

## Faster

Time per operation on Linux x86-64 (WSL, GCC build), 1.17.5 and this version:

| Operation | 1.17.5 | 1.17.6 |
|---|---:|---:|
| `for each i, x in range(n)`, one round | 10.3 ns | 1.4 ns |
| `for each i, x in gen()` with a generator, one round | 26.7 ns | 25.2 ns |
| Read `d["name"]` | 7.6 ns | 3.4 ns |
| `d["name"] += 1` | 16.0 ns | 10.5 ns |
| `d.name = x` on a dict | 10.8 ns | 5.8 ns |
| Read fields from a list of records, one record | 23.2 ns | 14.1 ns |
| `len(s)` of a text | 10.2 ns | 4.4 ns |
| `len(d)` of a dict | 8.2 ns | 4.9 ns |
| `len(s)` of a set | 8.5 ns | 4.3 ns |
| `s += "x"`, growing a text | 25.9 ns | 20.9 ns |

These are the best of 60 timings of each version. The seven programs in the README take the same time as
in 1.17.5, within about 2%. Windows was not timed.

## Changed

These raise an error now. Before, they were accepted:

- Slicing a dict, a number or `none`, which gave `none`. By Flávio Martil.
- A zero byte in a path, a name, a command or SQL text, where the rest was ignored. File contents,
  process output and bound SQL values may still hold zero bytes.
- A zero byte in a PostgreSQL connection option, also written as `%00` in the URL.
- A PostgreSQL server without TLS that asks for the password as plain text. A server on the same
  computer is still allowed, and so is `sslmode=disable`.

## Testing

All 493 tests pass with the JIT, in the interpreter, under GC stress, with AddressSanitizer, with GC
verification and with ThreadSanitizer. 20,425 random programs gave the same result compiled and
interpreted.

Not tried: opening a workbook from `excel.write` in Microsoft Excel (its format was checked by a script),
and saving one on a Mac, an exFAT disk or a network folder. Energy use was not measured for this version.

## Thanks

Anamika Mukherjee, Flávio Martil and Peter Z (Nitjsefnie) wrote code for this version.
