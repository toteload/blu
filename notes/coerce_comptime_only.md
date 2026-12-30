# Compiler abort when coercing a runtime value of a comptime-only type

Location: `coerce` in `src/specialize.c:115`, `case Coercion_comptime: Unreachable();`

Found on 2026-12-30 on branch `comptime-parameter-qualifier`. Not fixed yet.

## Reproduction

```
mod main

id := |a: i32|: i32 { a }
main := ||: i32 { id(if true do 1 else 2) }
```

- Actual: `Reach unreachable code`, panic in `coerce` at `src/specialize.c:115`.
- Expected: an error message, or ideally a working program (see "Later").

## Why the case is marked unreachable

`Coercion_comptime` means the source type is comptime-only, such as `comptime_int -> i32`.
That conversion happens on the value itself, in `eval_coerce`.
`coerce` handles known values first and returns early, so only runtime refs reach the switch.

The `Unreachable()` therefore assumes that a value of a comptime-only type is always known at comptime.
This intent is inferred from the code; the commit that added the line (`41d25cb`) does not explain it.

## Why it is reachable

A runtime block always produces an instruction ref, even when every value it breaks with is known.

1. Codegen does not know the callee's signature, so the argument has no type destination and the `if` block has no `result_type`.
2. `finalize_residual_block` infers the block's type from its breaks, which gives `comptime_int`.
3. `finish_call` coerces that instruction ref to `i32` and hits the `Unreachable()`.

`expect_runtime_types` checks for runtime values of comptime-only types, but only when the whole function is finished.
`dbg if yes() do 1 else 2` gets that far and reports the error.
A call argument is coerced before then, so it crashes first.

## Suggested fix

Report the error that `expect_runtime_types` uses instead of calling `Unreachable()`:

"A value of comptime-only type %type cannot be used at runtime"

Add the reproduction above as a snippet test in `test/snippet/error`.

## Later

The fix above still rejects `id(if true do 1 else 2)`, which users would reasonably expect to work.
Supporting it means passing the parameter type to the block before its breaks are specialized, so that each value is coerced at its `br`.
The specializer knows the callee's type before it runs the arguments, so this looks possible, but it is a separate design change.
