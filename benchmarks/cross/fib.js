function fib(n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

// BENCH_REPEAT repeats the work in one process (the energy runs use it).
const reps = Number(process.env.BENCH_REPEAT || "1");
let total = 0;
for (let r = 0; r < reps; r++) {
    total = 0;
    for (let i = 0; i < 30; i++) total += fib(i);
}
console.log(total);
