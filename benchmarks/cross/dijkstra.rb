V = 1000
INF = 999_999

def min_distance(dist, spt_set)
  min_val = INF
  min_index = -1
  V.times do |v|
    if !spt_set[v] && dist[v] <= min_val
      min_val = dist[v]
      min_index = v
    end
  end
  min_index
end

def dijkstra(graph, src)
  dist = Array.new(V, INF)
  spt_set = Array.new(V, false)
  dist[src] = 0
  (V - 1).times do
    u = min_distance(dist, spt_set)
    break if u == -1
    spt_set[u] = true
    row = graph[u]
    V.times do |v|
      if !spt_set[v] && row[v] != 0 && dist[u] != INF && dist[u] + row[v] < dist[v]
        dist[v] = dist[u] + row[v]
      end
    end
  end
  dist.sum
end

graph = Array.new(V) { |i| Array.new(V) { |j| i == j ? 0 : (i * j + 1) % 100 } }
puts dijkstra(graph, 0)
