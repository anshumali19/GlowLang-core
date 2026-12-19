struct NQueens {
    n: i64,
    count: i64,
}

impl NQueens {
    fn new(n: i64) -> Self {
        NQueens { n, count: 0 }
    }

    fn solve(&mut self) -> i64 {
        let mut board = vec![-1i64; self.n as usize];
        self.backtrack(&mut board, 0);
        self.count
    }

    fn backtrack(&mut self, board: &mut Vec<i64>, row: i64) {
        if row == self.n {
            self.count += 1;
            return;
        }
        for col in 0..self.n {
            if self.is_safe(board, row, col) {
                board[row as usize] = col;
                self.backtrack(board, row + 1);
                board[row as usize] = -1;
            }
        }
    }

    fn is_safe(&self, board: &[i64], row: i64, col: i64) -> bool {
        for i in 0..row {
            let b = board[i as usize];
            if b == col || (col - b).abs() == row - i {
                return false;
            }
        }
        true
    }
}

fn main() {
    println!("{}", NQueens::new(10).solve());
}
