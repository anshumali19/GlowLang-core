# GlowLang 1.16.1

## Fixed

- **`bridge.python()` on Windows takes a Python that runs.** Windows puts a
  `python.exe` and a `python3.exe` on PATH that only print "Python was not
  found" when Python was not installed from the Microsoft Store. The bridge
  took the first name it found on PATH, so on a PC whose Python is reached
  through the `py` launcher it started that placeholder and failed with
  "the python worker exited before it started (exit code 9009)". It now
  takes the first of `python`, `py -3` and `python3` (`python3`, `python`
  on Linux and macOS) whose `--version` runs, so it finds `py -3` there
  ([bridge guide](bridge_guide.md)). An interpreter named in the options or
  in `GLOW_PYTHON` is used as given, as before.

## Other

- The Homebrew formula, on Linux, also installs the library
  `glowlang build --c` links with.
- The README says the benchmark table is from Linux, and gives the Windows
  start-up and benchmark times of the Microsoft Store build.
