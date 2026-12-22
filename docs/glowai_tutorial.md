# A small neural network

`lib/ai.glow` is a neural-network library written in GlowLang, for learning
how training works and for small models. It runs on one CPU core. For large
models or a GPU, call PyTorch through the [Python bridge](bridge_guide.md).

This page trains two networks. [tensor_guide.md](tensor_guide.md) explains
tensors, which hold the numbers.

## Learn a line

The network sees four points of `y = 2x + 1` and has to find the 2 and the 1:

```glow
use "lib/ai.glow"

let xs = []
let ys = []
for each x in [0.0, 1.0, 2.0, 3.0]:
    xs.push(list_to_tensor([x]))
    ys.push(list_to_tensor([2 * x + 1]))
end

let net = NeuralNet([1, 1])                  # one number in, one number out
let training = TrainingLoop(net, Optimizer(0.05), LossFunction("mse"))
training.train(xs, ys, 200, 1)               # 200 rounds, 1 output

show round(net.predict(list_to_tensor([10.0]))[0], 2)      # 21
```

- `NeuralNet([1, 1])` has one layer. `NeuralNet([10, 8, 1])` would take 10
  numbers, pass them through a hidden layer of 8 and give 1.
- `Optimizer(0.05)` changes the weights after every example by 0.05 times the
  gradient. A larger number learns faster, until the loss grows instead of
  shrinking.
- `LossFunction("mse")` is the mean squared error. `"cross_entropy"` is for
  yes-or-no answers.
- `train` prints the loss every 10 rounds and returns the loss of every round.

## Learn yes or no

A layer can end with `"relu"`, `"sigmoid"` or `"tanh"`. A sigmoid gives a number
between 0 and 1, which suits a yes-or-no answer. This one learns "or":

```glow
use "lib/ai.glow"

let inputs = [[0.0, 0.0], [0.0, 1.0], [1.0, 0.0], [1.0, 1.0]]
let answers = [0.0, 1.0, 1.0, 1.0]

let net = NeuralNet([2, 1])
net.set_layer_activation(0, "sigmoid")
let training = TrainingLoop(net, Optimizer(0.5), LossFunction("cross_entropy"))
training.train([list_to_tensor(x) for each x in inputs], [list_to_tensor([a]) for each a in answers], 500, 1)

for each x in inputs:
    show x, net.predict(list_to_tensor(x))[0] > 0.5
end
```

It ends with:

```
[0, 0] false
[0, 1] true
[1, 0] true
[1, 1] true
```

## Save and load

```glow
save_model(net, "or.json")

let copy = NeuralNet([2, 1])            # the same shape
load_model(copy, "or.json")
```

The file holds the weights as JSON.

## Other helpers

| Function | What it does |
|---|---|
| `normalize_tensor(t, n)` | shifts and scales to mean 0 and standard deviation 1 |
| `min_max_normalize(t, n)` | scales to the range 0 to 1 |
| `one_hot_encode(value, classes)` | a tensor of zeros with a 1 at `value` |
| `list_to_tensor(list)`, `tensor_to_list(t, n)` | conversions |

`lib/tensor_utils.glow` has `tensor_mean`, `tensor_variance`, `tensor_softmax`
and similar functions. For larger networks with automatic gradients there is
`lib/glowgrad.glow`: [ai_libraries.md](ai_libraries.md) describes it and the
other data libraries.
