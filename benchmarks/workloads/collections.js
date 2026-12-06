const l = [];
let i = 0;
while (i < 1000000) {
    l.push(i * 2);
    i = i + 1;
}
let s = 0;
for (const x of l) s = s + x;
const d = new Map();
i = 0;
while (i < 200000) {
    d.set("k" + i, i);
    i = i + 1;
}
let hits = 0;
i = 0;
while (i < 200000) {
    if (d.get("k" + i) === i) hits = hits + 1;
    i = i + 1;
}
console.log(s);
console.log(hits);
