local V = 1000
local INF = 999999

local function minDistance(dist, sptSet)
    local min_val = INF
    local min_index = -1
    for v = 0, V - 1 do
        if not sptSet[v] and dist[v] <= min_val then
            min_val = dist[v]
            min_index = v
        end
    end
    return min_index
end

local function dijkstra(graph, src)
    local dist, sptSet = {}, {}
    for i = 0, V - 1 do
        dist[i] = INF
        sptSet[i] = false
    end
    dist[src] = 0
    for _ = 1, V - 1 do
        local u = minDistance(dist, sptSet)
        if u == -1 then break end
        sptSet[u] = true
        local row = graph[u]
        for v = 0, V - 1 do
            if not sptSet[v] and row[v] ~= 0 and dist[u] ~= INF and dist[u] + row[v] < dist[v] then
                dist[v] = dist[u] + row[v]
            end
        end
    end
    local total = 0
    for v = 0, V - 1 do total = total + dist[v] end
    return total
end

local graph = {}
for i = 0, V - 1 do
    local row = {}
    for j = 0, V - 1 do
        if i == j then row[j] = 0 else row[j] = (i * j + 1) % 100 end
    end
    graph[i] = row
end

print(dijkstra(graph, 0))
