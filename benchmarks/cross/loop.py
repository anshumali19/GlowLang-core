import os

# BENCH_REPEAT repeats the work in one process (the energy runs use it).
reps = int(os.environ.get("BENCH_REPEAT", "1"))

for _ in range(reps):
    i = 0
    total = 0
    while i < 1000000:
        total += i
        i += 1
print(total)
