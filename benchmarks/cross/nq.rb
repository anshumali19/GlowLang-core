class NQueens
  def initialize(n)
    @n = n
    @count = 0
  end

  def solve
    board = Array.new(@n, -1)
    backtrack(board, 0)
    @count
  end

  def backtrack(board, row)
    if row == @n
      @count += 1
      return
    end
    @n.times do |col|
      if safe?(board, row, col)
        board[row] = col
        backtrack(board, row + 1)
        board[row] = -1
      end
    end
  end

  def safe?(board, row, col)
    row.times do |i|
      b = board[i]
      return false if b == col
      return false if (col - b).abs == row - i
    end
    true
  end
end

puts NQueens.new(10).solve
