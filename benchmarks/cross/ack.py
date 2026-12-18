import os
import sys
sys.setrecursionlimit(5000)

def ack(m, n):
    if m == 0:
        return n + 1
    if n == 0:
        return ack(m - 1, 1)
    return ack(m - 1, ack(m, n - 1))

# BENCH_REPEAT repeats the work in one process (the energy runs use it).
reps = int(os.environ.get("BENCH_REPEAT", "1"))
for _ in range(reps):
    result = ack(3, 8)
print(result)
