# GlowLang 1.16.3

## New: `glowlang build --c` on macOS

`glowlang build --c app.glow` now works on macOS, Apple silicon and
Intel. The macOS downloads include `libglowlang.a` and
`glowlang_embed.h`, and the library holds OpenSSL, so a Mac needs only
the Xcode command line tools (`xcode-select --install`). Before, it
worked on Linux and Windows only. See
[Compiling Typed Functions to C](language_reference.md#compiling-typed-functions-to-c).

## Changed: idle `parallel` workers are freed

A `parallel` worker that has had no work for 10 seconds now ends and
gives back its thread and memory. Before, every worker stayed until the
program ended, so a long-running program that used many modules kept
them all. An open `parallel.Pool` keeps its workers.

In a test on Linux that ran 16 modules on 4 workers each, then 16 other
modules, the program held 1,035 MB and 129 threads 12 seconds later with
1.16.2, and 8.8 MB and 1 thread with 1.16.3.
