<?php
const V = 1000;
const NO_PATH = 999999;

function minDistance(&$dist, &$sptSet) {
    $min_val = NO_PATH;
    $min_index = -1;
    for ($v = 0; $v < V; $v++) {
        if (!$sptSet[$v] && $dist[$v] <= $min_val) {
            $min_val = $dist[$v];
            $min_index = $v;
        }
    }
    return $min_index;
}

function dijkstra(&$graph, $src) {
    $dist = array_fill(0, V, NO_PATH);
    $sptSet = array_fill(0, V, false);
    $dist[$src] = 0;
    for ($c = 0; $c < V - 1; $c++) {
        $u = minDistance($dist, $sptSet);
        if ($u == -1) break;
        $sptSet[$u] = true;
        $row = $graph[$u];
        for ($v = 0; $v < V; $v++) {
            if (!$sptSet[$v] && $row[$v] != 0 && $dist[$u] != NO_PATH && $dist[$u] + $row[$v] < $dist[$v]) {
                $dist[$v] = $dist[$u] + $row[$v];
            }
        }
    }
    return array_sum($dist);
}

$graph = [];
for ($i = 0; $i < V; $i++) {
    $row = [];
    for ($j = 0; $j < V; $j++) {
        $row[] = $i == $j ? 0 : ($i * $j + 1) % 100;
    }
    $graph[] = $row;
}

echo dijkstra($graph, 0), "\n";
