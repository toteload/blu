# Review: comptime-parameter-qualifier

Review of the uncommitted changes on this branch, 2026-12-29.
The reviewer reproduced each finding with `out/blu`. None are fixed yet.

## 1. Infinite specialization after an early `break` or `continue`

Location: `src/specialize.c:1330`

Recursion on a `comptime` parameter never terminates at runtime if the base case is an early exit.
When the condition is known, a runtime `br` only skips to the end of the innermost scope, and `SIR_repeat` only advances by one instruction.
The unreachable code after the guard is still specialized, including the recursive call.

```
f := |comptime n: i32, x: i32|: i32 {
    ::b {
        if n == 0 { break ::b 1 }
        x * f(n - 1, x)
    }
}
```

- Runtime call `f(2, x)`: fails with "Function specializations are nested more than 1024 levels deep".
- `comptime f(2, 3)`: returns 9, as expected.
- `while i < x { i += 1 if n == 0 { continue } f(n - 1, x) }` fails the same way.

Suggested fix: when a jump is taken unconditionally, skip the remaining instructions of every enclosing scope up to the target, stopping at a runtime `Scope_condbr`.

## 2. Compiler abort instead of an error

Location: `src/specialize.c:461`

Passing a runtime value to a `comptime` parameter through a same-type `as` or `cast` aborts the compiler when the target type is a binding.
`coerce` returns the runtime instruction unchanged, so no IIR is emitted and the new check in `step` does not fire.
The argument's `Scope_comptime` then pops with an instruction ref as its first value and hits `Todo()`.

```
f := |comptime n: i32|: i32 { n }
g := |comptime T: type, p: i32|: i32 { f(cast(T) p) }
main := ||: i32 { g(i32, 1) }
```

- Actual: `TODO: panic in pop_finished_scopes at src/specialize.c:461`.
- Expected: "This value is not known at comptime".
- `T := comptime i32 f(as(T) p)` fails the same way.

Suggested fix: do not read or assert the start instruction's value when popping an argument scope, for example by giving comptime arguments their own scope kind. `finish_call` can then report the error.

## 3. `--print-sir` crashes on deeply nested calls

Location: `src/print.c:311`

Every `SIR_call` with argument instructions now pushes an entry on the fixed 64-entry `blocks` stack in `print_sir_chunk`, and `stack_push` asserts when it is full.
This is a regression: a build of `HEAD` prints the same program.

With `add := |a: i32, b: i32|: i32 { a + b }`, a `main` that evaluates `add(1, add(1, ...))` nested 70 deep makes `out/blu --print-sir` exit with 134 and an assertion failure.
Without the flag, the program runs fine.

Suggested fix: allocate the stack from scratch with room for the chunk's nesting, or stop indenting past the limit.
