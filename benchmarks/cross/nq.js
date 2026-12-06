class NQueens {
    constructor(n) {
        this.n = n;
        this.count = 0;
    }

    solve() {
        const board = new Array(this.n).fill(-1);
        this.backtrack(board, 0);
        return this.count;
    }

    backtrack(board, row) {
        if (row === this.n) {
            this.count += 1;
            return;
        }
        for (let col = 0; col < this.n; col++) {
            if (this.isSafe(board, row, col)) {
                board[row] = col;
                this.backtrack(board, row + 1);
                board[row] = -1;
            }
        }
    }

    isSafe(board, row, col) {
        for (let i = 0; i < row; i++) {
            const b = board[i];
            if (b === col) return false;
            if (Math.abs(col - b) === row - i) return false;
        }
        return true;
    }
}

console.log(new NQueens(10).solve());
