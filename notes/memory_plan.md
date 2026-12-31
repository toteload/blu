# Memory plan

A design for memory allocation in Blu, from a discussion on 2026-12-31. **Nothing in this file is implemented yet**, and it is a direction for now, not a final decision.

The syntax for growing arrays (`[dyn]T`, `push`), slicing (`s[1..]`), `new_on_heap`, `free`, `'global` and `in` is made up and still has to be designed.

## The problem

```blu
s: []i32 = if c do .[x, 1] else .[x, 2, 3]
```

Now this is an error, because coercing an array that is not known at comptime to a slice is not implemented. Implementing only the coercion is not enough: each array is allocated in the block of its branch, so `s` would dangle as soon as the `if` ends. Coercing after the `if` is not possible, because the branches can have different lengths. Returning a slice of a local array from a function has the same problem.

## Decisions for now

### Stacks

- Dynamic memory lives on several stacks. Their lifetimes are not tied to function frames.
- Each stack is a large reserved address range that is only committed when used, so memory never moves and slices stay valid.
- A growing array is on top of its own stack. Two arrays that grow at the same time need two stacks.
- The compiler computes how many stacks are needed. This is like register allocation, with stacks as the registers.
- A growing array that is alive during a recursive call of the function that owns it is an error, because the number of stacks would have no limit. Passing one array down is fine: remember its length, push, and cut it back.
- Arrays of growing arrays are not supported. Use indexes into one array, count first and then fill, or the heap.

### How long memory lives

- A named variable is freed at the end of its block. The compiler never extends its lifetime.
- An array literal without a name lives as long as the variable it is assigned to. This is what makes the `if` example work.
- Data that must live as long as a growing array goes in a second growing array that the programmer declares. The compiler does not add one, so memory growth is visible in the code:

```blu
add_number := |names: mut [dyn][]u8, texts: mut [dyn]u8 in names, n: i32| {
  start := #len(texts)
  format(texts, n)
  push(names, texts[start..])
}
```

### Local and `'global`

- Slices are local by default. Local memory is managed by the compiler, and a local slice never dangles unless there is a `cast`.
- `'global` means that the memory is not tied to any function or scope: constants, global variables and heap memory.
- Only `'global` slices can be stored in globals and heap objects.
- An array has no mark. It gets one when it is coerced to a slice, so constants and global variables can become either.
- `'global` memory from the heap is freed by the programmer, so it can dangle.
- Local and `'global` do not convert to each other, except when an argument does not survive the call. A `cast` in either direction means "I know what I am doing".
- For now, heap memory is just a `'global` slice, and `free` takes a `'global` slice.

### Signatures

A signature says where a reference to an argument can end up. Without a mark, nothing that refers to it survives the call.

```blu
sum        := |xs: []i32|: i32                             // nowhere
skip_first := |s: []u8 in result|: []u8 { s[1..] }         // in the result
add        := |list: mut [dyn][]u8, name: []u8 in list|    // in another argument
remember   := |name: []'global u8|                         // anywhere
```

- A missing mark is an error in the function itself. The error should say which mark to add.
- The caller checks that the argument lives at least as long as the place it ends up in.
- A result has the same local or `'global` mark as the arguments it can refer to.
- The marks are part of the function type, so they also work for function values.
- Marks are never inferred for callers. Otherwise, changing only the body of a function could break its callers.
- A function that passes its parameters on to a marked parameter needs the mark too.

## Open questions

- **Literals in loops.** A literal has one slot, so the next iteration overwrites it. That is fine for `s = .[i, 2]`, but not if an older array is still used after `keep = s`. Either an error, or a new array per iteration with memory that grows.
- **Literals pushed into a growing array**, as in `push(list, .[x, 1])` for a list of slices. By the rule for literals, this needs a second stack that is not visible in the code. An error is more consistent.
- **Results.** A function that returns a slice of a literal, or a growing array, has to put it in memory chosen by the caller. The size and the number of stacks can depend on the function.
- **How functions agree on stacks.** One idea: a hidden bitmask of free stacks plus the stacks for the result, and a growing array that knows its own stack. Function values need the highest count of all functions they can be. C does not pass the mask on, so it must be saved per thread for callbacks into Blu.
- **When a stack is free again.** The simple rule is when its growing array dies. It could already be after the last push.
- **Representation of a growing array.** A small value (pointer, length, stack) allows several in one struct, but copies must be prevented, because two copies that push overwrite each other.
- **Shrinking.** What happens to slices of a growing array when it shrinks.
- **A separate type for memory that can be freed**, postponed on purpose. It would prevent freeing constants, global variables and parts of an allocation. If it should be move-only, that has to be decided before much code copies such values.
- **Combining marks.** What the result is when it can refer to both a local and a `'global` argument. Requiring a `cast` is the strict choice.

## Suggested order

1. Give literals the lifetime of the variable they are assigned to, inside one function.
2. Decide on literals in loops.
3. Signature marks and returning slices.
4. Growing arrays and multiple stacks.
5. `'global` and the heap.

## Prior art

- [Goose](https://github.com/aardappel/goose/blob/master/docs/goose_spec.md): the closest design. It has only stacks, a stack count computed by the compiler, and one growing array on top of each. It has no heap, no runtime function pointers and no lifetime annotations. Functions are checked again for each combination of owners their callers pass in, so changing a body can break callers. It rejects the `if` example. Its [survey of prior art](https://github.com/aardappel/goose/blob/master/docs/design/prior_art.md) covers much more.
- [ML Kit](https://elsman.com/mlkit/pdf/retro.pdf): the compiler infers regions, and results go in regions chosen by the caller. Known weakness: memory is often kept too long.
- [Cyclone](https://www.cs.umd.edu/projects/PL/cyclone/scp.pdf): regions combined with memory that is freed individually.
- [OCaml at Jane Street](https://blog.janestreet.com/oxidizing-ocaml-locality/): `local` and `global`. There, global converts to local freely, because the garbage collector keeps it alive.
- Rust: a literal that initializes a `let` lives as long as the variable, also through `if` branches. Assigning it to an existing variable does not extend it.
- [GNAT](https://docs.adacore.com/live/wave/gnat_ugx/html/gnat_ugx/gnat_ugx/the_stacks.html): a secondary stack for results whose size the caller does not know.
- [OpenCL](https://www.intel.com/content/www/us/en/developer/articles/technical/the-generic-address-space-in-opencl-20.html): before 2.0, every pointer needed an address space and functions had to be duplicated. This is why unmarked has to be usable for all memory.
