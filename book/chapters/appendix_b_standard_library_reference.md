# Appendix B: CLI, Built-in Functions, Type Methods, and Standard Library Reference

This is a selection of commands and APIs. See the [language reference](../../docs/language_reference.md) for the full built-in reference.

---

## B.1 Command-Line Tools (`glowlang` and `gdu`)

### `glowlang` CLI

| Command | Summary |
|---|---|
| `glowlang` / `glowlang repl` | Interactive REPL (`~/.glowlang_history` on Unix TTYs; two blank lines cancel unfinished block) |
| `glowlang [run] <file.glow> [args...]` | Compile, optimize, and run `<file.glow>` (`os.args = [args...]`) |
| `glowlang check <file.glow>` | Parse, compile, and optimize without running (`Syntax Check: OK` or exit `1`) |
| `glowlang fmt [--check] [- \| paths...]` | Format `.glow` files to 4-space style (`-` formats stdin -> stdout) |
| `glowlang test [paths...]` | Run `test_*.glow` and `*_test.glow` in isolated child processes (`func test_*():`) |
| `glowlang watch <file.glow> [args...]` | Auto-restart `<file.glow>` when sibling `.glow` files change |
| `glowlang run --allow ENTRY <file.glow>` | Limit permissions. Repeat `--allow` for each entry. |
| `glowlang profile --energy <file.glow>` | Request energy measurements on supported hardware |
| `glowlang build --c <file.glow> -o out` | Compile eligible typed functions to C and package the program. Other functions keep their GlowLang bodies. |
| `glowlang profile <file.glow> [args...]` | Deterministic line-count and monotonic per-function time profiler |
| `glowlang debug <file.glow> [args...]` | Interactive `(glowdb)` step/breakpoint/register debugger |
| `glowlang trace <file.glow> [args...]` | Print every executed instruction and register stack frame |
| `glowlang --dump-bc <file.glow>` | Print optimized bytecode for all functions and `Main`, then execute |
| `glowlang package <src.glow> [-o out] [--target <t>]` | Bundle script + imports onto runtime (`linux-x64`, `macos-arm64`, `macos-x64`, `windows-x64`) |
| `glowlang new <name> [--cli]` | Scaffold a web/SQLite app or `--cli` project |
| `glowlang --lsp` | Start JSON-RPC 2.0 Language Server over stdin/stdout |
| `glowlang --version` / `--help` | Print version (`GlowLang 1.17.5`) or CLI help |

### `gdu` Package Manager

`gdu init` · `gdu add <pkg>[@ver]` · `gdu install` (`gdu i`) · `gdu remove <pkg>` (`gdu rm`) · `gdu resolve` (`gdu lock`) · `gdu verify` · `gdu list` (`gdu ls`) · `gdu outdated` · `gdu info <pkg>` · `gdu search <query>` · `gdu cache` · `gdu publish`.

---

## B.2 Global Built-in Functions

| Signature | Return & Behavior |
|---|---|
| `len(x)` | Code points (`string`), elements (`list`, `set`, `tensor`), entries (`dict`), `0` otherwise |
| `type(x)` | `"int"`, `"float"`, `"bool"`, `"string"`, `"list"`, `"dict"`, `"set"`, `"none"`, `"class"`, `"instance"`, `"function"`, `"method"`, `"native_func"`, `"tensor"`, `"trait"`, `"generator"` |
| `class_name(x)` | Blueprint name for instances/classes; `type(x)` otherwise |
| `is_a(x, cls_or_name)` | `true` if `x` is an instance of `cls` (or ancestor via `extends`), or `type(x) == name` |
| `int(x = 0, base = 10)` | Truncates floats toward 0; parses strings in base `2..36` (promotes to `BigInt` in base 10) |
| `float(x = 0.0)` | Converts number, `bool`, or numeric `string` to `float` |
| `str(x = "")` / `string(x = "")` | Converts any value to text (calls `.to_string()` on instances) |
| `bool(x = false)` | Boolean conversion (`bool(non_empty_dict)` is `true`; see Appendix A.4) |
| `chr(codepoint)` / `ord(ch)` | Unicode code point (`1..0x10FFFF`) <-> 1-character `string` |
| `format(val, spec = "")` | Formats `val` using f-string specifier syntax |
| `range(stop)` / `range(start, stop, step = 1)` | Materializes `list` of integers `[start, stop)` |
| `enumerate(xs, start = 0)` | `[[start + i, item], ...]` for `list` or `string` |
| `zip(list1, list2, ...)` | Pairs elements across lists up to shortest list |
| `pairs(coll)` | `[[i, v], ...]` on `list`/`string`; `[[k, v], ...]` on `dict` |
| `next(gen, default = <omitted>)` | Advances `generator`; throws when exhausted unless `default` supplied |
| `sorted(xs, key = none, descending = false)` | Returns new sorted `list` from `list` or `set` |
| `reversed(list)` | Returns new reversed `list` *(for strings, use `s[::-1]`)* |
| `sum(xs)` | Sum of numbers in `list` or `set` (`0` when empty) |
| `min(...)` / `max(...)` | Minimum / maximum of `(a, b, ...)`, `(coll)`, or `(coll, key_fn)` |
| `abs(x)`, `floor(x)`, `ceil(x)` | Magnitude, floor, ceiling |
| `round(x, digits = none)` | Rounds halves away from zero (`digits < 0` rounds tens/hundreds) |
| `random()`, `random_int(lo, hi)`, `random_seed(n)` | xoshiro256\*\* PRNG (`[0.0, 1.0)` and inclusive `[lo, hi]`) |
| `dict(...)`, `set(items = none)` | Constructs `dict` or `set` |
| `text_builder()`, `append(b, s)`, `build(b)` | Mutating string builder (also `append(list, item)`) |
| `input(prompt = "")` / `ask(prompt = "")` | Reads one line from `stdin` (releases GIL) |
| `assert(cond, message = none)` | Throws if `cond` is falsy |

---

## B.3 Built-in Type Methods

### `string` Methods
`s.len()` · `s.backwards()` · `s.numbered(start = 0)` · `s.code()` · `s.byte_len()` · `s.bytes()` · `s.upper()` · `s.lower()` · `s.capitalize()` · `s.title()` · `s.trim(chars = none)` (`s.strip`) · `s.trim_start(chars = none)` · `s.trim_end(chars = none)` · `s.starts_with(pre)` · `s.ends_with(suf)` · `s.remove_prefix(pre)` · `s.remove_suffix(suf)` · `s.contains(sub)` · `s.find(sub)` · `s.find_last(sub)` · `s.cut_at(sep)` · `s.count(sub)` · `s.replace(old, new)` · `s.split(sep = none)` · `s.lines()` · `sep.join(list)` · `s.slice(start, end = none)` · `s.pad_start(w, fill = " ")` · `s.pad_end(w, fill = " ")` · `s.is_number()` · `s.is_digit()` · `s.is_alpha()` · `s.is_alnum()` · `s.is_space()`.

### `list` Methods
`xs.push(v)` (`append`, `add`) · `xs.pop()` *(returns `none` if empty)* · `xs.insert(i, v)` · `xs.remove(v)` -> `bool` · `xs.extend(other)` · `xs.clear()` · `xs.copy()` · `xs.len()` · `xs.is_empty()` · `xs.first()` · `xs.last()` · `xs.index(v)` · `xs.contains(v)` · `xs.join(sep = "")` · `xs.sort(key = none, descending = false)` · `xs.reverse()` · `xs.in_order(key = none, descending = false)` · `xs.backwards()` · `xs.numbered(start = 0)` · `xs.pair_up(other, ...)` · `xs.map(fn)` · `xs.filter(fn)` · `xs.each(fn)` · `xs.reduce(fn, start = <omitted>)`.

### `dict` Methods
`d.get(k, default = none)` · `d.get_or_add(k, default = none)` · `d.has(k)` · `d.keys()` · `d.values()` · `d.items()` · `d.remove(k)` · `d.merge(other)` · `d.copy()` · `d.len()` · `d.is_empty()`.

### `set` Methods
`s.add(x, ...)` · `s.remove(x)` *(throws if missing)* · `s.discard(x)` *(no-op if missing)* · `s.has(x)` (`contains`) · `s.union(other)` · `s.intersection(other)` · `s.difference(other)` · `s.symmetric_difference(other)` · `s.is_subset(other_set)` · `s.is_superset(other_set)` · `s.is_disjoint(other_set)` · `s.copy()` · `s.clear()` · `s.to_list()` · `s.in_order(key = none, descending = false)` · `s.len()` · `s.is_empty()`.

---

## B.4 Native C Global Modules

| Module | Key Functions & Properties |
|---|---|
| **`fs`** | `read`, `write`, `append`, `exists`, `is_file`, `is_dir`, `size`, `stat`, `list`/`readdir`, `mkdir`, `mkdirs`, `remove`, `remove_all`, `copy`, `move`, `glob`, `walk`, `join`, `basename`, `dirname`, `extension`, `abspath` |
| **`os`** | `args`, `script`, `platform`, `getenv`, `env`, `setenv`, `unsetenv`, `cwd`, `chdir`, `home`, `temp_dir`, `pid`, `cpu_count`, `isatty`, `read_stdin`, `write`, `ewrite`, `eprint`, `time`, `format_time(fmt, ts)`, `sleep(ms)`, `exit`, `system`, `gc_info`, `verify_gc` |
| **`process`** | `executable`, `run(cmd, opts)`, `start(cmd, opts)`, `send`, `read_line`, `read_all`, `close_input`, `wait`, `alive`, `pid`, `kill`, `close`, `find`, `cwd` |
| **`sqlite`** | `open(path)`, `exec(db, sql, params)`, `query(db, sql, params)`, `step_query(db, sql, params)`, `last_insert_id`, `changes`, `close` |
| **`pg`** | `connect(opts)`, `query(h, sql, params)`, `script(h, sql)`, `status`, `server_version`, `close` *(use `lib/postgres.glow` for high-level API)* |
| **`http`** | `request(method, url, opts)`, `listen`, `accept`, `read`, `send`, `close`, `url_encode`, `url_decode(s, plus = false)` |
| **`json`** | `parse(text)`, `stringify(val)`, `scan_fast(text)` |
| **`crypto`** | `sha256`, `blake3`, `hmac`, `random_bytes`, `random_hex`, `random_token`, `equal`, `uuid4`, `password_hash`, `password_check`, `base64`, `unbase64`, `sha256_b64url`, `sign`, `verify`, `generate_keypair`, `jwk_to_pem`, `pem_to_jwk` |
| **`math`** | `pi`, `e`, `tau`, `inf`, `nan`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `exp`, `log`, `log2`, `log10`, `sqrt`, `pow`, `hypot`, `floor`, `ceil`, `round`, `trunc`, `abs`, `min`, `max`, `random`, `isnan`, `isinf`, `vec2_add`, `vec2_dist` |
| **`threads`** | `join_all()`, `active()` *(with `spawn expr` statement)* |
| **`ffi`** | `null`, `open(path)` -> `.function`/`.symbol`, `libc()`, `libm()`, `lib_name(stem)`, `alloc`, `free`, `load`, `store`, `string`, `from_string`, `sizeof`, `errno`, `last_error` |
| **`tensor`** | `create`, `zeros`, `ones`, `shape`, `reshape`, `get`, `set`, `add`, `sub`, `mul`, `dot`, `transpose`, `matmul`, `to_device`, `dequantize_int4` |
| **`debug`** | `dump_stack()`, `stacktrace()`, `profile_start()`, `profile_stop()`, `assert(cond, msg)` |

---

## B.5 Standard Library Modules (`lib/*.glow`)

| Import Name | Primary Exports & Purpose |
|---|---|
| `ai` | `NeuralNet`, `Layer`, `Optimizer`, `LossFunction`, `TrainingLoop` |
| `async` | `Channel`, `Task`, `TaskGroup`, `Timer`, `Periodic` |
| `bridge` | `bridge.python()`, `bridge.node()`, `ForeignRef` |
| `cli` | `ArgParser`, `ColorOutput`, `ProgressBar`, `TextTable`, `Prompt` |
| `collections` | `collections.Heap`, `collections.Deque`, `collections.count`, `collections.most_common` |
| `cron` | `cron.parse`, `cron.next`, `Schedule` (5-field + `@daily`..`@yearly`) |
| `crypto` | `hash` (`Hash` facade: `password`, `check_password`, `sha256`, `blake3`, `hmac`, `equal`, `uuid4`) |
| `csv` | `csv.parse`, `csv.parse_dicts`, `csv.stringify`, `csv.read`, `csv.read_dicts`, `csv.write` |
| `datetime` | `datetime.now`, `utcnow`, `create`, `parse`, `from_timestamp`, `DateTime` |
| `db` / `orm` | `Model` (`db.glow`); `ORM`, `Schema`, `Query`, `Migration`, `Transaction` (`orm.glow`) |
| `decimal` | `decimal.of`, `decimal.sum` (exact numbers for money) |
| `diff` | `diff.lines`, `diff.unified` (Myers linear-space diff) |
| `dotenv` | `dotenv.load`, `dotenv.parse` |
| `formatter` | `formatter.format`, `formatter.parses`, `formatter.format_checked` |
| `functools` | `@cache` memoization decorator |
| `glowframe` | `DataFrame`, `GroupBy`, `parse_csv`, `read_csv` |
| `glowgrad` | `Var`, `Dense`, `Sequential`, `SGDOptimizer`, `AdamOptimizer`, `train_network` |
| `glowguard` | `guard` (`guard.object`, `guard.str`, `guard.num`, `guard.bool`) |
| `glowlearn` | Classical ML: regression, trees, random forests, k-NN, Naive Bayes, KMeans, PCA, metrics |
| `glownum` | `gnum` (`GlowNum` linear algebra, `solve`, `inv`, `eigh`, `cholesky`), `RandomState` |
| `glowtext` | Tokenization, edit/cosine similarity, `TfidfVectorizer`, `MultinomialNB` |
| `glowtorch` | Packed-tensor autograd (`Tensor`, `Linear`, `ReLU`, `MSELoss`, `SGD`) |
| `http_client` | `HttpClient`, `URLBuilder`, `http_get`, `http_post_json` |
| `humanize` | `humanize.bytes`, `duration`, `ago`, `ordinal`, `slug` |
| `ini` | `ini.parse`, `ini.read`, `ini.stringify`, `ini.write` |
| `json_utils` | `JsonPath` (`jpath`), `json_diff`, `json_merge`, `json_pretty` |
| `jwt` | `jwt.encode`, `jwt.decode`, `jwt.header`, `jwt.unverified`, `jwt.now` |
| `log` | `log.debug`/`info`/`warn`/`error`, `log.child`, `log.set_level`, `log.set_format` |
| `lru` | `lru.Cache(max_items = 1000, ttl = none)` |
| `mail` | `mail.send`, `send_message`, `address`, `file` |
| `markdown` | `markdown.to_html(text)` |
| `msgpack` | `msgpack.encode`, `decode`, `map`, `extension`, `timestamp` |
| `middleware` | `MiddlewarePipeline`, `CORS`, `RateLimiter`, `Auth`, `Logger` |
| `oauth` | `oauth.provider`, `oauth.google_service_token`, `OAuthClient` (PKCE + JWKS) |
| `one_time` | `one_time.key`, `code`, `check`, `counter_code`, `check_counter` |
| `parallel` | `parallel.map`, `parallel.Pool` (workers on every CPU core) |
| `postgres` | `postgres.connect`, `postgres.ident`, `postgres.error_code`, `PgConnection` |
| `razorpay` / `sheets` / `sms` / `whatsapp` | Service clients (Razorpay orders/webhooks, Google Sheets, Twilio/MSG91 SMS, WhatsApp Cloud API) |
| `re` | `re.find`, `fullmatch`, `findall`, `finditer`, `replace`, `split`, `escape`, `compile`, `RegexMatch` |
| `retry` | `retry.call(fn, options)` (exponential backoff with jitter) |
| `schema` | `schema.validate`, `schema.is_valid`, `schema.check` (JSON Schema 2020-12) |
| `stats` | `stats.mean`, `median`, `mode`, `quantiles`, `variance`, `deviation`, `population_variance`, `population_deviation`, `correlation`, `linear_fit` |
| `semver` | `semver.parse`, `valid`, `compare`, `sort`, `satisfies`, `max_satisfying`, `bump` |
| `sync` | `Mutex`, `AtomicCounter`, `WaitGroup`, `Barrier`, `Channel` |
| `template` | `template.render`, `template.compile` (Mustache-style templates) |
| `testing` / `unittest` | `TestSuite`, `assert_equal`, `assert_true`, `assert_false`, `assert_throws` |
| `textwrap` | `textwrap.wrap`, `fill`, `dedent`, `indent`, `shorten` |
| `toml` | `toml.parse`, `toml.read`, `toml.stringify`, `toml.write` (TOML 1.0) |
| `url` | `url.parse`, `url.build`, `url.join`, `url.encode`, `url.decode`, `url.query`, `url.parse_query` |
| `web` | `Server`, `Router`, `Request`, `Response`, `MiddlewareChain`, `serve_static`, `WebClient` |
| `websocket` | `websocket.connect`, `websocket.accept`, `websocket.serve`, `WebSocket` |
| `xml` | `xml.parse`, `xml.read`, `xml.element`, `xml.stringify`, `xml.write`, `xml.escape` (XML 1.0, UTF-8) |
| `yaml` | `yaml.parse`, `yaml.read`, `yaml.stringify`, `yaml.write` |
