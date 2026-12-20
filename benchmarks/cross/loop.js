// BENCH_REPEAT repeats the work in one process (the energy runs use it).
const reps = Number(process.env.BENCH_REPEAT || "1");
let total = 0;
for (let r = 0; r < reps; r++) {
    let i = 0;
    total = 0;
    while (i < 1000000) {
        total += i;
        i += 1;
    }
}
console.log(total);
