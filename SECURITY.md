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
