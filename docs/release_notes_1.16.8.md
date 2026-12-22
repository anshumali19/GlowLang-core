# GlowLang 1.16.8

## New

**Buffers in C functions.** An `ffi` function can read and write a buffer's
memory directly, without a copy. Declare the parameter as `float32*`,
`float16*`, `int32*`, `int8*` or `uint8*`:

```glow
# void scale(float *x, int64_t n, float by);
let scale = lib.function("scale", ["float32*", "int64", "float"], "void")
let x = buffer.from_list([1, 2, 3, 4], "float32")
scale(x, len(x), 10)        # x is now [10, 20, 30, 40]
```

A buffer of another type raises an error. A `pointer` parameter takes a
buffer of any type, unchecked. C gets only the address, so pass the length
too: nothing checks that C stays inside the buffer. See
[Passing buffers](ffi_guide.md#passing-buffers).

## Fixes

**Endless method recursion crashed the program.** A method that calls
itself without end now raises "Maximum recursion depth exceeded" in
compiled code too, and the program can catch it. Compiled code did not
check the stacks when it called a method. 1.16.7 has this fault; older
releases were not checked.

**`glowlang build --c`: a loop whose body changed its upper bound** could
stop early. `for x from a to b` now reads `b` once, before the first
iteration, as `glowlang run` does.

**`glowlang build --c`: float arithmetic with very large numbers** could
differ from `glowlang run`. From 2^53 on, a float cannot hold every whole
number, so such a call now runs the GlowLang body instead of the C code. A
float result of zero may still print as `-0` where `glowlang run` prints
`0`.

## Not measured

The speed of a C function on a buffer against the same work in GlowLang, and
`float16` buffers through a C function that computes with them.
