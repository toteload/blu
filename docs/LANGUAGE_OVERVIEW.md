# Blu

```blu
mod main

main := ||: i32 {
  dbg 0
}
```

## Syntax

```blu
// Examples for if-else

// Putting braces around the if- and else-value is optional, because `do` is used.
// If you use `do` then `else` must also be used.
msg : []u8 = if is_good_boi do "*pets*" else "No pets for you"

// `do` is not used, so braces are mandatory for the branches.
if big_problem {
  ...
} else {
  ...
}
```

```blu
// Blocks

// Blocks are used to introduce a new scope.
// Variables declared inside a scope are no longer available after the scope ends.
// The last expression of a block is returned.
// This way you can return values from a block.
// `break` can be used to return from a labeled block.
// `break` can also return a value.

// The last expression in the block (`1`) is returned.
one : i32 = { 1 }

// A label starts with `::`
two : i32 = ::b { break ::b 2 }

// Blocks are also the way to force a certain order of operations.
// Most languages use `(...)` instead for this, but Blu reserves parentheses for function calls.
a : i32 = {b + c} * d
```

## Variable scoping

```blu
mod main

main := ||: i32 {
  a : i32 = 0

  // variables may be overridden if they are in the same scope
  a : []u8 = "hello"

  {
    // error: a has already been declared in a parent scope
    a : bool = false
  }

  ...
}
```

## Comptime parameters

```blu
// The argument for a `comptime` parameter must be known at compile time.
// The function is specialized for every distinct value, and `n` no longer exists at runtime.
pow := |comptime n: i32, x: i32|: i32 {
  if n == 0 do 1 else x * pow(n - 1, x)
}

// The argument is evaluated at compile time, so `fib` does not run at runtime.
y := pow(fib(4), x)

// `comptime` is part of the function type.
f: (comptime i32, i32) i32 = pow

// Only the first 32 parameters can be `comptime`. A function can have at most 1024 parameters.

// Parameters of type `type` and `comptime_int` must be marked `comptime`.
to_i64 := |comptime T: type, x: i32|: i64 { y: T = x as(i64) y }
```

## Array literals

```blu
a: [3]i32 = .[1, 2, 3]

// The elements take their type from the destination, also when nested.
grid: [2][2]u8 = .[.[1, 2], .[3, 4]]

// Without a destination type, the element type is inferred from the elements.
b := .[x, 1]

// A literal can be used as a slice if all its elements are known at compile time.
s: []i32 = .[1, 2, 3]
```

## Builtins

`#len` can be used on arrays and slices and returns their size as a `usize`.

## Debug printing

`dbg` can be used on any value and will print it to stdout and returns the same value again.
It is used for debugging and getting output.

`dbg` is a prefix operator that binds weaker than any binary operator, so `dbg a + b` prints the sum.
Use braces to print only a part of an expression: `{dbg a} + b`.

