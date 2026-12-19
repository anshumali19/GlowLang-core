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

// BENCH_REPEAT repeats the work in one process (the energy runs use it).
const reps = Number(process.env.BENCH_REPEAT || "1");
let result = 0;
for (let r = 0; r < reps; r++) result = new NQueens(10).solve();
console.log(result);
