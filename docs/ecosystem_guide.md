# Modules and packages

Where a GlowLang program finds code it did not write itself: the modules
built into GlowLang, the standard library, your own files, and packages.

## Built-in modules

These are part of the `glowlang` program and need no `import`:

| Module | What it is for |
|---|---|
| `os`, `fs` | time, environment, exit codes; files and folders |
| `math`, `crypto` | mathematics; hashes, signatures, random values |
| `json`, `sqlite`, `redis` | JSON; the SQLite and Redis databases |
| `http`, `tcp` | HTTP client and server; plain TCP connections |
| `buffer`, `tensor` | typed number arrays; arrays of decimals with vector instructions |
| `threads`, `debug` | waiting for threads and locks; stack traces and profiling |

The [language reference](language_reference.md#18-standard-library) lists
every function.

## Standard library

Files written in GlowLang that come with it, in `lib/`. Load one by name:

```glow
import "csv"
show csv.parse("name,age\nAda,36\n")     # [[name, age], [Ada, 36]]
```

| For | Libraries |
|---|---|
| Web and services | `web`, `websocket`, `middleware`, `http_client`, `jwt`, `oauth`, `one_time`, `rest`, `mail`, `msgpack`, `schema`, `url` |
| Files and settings | `csv`, `toml`, `yaml`, `ini`, `xml`, `dotenv` |
| Text | `re`, `template`, `markdown`, `textwrap`, `humanize`, `diff` |
| Databases | `orm`, `db`, `postgres` |
| Programs and processes | `cli`, `shell`, `parallel`, `async`, `sync`, `log`, `retry`, `cron` |
| Data and numbers | `decimal`, `collections`, `lru`, `datetime`, `semver`, `tensor_utils`, `stats`, `glownum`, `glowframe`, `glowlearn`, `ai` |
| Outside services | `sheets`, `sms`, `whatsapp`, `razorpay` ([services.md](services.md)) |
| Other languages | `bridge`, for Python and Node.js ([bridge_guide.md](bridge_guide.md)) |

## Your own files

```glow
import "lib/prices.glow"          # a path, seen from this file
```

`import` and `use` do the same thing. A path ending in `.glow` is a file; a
bare name such as `"csv"` is looked up next to the importing file, then in
`.glow_pkg/`, then in the standard library. Neither ever downloads anything.

`use "report.glow" with ["read:data/"]` limits what a file may do: see
[module permissions](module_permissions.md).

## Packages

`gdu` (Glow Dependency Utility) is the package manager. It comes with
GlowLang and installs from the
[GlowLang-packages](https://github.com/anshumali19/GlowLang-packages) registry
into `.glow_pkg/` inside your project.

```bash
gdu init                    # make Glow.deps and .glow_pkg/
gdu search json             # search the registry by name and description
gdu install middleware      # download a package and add it to Glow.deps
gdu install                 # install everything in Glow.deps
gdu resolve                 # write Glow.lock: versions with SHA-256 checksums
gdu verify                  # check the installed files against Glow.lock
gdu list                    # what is installed
gdu outdated                # what has a newer version
gdu remove middleware
```

Commit `Glow.deps` and `Glow.lock`. With a lock file, `gdu install` refuses a
download whose checksum differs. How `gdu` works is described in
[GDU_DESIGN.md](../tools/gdu/GDU_DESIGN.md); how to publish, in
[package_authoring.md](package_authoring.md).

## Layout of a project

```
my_project/
├── app.glow           # where the program starts
├── lib/               # your own modules
├── test_app.glow      # tests: glowlang test
├── Glow.deps          # packages the project needs
├── Glow.lock          # their exact versions and checksums
└── .glow_pkg/         # the installed packages (not committed)
```

`glowlang new my_project` makes a web API to start from, and
`glowlang new my_tool --cli` a command-line tool.
