# Benchmarks against other languages

- [RESULTS-linux.md](RESULTS-linux.md): GlowLang and ten other languages on seven programs, written by
  `benchmarks/run-benchmarks.sh`. Every program must print the same answer.
- [RESULTS-energy-windows.md](RESULTS-energy-windows.md): time and CPU energy on Windows against Python
  and Node.js, written by `benchmarks/run-benchmarks.ps1 -Report benchmarks\RESULTS-energy-windows.md`.
  Each program repeats its work in one process (`BENCH_REPEAT`) until a run lasts 2 seconds, and the
  result is the energy of one pass. A row says "unsteady" where the computer's own draw changed too much.
- [RESULTS.md](RESULTS.md): an older run on Windows.
- [libs/](libs/README.md) and [web/](web/README.md): standard modules and web servers.
