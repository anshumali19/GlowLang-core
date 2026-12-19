function ack(m, n) {
    if (m === 0) return n + 1;
    if (n === 0) return ack(m - 1, 1);
    return ack(m - 1, ack(m, n - 1));
}

// BENCH_REPEAT repeats the work in one process (the energy runs use it).
const reps = Number(process.env.BENCH_REPEAT || "1");
let result = 0;
for (let r = 0; r < reps; r++) result = ack(3, 8);
console.log(result);
