# GlowLang 1.17.8

This version fixes what deliberately harsh testing found: security problems in the web server
and in libraries, crashes, and wrong results with unusual input. Dicts in loops and big numbers are
faster. If you serve a folder with GlowWeb on Windows, please update.

## Security

- **GlowWeb on Windows could send hidden files.** The static folder refused `/.env`, but Windows keeps a
  short second name for many files, and that name was not refused. 1.17.7 has this fault.
- **An error in a middleware left its connection open for good.** Enough such requests used up the files
  the server may open. The visitor now gets 500.
- **Unfinished requests could block the server.** Each had its own thread. They are now collected without
  one, and use a limited amount of memory.
- **A text that is not valid UTF-8 could crash the program** or be read wrongly in a compiled loop.
- **Markdown:** a `javascript:` link with a hidden character before it got through. Texts with very many
  `[` or `<` no longer take a time that grows with the square of their length.
- **The ORM** did not report a column that does not exist, because SQLite takes an unknown name in double
  quotes for a text. A query could then match every row. It is now an error.
- `jwt.decode` refuses tokens with a `crit` header, as RFC 7515 says.
- `http.request` refuses control characters in the method and the address.
- GlowWeb sends one well-formed answer whatever a handler puts into it: a status with a line break gives
  500, `Content-Length` is always counted, and `set_cookie` refuses `;` in its options.

## New

- `s.is_utf8()` tells whether a text is valid UTF-8.
- Every word is a name after a dot, such as `d.from` and `d.end`.
- `\x20` and `\u00e9` work in regular expressions.
- Whole-number powers are exact up to at least 2.5 million digits.

## Fixed

- Programs with more than 256 `stop`, `skip` or `return` in one block, with 65 nested loops or with a list
  of 50,000 items ended the compiler or crashed it. They work now. Code nested too deeply is a syntax error
  that names the line.
- Dividing whole numbers over 2^53 could give a wrong last digit.
- Numbers of more than 4,095 digits in a program lost the rest of their digits.
- `input()` and `show` stopped at a zero byte, and `chr(0)` gave an empty text.
- Output that could not be written, to a full disk for example, was lost without an error. So was the text
  of `fs.append`.
- `http.request` took a response that ended too early for a whole one.
- `sorted` crashed without memory for its copy. The error can now be caught.
- `fs.read` of a slow file stopped all threads.
- `d.break` used the key `stop`, and `d.print` the key `show`.
- GlowWeb serves files with spaces and accents in their names, and answers 404 for a file it may not read.
  A body that is not JSON gives 400, not 500.
- GlowGuard threw an error for a list where an object is expected.

## Changed

Some mistakes that used to pass are errors now. A program that relied on them has to be corrected:

- a regular expression with an unknown escape, such as `\q`;
- TOML with numbers, dates or tables that TOML 1.0 does not allow, and XML or TOML that is not UTF-8;
- `0 ** -1`, which gave `inf`, is "Division by zero";
- an ORM query with an unknown column;
- calling a method defined as `action show()` by the name `print`, and the same for `stop` and `break`,
  `skip` and `continue`.

`app.use_before` does not run for WebSocket routes. That is not new, but the
[WebSocket guide](websocket.md) did not say so: check logins in the handler.

## Faster

Time on Linux x86-64 (WSL, GCC build), 1.17.7 and this version:

| Operation | 1.17.7 | 1.17.8 |
|---|---:|---:|
| `d[i % 1000]`, 1,000 entries | 22.4 ns | 4.9 ns |
| `d[k] = d[k] + 1`, whole-number keys | 35.0 ns | 9.5 ns |
| `key in d`, text keys | 10.7 ns | 4.9 ns |
| `d["a"]` in a loop | 4.1 ns | 1.6 ns |
| Product of two numbers of 18,593 and 17,704 digits | 396 µs | 248 µs |
| That product divided by the second number | 1,809 µs | 314 µs |
| `str(n)`, 59,641 digits | 18.2 ms | 2.6 ms |
| `int(text)`, 59,641 digits | 8.7 ms | 1.3 ms |
| Markdown of 16,000 `[` | 152 ms | 2.9 ms |
| Markdown of 40,000 times `<a ` | 230 ms | 29 ms |
| `textwrap.wrap` of one word of 100,000 characters | 29 ms | 0.2 ms |
| A program with 20,000 functions, whole run | 3.4 s | 0.09 s |
| A program with a text of 3 MB, whole run | 2.7 s | 0.02 s |

The best of 21 timings of each version; the last two are the best of 3. The seven
programs in the README take the same time as in 1.17.7, within the variation between runs. Windows was not
timed.

## Testing

All 531 tests pass with the JIT, in the interpreter, under GC stress, with AddressSanitizer, with GC
verification and with ThreadSanitizer. On ARM64 Linux they pass in the first five of these. 17,522 random
programs on x86-64 and 18,326 on ARM64 gave the same result compiled and interpreted.

Energy use was not measured for this version.
