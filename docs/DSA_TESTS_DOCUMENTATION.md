# Algorithm programs

Twenty well-known algorithms and data structures written in GlowLang, in `benchmarks/`.
`tests/regress_dsa_programs.glow` runs all of them in the test suite and checks each answer. Run one with:

```bash
glowlang run benchmarks/dsa_mergesort.glow
```

| Program | File | What it uses |
|---|---|---|
| Ackermann | [`dsa_ackermann.glow`](../benchmarks/dsa_ackermann.glow) | recursion |
| N-Queens | [`dsa_nqueens.glow`](../benchmarks/dsa_nqueens.glow) | backtracking, with a class |
| Merge sort | [`dsa_mergesort.glow`](../benchmarks/dsa_mergesort.glow) | O(n log n) |
| Binary search tree | [`dsa_bst.glow`](../benchmarks/dsa_bst.glow) | insert and search, O(log n) on average |
| 0/1 knapsack | [`dsa_knapsack.glow`](../benchmarks/dsa_knapsack.glow) | dynamic programming, O(n × W) |
| Longest common subsequence | [`dsa_lcs.glow`](../benchmarks/dsa_lcs.glow) | dynamic programming, O(m × n) |
| Longest increasing subsequence | [`dsa_lis.glow`](../benchmarks/dsa_lis.glow) | dynamic programming, O(n²) |
| Dijkstra | [`dsa_dijkstra.glow`](../benchmarks/dsa_dijkstra.glow) | shortest paths with an array, O(V²) |
| Bellman-Ford | [`dsa_bellmanford.glow`](../benchmarks/dsa_bellmanford.glow) | shortest paths with negative edges, O(V × E) |
| Floyd-Warshall | [`dsa_floydwarshall.glow`](../benchmarks/dsa_floydwarshall.glow) | shortest paths between all pairs, O(V³) |
| Trie | [`dsa_trie.glow`](../benchmarks/dsa_trie.glow) | words by prefix, O(length of the word) |
| Segment tree | [`dsa_segmenttree.glow`](../benchmarks/dsa_segmenttree.glow) | range queries, O(log n) |
| Fenwick tree | [`dsa_fenwicktree.glow`](../benchmarks/dsa_fenwicktree.glow) | prefix sums, O(log n) |
| Edit distance | [`dsa_editdistance.glow`](../benchmarks/dsa_editdistance.glow) | dynamic programming, O(m × n) |
| Subset sum | [`dsa_subsetsum.glow`](../benchmarks/dsa_subsetsum.glow) | dynamic programming, O(n × sum) |
| Quicksort | [`dsa_quicksort.glow`](../benchmarks/dsa_quicksort.glow) | O(n log n) on average |
| Heapsort | [`dsa_heapsort.glow`](../benchmarks/dsa_heapsort.glow) | O(n log n) |
| Knuth-Morris-Pratt | [`dsa_kmp.glow`](../benchmarks/dsa_kmp.glow) | text search, O(n + m) |
| Rabin-Karp | [`dsa_rabinkarp.glow`](../benchmarks/dsa_rabinkarp.glow) | text search with a rolling hash, O(n + m) on average |
| Depth-first and breadth-first search | [`dsa_graph_dfs_bfs.glow`](../benchmarks/dsa_graph_dfs_bfs.glow) | O(V + E) |
