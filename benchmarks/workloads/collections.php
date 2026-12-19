<?php
$l = [];
$i = 0;
while ($i < 1000000) {
    $l[] = $i * 2;
    $i++;
}
$s = 0;
foreach ($l as $x) {
    $s += $x;
}
$d = [];
$i = 0;
while ($i < 200000) {
    $d["k" . $i] = $i;
    $i++;
}
$hits = 0;
$i = 0;
while ($i < 200000) {
    if ($d["k" . $i] == $i) {
        $hits++;
    }
    $i++;
}
echo $s, "\n", $hits, "\n";
