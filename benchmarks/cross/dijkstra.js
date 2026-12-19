const V = 1000;
const INF = 999999;

function minDistance(dist, sptSet) {
    let minVal = INF;
    let minIndex = -1;
    for (let v = 0; v < V; v++) {
        if (!sptSet[v] && dist[v] <= minVal) {
            minVal = dist[v];
            minIndex = v;
        }
    }
    return minIndex;
}

function dijkstra(graph, src) {
    const dist = new Array(V).fill(INF);
    const sptSet = new Array(V).fill(false);
    dist[src] = 0;
    for (let k = 0; k < V - 1; k++) {
        const u = minDistance(dist, sptSet);
        if (u === -1) break;
        sptSet[u] = true;
        for (let v = 0; v < V; v++) {
            if (!sptSet[v] && graph[u][v] !== 0 && dist[u] !== INF && dist[u] + graph[u][v] < dist[v]) {
                dist[v] = dist[u] + graph[u][v];
            }
        }
    }
    return dist.reduce((a, b) => a + b, 0);
}

// BENCH_REPEAT repeats the work in one process (the energy runs use it).
const reps = Number(process.env.BENCH_REPEAT || "1");
let result = 0;
for (let r = 0; r < reps; r++) {
    const graph = [];
    for (let i = 0; i < V; i++) {
        const row = new Array(V).fill(0);
        for (let j = 0; j < V; j++) row[j] = i === j ? 0 : (i * j + 1) % 100;
        graph.push(row);
    }
    result = dijkstra(graph, 0);
}
console.log(result);
