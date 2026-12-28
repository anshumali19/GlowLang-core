# GlowLang 1.17.5

This version makes everyday work on texts, lists, dicts, sets and function values faster, adds
libraries for XML, exact decimals, statistics, MessagePack and sign-in codes, adds verified TLS to
`tcp`, and fixes wrong results in compiled functions with
default arguments. Three calls that used to accept a mistake now raise an error; see "Changed".

## New

The five libraries are loaded by name: `import "xml"`.

- **`xml`** reads and writes XML. It loads nothing from outside and refuses entities a document
  declares itself, so it can read files from strangers.
- **`decimal`** calculates without rounding, for money: `decimal.of("0.1").plus("0.2")` is `0.3`.
  `share` splits an amount into parts that add up to it.
- **`stats`** has mean, median, mode, quantiles, spread, correlation and a line fit.
- **`msgpack`** reads and writes MessagePack, a compact format for data between programs. It checks
  every declared length before it builds anything.
- **`one_time`** makes and checks the six-digit codes of authenticator apps (RFC 6238 and RFC 4226).
- **`tcp.tls(host, port)`** opens a verified TLS connection, and `conn.start_tls()` upgrades one that
  is open. The certificate and the host name are always checked.
- `crypto.hmac` takes `uint8` buffers as key and data.
- `text.find(x, start)` and `starts_with(x, start)` begin at a position. Lists have `count(x)`.
- **Names from Python** work next to ours where they mean the same: `startswith`, `endswith`,
  `lstrip`, `rstrip`, `ljust`, `rjust`, `removeprefix`, `removesuffix`, `isspace`, `issubset`,
  `issuperset`, `isdisjoint`.

## Fixed

- **A function with a default argument that calls itself without it** gave wrong results once it was
  compiled. 1.17.4 has this bug.
- **`re` functions ignored everything after a zero byte**, so `re.fullmatch` could accept a text that
  does not match.
- `lines()` removed all blanks at the end of a line that ends with `\r\n`, not only the line end.
- `sum`, `abs`, `round`, `floor` and `ceil` keep whole numbers of any size exact.
- `is_subset`, `is_superset` and `is_disjoint` take a list, as the reference says.

## Faster

Time per operation on Linux x86-64 (WSL, GCC build), 1.17.4 and this version:

| | 1.17.4 | 1.17.5 | 1.17.5 / 1.17.4 |
|---|---:|---:|---:|
| Count one letter in 1,000 characters | 13 µs | 4.9 µs | 0.39 |
| Count the letters a to z in 1,000 characters | 18 µs | 6.8 µs | 0.38 |
| `x in [1, 2]` | 16 ns | 0.5 ns | 0.03 |
| `x in xs`, the last of 6 numbers | 23 ns | 7.1 ns | 0.31 |
| f-string of 5 pieces | 66 ns | 31 ns | 0.46 |
| Add 5 texts | 63 ns | 28 ns | 0.44 |
| `str(19.99)` | 80 ns | 21 ns | 0.27 |
| Call a function value | 12 ns | 4.7 ns | 0.39 |
| Call that leaves out a default | 16 ns | 5.2 ns | 0.32 |
| `super.method()` | 38 ns | 6.7 ns | 0.18 |
| New object with 2 fields | 33 ns | 25 ns | 0.77 |
| `d[i % 1000]` | 24 ns | 20 ns | 0.81 |
| `d.get("k", 0)` | 17 ns | 8.4 ns | 0.50 |
| `d.copy()`, 4 keys | 57 ns | 15 ns | 0.27 |
| `list + list`, 100 numbers each | 439 ns | 149 ns | 0.34 |
| `x in set` | 22 ns | 10 ns | 0.47 |
| `sorted` of 1,000 texts | 70 µs | 26 µs | 0.37 |
| `text[::-1]`, 100 characters | 385 ns | 60 ns | 0.16 |
| `re.replace` of a letter in 2,250 characters | 11 µs | 2.9 µs | 0.27 |
| Loop over a generator of 1,000 items | 30 µs | 23 µs | 0.76 |

Each row is the best of five runs of a small loop that does only this. The seven programs in the README
hardly change: they take 0.96 to 1.00 times as long as with 1.17.4.

## Changed

- `text.find` with a start that is not a whole number, a pattern with a zero byte in `re`, and extra
  arguments for `starts_with` and `ends_with` are errors. Before, they were ignored.

## Testing

All 474 test programs pass in six ways on Linux x86-64: compiled, interpreted, with frequent garbage
collection, with AddressSanitizer, with collector checks, and with ThreadSanitizer. More than 30,000
random programs gave the same result compiled and interpreted, and 25 minutes of fuzzing the compiler
found no crash. CI builds and tests this version on Linux, macOS and Windows. The Microsoft Store build
has not been timed yet, and there is no new energy measurement.
