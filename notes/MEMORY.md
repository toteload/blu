# Project memory

Design decisions and preferences that the code does not show on its own.
Anything not implemented yet is marked as planned. Never describe planned work as if it already exists.

## IR design

- Keep the opcode set minimal and orthogonal. Every opcode must express something the others cannot. Do not add convenience or fused opcodes unless asked.
- Split an opcode when the split carries real semantics, such as "can fail" vs "cannot fail" (`int_extend` vs `int_cast_check`).
- IIR should lower cleanly to C/LLVM.
- There is no aggregate opcode in IIR. An array literal with runtime items becomes `alloc`, an `index_ptr` and `store` per item, then `load`. This was chosen over an `IIR_array` opcode.
- Planned, not implemented yet: no IIR instruction has an array type, so arrays are never loaded as a whole. They are only handled by address and copied with an explicit `copy dst, src`. `slice ptr, len` builds a slice, and `index_ptr` also accepts slices, which replaces `index`. Slices are still loaded as values, like Zig does.
  - A slice of a `mut` array must be a view of that array. Any other use of a `mut` array as a value copies it.
- Present new IR formats for review before writing lowering or interpreter code.

## Interpreter

- The interpreter runs IIR directly. The separate bytecode layer was dropped on purpose; being slower than a bytecode interpreter is accepted. Do not reintroduce a bytecode layer.
- The interpreter is runtime-only. It never runs comptime code.
- Memory should be reclaimed at scope boundaries, not held in compiler-lifetime arenas.
- Planned, not implemented yet:
  - Runtime memory uses 8-byte host addresses instead of `ValuePointer`, so its layout matches C exactly. Runtime memory regions must never move once addresses into them exist.
  - Calling C functions through libffi (`dlopen`/`dlsym`, `LoadLibraryW`/`GetProcAddress` on Windows). The goal is to call any C function, including structs by value, so do not restrict the signatures that can cross the boundary.
- See `notes/iir_plan.md`.

## Memory allocation

- Planned, not implemented yet: dynamic memory on several stacks that are not tied to function frames, growing arrays, `'global` slices, and marks in signatures for where a reference can end up. See `notes/memory_plan.md`.

## Values and refs

- Refs share a 2-bit tag in the top bits: ValueKey, ValueOffset or InstructionOffset. IRef, SRef and ValueRef can be combined.
- A pointer is `ValuePointer { base, offset }`, in comptime, interned and (for now) runtime memory. Comptime and interned memory keep it permanently, which keeps comptime target-independent and safe; do not use `void *` pointers there. Runtime memory is planned to switch to host addresses (see Interpreter).
- Interned values hold canonical bytes, so a pointer inside an interned value is always a ValueKey, never an offset or an address.
- Planned, not implemented yet: once runtime memory uses host addresses, an interned value without pointers is used in place at runtime, and one with pointers is materialized once into runtime memory with its pointers relocated to addresses, like a linker does for static data. These will be the only per-key copies.
- `mut` globals live in a preallocated region. The specializer records emitted `IIR_global` instructions, and after specialization `compiler.c` allocates only the referenced `mut` globals and patches the offsets.
- Writing through a slice requires `[]mut T`. A literal copied into a `[]mut` local gets fresh memory, so it is valid.

## Comptime

- The specializer is the comptime engine. Comptime code is never specialized to IIR and then interpreted.
- Comptime code never calls C. Comptime access to the outside world will go through explicit compiler builtins; none exist yet.
- Comptime function calls run in the specializer and push onto its explicit frame list, never C recursion. Nesting deeper than `MAX_COMPTIME_CALL_DEPTH` is an error, so deep comptime recursion cannot crash the compiler.
- `Scope_comptime` rewinds `compiler->memory` when popped. The frame of a comptime call holds the snapshot of `compiler->scratch` from before the call, and `SIR_ret` rewinds to it; resolve entries rewind `scratch` for all other frames. Anything that must outlive a call may not be allocated in scratch during that call. This is why `DeferredFunction` entries are allocated in `perm` and why frames and resolve entries are linked lists instead of segment lists, which keep freed segments as capacity.
- `comptime` on a parameter belongs to the binding, not to the type: there is no type `comptime i32`. It is part of the function type, as the bitmap `comptime_params`, so only the first `MAX_COMPTIME_PARAM_COUNT` (32) parameters can be `comptime`. Functions can have up to `MAX_PARAM_COUNT` (1024) parameters; C functions with many parameters must stay callable. The AST, SIR and `TypeFunction` all use the same bitmap.
- A parameter of a comptime-only type (`type`, `comptime_int`) must be marked `comptime` explicitly. This was chosen over making it implicit.
- An argument for a `comptime` parameter is evaluated at comptime without writing `comptime` at the call. Codegen does not know the callee's signature, so the argument instructions follow `SIR_call` and the specializer picks the mode per argument.
- The scope of an argument or stored value holds its `destination_type`, and `SIR_destination_type` evaluates to it, like `SIR_return_type` does for functions. This is why the value instructions of `SIR_store` follow it, like the arguments of `SIR_call`.
- Codegen only emits `SIR_destination_type` for expressions that use a destination type, see `gen_scoped_value`. A new kind of expression that uses one must be added there.
- The value of a `break` gets the `result_type` of the block it jumps to as its destination type.
- SIR has no capture instruction. Using a runtime value at comptime is caught in `step`: an instruction in a comptime scope may not emit IIR.
- A runtime call with `comptime` parameters calls a specialization without those parameters. Every specialization has its own stub. Nesting deeper than `MAX_SPECIALIZATION_DEPTH` is an error.
- An `if` with a comptime-known condition only specializes the branch that is taken, also at runtime. Recursion on a `comptime` parameter depends on this. Errors in the other branch are not reported.
- A function with a `comptime` parameter or comptime-only return type is itself comptime-only. Its stub resolves to a function value with a nil `ResidualFunctionKey`, and its body is only checked when it is called. With a comptime-only return type it cannot be called from runtime code at all.
- Planned, not implemented yet: dependent signatures, such as `|comptime T: type, x: T|: T`.
- `Compiler.calls` is one cache for both comptime call results and specializations. The key holds the function, the `CallKind`, and the known arguments (nil for runtime arguments). The value is the result, or the stub of the specialization. Memoizing is only valid because comptime code is pure; a builtin with side effects must not be cached.
- Planned, not implemented yet: an evaluation quota (an infinite comptime loop still hangs the compiler).
- Comptime locals live in `compiler->memory` as offset refs. Each comptime scope snapshots and restores that memory.
- Values are interned only when they escape, and escaping memory is frozen (deep-interned). Escape detection does not exist yet because there is no address-of syntax.
- There are no top-level comptime mutable variables.
- Immutable locals are bindings, like params, and whether they are comptime is inferred.
- A `mut` local of a comptime-only type at runtime is an error. Explicit `comptime mut` is planned for later.
- Do not default `comptime_int` to `i64`; this was explicitly rejected.

## Nil, never and unknown

- `TypeKey` 0 means "unknown, still to be inferred" (omitted annotations, unification). It never means "nothing".
- "Nothing" is the type `TYPE_NIL`, and its only value is `VAL_NIL_NIL`. `VAL_TYPE_NIL` is the type `nil` as a value of type `type`; do not use it to mean "no value".
- A function's return type is always a real type after its signature is finalized. A function that returns nothing has return type `nil`.
- A block with no breaks never falls through, so its type is `never`. `never` coerces to any type, so it also unifies with any type.
- `br` and `repeat` have type `never`. An assignment expression has the value `VAL_NIL_NIL`.
- An `if` without `else` has type `nil`; the `then` value is discarded.
- Every executed SIR instruction records its type in `inst_types`. `get_sref_type` asserts on a missing type.
- Every emitted IIR instruction has a type. `condbr`, `br` and `repeat` have type `never`. The interpreter's `layout_of` asserts on a missing type.

## Naming

- `TokenIndex` and `InstructionIndex` are plain offsets and never optional. Never treat 0 as "no location".
- Every other u32 handle is a `*Key` type from `key.h`, with 0 as nil. Use the `Key` suffix for new opaque handles.
