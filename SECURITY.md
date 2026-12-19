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

## Changing the release key

One Ed25519 key signs both the releases (`release.yml` in GlowLang-core) and
the package registry (`sign.yml` in GlowLang-packages). Each repository
keeps the private key in its own `GDU_SIGNING_KEY` secret, and checks it
against the public half it expects: `RELEASE_KEY` in `tools/gdu/gdu.c` here,
and the `RELEASE_KEY` line of `sign.yml` there. `gdu` trusts exactly one
key, the one built into it, so after a change every older `gdu` refuses new
releases and the registry until it is replaced (see the last step).

Change the key when the private key may have been seen by anyone else, and
otherwise only when there is a reason to; each change costs `gdu` users a
manual update.

1. **Make the new key** on a trusted machine, outside any repository:

   ```bash
   umask 077
   openssl genpkey -algorithm ed25519 -out gdu-release-key-new.pem
   openssl pkey -in gdu-release-key-new.pem -pubout -out release-key.pem
   openssl pkey -in gdu-release-key-new.pem -pubout -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n'
   ```

   The last command prints the public key as 64 hex digits. Keep
   `gdu-release-key-new.pem` offline (an encrypted backup, never a
   repository, chat or issue), and delete the old private key once step 4
   is done, unless it has to be kept to investigate a leak.

2. **Publish the public key** in one pull request to GlowLang-core: the hex
   digits as `RELEASE_KEY` in `tools/gdu/gdu.c`, and `release-key.pem` in
   place of the public key under "How releases are signed" above. Say in
   the pull request why the key changed. A second pull request to
   GlowLang-packages puts the same hex digits on the `RELEASE_KEY` line of
   `.github/workflows/sign.yml`. Merge both together, after step 3, so that
   neither repository's check fails between them.

3. **Replace the secret** in both repositories. Only the repository owner
   does this, from the machine that holds the key:

   ```bash
   gh secret set GDU_SIGNING_KEY --repo anshumali19/GlowLang-core < gdu-release-key-new.pem
   gh secret set GDU_SIGNING_KEY --repo anshumali19/GlowLang-packages < gdu-release-key-new.pem
   ```

   Both workflows refuse to sign when the secret is not the key their
   `RELEASE_KEY` names, so a mismatch stops them instead of publishing a
   signature `gdu` would reject.

4. **Re-sign.** Run the registry's "Sign the registry" workflow by hand (or
   push to its main branch); it signs `SHA256SUMS` again because the old
   signature no longer checks against the new key. Then make a release in
   the usual way (a new patch version, as in AGENTS.md): it is signed
   with the new key and carries a `gdu` that trusts it. `gdu install
   glowlang` always fetches the latest release, so older releases need no
   new signature for `gdu`. They keep their old `SHA256SUMS.sig`; someone
   checking one of them by hand uses the old public key, which the release
   notes of the new version should give, with the date of the change.

5. **Tell users.** The release notes, the README and the GlowLang-docs
   repository say that the key changed, why, and what users do:

   * Microsoft Store and `winget` installs update themselves; nothing to do.
   * Built from source: update the source and rebuild.
   * Everyone else: an older `gdu` now stops with "SHA256SUMS is not signed
     by the GlowLang release key". Download the new archive from the
     releases page as in the README, check it by hand with the new
     `release-key.pem` above (the `openssl` and `sha256sum` commands) and
     with `gh attestation verify`, and unpack it over the old install.
     From then on `gdu install glowlang` works again.

   If the key was changed because it leaked, say so plainly: an older
   `gdu` still trusts the old key, so it should not be used to install
   anything until it is replaced.
