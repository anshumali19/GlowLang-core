# Contributing to GlowLang

Thank you for your interest in GlowLang! It is an Indian-origin programming language with
natural-language syntax, created by Anshumali Sharma and Anamika Mukherjee, and contributions
of every size are welcome:

* bug reports and fixes,
* performance work on the VM, JIT and garbage collector,
* standard-library functions and `lib/` modules,
* tooling, editor support and documentation,
* example programs and tests.

[AGENTS.md](AGENTS.md) is the working guide for this repository, for developers and AI
coding agents alike: the strict rules, how a change is made and tested, and how to check it.

---

## Your first contribution

You do not need to know the VM or the JIT. Issues marked
[good first issue](https://github.com/anshumali19/GlowLang-core/labels/good%20first%20issue) name the
file to change, and most have a small test that fails today. Your job is to make it pass.

On Ubuntu or Debian, WSL included:

```bash
sudo apt-get install gcc make flex bison libsqlite3-dev libssl-dev zlib1g-dev
git clone https://github.com/<your-name>/GlowLang-core && cd GlowLang-core    # your fork
make                                  # builds bin/glowlang
echo 'show "hello"' > hello.glow
bin/glowlang hello.glow
```

On macOS, `brew install flex bison openssl@3 sqlite` takes the place of the first line.

1. Say in the issue that you are working on it. Ask there when something is unclear.
2. Save the test from the issue and run it: `scripts/run-tests.sh test_json_set`.
3. Change the code, run `make` and then the test, until it passes.
4. Run `make test`. If all tests pass, open a pull request against `main`. A first pull request
   does not need the other test modes below: say that you have not run them, and we will.

---

## How to contribute

1. **Fork** the repository on GitHub and clone your fork.
2. Create a branch: `git checkout -b fix/short-description`.
3. Build:
   * Windows: `.\build.bat -NoSign` (see `scripts\build-windows.ps1` for requirements)
   * Linux/macOS: `make`
4. Make your change, and add a test in `tests/` with its expected output in
   `tests/expected/<name>.out` (check the output by hand before recording it).
5. Run the test suite — it compares every program's output, not just its exit code:
   * Windows: `.\run_all_tests.bat`
   * Linux/macOS: `make test`
   Then run `scripts/test-all-modes.sh`, which runs the suite in the five modes AGENTS.md describes.
6. Commit with a sign-off (see below) and open a pull request against `main`.

For large changes to the compiler, VM, JIT or GC, please open an issue or discussion first so
we can agree on the design before you spend time on it.

---

## Sign your commits (Developer Certificate of Origin)

Every commit must be signed off, which certifies the [Developer Certificate of Origin
1.1](https://developercertificate.org/): that you wrote the change, or otherwise have the right to
submit it under the project's license. Add the sign-off with `-s`:

```bash
git commit -s -m "Fix list index error message"
```

This adds a line such as `Signed-off-by: Your Name <you@example.com>` to the commit.

---

## License of contributions

GlowLang is licensed under the Apache License, Version 2.0 ([LICENSE](LICENSE)). By contributing
you agree that:

* your contribution is licensed under the Apache License, Version 2.0 (Section 5);
* you keep the copyright in your contribution;
* the name "GlowLang" and its logos remain the marks of Anshumali Sharma and Anamika Mukherjee
  (Section 6; see [NOTICE](NOTICE)).

---

## Pull request checklist

* Focused: one fix or feature per pull request; no unrelated reformatting.
* Tested: new behaviour has a test; the full suite passes.
* Documented: user-visible changes are reflected in `docs/` or the README. Documentation states
  only what the code really does — speed claims come from `benchmarks/run-benchmarks.sh`.
* Matches the surrounding code style: naming, comment density and structure.

---

## Reporting bugs and security issues

* Bugs and feature requests: open a GitHub issue with a minimal `.glow` program that shows the
  problem, the output you expected and the output you got.
* Security vulnerabilities: do **not** open a public issue — follow [SECURITY.md](SECURITY.md).

---

## Community standards

Be respectful, patient and constructive. Harassment, abuse, spam or deliberately disruptive
behaviour may lead to being blocked from contributing.

Thank you for helping build GlowLang.
