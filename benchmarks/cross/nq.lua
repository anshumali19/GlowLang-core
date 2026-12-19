local NQueens = {}
NQueens.__index = NQueens

function NQueens.new(n)
    return setmetatable({ n = n, count = 0 }, NQueens)
end

function NQueens:solve()
    local board = {}
    for i = 0, self.n - 1 do board[i] = -1 end
    self:backtrack(board, 0)
    return self.count
end

function NQueens:backtrack(board, row)
    if row == self.n then
        self.count = self.count + 1
        return
    end
    for col = 0, self.n - 1 do
        if self:is_safe(board, row, col) then
            board[row] = col
            self:backtrack(board, row + 1)
            board[row] = -1
        end
    end
end

function NQueens:is_safe(board, row, col)
    for i = 0, row - 1 do
        local b = board[i]
        if b == col then return false end
        if math.abs(col - b) == row - i then return false end
    end
    return true
end

print(NQueens.new(10):solve())
