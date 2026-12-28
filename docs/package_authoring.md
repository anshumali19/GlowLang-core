# GlowLang Package Authoring Guide

## Package Structure

A GlowLang package is a single `.glow` file or a directory with a main entry point:

```
my_package/
├── my_package.glow    # Main entry point
├── Glow.deps          # Dependencies (if any)
└── README.md          # Documentation
```

## Glow.deps Format

```
# Dependencies, one per line
# Format: name@version (optional_url)
web@^1.0.0
tensor@~1.0.0
json@latest
custom_lib@1.2.3 (https://example.com/custom_lib.glow)
```

A name may hold letters, digits, `_` and `-` only, and a URL must be
`https://` (or `http://127.0.0.1` / `http://localhost`, for a registry on
your own machine). A local port must contain only digits. Leave user names
and passwords out of the URL. Redirects must use HTTPS.
gdu stops with an error on any other line, since these
values become file names and download addresses. Downloads run `curl`
directly, never through a shell.

### Version Constraints

| Prefix | Meaning | Example |
|--------|---------|---------|
| `^` | Compatible (same major) | `^1.2.0` matches `1.2.0` through `1.99.99`; `^0.2.0` matches `0.2.x` only |
| `~` | Approximate (same minor) | `~1.2.0` matches `1.2.0` through `1.2.99` |
| `>=` | Minimum version | `>=1.0.0` |
| `latest` | Latest available | Always resolves |

The registry keeps one version of each package. When a package comes from
the registry, gdu checks that version, listed in `index.txt`, against the
one you asked for, and stops with an error when they do not match:

```
Error: the registry has web 1.2.0, which does not match ^2.0.0.
```

`gdu install web` with no version takes the registry's version and adds
`web@latest` to `Glow.deps`.

## Publishing

The registry is the
[GlowLang-packages](https://github.com/anshumali19/GlowLang-packages)
repository, and a package is published by a pull request to it. In the
folder that holds `my_package.glow` (or `lib/my_package.glow`), run:

```bash
gdu publish my_package 1.0.0
```

It uploads nothing. It writes `publish/packages/my_package/`, with the
source and a `package.json` whose author and description you fill in, and
prints the steps: copy the folder into `packages/` in your fork, run
`glowlang scripts/make_index.glow` there to add it to `index.txt`, and
open a pull request. Running it again copies the source again and keeps
the `package.json` you edited.

## Finding packages

`gdu search <text>` downloads the registry's `index.txt` and lists the
packages whose name or description contains the text, ignoring case.

## Using Your Package

Others can install it with:

```bash
gdu install my_package
```

Then use it in their code:

```glow
use "my_package"
```

## Lockfile (Glow.lock)

`gdu resolve` writes it, with the SHA-256 checksum of each installed
package:

```
# GlowLang Dependency Lock File
web@1.2.0 sha256:<64 hex digits>
```

Commit it with your project. From then on `gdu install` checks every
package against it, whether downloaded or taken from the cache, and
refuses one that does not match: the file is not installed, the bad copy
is deleted, and gdu exits with code 1. The registry keeps one file per
package, so the checksum, not the version number, is what pins the
content.

To take a new version on purpose: read the new file, delete its line in
`Glow.lock`, run `gdu install`, then `gdu resolve`. A package with no line
in `Glow.lock` is installed as downloaded.
