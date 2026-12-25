# gdu (Glow Dependency Utility)

`gdu` is GlowLang's package manager. It is a single C program (`gdu.c`, linked with SQLite and
OpenSSL's libcrypto) that installs packages from the
[GlowLang-packages](https://github.com/anshumali19/GlowLang-packages) registry, tracks a
project's dependencies and can install the GlowLang toolchain itself.

## Commands

| Command | What it does |
|---------|--------------|
| `gdu init` | Create `Glow.deps` and the `.glow_pkg/` folder in the current project |
| `gdu install <pkg>[@version]` | Download a package and add it to `Glow.deps` |
| `gdu install` | Install everything listed in `Glow.deps` (pinned by `Glow.lock` when present) |
| `gdu add <pkg> [version]`, `gdu add --url <url>` | Add a dependency |
| `gdu remove <pkg>` | Remove a dependency and its file |
| `gdu resolve` | Resolve versions and write `Glow.lock` (with SHA-256 checksums) |
| `gdu verify [pkg]` | Check installed packages against their SHA-256 checksums |
| `gdu list`, `gdu info <pkg>`, `gdu outdated` | Inspect packages |
| `gdu search <text>` | Search the registry's `index.txt` by name and description |
| `gdu publish <pkg> <version>` | Write `publish/packages/<pkg>/` for a pull request to the registry; uploads nothing |
| `gdu cache list`, `gdu cache clean` | Manage the download cache |
| `gdu install glowlang` | Download the latest GlowLang release and add it to PATH |
| `gdu run <file> [arguments]` | Run a GlowLang script with the `glowlang` next to `gdu`, and exit with its exit code |

## Files

* **`Glow.deps`** — one dependency per line: `name@version`, optionally followed by `(url)`.
  Lines starting with `#` are comments.
* **`Glow.lock`** — `name@version sha256:<hash>` per line, written by `gdu resolve`.
* **`.glow_pkg/<name>.glow`** — the installed package, inside the project.
* **`.glow_pkg/.cache/`** — downloaded versions, reused by later installs.

## Where packages come from

`gdu install <name>` takes the package from the download cache, from the URL given in
`Glow.deps`, from a local GlowLang `lib/` folder, or else downloads
`packages/<name>/<name>.glow` from the registry on GitHub, in that order. If none has it, the
install fails with an error.

The registry's root holds `index.txt`, one `name<TAB>version<TAB>description` line per
package, which `gdu search` reads. The `GDU_REGISTRY` environment variable points gdu at
another copy of the registry (an `https://` URL, or `http://` to this machine);
`tests/test_gdu.glow` uses it.

A package from the registry must match its line in the registry's `SHA256SUMS`, and that list must be
signed with the GlowLang release key (`SHA256SUMS.sig`, checked against `RELEASE_KEY` in `gdu.c`).
Otherwise it is not installed. A package from a URL of your own has no such signature; pin it with
`Glow.lock`.

Downloads run `curl` with an argument list, never through a shell, into
`.glow_pkg/.cache/download.tmp`. When `Glow.lock` has a checksum for the package, the file must
match it before it is copied into `.glow_pkg/`; a download or a cached copy that does not match
is deleted and the install fails (exit code 1). Names (letters, digits, `_`, `-`), versions and
URLs (`https://`, or `http://` to 127.0.0.1 or localhost) are checked where they are read, since
they become file names and download addresses.

## How programs load packages

`use "name"` in a GlowLang program finds, in order: `name.glow` next to the program or in the
current directory, an installed package in `.glow_pkg/name.glow`, and `name.glow` in the
`lib/` folder bundled with GlowLang.
