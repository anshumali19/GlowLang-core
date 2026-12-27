# Module permissions

A module loaded with a `with` list can reach only what the list names:

```glow
use "report.glow" with ["read:data/", "write:out/", "net:api.example.com", "env:REPORT_KEY"]
```

`report.glow`, and every module it imports, can then read files under
`data/`, write under `out/`, connect to `api.example.com` and read the
variable `REPORT_KEY`. Anything else raises an error that can be caught:

```
permission denied: report.glow may not read /home/me/.ssh/id_rsa
```

The program itself, and modules loaded without `with`, keep full access.
Nothing changes for a program that never uses `with`, and the check does
not run until the first `use ... with`.

## The list

| Entry | Allows |
|---|---|
| `read:PATH` | Reading files and folders at or under PATH: `fs.read`, `fs.mmap_buffer`, `fs.list`, `fs.exists`, `fs.stat`, `fs.glob`, `fs.walk`, ... and `os.chdir` |
| `write:PATH` | Writing, creating and removing at or under PATH: `fs.write`, `fs.append`, `fs.mkdirs`, `fs.remove`, ... `fs.copy` needs `read` for the source and `write` for the target; `fs.move` needs `write` for both |
| `net:HOST` | Connecting to HOST: `http.request`, `websocket` clients, `pg.connect`, `redis.connect`, `tcp.connect`, `tcp.tls`, `conn.start_tls`. A custom TLS CA file also needs read permission. A redirect to another host needs that host too. `net:*` allows every host |
| `env:NAME` | `os.getenv`, `os.setenv` and `os.unsetenv` for NAME. `env:*` allows all variables, and is needed for `os.env()` |
| `listen` | Accepting connections: `http.listen`, `net.listen`, `ssl.listen` |
| `run` | Starting programs and workers: `process.run`, `process.start`, `os.system`, and the workers of `lib/parallel.glow` |
| `ffi` | Loading C code with `ffi` |

A path is taken relative to the current folder when the `use` line runs,
and turned into an absolute path. A target is compared the same way after
`..` and, on Linux and macOS, symlinks are resolved: a link inside `data/`
that points to `/etc/passwd` is refused. `sqlite.open(":memory:")` needs no
permission; a database file needs `read` and `write` for its path. SQL that
opens a file, `ATTACH` or `VACUUM INTO`, needs the same for that file, and a
limited module must write the file's name in the SQL itself: a name given as
a `?` value is refused.

The list is an ordinary expression, so it can be built at run time:

```glow
let data_dir = fs.join(os.home(), "reports")
use "report.glow" with ["read:" + data_dir]
```

An entry that is not one of the forms above raises an error at the `use`
line.

## Who is checked

Every limited module whose code is on the call stack must allow the
action:

- When the program calls a function of `report.glow`, that function runs
  with `report.glow`'s limits.
- When `report.glow` calls a function of the program, that function runs
  with `report.glow`'s limits too. So a limited module cannot use the
  program's own helpers to get around its limits. A callback the program
  hands to `report.glow` is limited in the same way.
- A thread started with `spawn` keeps the limits of the code that started it.
- A module imported by a limited module keeps that module's limits, and a
  `with` list there can only narrow them, never widen them.

## The whole program: `glowlang run --allow`

```bash
glowlang run --allow read:data/ --allow write:out/ --allow net:api.example.com report.glow
```

runs `report.glow` with the limits a `with` list would give it, written
as one `--allow` per entry. Every module it loads stays inside them. A
bad entry, or a `read:` or `write:` path that does not exist, stops
`glowlang` before the program runs.

On Linux 5.13 or later the kernel holds the whole process to the list too,
through Landlock. This also covers what GlowLang's own checks cannot see:
C code loaded with `ffi`, and the programs the program starts, which
inherit the limits. Landlock can only limit network access by port, not
by host, so the kernel's rules are:

| Entry | The kernel allows |
|---|---|
| `read:PATH` | reading files and listing folders under PATH |
| `write:PATH` | creating, changing, renaming and removing under PATH |
| `net:HOST` (any) | TCP connections to any host; GlowLang still checks the host for its own code |
| `listen` | binding TCP ports |
| `run` | starting programs from the system folders (`/usr`, `/bin`, `/lib`, ...) and `glowlang` itself |
| `env:NAME` | nothing more: GlowLang checks this itself |
| `ffi` | loading C libraries (see below) |

Without a `net:` entry no TCP connection can be opened, and without
`listen` no TCP port can be bound. Without `run` no program can be
started. The process may always read what running needs: the system
folders `/usr`, `/lib` and `/bin`; `/etc/ssl` and the resolver and time zone files; the
program's own folder; `.glow_pkg/` and `lib/` in the current folder; and
the standard library. So keep secrets out of the program's folder.
Landlock needs kernel 6.7 or later for the TCP rules, and older kernels
enforce only the file rules.

A seccomp filter adds two rules, with or without Landlock. Without `run`, starting a program fails (`execve` and
`execveat` return EPERM), even from C code loaded with `ffi`. Without `ffi`
and without `run`, mapping a file as code fails, so no C library can be
loaded (`dlopen` reports "failed to map segment"); the JIT's code is not a
file, so it still runs. With `run` the second rule is left off, because the
programs the program starts are held to the same filter and must load their
own libraries; `ffi` is then GlowLang's check only. The filter covers
x86-64 and ARM64.

On macOS and Windows, and on Linux without Landlock, GlowLang applies the
same limits to the GlowLang code. It also prints a note to stderr saying
that the OS does not enforce them (on Linux, the seccomp rules above still
hold).

## Limits of this design

- Modules share one global namespace. A limited module can change a global
  variable of the program, and the program may later act on the changed
  value with its full access. Keep the data a limited module could change
  away from file names, URLs and commands the program uses.
- Function names are global too. When a limited module defines a function
  with the same name as one of the program's, the new body replaces the old
  one and runs with the module's limits.
- A module's code is compiled when its `use` line runs. A file loaded both
  by the program and by a limited module gets the limits of the `use` that
  ran last.
- Sockets, processes started with `process.start` and PostgreSQL connections
  are plain numbers. A limited module can guess the number of one the program
  has open and use it: read, write, run a query, or stop the process. Files
  and SQLite databases cannot be reached this way.
- On Windows, symlinks and junctions are not followed when a path is
  checked. A link inside an allowed folder is judged by its own path.
- The limits apply to GlowLang code. C code loaded with `ffi` is not
  limited, which is why `ffi` must be granted on its own.
- A `with` list is not a sandbox for hostile code: a bug in the
  interpreter itself could be used to get around it. Run untrusted code in
  a separate process, with `glowlang run --allow` on Linux (the kernel's
  limits hold even then) or in a container.
