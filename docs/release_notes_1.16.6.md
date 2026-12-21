# GlowLang 1.16.6

## Security

**Dict keys are hashed with seeded SipHash-1-3.** They used FNV-1a with no
seed, so anyone could compute keys that collide. Data that becomes dict
keys, such as a JSON body sent to a server, could make every insert step
past all earlier keys. The hash is now SipHash-1-3 under a random 16-byte
key chosen when the process starts, the hash Python and Rust use for this.
Sets are built on dicts, so they are covered too.

**`glowlang run --allow` adds a seccomp filter on Linux.** Without `run` in
the list, starting a program fails, also from C code loaded with `ffi`.
Without `ffi` and `run`, no native library can be loaded. This holds on
kernels without Landlock as well. On macOS and Windows the note on stderr
again says the system cannot enforce `--allow` for the whole process.

**Release archives carry build provenance.** Besides the Ed25519
signature, each archive can be checked with
`gh attestation verify <file> --repo anshumali19/GlowLang-core`. See
[SECURITY.md](../SECURITY.md), which also says how the release signing key
is changed.

**CI.** Every GitHub Action is pinned to a commit, and CodeQL scans the C
code on every change.

## Fixes

**Nested functions have their own scope.** A function defined inside
another was registered under its bare name, so it replaced a top-level
function of the same name. One named like the function around it replaced
that function while it was compiled, which the program fuzzer found as a
heap overflow. Now a nested function may share its name with a top-level
function or with the function it is in, and it is used only inside that
function. Error messages and stack traces name it `outer/name`.

## Faster

Measured in WSL 2, interleaved runs on one core, medians.

**Dicts.** Keys are now the program's own strings. A new key is the string
the program used, and it keeps its hash, so a key used again is not hashed
again. The collector frees keys like any other string. Against the build
just before this change, inserting 200,000 new keys five times took 30%
less time and 17% less memory, and `benchmarks/workloads/collections.glow`
15% less time and 19% less memory. A lookup with a computed key probes the dict once instead of
going through a global table first.

**2 MB pages on Linux.** GC blocks and large tables use huge pages, so a
program takes far fewer page faults: 19,284 to 5,671 on `collections.glow`
and 11,105 to 2,928 on `strings.glow`, which ran in 50.8 ms instead of
67.5 ms and 29.2 ms instead of 37.3 ms. A small program's memory does not
grow.

**Calls with many locals.** The x86-64 JIT clears a frame of up to 128
locals with plain stores. Ackermann went from 42.0 ms to 38.6 ms, and a
recursive function with 26 locals from 63.9 ms to 45.7 ms.

## Benchmarks

`benchmarks/run-benchmarks.sh` times every language it finds on Linux:
CPython, Node.js, PyPy, Lua 5.4, LuaJIT, Ruby, PHP, Go, Rust and C. See
[RESULTS-linux.md](../benchmarks/RESULTS-linux.md). The Windows run with
energy now includes Node.js.

## Behaviour changes

* A nested function no longer replaces a top-level function of the same
  name, and it is named `outer/name` in errors and stack traces.
* `os.gc_info()` has a new `system_blocks` field.
