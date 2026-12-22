# Tensors

A tensor is a fixed-size array of decimal numbers (64-bit floats) stored side
by side. The functions of the built-in `tensor` module work on whole tensors at
once, in C, and use AVX2 and FMA vector instructions when the processor has
them.

For arrays of other number types, data shared with C, or files mapped into
memory, use a [buffer](language_reference.md#buffers-buffer) instead.

## Making and filling one

```glow
let z = tensor.zeros(5)
let o = tensor.ones(5)
z[0] = 3.5
show z                 # [3.5, 0, 0, 0, 0]
show z[0], len(o)      # 3.5 5
```

`tensor.create(n)` is the same as `tensor.zeros(n)`. A tensor holds at most
10,000,000 numbers: `create`, `zeros` and `ones` give `none` for more. An index
outside the tensor gives `none` as well; it is not an error.

From a list, and back:

```glow
use "lib/tensor_utils.glow"
let t = tensor_from_list([1.0, 2.0, 3.0])
show tensor_to_list(t, 3)      # [1, 2, 3]
```

## Arithmetic

```glow
let a = tensor.ones(4)
let b = tensor.ones(4)
b[3] = 5

show tensor.add(a, b)      # [2, 2, 2, 6]
show tensor.sub(a, b)      # [0, 0, 0, -4]
show tensor.mul(a, b)      # [1, 1, 1, 5]
show tensor.dot(a, b)      # 8
```

- Each function returns a new tensor; `dot` returns one number, the sum of the
  products.
- The second tensor of `add`, `sub` and `mul` may be shorter when its length
  divides the first one's: it is then repeated. For other lengths the result is
  `none`.
- `+`, `-` and `*` do not work on tensors.

## Matrices

A matrix is a tensor that holds its rows one after another. The functions take
the number of rows and columns:

```glow
let m = tensor.zeros(6)            # 2 rows, 3 columns
every i from 0 to 5:
    m[i] = i + 1                   # [1, 2, 3, 4, 5, 6]
end

show tensor.transpose(m, 2, 3)     # [1, 4, 2, 5, 3, 6]

# (2 x 3) times (3 x 2) is a 2 x 2 matrix
show tensor.matmul(m, 2, 3, tensor.transpose(m, 2, 3), 3, 2)     # [14, 32, 32, 77]
```

`tensor.dot` is not matrix multiplication.

`tensor.reshape(t, [rows, cols])` gives a view with a shape: the same numbers,
not a copy.

```glow
let grid = tensor.reshape(m, [2, 3])
show tensor.shape(grid)            # [2, 3]
show tensor.get(grid, [1, 2])      # 6
tensor.set(grid, [0, 0], 10)
show m[0]                          # 10
```

## Speed

Adding two tensors of 1,000,000 numbers took 1.9 ms; a list comprehension that
adds two lists of the same length took 18 ms (Intel i7-14650HX, Linux under
WSL 2, best of 7 runs, 2026-12-23). A loop of your own that reads `t[i]` one at
a time does not gain from vector instructions.

There are no vector versions for ARM64: there the same functions run as plain
C. `GLOW_NO_SIMD=1` turns the vector versions off.

## Neural networks

`lib/ai.glow` trains small networks ([tutorial](glowai_tutorial.md)). For large
models or a GPU, call NumPy or PyTorch through the
[Python bridge](bridge_guide.md).
