# Continuous integration

How to run the tests of a GlowLang project on every push, and what this
repository's own CI checks.

## For your project

`glowlang test` runs every `test_*.glow` file and exits with 1 when a test
fails, which is all a CI system needs ([testing your code](testing_your_code.md)).
With GitHub Actions, put this in `.github/workflows/test.yml`:

```yaml
name: test
on: [push, pull_request]

jobs:
  test:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - name: Install GlowLang
        run: |
          mkdir -p ~/glowlang
          curl -fsSL https://github.com/anshumali19/GlowLang-packages/releases/latest/download/glowlang-linux-x64.tar.gz | tar -xz -C ~/glowlang
          echo "$HOME/glowlang" >> "$GITHUB_PATH"
      - run: glowlang fmt --check      # fails when a file is not formatted
      - run: gdu install               # only if the project has a Glow.deps
      - run: glowlang test
```

To stay on one version, replace `latest/download` with
`download/v1.16.10` or whichever release you use.

## This repository

`.github/workflows/ci.yml` runs five jobs on every pull request and on every
push to `main`:

| Job | What it checks |
|---|---|
| `build-and-test` | Linux: the test suite compiled, interpreted only, under GC stress and with AddressSanitizer; the fuzzers; the C embedding and `build --c` tests |
| `build-macos` | Apple silicon: the test suite, embedding, `build --c`, and that the ARM64 compiler ran |
| `build-windows` | the test suite, embedding, `build --c`, and that Control Flow Guard is on |
| `postgres` | the PostgreSQL client against a real PostgreSQL 17 server with TLS |
| `websocket` | the WebSocket client and server against Node.js, Python and the Autobahn test suite |

`codeql.yml` runs GitHub's code scanning. `release.yml` builds, tests and
publishes a release when a version tag is pushed, and `verify-release.yml`
then downloads each published archive on a clean machine, checks its checksum
and runs the test suite with it.

To run the same tests on your own computer before you push, see
[testing GlowLang itself](integration_testing.md).
