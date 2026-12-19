// BENCH_REPEAT repeats the work in one process (the energy runs use it).
const reps = Number(process.env.BENCH_REPEAT || "1");
let s = 0, hits = 0;
for (let r = 0; r < reps; r++) {
    const l = [];
    let i = 0;
    while (i < 1000000) {
        l.push(i * 2);
        i = i + 1;
    }
    s = 0;
    for (const x of l) s = s + x;
    const d = new Map();
    i = 0;
    while (i < 200000) {
        d.set("k" + i, i);
        i = i + 1;
    }
    hits = 0;
    i = 0;
    while (i < 200000) {
        if (d.get("k" + i) === i) hits = hits + 1;
        i = i + 1;
    }
}
console.log(s);
console.log(hits);
