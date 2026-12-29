#include "blu.h"
#include "resolver.h"
#include "specialize.h"

typedef struct ResolveEntry {
  struct ResolveEntry *parent;
  ArenaSnapshot snapshot;
  u8 is_started;
  StubKey stub;
  Specializer state;
} ResolveEntry;

typedef struct DeferredFunction {
  struct DeferredFunction *next;
  StubKey stub;
  u32 specialization_depth;
} DeferredFunction;

typedef struct {
  ResolveEntry *top;
  DeferredFunction *deferred;
} Resolver;

internal ResolveEntry *push_entry(Resolver *resolver, Arena *scratch, StubKey stub) {
  ArenaSnapshot snapshot = arena_scope_begin(scratch);
  ResolveEntry *entry = arena_push_one(ResolveEntry, scratch);

  *entry = (ResolveEntry){
    .parent = resolver->top,
    .snapshot = snapshot,
    .stub = stub,
  };

  resolver->top = entry;

  return entry;
}

internal void pop_entry(Resolver *resolver) {
  ArenaSnapshot snapshot = resolver->top->snapshot;
  resolver->top = resolver->top->parent;
  arena_scope_end(snapshot.arena, snapshot);
}

internal void push_resolve_decl_entry(SpecializerContext *ctx, Resolver *resolver, DeclarationKey decl) {
  Declaration *d = decls_extra_get_ptr(ctx->declarations, decl);
  ResolveEntry *entry = push_entry(resolver, ctx->scratch, d->data.decl.stub);

  Frame *frame = frame_push(ctx, &entry->state, d);
  frame_push_scope(ctx, frame, Scope_comptime, 0, d->data.decl.chunk.opcode_count);
}

internal b32 try_resolve_entry(ResolveContext *ctx, Resolver *resolver, SpecializerContext *sp) {
  ResolveEntry *entry = resolver->top;
  Stub *stub = compiler_get_stub(ctx->compiler, entry->stub);

  if (!entry->is_started) {
    Assert(stub->resolve_status == RESOLVE_STATUS_UNRESOLVED);
    stub->resolve_status = RESOLVE_STATUS_RESOLVING;
    entry->is_started = True;
  }

  StepResult res = run_toplevel_block(sp, &entry->state);

  switch (res.kind) {
  // This can be cleaned up by returning a different type than StepResult,
  // because next_step will never be returned.
  case Step_next_step: Panic(); // this should never be returned.
  case Step_error:
    return False;
  case Step_finished: {
    stub->resolve_status = RESOLVE_STATUS_FULLY_RESOLVED;
    stub->val = res.data.finished.val;
    pop_entry(resolver);
    return True;
  }
  case Step_resolve_declaration_value: {
    push_resolve_decl_entry(sp, resolver, res.data.resolve_decl.decl);
    return True;
  }
  case Step_register_function: {
    StubKey key = res.data.register_function.stub;
    Stub *func = compiler_get_stub(ctx->compiler, key);

    if (is_type_comptime(ctx->types, func->type_hint)) {
      func->val = values_intern_data(ctx->values, func->type_hint, &(ValueResidualFunction){0});
      func->resolve_status = RESOLVE_STATUS_FULLY_RESOLVED;
      return True;
    }

    DeferredFunction *deferred = arena_push_one(DeferredFunction, ctx->perm);
    *deferred = (DeferredFunction){
      .next = resolver->deferred,
      .stub = key,
      .specialization_depth = res.data.register_function.specialization_depth,
    };
    resolver->deferred = deferred;

    return True;
  }
  }

  Unreachable();
}

internal void clear_resolve_stack_with_error(ResolveContext *ctx, Resolver *resolver) {
  while (resolver->top) {
    compiler_get_stub(ctx->compiler, resolver->top->stub)->resolve_status = RESOLVE_STATUS_ERROR;
    pop_entry(resolver);
  }
}

internal b32 try_resolve_primary_stack(ResolveContext *ctx, Resolver *resolver, SpecializerContext *sp) {
  while (resolver->top) {
    ResolveEntry *entry = resolver->top;
    Stub *stub = compiler_get_stub(ctx->compiler, entry->stub);

    switch (stub->resolve_status) {
    case RESOLVE_STATUS_UNRESOLVED: break;
    case RESOLVE_STATUS_RESOLVING: {
      if (!entry->is_started) {
        Message_error(
          ctx->msg_sink,
          (MessageLocation){
            .kind = MessageLocation_unspecified,
            .decl_idx = entry->state.frame->decl,
          },
          string_lit("Encountered circular declaration")
        );

        clear_resolve_stack_with_error(ctx, resolver);

        return False;
      }

      break;
    }
    case RESOLVE_STATUS_FULLY_RESOLVED: Panic(); // This should never happen
    case RESOLVE_STATUS_ERROR: Panic(); // This should never happen
    }

    b32 ok = try_resolve_entry(ctx, resolver, sp);

    if (!ok) {
      clear_resolve_stack_with_error(ctx, resolver);
      return False;
    }
  }

  return True;
}

b32 resolve_declarations(ResolveContext *ctx, u32 decls_to_resolve_count, DeclarationKey *decls_to_resolve) {
  Resolver resolver = { 0 };

  SpecializerContext sp = {
    .perm = ctx->perm,
    .scratch = ctx->scratch,
    .memory = &ctx->compiler->memory,
    .msg_sink = ctx->msg_sink,
    .declarations = ctx->decls,
    .types = ctx->types,
    .values = ctx->values,
    .compiler = ctx->compiler,
  };

  b32 all_ok = True;

  for (u32 i = 0; i < decls_to_resolve_count; i++) {
    DeclarationKey decl_idx = decls_to_resolve[i];
    Declaration *decl = decls_extra_get_ptr(ctx->decls, decl_idx);
    Stub *stub = compiler_get_stub(ctx->compiler, decl->data.decl.stub);

    Assert(stub->resolve_status != RESOLVE_STATUS_RESOLVING);

    if (stub->resolve_status == RESOLVE_STATUS_ERROR || stub->resolve_status == RESOLVE_STATUS_FULLY_RESOLVED) {
      continue;
    }

    ArenaSnapshot snapshot = arena_scope_begin(ctx->scratch);

    push_resolve_decl_entry(&sp, &resolver, decl_idx);

    b32 ok = try_resolve_primary_stack(ctx, &resolver, &sp);
    if (!ok) {
      all_ok = False;
    }

    while (resolver.deferred) {
      DeferredFunction *deferred = resolver.deferred;
      resolver.deferred = deferred->next;

      ResolveEntry *entry = push_entry(&resolver, ctx->scratch, deferred->stub);
      specializer_init_function(&sp, &entry->state, deferred->stub, deferred->specialization_depth);

      b32 ok = try_resolve_primary_stack(ctx, &resolver, &sp);
      if (!ok) {
        all_ok = False;
      }
    }

    arena_scope_end(ctx->scratch, snapshot);
  }

  return all_ok;
}

