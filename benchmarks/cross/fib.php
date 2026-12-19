<?php
function fib($n) {
    if ($n < 2) return $n;
    return fib($n - 1) + fib($n - 2);
}

$total = 0;
for ($i = 0; $i < 30; $i++) {
    $total += fib($i);
}
echo $total, "\n";
