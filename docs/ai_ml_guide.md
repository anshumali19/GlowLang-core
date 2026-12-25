# Machine learning with GlowLang

What is there, and which part to use:

| You want to | Use |
|---|---|
| multiply matrices and add large arrays | the built-in `tensor` module: [tensors](tensor_guide.md) |
| see how a network learns, or train a small one | `lib/ai.glow`: [a small neural network](glowai_tutorial.md) |
| work with tables, vectors and classic models | `glowframe`, `glownum`, `glowlearn`: [AI libraries](ai_libraries.md) |
| build a network with automatic gradients | `glowgrad`: [AI libraries](ai_libraries.md) |
| use NumPy, PyTorch or a model from Hugging Face | Python, through the [bridge](bridge_guide.md) |

The GlowLang libraries run on one CPU core and suit learning, small data and
small models. Large models and GPUs are Python's side of the bridge. (A build
with NVIDIA's `nvcc` can also place tensors on a GPU; the downloads are not
built that way.)

## Automatic differentiation in 30 lines

Training needs to know how the result changes when an input changes. A *dual
number* carries both: a value, and its rate of change. This is the smallest
working form of the idea behind `glowgrad`:

```glow
blueprint Dual:
    action init(val, grad):
        self.val = val
        self.grad = grad
    end

    action add(other):
        give back Dual(self.val + other.val, self.grad + other.grad)
    end

    action mul(other):
        give back Dual(self.val * other.val, self.val * other.grad + self.grad * other.val)
    end
end

# f(x) = x * x + 3 * x at x = 2. The rate of change of x itself is 1.
let x = Dual(2.0, 1.0)
let three = Dual(3.0, 0.0)
let f = x.mul(x).add(three.mul(x))

show "f(2) =", f.val          # 10
show "f'(2) =", f.grad        # 7, which is 2 * 2 + 3
```

## Preparing data

Networks learn better from numbers of similar size. `lib/tensor_utils.glow`
scales them:

```glow
use "lib/tensor_utils.glow"

let ages = tensor_from_list([10.0, 25.0, 5.0, 45.0])
show tensor_min_max_normalize(ages, 4)      # [0.125, 0.5, 0, 1]
show tensor_mean(ages, 4)                   # 21.25
show tensor_std(ages, 4)                    # 15.56
```

`lib/csv.glow` reads CSV files, and `glowframe` keeps them as tables.

## Speed

- One call on a whole tensor is faster than a loop over its numbers: see
  [the measurement](tensor_guide.md#speed).
- `lib/ai.glow` is written in GlowLang and loops over the numbers one by one.
  It is made to be read, not to be fast.
- To load several files or web pages at once, use
  [threads](async_guide.md); to compute on several cores, use
  [workers](process_guide.md#using-every-core-import-parallel).

Two finished examples are in
`APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/`: `webapps/churn-predictor/`
(a prediction API with a web page) and
`softwares/systems-and-ml/csv_ai_training.glow`.
