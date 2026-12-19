<?php
class NQueens {
    private $n;
    private $count = 0;

    public function __construct($n) {
        $this->n = $n;
    }

    public function solve() {
        $board = array_fill(0, $this->n, -1);
        $this->backtrack($board, 0);
        return $this->count;
    }

    private function backtrack(&$board, $row) {
        if ($row == $this->n) {
            $this->count++;
            return;
        }
        for ($col = 0; $col < $this->n; $col++) {
            if ($this->isSafe($board, $row, $col)) {
                $board[$row] = $col;
                $this->backtrack($board, $row + 1);
                $board[$row] = -1;
            }
        }
    }

    private function isSafe(&$board, $row, $col) {
        for ($i = 0; $i < $row; $i++) {
            $b = $board[$i];
            if ($b == $col) return false;
            if (abs($col - $b) == $row - $i) return false;
        }
        return true;
    }
}

echo (new NQueens(10))->solve(), "\n";
