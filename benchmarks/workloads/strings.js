const parts = [];
let i = 0;
while (i < 200000) {
    parts.push("item" + i);
    i = i + 1;
}
let total = 0;
for (const p of parts) total = total + p.length;
const csv = "a,b,c,d,e,f,g,h";
let n = 0;
i = 0;
while (i < 50000) {
    n = n + csv.split(",").length;
    i = i + 1;
}
console.log(total);
console.log(n);
