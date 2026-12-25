# Running GlowLang in production

Settings and habits for a server that has to stay up. How to get the program
there is in the [deployment guide](deployment_guide.md).

## SQLite

```glow
let db = sqlite.open(os.getenv("DB_PATH") ?? "app.db")
sqlite.exec(db, "PRAGMA journal_mode=WAL")       # readers do not wait for a writer
sqlite.exec(db, "PRAGMA busy_timeout=5000")      # wait up to 5 s for a lock, then fail
sqlite.exec(db, "PRAGMA foreign_keys=ON")
```

- Put changes that belong together between `BEGIN` and `COMMIT`.
- Do not copy the file of a running app: a copy made in the middle of a write is
  broken. `sqlite.exec(db, "VACUUM INTO 'backup.db'")` makes a complete one.
- SQLite is one file on one computer. When several servers share the data, use
  [PostgreSQL](postgres.md).

## Limits

GlowWeb closes slow clients and refuses oversized requests
([the limits](glowweb_tutorial.md#using-the-glowweb-library)). Make them as
small as the app allows:

```glow
import "web"
let app = Server(8080)
app.timeout = 5                       # seconds
app.max_body = 1024 * 1024            # 1 MB
app.max_connections = 200
```

Limit the process too: `MemoryMax=512M` in a systemd unit, or `mem_limit` in
Docker. A program can also be started with only the rights it needs:

```bash
glowlang run --allow listen --allow read:. --allow write:data/ app.glow
```

See [module permissions](module_permissions.md).

## More requests

Requests are answered on threads that share one interpreter lock, so one process
uses about one core for GlowLang code. When that is not enough:

- run several processes on different ports behind the proxy (with PostgreSQL, or
  SQLite in WAL mode on the same computer);
- move heavy computing into [workers](process_guide.md#using-every-core-import-parallel).

Measured requests per second are in
[benchmarks/web](../benchmarks/web/README.md).

## Watching it

- `lib/log.glow` writes one line per event with a level and fields; systemd or
  Docker collects them.
- A health check should do what the app does, for instance read one row:

  ```glow
  @app.get("/health")
  func health(req):
      sqlite.query(db, "SELECT 1")
      give back {"ok": true}
  end
  ```

- `os.gc_info()` gives the memory the garbage collector holds.
- To see where the time goes, run a copy with `glowlang profile` on your own
  computer. The profiler slows the program down, so do not leave it on in
  production.

## Systems

| System | State |
|---|---|
| Linux x64 | released, tested on every change |
| Windows x64 | released, tested on every change |
| macOS, Apple silicon | released, tested on every change |
| macOS, Intel | released; tested when a release is built |
| Linux ARM64 | build it from source on the machine; there is no download |
| WebAssembly | runs the [playground](wasm_deployment.md); no threads, files or network of the computer |
