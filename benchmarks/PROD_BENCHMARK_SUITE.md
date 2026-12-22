# Single-topic benchmarks

These programs each stress one part of GlowLang and print their own timings. For comparisons with
other languages, use `benchmarks/run-benchmarks.sh`, which writes [RESULTS-linux.md](RESULTS-linux.md).

| Program | What it does |
|---|---|
| `prod_throughput.glow` | computes pi and runs nested loops |
| `prod_jit_warmup.glow` | times the same function in batches, to see when it gets compiled |
| `prod_multicore.glow` | runs several threads that compute. They share one interpreter lock, so more threads do not make it faster; `parallel.map` does |
| `prod_memory_heavy.glow` | builds large lists and dicts and keeps them |
| `prod_latency.glow` | runs thousands of small tasks and reports the slowest |
| `prod_gc_stress.glow` | makes and drops many small objects |
| `prod_graph_dijkstra.glow` | shortest paths on nested lists |
| `prod_startup.glow` | almost nothing: what remains is starting and ending |

Run one from the repository folder:

```bash
glowlang run benchmarks/prod_throughput.glow
/usr/bin/time -v glowlang run benchmarks/prod_memory_heavy.glow   # also the peak memory (Linux)
```

Repeat a run at least 10 times and compare medians: other programs on the computer move single times.
