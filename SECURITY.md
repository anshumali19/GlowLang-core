# Security Policy

## Reporting a Vulnerability

If you discover a security vulnerability in GlowLang, please report it responsibly.

Do NOT publicly disclose security issues before they have been reviewed and addressed.

Please include:

* a clear description of the vulnerability,
* affected components,
* reproduction steps,
* potential impact,
* and any suggested fixes if available.

## Contact

Security reports should be sent to the GlowLang maintainers directly.

Primary maintainers:

* Anshumali Sharma
* Anamika Mukherjee

Until an official security email/domain is established, security discussions should remain private and coordinated through approved repository communication channels.

## Supported Versions

Only actively maintained versions of GlowLang may receive security patches and updates.

## Responsible Disclosure

We appreciate responsible disclosure practices that help improve the safety and reliability of the GlowLang ecosystem.

Please avoid:

* public exploit releases,
* weaponized proof-of-concepts,
* or harmful disclosure practices.

## Scope

This policy applies to:

* compiler components,
* runtime systems,
* package management tools,
* official extensions,
* standard libraries,
* and officially maintained GlowLang ecosystem software.

## How the binaries are built

Release builds (`cmake -DCMAKE_BUILD_TYPE=Release`, and `make`) turn on the
compiler's protections against memory bugs being exploited, whatever the
compiler does by default:

* stack canaries (`-fstack-protector-strong`) and checked string and memory
  calls (`_FORTIFY_SOURCE`, level 2 unless the compiler sets a higher one);
* on Linux, a position-independent executable (`-pie`) whose relocations
  are read-only once it has loaded (`-z relro -z now`);
* on Windows, Control Flow Guard (`/guard:cf`), with ASLR, DEP and `/GS`,
  which are on by default. CI checks that `glowlang.exe` and `gdu.exe` have
  it.

## How releases are signed

Each release has `SHA256SUMS`, the SHA-256 of every download, and
`SHA256SUMS.sig`, an Ed25519 signature of that file. The release workflow
signs it with a private key kept in the `GDU_SIGNING_KEY` secret of
GlowLang-core; `gdu` carries the public half (`RELEASE_KEY` in
`tools/gdu/gdu.c`). `gdu install glowlang` downloads the archive and both
files, and unpacks the archive only when the signature and the archive's
checksum match. Anyone who can replace files in a release, but does not
have the key, cannot make `gdu` install them. Someone with the key, or with
write access to GlowLang-core's secrets, can.

The public key, as `release-key.pem`:

```
-----BEGIN PUBLIC KEY-----
MCowBQYDK2VwAyEA1gZR6I2J7txQTKFflL1KeG8amabMyQuyLOnZa0blP8M=
-----END PUBLIC KEY-----
```

To check a download by hand (OpenSSL 3), from the folder that holds it:

```bash
openssl pkeyutl -verify -pubin -inkey release-key.pem -rawin -in SHA256SUMS -sigfile SHA256SUMS.sig
sha256sum --ignore-missing -c SHA256SUMS
```

## Where a download was built

The release workflow also records build provenance for each archive: a
statement, signed through Sigstore with the workflow's own identity, that
names the archive's SHA-256, the GlowLang-core commit and the workflow run
that built it. The records are kept with GlowLang-core, not with the
release. To check a download with the GitHub CLI:

```bash
gh attestation verify glowlang-linux-x64.tar.gz --repo anshumali19/GlowLang-core
```

It succeeds only for a file that GlowLang-core's release workflow built.
This is a second check, not a replacement for the signature above: it shows
where the archive came from, while the signature is what `gdu` checks.
Releases up to 1.16.5 were made before this and have no provenance records.
