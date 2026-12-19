<?php
$parts = [];
$i = 0;
while ($i < 200000) {
    $parts[] = "item" . $i;
    $i++;
}
$total = 0;
foreach ($parts as $p) {
    $total += strlen($p);
}
$csv = "a,b,c,d,e,f,g,h";
$n = 0;
$i = 0;
while ($i < 50000) {
    $n += count(explode(",", $csv));
    $i++;
}
echo $total, "\n", $n, "\n";
