const V: usize = 1000;
const INF: i64 = 999999;

fn min_distance(dist: &[i64], spt_set: &[bool]) -> i64 {
    let mut min_val = INF;
    let mut min_index: i64 = -1;
    for v in 0..V {
        if !spt_set[v] && dist[v] <= min_val {
            min_val = dist[v];
            min_index = v as i64;
        }
    }
    min_index
}

fn dijkstra(graph: &[Vec<i64>], src: usize) -> i64 {
    let mut dist = vec![INF; V];
    let mut spt_set = vec![false; V];
    dist[src] = 0;
    for _ in 0..V - 1 {
        let u = min_distance(&dist, &spt_set);
        if u == -1 {
            break;
        }
        let u = u as usize;
        spt_set[u] = true;
        for v in 0..V {
            if !spt_set[v] && graph[u][v] != 0 && dist[u] != INF && dist[u] + graph[u][v] < dist[v] {
                dist[v] = dist[u] + graph[u][v];
            }
        }
    }
    dist.iter().sum()
}

fn main() {
    let graph: Vec<Vec<i64>> = (0..V)
        .map(|i| (0..V).map(|j| if i == j { 0 } else { ((i * j + 1) % 100) as i64 }).collect())
        .collect();
    println!("{}", dijkstra(&graph, 0));
}
