#include "specialize.h"
#include "sir.h"
#include "iir.h"
#include "eval.h"

#define SEGMENTLIST_NAME BREAK_LIST_NAME
#define SEGMENTLIST_TYPE BREAK_LIST_TYPE
#define SEGMENTLIST_MIN_SIZE_LOG2 BREAK_LIST_MIN_SIZE_LOG_2
#define SEGMENTLIST_SEGMENT_COUNT BREAK_LIST_SEGMENT_COUNT
#define SEGMENTLIST_FUNCTION_PREFIX breaks
#define SEGMENTLIST_LINKAGE internal
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

#define SEGMENTLIST_NAME SCOPE_STACK_NAME
#define SEGMENTLIST_TYPE SCOPE_STACK_TYPE
#define SEGMENTLIST_MIN_SIZE_LOG2 SCOPE_STACK_MIN_SIZE_LOG_2
#define SEGMENTLIST_SEGMENT_COUNT SCOPE_STACK_SEGMENT_COUNT
#define SEGMENTLIST_FUNCTION_PREFIX scopes
#define SEGMENTLIST_LINKAGE internal
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

extern Allocator const cstd_allocator;

internal StepResult pop_finished_scopes(SpecializerContext *ctx, Specializer *state);
internal StepResult finish_call(SpecializerContext *ctx, Specializer *state, InstructionOffset pc);
internal b32 finish_store(SpecializerContext *ctx, Specializer *state, InstructionOffset pc, TypeKey type);

internal void store_inst_value(Frame *f, InstructionOffset idx, IRef val);
internal void store_inst_type(Frame *f, InstructionOffset idx, TypeKey type);

internal IRef load_inst_value(Frame *f, InstructionOffset inst) {
  return f->inst_map[inst];
}

internal TypeKey get_value_type(SpecializerContext *ctx, ValueKey key);
internal TypeKey get_sref_type(SpecializerContext *ctx, Frame *f, SRef ref);
internal TypeKey get_iref_type(SpecializerContext *ctx, Specializer *sp, IRef ref);

internal b32 finalize_residual_block(SpecializerContext *ctx, IIrBuilder *builder, Frame *f, Scope *block);
internal InstructionOffset function_body_start(SIrChunk *chunk, InstructionOffset func);
internal b32 finalize_function_signature(SpecializerContext *ctx, Specializer *state, TypeKey *type_signature);

void specializer_init_function(SpecializerContext *ctx, Specializer *state, StubKey stub_key, u32 specialization_depth);

internal IRef resolve(Frame *f, SRef ref);

internal InstructionOffset expect_residual_at_instruction_index(Frame *f, InstructionOffset inst);
internal b32 expect_comptime_value_or_nil(SpecializerContext *ctx, Specializer *state, SRef ref, ValueKey *out);
internal b32 expect_some_comptime_value(SpecializerContext *sp, Specializer *state, SRef ref, ValueKey *out);
internal b32 _get_value_expect_type(SpecializerContext *sp, Specializer *state, ValueKey val, TypeKey *out);
internal b32 expect_some_type_value(SpecializerContext *sp, Specializer *state, SRef ref, TypeKey *out);
internal b32 expect_type_value_or_nil(SpecializerContext *sp, Specializer *state, SRef ref, TypeKey *out);
internal ValueKey val_from_type(SpecializerContext *ctx, TypeKey t);
internal ValueKey val_from_usize(SpecializerContext *ctx, usize x);
internal ValueKey create_value_pointer(SpecializerContext *sp, ValueKey idx);

// ---

internal b32 coerce(SpecializerContext *ctx, Specializer *sp, IRef ref, TypeKey dst, InstructionOffset pc, IRef *res) {
  MessageLocation loc = {
    .kind = MessageLocation_ir_instruction,
    .decl_idx = sp->frame->decl,
    .data.offset = pc,
  };

  if (iref_is_nil(ref)) {
    Message_error(ctx->msg_sink, loc, string_lit("Expected a value of type %type"), dst);
    return False;
  }

  if (iref_is_some_value(ref)) {
    TypeKey from = get_value_type(ctx, iref_to_value(ref));
    if (key_eq(from, dst)) {
      *res = ref;
      return True;
    }

    ValueKey val_res;
    u32 err = eval_coerce(ctx->types, ctx->values, dst, iref_to_value(ref), &val_res);
    if (err == CoerceResult_comptime_int_value_out_of_range) {
      Message_error(ctx->msg_sink, loc, string_lit("Value of comptime_int does not fit in the destination type %type"), dst);
      return False;
    }

    if (err == CoerceResult_invalid_coercion_types) {
      Message_error(ctx->msg_sink, loc, string_lit("Cannot coerce value of type %type to type %type"), from, dst);
      return False;
    }

    *res = iref_from_value(val_res);
    return True;
  }

  TypeKey from = get_iref_type(ctx, sp, ref);
  if (key_is_nil(from)) {
    TodoMsg("coerce a runtime value whose type is unknown");
  }

  switch (Cast(CoercionResult, classify_type_coercion(ctx->types, dst, from))) {
  case Coercion_identical_types:
    *res = ref;
    return True;

  case Coercion_int_widen: {
    IIrBuilder *builder = &sp->function.builder;
    InstructionOffset inst = iir_builder_add(builder, IIR_int_extend, sp->frame->chunk->sources[pc]);
    iir_builder_set_data(builder, inst, iref_to_u32(ref));
    iir_builder_set_type(builder, inst, dst);
    *res = iref_from_instruction(inst);
    return True;
  }

  case Coercion_array_to_slice:
    Message_error(ctx->msg_sink, loc, string_lit("Coercing a runtime array of type %type to type %type is not supported yet"), from, dst);
    return False;

  case Coercion_comptime:
    Message_error(ctx->msg_sink, loc, string_lit("A value of comptime-only type %type cannot be used at runtime"), from);
    return False;

  case Coercion_invalid:
    Message_error(ctx->msg_sink, loc, string_lit("Cannot coerce value of type %type to type %type"), from, dst);
    return False;
  }

  Unreachable();
}

// --- Scope

b8 scope_kind_is_comptime(ScopeKind kind) {
  switch (kind) {
  case Scope_block:
  case Scope_condbr:
  case Scope_function:
  case Scope_call:
  case Scope_arg:
  case Scope_store:
    return False;
  case Scope_comptime:
  case Scope_comptime_arg:
  case Scope_comptime_store:
  case Scope_comptime_function:
  case Scope_comptime_call:
  case Scope_signature_of_function:
    return True;
  }
}

Scope *find_scope(ScopeStack *scopes, InstructionOffset start_of_block) {
  for (u32 i = scopes->len; i-- > 0;) {
    Scope *s = scopes_ptr_at_unchecked(scopes, i);
    if (s->start == start_of_block) {
      return s;
    }
  }

  Panic();
}

// --- Frame

Frame *frame_push(SpecializerContext *ctx, Specializer *state, Declaration *decl) {
  SIrChunk *chunk = &decl->data.decl.chunk;
  Frame *f = arena_push_one(Frame, ctx->scratch);

  *f = (Frame){
    .caller = state->frame,
    .decl = decl->idx,
    .chunk = chunk,
    .inst_map = arena_push_array(IRef, ctx->scratch, chunk->opcode_count),
    .inst_types = arena_push_array(TypeKey, ctx->scratch, chunk->opcode_count),
  };

  memset(f->inst_map, 0, chunk->opcode_count * sizeof(IRef));
  memset(f->inst_types, 0, chunk->opcode_count * sizeof(TypeKey));

  state->frame = f;
  state->frame_count += 1;

  return f;
}

void frame_pop(Specializer *state) {
  Frame *f = state->frame;

  while (!scopes_is_empty(&f->scopes)) {
    frame_pop_scope(f);
  }

  state->frame = f->caller;
  state->frame_count -= 1;
}

b32 frame_is_comptime(Frame *frame) {
  return scope_kind_is_comptime(scopes_peek_ptr_unchecked(&frame->scopes)->scope_kind);
}

Scope *frame_push_scope(SpecializerContext *ctx, Frame *frame, ScopeKind kind, InstructionOffset start, u32 count) {
  Scope *span = scopes_push(&frame->scopes, ctx->scratch);

  *span = (Scope){
    .scope_kind = kind,
    .start = start,
    .end = start + count,
    .pc = start + 1,
  };

  if (kind == Scope_comptime) {
    span->data.comptime.memory_snapshot = arena_scope_begin(ctx->memory);
  }

  return span;
}

Scope frame_pop_scope(Frame *frame) {
  Scope *top = scopes_peek_ptr_unchecked(&frame->scopes);
  if (top->scope_kind == Scope_comptime) {
    ArenaSnapshot snapshot = top->data.comptime.memory_snapshot;
    arena_scope_end(snapshot.arena, snapshot);
  }

  return scopes_pop(&frame->scopes);
}

Scope *frame_get_func_scope(Frame *f) {
  Scope *s = scopes_ptr_at_unchecked(&f->scopes, 0);
  Assert(s->scope_kind == Scope_function || s->scope_kind == Scope_comptime_function);
  return s;
}

// ---

internal void store_inst_value(Frame *f, InstructionOffset idx, IRef val) {
  f->inst_map[idx] = val;
}

internal void store_inst_type(Frame *f, InstructionOffset idx, TypeKey type) {
  f->inst_types[idx] = type;
}

internal TypeKey get_value_type(SpecializerContext *ctx, ValueKey key) {
  Assert(key_is_some(key));

  Value *v = values_get(ctx->values, key);
  Type *t = types_get(ctx->types, v->type);

  if (t->kind == Type_stub) {
    Stub *stub = compiler_get_stub(ctx->compiler, Cast(ValueStubRef*, v->data)->stub);
    return stub->type_hint;
  }

  return v->type;
}

internal void store_inst_comptime(SpecializerContext *ctx, Frame *f, InstructionOffset idx, ValueKey val) {
  store_inst_value(f, idx, iref_from_value(val));
  store_inst_type(f, idx, get_value_type(ctx, val));
}

internal TypeKey get_sref_type(SpecializerContext *ctx, Frame *f, SRef ref) {
  if (sref_is_some_value(ref)) {
    return get_value_type(ctx, sref_to_value(ref));
  }

  TypeKey type = f->inst_types[sref_to_instruction(ref)];
  ttld_assert_safe(key_is_some(type));
  return type;
}

internal TypeKey get_iref_type(SpecializerContext *ctx, Specializer *sp, IRef ref) {
  if (iref_is_some_value(ref)) {
    return get_value_type(ctx, iref_to_value(ref));
  }

  return iir_builder_get_type(&sp->function.builder, iref_to_instruction(ref));
}

internal b32 finalize_residual_block(SpecializerContext *ctx, IIrBuilder *builder, Frame *f, Scope *scope) {
  Assert(scope->scope_kind == Scope_block);
  InstructionOffset residual = scope->data.block.residual;
  TypeKey result_type = scope->data.block.result_type;
  BreakList *breaks = &scope->data.block.breaks;

  iir_builder_set_data(builder, residual, iir_builder_offset(builder, residual));

  if (key_is_some(result_type)) {
    f->inst_types[scope->start] = result_type;
    iir_builder_set_type(builder, residual, result_type);
    return True;
  }

  TypeKey type_unified = TYPE_NEVER;
  u32 err = UnifyResult_ok;

  for (u32 i = 0; i < breaks->len; i++) {
    SIrBr *br = sir_chunk_extra(f->chunk, breaks_at_unchecked(breaks, i));
    TypeKey t = get_sref_type(ctx, f, br->value);

    err = eval_unify(ctx->scratch, ctx->types, type_unified, t, &type_unified);

    switch (Cast(UnifyResult, err)) {
    case UnifyResult_ok:
    case UnifyResult_type_is_incomplete:
      continue;
    case UnifyResult_types_cannot_be_unified:
      Todo();
    }
  }

  if (err == UnifyResult_types_cannot_be_unified) {
    Todo();
  }

  if (err == UnifyResult_type_is_incomplete && !key_is_nil(type_unified)) {
    // partially complete type
    Todo();
  }

  f->inst_types[scope->start] = type_unified;

  iir_builder_set_type(builder, residual, type_unified);

  return True;
}

// A value-index ref is already a comptime value; an instruction-index ref is the result recorded
// for that instruction in the current frame.
// The returned IrRef can be either a value or an instruction index that maps to a residual
// instruction.
internal IRef resolve(Frame *f, SRef ref) {
  if (sref_is_value(ref)) {
    return iref_from_value(sref_to_value(ref));
  }

  return f->inst_map[sref_to_instruction(ref)];
}

internal InstructionOffset expect_residual_at_instruction_index(Frame *f, InstructionOffset inst) {
  IRef res = f->inst_map[inst];

  Assert(iref_is_instruction(res));

  return iref_to_instruction(res);
}

internal b32 expect_runtime_types(SpecializerContext *ctx, IIrBuilder *builder) {
  for (InstructionOffset i = 0; i < builder->kinds.len; i++) {
    TypeKey type = iir_builder_get_type(builder, i);
    if (key_is_nil(type) || !is_type_comptime(ctx->types, type)) {
      continue;
    }

    AstAndSourceKey src = sourcelist_at_unchecked(&builder->ast_source, i);
    Message_error(
      ctx->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ast_index,
        .source_idx = src.source_idx,
        .data.ast_index = src.ast_idx,
      },
      string_lit("A value of comptime-only type %type cannot be used at runtime"),
      type
    );

    return False;
  }

  return True;
}

internal void skip_unreachable(Frame *f) {
  Scope *s = scopes_peek_ptr_unchecked(&f->scopes);

  while (s->scope_kind == Scope_call || s->scope_kind == Scope_arg || s->scope_kind == Scope_comptime_arg || s->scope_kind == Scope_store) {
    frame_pop_scope(f);
    s = scopes_peek_ptr_unchecked(&f->scopes);
  }

  s->pc = s->end;
}

internal StepResult pop_finished_scopes(SpecializerContext *ctx, Specializer *state) {
  IIrBuilder *builder = &state->function.builder;
  Frame *f = state->frame;

  ValueKey last_value = {0};

  while (!scopes_is_empty(&f->scopes)) {
    Scope *span = scopes_peek_ptr_unchecked(&f->scopes);

    if (span->pc < span->end) {
      return (StepResult){ .kind = Step_next_step };
    }

    switch (Cast(ScopeKind, span->scope_kind)) {
    case Scope_signature_of_function: {
      TypeKey type_signature;
      b32 ok = finalize_function_signature(ctx, state, &type_signature);

      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }

      Stub *stub = compiler_get_stub(ctx->compiler, span->data.signature_of_function.stub);
      stub->type_hint = type_signature;
      store_inst_type(f, span->start, type_signature);

      frame_pop_scope(f);

      return (StepResult){
        .kind = Step_register_function,
        .data.register_function = {
          .stub = span->data.signature_of_function.stub,
          .specialization_depth = state->specialization_depth,
        },
      };
    } break;

    case Scope_function: {
      if (!expect_runtime_types(ctx, builder)) {
        return (StepResult){ .kind = Step_error };
      }

      ResidualFunction *func;
      ResidualFunctionKey key = compiler_add_function(ctx->compiler, &func);

      iir_builder_flatten(builder, ctx->perm, &func->chunk);

      ValueResidualFunction data = { .key = key };
      last_value = values_intern_data(ctx->values, span->data.function.function_type, &data);

      frame_pop_scope(f);
    } break;

    case Scope_comptime_function: Unreachable();

    case Scope_arg:
    case Scope_comptime_arg: {
      frame_pop_scope(f);
    } break;

    case Scope_call:
    case Scope_comptime_call: {
      InstructionOffset call = span->start;
      frame_pop_scope(f);

      StepResult res = finish_call(ctx, state, call);
      if (res.kind != Step_next_step) {
        return res;
      }

      f = state->frame;
    } break;

    case Scope_store:
    case Scope_comptime_store: {
      InstructionOffset store = span->start;
      TypeKey type = span->data.destination_type;
      frame_pop_scope(f);

      if (!finish_store(ctx, state, store, type)) {
        return (StepResult){ .kind = Step_error };
      }
    } break;

    case Scope_block: {
      b32 ok = finalize_residual_block(ctx, builder, f, span);
      if (!ok) {
        Todo();
      }

      b32 never_runs_to_end_of_block = span->data.block.breaks.len == 0;
      frame_pop_scope(f);

      if (never_runs_to_end_of_block) {
        skip_unreachable(f);
      }
    } break;

    case Scope_condbr: {
      SIrCondbr *condbr = sir_chunk_extra(f->chunk, span->start);

      IIrCondbr *data = iir_builder_push_data(builder, expect_residual_at_instruction_index(f, span->start), IIrCondbr);
      *data = (IIrCondbr){
        .cond = resolve(f, condbr->cond),
        .otherwise = builder->kinds.len,
      };

      frame_pop_scope(f);
    } break;

    case Scope_comptime: {
      IRef r = load_inst_value(f, span->start);
      if (iref_is_instruction(r)) {
        Todo();
      }
      last_value = iref_to_value(r);
      frame_pop_scope(f);
    } break;
    }
  }

  return (StepResult){
    .kind = Step_finished,
    .data.finished = { .val = last_value },
  };
}

internal b32 expect_comptime_value_or_nil(SpecializerContext *ctx, Specializer *state, SRef ref, ValueKey *out) {
  Frame *f = state->frame;

  IRef x = resolve(f, ref);

  if (iref_is_value(x)) {
    *out = iref_to_value(x);
    return True;
  }

  Scope *s = scopes_peek_ptr_unchecked(&f->scopes);

  Message_error(
    ctx->msg_sink,
    (MessageLocation){
      .kind = MessageLocation_ir_instruction,
      .decl_idx = state->frame->decl,
      .data.offset = s->pc,
    },
    string_lit("This value is not known at comptime")
  );

  return False;
}

internal b32 expect_some_comptime_value(SpecializerContext *sp, Specializer *state, SRef ref, ValueKey *out) {
  Frame *f = state->frame;

  ValueKey idx;
  b32 ok = expect_comptime_value_or_nil(sp, state, ref, &idx);
  if (!ok) {
    return False;
  }

  if (key_is_nil(idx)) {
    Scope *s = scopes_peek_ptr_unchecked(&f->scopes);
    Message_error(
      sp->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ir_instruction,
        .decl_idx = state->frame->decl,
        .data.offset = s->pc,
      },
      string_lit("Value may not be omitted")
    );

    return False;
  }

  *out = idx;

  return True;
}

internal b32 _get_value_expect_type(SpecializerContext *sp, Specializer *state, ValueKey val, TypeKey *out) {
  Frame *f = state->frame;

  Value *v = values_get(sp->values, val);

  if (!key_eq(v->type, TYPE_TYPE)) {
    Scope *s = scopes_peek_ptr_unchecked(&f->scopes);
    Message_error(
      sp->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ir_instruction,
        .decl_idx = state->frame->decl,
        .data.offset = s->pc,
      },
      string_lit("Expected a type, but got something else")
    );

    return False;
  }

  *out = *Cast(TypeKey *, v->data);

  return True;
}

internal b32 expect_some_type_value(SpecializerContext *sp, Specializer *state, SRef ref, TypeKey *out) {
  ValueKey val;
  b32 ok = expect_some_comptime_value(sp, state, ref, &val);
  if (!ok) {
    return False;
  }

  TypeKey t;
  ok = _get_value_expect_type(sp, state, val, &t);
  if (!ok) {
    return False;
  }

  if (key_is_nil(t)) {
    Todo();
  }

  *out = t;

  return True;
}

internal b32 expect_type_value_or_nil(SpecializerContext *sp, Specializer *state, SRef ref, TypeKey *out) {
  ValueKey val;
  b32 ok = expect_comptime_value_or_nil(sp, state, ref, &val);
  if (!ok) {
    return False;
  }

  if (key_is_nil(val)) {
    *out = (TypeKey){0};
    return True;
  }

  return _get_value_expect_type(sp, state, val, out);
}

internal ValueKey val_from_type(SpecializerContext *ctx, TypeKey t) {
  return values_intern_data(ctx->values, TYPE_TYPE, &t);
}

internal ValueKey val_from_usize(SpecializerContext *ctx, usize x) {
  return values_intern_data(ctx->values, TYPE_USIZE, &x);
}

internal ValueKey create_value_pointer(SpecializerContext *sp, ValueKey idx) {
  TypeKey type_ptr = types_add_pointer(sp->types, get_value_type(sp, idx));

  ValuePointer data = {
    .base = vref_from_value(idx),
    .offset = 0,
  };

  return values_intern_data(sp->values, type_ptr, &data);
}

internal b32 expect_param(SpecializerContext *ctx, Specializer *state, SRef type, b32 is_comptime, InstructionOffset pc, TypeKey *out) {
  if (!expect_type_value_or_nil(ctx, state, type, out)) {
    return False;
  }

  if (!is_comptime && is_type_comptime(ctx->types, *out)) {
    Message_error(
      ctx->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ir_instruction,
        .decl_idx = state->frame->decl,
        .data.offset = pc,
      },
      string_lit("A parameter of comptime-only type %type must be marked 'comptime'"),
      *out
    );
    return False;
  }

  return True;
}

internal b32 finalize_function_signature(SpecializerContext *ctx, Specializer *state, TypeKey *type_signature) {
  Frame *f = state->frame;

  Scope *s = scopes_peek_ptr_unchecked(&f->scopes);
  Assert(s->scope_kind == Scope_signature_of_function);

  InstructionOffset pc = s->start;
  SIrFunc *func = sir_chunk_extra(f->chunk, pc);

  ArenaSnapshot snapshot = arena_scope_begin(ctx->scratch);

  Type *type_value = arena_push_type_function(ctx->scratch, func->param_count);
  type_value->kind = Type_function;
  type_value->data.function.comptime_params = func->comptime_params;
  type_value->data.function.param_count = func->param_count;

  InstructionOffset at = pc + 1;
  if (!expect_type_value_or_nil(ctx, state, sref_from_instruction(at), &type_value->data.function.return_type)) {
    arena_scope_end(ctx->scratch, snapshot);
    return False;
  }

  for (u32 i = 0; i < func->param_count; i++) {
    at += sir_chunk_block_count(f->chunk, at);

    InstructionOffset param = func->body + i;
    b32 is_comptime = is_param_comptime(func->comptime_params, i);
    if (!expect_param(ctx, state, sref_from_instruction(at), is_comptime, param, &type_value->data.function.param_types[i])) {
      arena_scope_end(ctx->scratch, snapshot);
      return False;
    }
  }

  TypeKey type_func = types_intern(ctx->types, type_value);

  TypeKey type_hint;
  if (!expect_type_value_or_nil(ctx, state, func->type_hint, &type_hint)) {
    arena_scope_end(ctx->scratch, snapshot);
    return False;
  }

  u32 err = eval_unify(ctx->scratch, ctx->types, type_func, type_hint, type_signature);
  if (err != UnifyResult_ok) {
    String text;
    switch (Cast(UnifyResult, err)) {
    case UnifyResult_type_is_incomplete: text = string_lit("Cannot infer the type of this function. Give it a return type (`|...|: T`) or give the declaration a type"); break;
    default: text = string_lit("The signature of this function does not match its type hint"); break;
    }

    Message_error(
      ctx->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ir_instruction,
        .decl_idx = state->frame->decl,
        .data.offset = pc,
      },
      text
    );

    arena_scope_end(ctx->scratch, snapshot);
    return False;
  }

  arena_scope_end(ctx->scratch, snapshot);

  return True;
}

internal TypeFunction *stub_signature(SpecializerContext *ctx, Stub *stub) {
  if (!is_null(stub->specialization)) {
    stub = compiler_get_stub(ctx->compiler, stub->specialization->func);
  }

  return &types_get(ctx->types, stub->type_hint)->data.function;
}

internal InstructionOffset push_function_frame(SpecializerContext *ctx, Specializer *state, Stub *stub, ScopeKind kind) {
  Declaration *decl = decls_extra_get_ptr(ctx->declarations, stub->decl);
  Frame *f = frame_push(ctx, state, decl);

  SIrFunc *ir_func = sir_chunk_extra(f->chunk, stub->inst);
  Scope *scope = frame_push_scope(ctx, f, kind, stub->inst, ir_func->instruction_count);

  TypeFunction *type = stub_signature(ctx, stub);

  scope->data.function.function_type = stub->type_hint;
  Assert(key_is_some(type->return_type));
  scope->data.function.return_type = type->return_type;

  InstructionOffset params = ir_func->body;

  for (u32 i = 0; i < type->param_count; i++) {
    Assert(sir_chunk_op(f->chunk, params + i) == SIR_param);
    store_inst_type(f, params + i, type->param_types[i]);
  }

  scope->pc = params + type->param_count;

  return params;
}

void specializer_init_function(SpecializerContext *ctx, Specializer *state, StubKey stub_key, u32 specialization_depth) {
  Stub *stub = compiler_get_stub(ctx->compiler, stub_key);

  zero_struct(Specializer, state);
  state->specialization_depth = specialization_depth;

  IIrBuilder *builder = &state->function.builder;
  builder->scratch = ctx->scratch;

  InstructionOffset params = push_function_frame(ctx, state, stub, Scope_function);
  Frame *f = state->frame;

  InstructionOffset inst_func = iir_builder_add(builder, IIR_func, f->chunk->sources[stub->inst]);
  iir_builder_set_type(builder, inst_func, stub->type_hint);

  TypeFunction *signature = stub_signature(ctx, stub);
  for (u32 i = 0; i < signature->param_count; i++) {
    if (is_param_comptime(signature->comptime_params, i)) {
      store_inst_value(f, params + i, iref_from_value(stub->specialization->args[i]));
      continue;
    }

    InstructionOffset inst_param = iir_builder_add(builder, IIR_param, f->chunk->sources[params + i]);
    iir_builder_set_type(builder, inst_param, f->inst_types[params + i]);
    store_inst_value(f, params + i, iref_from_instruction(inst_param));
  }
}

internal StubKey get_stub_key(SpecializerContext *ctx, ValueKey func) {
  Value *v = values_get(ctx->values, func);
  Assert(key_eq(v->type, TYPE_STUB));
  return Cast(ValueStubRef *, v->data)->stub;
}

internal b32 expect_comptime_break_target(SpecializerContext *ctx, Frame *f, Scope *target, InstructionOffset pc) {
  if (target->scope_kind == Scope_comptime) {
    return True;
  }

  Message_error(
    ctx->msg_sink,
    (MessageLocation){
      .kind = MessageLocation_ir_instruction,
      .decl_idx = f->decl,
      .data.offset = pc,
    },
    string_lit("Cannot jump out of a comptime expression")
  );
  return False;
}

internal CallKey *make_call_key(SpecializerContext *ctx, ValueKey func, TypeFunction *type, CallKind kind, IRef *args) {
  CallKey *key = arena_push(ctx->scratch, sizeof(CallKey) + type->param_count * sizeof(ValueKey), Align_of(CallKey));
  key->func = get_stub_key(ctx, func);
  key->kind = kind;
  key->arg_count = type->param_count;

  for (u32 i = 0; i < type->param_count; i++) {
    b32 is_known = kind == CallKind_comptime_call || is_param_comptime(type->comptime_params, i);
    key->args[i] = is_known ? iref_to_value(args[i]) : (ValueKey){0};
  }

  return key;
}

internal b32 specialize_function(SpecializerContext *ctx, Specializer *state, TypeFunction *type, CallKey *key, InstructionOffset pc, ValueKey *out) {
  if (state->specialization_depth >= MAX_SPECIALIZATION_DEPTH) {
    Message_error(
      ctx->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ir_instruction,
        .decl_idx = state->frame->decl,
        .data.offset = pc,
      },
      string_lit("Function specializations are nested more than %u64 levels deep"),
      Cast(u64, MAX_SPECIALIZATION_DEPTH)
    );
    return False;
  }

  Type *residual = arena_push_type_function(ctx->scratch, type->param_count);
  residual->kind = Type_function;
  residual->data.function.return_type = type->return_type;
  residual->data.function.comptime_params = 0;
  residual->data.function.param_count = 0;

  for (u32 i = 0; i < type->param_count; i++) {
    if (!is_param_comptime(type->comptime_params, i)) {
      residual->data.function.param_types[residual->data.function.param_count] = type->param_types[i];
      residual->data.function.param_count += 1;
    }
  }

  Stub *generic = compiler_get_stub(ctx->compiler, key->func);
  ValueStubRef ref = {
    .stub = compiler_add_stub(ctx->compiler, generic->decl, generic->inst, types_intern(ctx->types, residual)),
  };
  *out = values_intern_data(ctx->values, TYPE_STUB, &ref);

  compiler_get_stub(ctx->compiler, ref.stub)->specialization = compiler_cache_call(ctx->compiler, key, *out);

  return True;
}

internal StepResult finish_call(SpecializerContext *ctx, Specializer *state, InstructionOffset pc) {
  Frame *f = state->frame;
  IIrBuilder *builder = &state->function.builder;
  SIrCall *call = sir_chunk_extra(f->chunk, pc);
  AstAndSourceKey src = f->chunk->sources[pc];
  TypeFunction *type = &types_get(ctx->types, get_sref_type(ctx, f, call->func))->data.function;
  IRef func = resolve(f, call->func);
  b32 is_comptime = frame_is_comptime(f);

  ArenaSnapshot snapshot = arena_scope_begin(ctx->scratch);

  IRef *args = arena_push_array(IRef, ctx->scratch, call->arg_count);
  u32 residual_count = 0;

  for (u32 i = 0; i < call->arg_count; i++) {
    IRef arg = resolve(f, call->args[i].value);
    b32 needs_value = is_comptime || is_param_comptime(type->comptime_params, i);

    if (needs_value && iref_is_instruction(arg)) {
      AstCall *ast_call = ast_data(&compiler_get_source(ctx->compiler, src.source_idx)->ast, src.ast_idx);
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ast_index,
          .source_idx = src.source_idx,
          .data.ast_index = ast_call->args[i],
        },
        string_lit("This value is not known at comptime")
      );
      return (StepResult){ .kind = Step_error };
    }

    if (!coerce(ctx, state, arg, type->param_types[i], pc, &args[i])) {
      return (StepResult){ .kind = Step_error };
    }

    residual_count += !needs_value;
  }

  if (is_comptime) {
    CallKey *key = make_call_key(ctx, iref_to_value(func), type, CallKind_comptime_call, args);
    ValueKey cached = compiler_find_call(ctx->compiler, key);

    if (key_is_some(cached)) {
      store_inst_value(f, pc, iref_from_value(cached));
      store_inst_type(f, pc, type->return_type);
      arena_scope_end(ctx->scratch, snapshot);
      return (StepResult){ .kind = Step_next_step };
    }

    if (state->frame_count > MAX_COMPTIME_CALL_DEPTH) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = f->decl,
          .data.offset = pc,
        },
        string_lit("Comptime calls are nested more than %u64 levels deep"),
        Cast(u64, MAX_COMPTIME_CALL_DEPTH)
      );
      return (StepResult){ .kind = Step_error };
    }

    InstructionOffset params = push_function_frame(ctx, state, compiler_get_stub(ctx->compiler, key->func), Scope_comptime_function);
    state->frame->return_value = pc;
    state->frame->call_key = key;
    state->frame->scratch_snapshot = snapshot;

    for (u32 i = 0; i < call->arg_count; i++) {
      store_inst_value(state->frame, params + i, args[i]);
    }

    return (StepResult){ .kind = Step_next_step };
  }

  StepResult res = { .kind = Step_next_step };

  if (residual_count != call->arg_count) {
    CallKey *key = make_call_key(ctx, iref_to_value(func), type, CallKind_function_specialization, args);
    ValueKey specialized = compiler_find_call(ctx->compiler, key);

    if (key_is_nil(specialized)) {
      if (!specialize_function(ctx, state, type, key, pc, &specialized)) {
        return (StepResult){ .kind = Step_error };
      }

      res = (StepResult){
        .kind = Step_register_function,
        .data.register_function = {
          .stub = get_stub_key(ctx, specialized),
          .specialization_depth = state->specialization_depth + 1,
        },
      };
    }

    func = iref_from_value(specialized);
  }

  InstructionOffset inst_call = iir_builder_add(builder, IIR_call, src);

  IIrCall *data_call = iir_builder_push_data_raw(
    builder,
    inst_call,
    sizeof(IIrCall) + residual_count * sizeof(IRef),
    Align_of(IIrCall)
  );

  *data_call = (IIrCall){ .func_ptr = func };

  for (u32 i = 0; i < call->arg_count; i++) {
    if (!is_param_comptime(type->comptime_params, i)) {
      data_call->args[data_call->arg_count] = args[i];
      data_call->arg_count += 1;
    }
  }

  store_inst_type(f, pc, type->return_type);
  iir_builder_set_type(builder, inst_call, type->return_type);
  store_inst_value(f, pc, iref_from_instruction(inst_call));

  return res;
}

internal b32 finish_store(SpecializerContext *ctx, Specializer *state, InstructionOffset pc, TypeKey type) {
  Frame *f = state->frame;
  IIrBuilder *builder = &state->function.builder;
  SIrStore *store = sir_chunk_extra(f->chunk, pc);
  IRef dst = resolve(f, store->dst);
  IRef val = resolve(f, store->value);

  if (iref_is_offset(dst) && iref_is_instruction(val)) {
    Message_error(
      ctx->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ir_instruction,
        .decl_idx = f->decl,
        .data.offset = pc,
      },
      string_lit("This value is not known at comptime")
    );
    return False;
  }

  if (!coerce(ctx, state, val, type, pc, &val)) {
    return False;
  }

  if (iref_is_offset(dst)) {
    TypeSizeInfo size_info = types_value_layout_by_key(ctx->types, type);
    memcpy(ptr_offset(ctx->memory->base, iref_to_offset(dst)), values_get(ctx->values, iref_to_value(val))->data, size_info.size);
    return True;
  }

  InstructionOffset inst = iir_builder_add(builder, IIR_store, f->chunk->sources[pc]);
  IIrStore *data = iir_builder_push_data(builder, inst, IIrStore);
  *data = (IIrStore){
    .ptr = dst,
    .value = val,
  };
  iir_builder_set_type(builder, inst, type);

  return True;
}

internal InstructionOffset emit(IIrBuilder *builder, u8 op, AstAndSourceKey src, TypeKey type) {
  InstructionOffset inst = iir_builder_add(builder, op, src);
  iir_builder_set_type(builder, inst, type);
  return inst;
}

internal b32 step_array(SpecializerContext *ctx, Specializer *state, InstructionOffset pc) {
  Frame *f = state->frame;
  IIrBuilder *builder = &state->function.builder;
  AstAndSourceKey src = f->chunk->sources[pc];
  SIrArray *array = sir_chunk_extra(f->chunk, pc);
  MessageLocation loc = {
    .kind = MessageLocation_ir_instruction,
    .decl_idx = f->decl,
    .data.offset = pc,
  };

  TypeKey base_type;
  if (!expect_type_value_or_nil(ctx, state, array->base_type, &base_type)) {
    return False;
  }

  if (key_is_nil(base_type)) {
    if (array->count == 0) {
      Message_error(ctx->msg_sink, loc, string_lit("Cannot infer the element type of an empty array literal"));
      return False;
    }

    base_type = TYPE_NEVER;
    for (u32 i = 0; i < array->count; i++) {
      TypeKey type = get_sref_type(ctx, f, array->items[i]);
      if (eval_unify(ctx->scratch, ctx->types, base_type, type, &base_type) != UnifyResult_ok) {
        Message_error(ctx->msg_sink, loc, string_lit("Array literal has elements of incompatible types %type and %type"), base_type, type);
        return False;
      }
    }
  }

  TypeKey type_array = types_intern(ctx->types, &(Type){
    .kind = Type_array,
    .data.array = { .base_type = base_type, .size = array->count },
  });
  store_inst_type(f, pc, type_array);

  ArenaSnapshot snapshot = arena_scope_begin(ctx->scratch);
  IRef *items = arena_push_array(IRef, ctx->scratch, array->count);
  b32 is_known = True;

  for (u32 i = 0; i < array->count; i++) {
    if (!coerce(ctx, state, resolve(f, array->items[i]), base_type, pc, &items[i])) {
      return False;
    }

    is_known = is_known && iref_is_value(items[i]) && !key_eq(values_get(ctx->values, iref_to_value(items[i]))->type, TYPE_STUB);
  }

  if (is_known) {
    TypeSizeInfo layout = types_value_layout_by_key(ctx->types, type_array);
    u32 stride = types_value_layout_by_key(ctx->types, base_type).stride;
    void *data = arena_push(ctx->scratch, layout.size, layout.align);

    for (u32 i = 0; i < array->count; i++) {
      memcpy(ptr_offset(data, i * stride), values_get(ctx->values, iref_to_value(items[i]))->data, stride);
    }

    store_inst_value(f, pc, iref_from_value(values_intern_data(ctx->values, type_array, data)));
    arena_scope_end(ctx->scratch, snapshot);
    return True;
  }

  if (frame_is_comptime(f)) {
    Message_error(ctx->msg_sink, loc, string_lit("This value is not known at comptime"));
    return False;
  }

  TypeKey type_item_ptr = types_add_pointer(ctx->types, base_type);
  IRef ptr = iref_from_instruction(emit(builder, IIR_alloc, src, types_add_pointer(ctx->types, type_array)));

  for (u32 i = 0; i < array->count; i++) {
    InstructionOffset item_ptr = emit(builder, IIR_index_ptr, src, type_item_ptr);
    *Cast(IIrBinary *, iir_builder_push_data(builder, item_ptr, IIrBinary)) = (IIrBinary){
      .lhs = ptr,
      .rhs = iref_from_value(val_from_usize(ctx, i)),
    };

    InstructionOffset store = emit(builder, IIR_store, src, base_type);
    *Cast(IIrStore *, iir_builder_push_data(builder, store, IIrStore)) = (IIrStore){
      .ptr = iref_from_instruction(item_ptr),
      .value = items[i],
    };
  }

  InstructionOffset load = emit(builder, IIR_load, src, type_array);
  iir_builder_set_data(builder, load, iref_to_u32(ptr));
  store_inst_value(f, pc, iref_from_instruction(load));

  return True;
}

internal StepResult step_instruction(SpecializerContext *ctx, Specializer *state) {
  Frame *f = state->frame;
  IIrBuilder *builder = &state->function.builder;

  Scope *s = scopes_peek_ptr_unchecked(&f->scopes);

  InstructionOffset pc = s->pc;
  SIrOpcode op = sir_chunk_op(f->chunk, pc);

  switch (op) {
  case SIR_comptime_block: {
    u32 inst_count = sir_chunk_block_count(f->chunk, pc);
    frame_push_scope(ctx, f, Scope_comptime, pc, inst_count);
    s->pc += inst_count;
  } break;

  case SIR_param: {
    Todo();
    s->pc += 1;
  } break;

  case SIR_return_type: {
    store_inst_comptime(ctx, f, pc, val_from_type(ctx, frame_get_func_scope(f)->data.function.return_type));
    s->pc += 1;
  } break;

  case SIR_loop:
  case SIR_block: {
    u32 inst_count = sir_chunk_block_count(f->chunk, pc);

    TypeKey result_type = {0};
    if (op == SIR_block) {
      SIrBlock *block = sir_chunk_extra(f->chunk, pc);
      b32 ok = expect_type_value_or_nil(ctx, state, block->result_type, &result_type);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }
    }

    if (frame_is_comptime(f)) {
      Scope *scope = frame_push_scope(ctx, f, Scope_comptime, pc, inst_count);
      scope->data.comptime.result_type = result_type;
    } else {
      InstructionOffset inst = iir_builder_add(builder, op == SIR_loop ? IIR_loop : IIR_block, f->chunk->sources[pc]);

      store_inst_value(f, pc, iref_from_instruction(inst));

      Scope *scope = frame_push_scope(ctx, f, Scope_block, pc, inst_count);
      scope->data.block.residual = inst;
      scope->data.block.result_type = result_type;
    }

    s->pc += inst_count;
  } break;

  case SIR_func: {
    SIrFunc *func = sir_chunk_extra(f->chunk, pc);

    DeclarationKey decl = f->decl;
    InstructionOffset inst = pc;

    StubKey stub = compiler_add_stub(ctx->compiler, decl, inst, (TypeKey){0});

    ValueStubRef stub_ref = { .stub = stub };
    ValueKey ref = values_intern_data(ctx->values, TYPE_STUB, &stub_ref);

    store_inst_value(f, pc, iref_from_value(ref));

    InstructionOffset body = func->body;
    Scope *scope = frame_push_scope(ctx, f, Scope_signature_of_function, pc, body - pc);
    scope->data.signature_of_function.stub = stub;

    s->pc += func->instruction_count;
  } break;

  case SIR_get_decl_value: {
    DeclarationKey decl_idx = {sir_chunk_data(f->chunk, pc)};
    Declaration *decl = decls_extra_get_ptr(ctx->declarations, decl_idx);

    switch (Cast(DeclarationKind, decl->kind)) {
    case Declaration_root: Panic(); break;
    case Declaration_mod: { Todo(); } break;
    case Declaration_primitive: {
      store_inst_comptime(ctx, f, pc, create_value_pointer(ctx, decl->data.primitive));
      s->pc += 1;
    } break;
    case Declaration_decl: {
      Stub *stub = compiler_get_stub(ctx->compiler, decl->data.decl.stub);

      switch (Cast(ResolveStatus, stub->resolve_status)) {
      case RESOLVE_STATUS_FULLY_RESOLVED: {
        if (decl->data.decl.is_mut) {
          if (frame_is_comptime(f)) {
            Message_error(
              ctx->msg_sink,
              (MessageLocation){
                .kind = MessageLocation_ir_instruction,
                .decl_idx = state->frame->decl,
                .data.offset = pc,
              },
              string_lit("A mutable declaration cannot be used at comptime")
            );

            return (StepResult){ .kind = Step_error };
          }

          TypeKey ptr_type = types_add_pointer(ctx->types, get_value_type(ctx, stub->val));

          InstructionOffset inst = iir_builder_add(builder, IIR_global, f->chunk->sources[pc]);
          iir_builder_set_data(builder, inst, decl_idx.x);
          iir_builder_set_type(builder, inst, ptr_type);

          store_inst_value(f, pc, iref_from_instruction(inst));
          store_inst_type(f, pc, ptr_type);

          s->pc += 1;
          break;
        }

        store_inst_comptime(ctx, f, pc, create_value_pointer(ctx, stub->val));
        s->pc += 1;
      } break;

      case RESOLVE_STATUS_ERROR: return (StepResult){ .kind = Step_error };

      case RESOLVE_STATUS_UNRESOLVED:
      case RESOLVE_STATUS_RESOLVING: {
        return (StepResult){
          .kind = Step_resolve_declaration_value,
          .data.resolve_decl = {
            .decl = decl_idx,
          },
        };
      } break;
      }
    } break;
    }
  } break;

  case SIR_as: {
    SIrCast *as = sir_chunk_extra(f->chunk, pc);
    IRef ref = resolve(f, as->val);
    IRef ref_type_to = resolve(f, as->type_dst);

    Assert(!iref_is_nil(ref));

    if (iref_is_nil(ref_type_to)) {
      if (iref_is_some_value(ref)) {
        store_inst_comptime(ctx, f, pc, iref_to_value(ref));
      } else {
        Todo();
      }

      s->pc = pc + 1;
      break;
    }

    TypeKey type_dst;
    b32 ok = expect_some_type_value(ctx, state, as->type_dst, &type_dst);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    f->inst_types[pc] = type_dst;

    ok = coerce(ctx, state, ref, type_dst, pc, &ref);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    store_inst_value(f, pc, ref);

    s->pc = pc + 1;
  } break;

  case SIR_cast: {
    SIrCast *cast = sir_chunk_extra(f->chunk, pc);

    TypeKey type_dst;
    b32 ok = expect_some_type_value(ctx, state, cast->type_dst, &type_dst);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    TypeKey type_src = get_sref_type(ctx, f, cast->val);

    CastClassification kind = classify_type_cast(ctx->types, type_dst, type_src);

    if (kind == CAST_INVALID) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Cannot cast value of type %type to type %type"),
        type_src,
        type_dst
      );

      return (StepResult){ .kind = Step_error };
    }

    store_inst_type(f, pc, type_dst);

    IRef ref = resolve(f, cast->val);
    Assert(!iref_is_nil(ref));

    switch (kind) {
    case CAST_INVALID:
      Unreachable();

    case CAST_COERCION_IDENTICAL_TYPES:
    case CAST_COERCION_INT_WIDEN:
    case CAST_COERCION_ARRAY_TO_SLICE:
    case CAST_COERCION_COMPTIME: {
      IRef res;
      if (!coerce(ctx, state, ref, type_dst, pc, &res)) {
        return (StepResult){ .kind = Step_error };
      }

      store_inst_value(f, pc, res);
    } break;

    case CAST_INT_RANGE_CHECK: {
      if (iref_is_some_value(ref)) {
        Type *t_src = types_get(ctx->types, type_src);
        Assert(t_src->kind == Type_integer);

        TypeInteger int_src = t_src->data.integer;

        TypeInteger int_dst = types_get(ctx->types, type_dst)->data.integer;

        u64 data = 0;
        Assert(int_byte_size(int_dst) <= sizeof(data));

        void *payload = values_get(ctx->values, iref_to_value(ref))->data;

        u32 err = eval_cast_int(int_src, payload, int_dst, &data);
        if (err) {
          Message_error(
            ctx->msg_sink,
            (MessageLocation){
              .kind = MessageLocation_ir_instruction,
              .decl_idx = state->frame->decl,
              .data.offset = s->pc,
            },
            string_lit("Value does not fit in the destination type %type of the cast"),
            type_dst
          );

          return (StepResult){ .kind = Step_error };
        }

        ValueKey res = values_intern_data(ctx->values, type_dst, &data);

        store_inst_value(f, pc, iref_from_value(res));
        break;
      }

      InstructionOffset inst = iir_builder_add(builder, IIR_int_cast_check, f->chunk->sources[pc]);
      iir_builder_set_data(builder, inst, iref_to_u32(ref));
      iir_builder_set_type(builder, inst, type_dst);

      store_inst_value(f, pc, iref_from_instruction(inst));
    } break;

    case CAST_BOOL_TO_INT: {
      if (iref_is_some_value(ref)) {
        TypeInteger int_dst = types_get(ctx->types, type_dst)->data.integer;
        TypeInteger int_bool = { .signedness = Unsigned, .bitwidth = 8 };

        u64 data = 0;
        void *payload = values_get(ctx->values, iref_to_value(ref))->data;

        u32 err = eval_cast_int(int_bool, payload, int_dst, &data);
        Assert(err == CastResult_ok);

        ValueKey res = values_intern_data(ctx->values, type_dst, &data);

        store_inst_value(f, pc, iref_from_value(res));
        break;
      }

      InstructionOffset inst = iir_builder_add(builder, IIR_int_extend, f->chunk->sources[pc]);
      iir_builder_set_data(builder, inst, iref_to_u32(ref));
      iir_builder_set_type(builder, inst, type_dst);

      store_inst_value(f, pc, iref_from_instruction(inst));
    } break;
    }

    s->pc = pc + 1;
  } break;

  case SIR_br: {
    SIrBr *br = sir_chunk_extra(f->chunk, pc);

    Scope *target = find_scope(&f->scopes, br->block);

    store_inst_type(f, pc, TYPE_NEVER);

    if (frame_is_comptime(f)) {
      if (!expect_comptime_break_target(ctx, f, target, pc)) {
        return (StepResult){ .kind = Step_error };
      }

      TypeKey result_type = target->data.comptime.result_type;

      ValueKey val;
      b32 ok = expect_comptime_value_or_nil(ctx, state, br->value, &val);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }

      if (key_is_some(result_type)) {
        IRef coerced;
        ok = coerce(ctx, state, iref_from_value(val), result_type, pc, &coerced);
        if (!ok) {
          return (StepResult){ .kind = Step_error };
        }

        val = iref_to_value(coerced);
      }

      if (key_is_some(val)) {
        f->inst_types[br->block] = get_value_type(ctx, val);
      }

      store_inst_value(f, br->block, iref_from_value(val));

      while (scopes_peek_ptr_unchecked(&f->scopes) != target) {
        frame_pop_scope(f);
      }

      target->pc = target->end;
      break;
    }

    Assert(target->scope_kind == Scope_block);
    TypeKey result_type = target->data.block.result_type;

    IRef ref = resolve(f, br->value);

    if (key_is_some(result_type)) {
      b32 ok = coerce(ctx, state, ref, result_type, pc, &ref);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }
    }

    InstructionOffset inst_br = iir_builder_add(builder, IIR_br, f->chunk->sources[pc]);
    IIrBr *data_br = iir_builder_push_data(builder, inst_br, IIrBr);
    *data_br = (IIrBr){
      .block = target->data.block.residual,
      .value = ref,
    };

    breaks_append(&target->data.block.breaks, ctx->scratch, pc);

    iir_builder_set_type(builder, inst_br, TYPE_NEVER);
    store_inst_value(f, pc, iref_from_instruction(inst_br));

    skip_unreachable(f);
  } break;

  case SIR_type_function: {
    SIrTypeFunction *type = sir_chunk_extra(f->chunk, pc);

    TypeKey return_type;
    if (!expect_type_value_or_nil(ctx, state, type->return_type, &return_type)) {
      return (StepResult){ .kind = Step_error };
    }

    ArenaSnapshot snapshot = arena_scope_begin(ctx->scratch);

    Type *func = arena_push_type_function(ctx->scratch, type->param_count);
    func->kind = Type_function;
    func->data.function.return_type = return_type;
    func->data.function.comptime_params = type->comptime_params;
    func->data.function.param_count = type->param_count;

    for (u32 i = 0; i < type->param_count; i++) {
      b32 is_comptime = is_param_comptime(type->comptime_params, i);
      if (!expect_param(ctx, state, type->param_types[i], is_comptime, pc, &func->data.function.param_types[i])) {
        return (StepResult){ .kind = Step_error };
      }
    }

    TypeKey t = types_intern(ctx->types, func);

    arena_scope_end(ctx->scratch, snapshot);

    store_inst_comptime(ctx, f, pc, val_from_type(ctx, t));
    s->pc += 1;
  } break;

  case SIR_type: {
    SIrType *type = sir_chunk_extra(f->chunk, pc);

    TypeKey t;
    switch (Cast(TypeKind, type->kind)) {
    case Type_slice: {
      Assert(type->arg_count == 1);

      TypeKey base_type;
      b32 ok = expect_type_value_or_nil(ctx, state, type->args[0], &base_type);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }

      t = types_intern(
        ctx->types,
        &(Type){
          .kind = Type_slice,
          .data.slice = { .base_type = base_type },
        }
      );
    } break;

    case Type_array: {
      Assert(type->arg_count == 2);

      ValueKey array_size;
      b32 ok = expect_some_comptime_value(ctx, state, type->args[SIR_TYPE_ARG_ARRAY_SIZE], &array_size);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }

      IRef ref_usize_array_size;
      ok = coerce(ctx, state, iref_from_value(array_size), TYPE_USIZE, pc, &ref_usize_array_size);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }

      ValueKey usize_array_size = iref_to_value(ref_usize_array_size);

      TypeKey array_base_type;
      ok = expect_some_type_value(ctx, state, type->args[SIR_TYPE_ARG_ARRAY_BASE_TYPE], &array_base_type);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }

      t = types_intern(
        ctx->types,
        &(Type){
          .kind = Type_array,
          .data.array = {
            .base_type = array_base_type,
            .size = read_int_zero_extend(64, values_get(ctx->values, usize_array_size)->data),
          },
        }
      );
    } break;

    default:
      Panic();
    }

    store_inst_comptime(ctx, f, pc, val_from_type(ctx, t));
    s->pc += 1;
  } break;

  case SIR_unify: {
    SIrUnify *unify = sir_chunk_extra(f->chunk, pc);

    b32 ok = True;

    TypeKey type_lhs;
    ok = expect_type_value_or_nil(ctx, state, unify->type_lhs, &type_lhs);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    TypeKey type_rhs;
    ok = expect_type_value_or_nil(ctx, state, unify->type_rhs, &type_rhs);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    TypeKey type_unified;
    u32 err = eval_unify(ctx->scratch, ctx->types, type_lhs, type_rhs, &type_unified);
    if (err) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Unable to unify types"));
      return (StepResult){ .kind = Step_error };
    }

    store_inst_comptime(ctx, f, pc, val_from_type(ctx, type_unified));
    s->pc += 1;
  } break;

  case SIR_ret: {
    SRef ref_val = (SRef){sir_chunk_data(f->chunk, pc)};
    IRef val = resolve(f, ref_val);

    TypeKey return_type = frame_get_func_scope(f)->data.function.return_type;

    b32 ok = coerce(ctx, state, val, return_type, pc, &val);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    if (frame_is_comptime(f)) {
      Assert(iref_is_some_value(val));

      frame_pop(state);

      compiler_cache_call(ctx->compiler, f->call_key, iref_to_value(val));
      store_inst_value(state->frame, f->return_value, val);
      store_inst_type(state->frame, f->return_value, return_type);
      arena_scope_end(ctx->scratch, f->scratch_snapshot);
      break;
    }

    InstructionOffset inst = iir_builder_add(builder, IIR_ret, f->chunk->sources[pc]);
    iir_builder_set_data(builder, inst, iref_to_u32(val));
    iir_builder_set_type(builder, inst, return_type);

    store_inst_type(f, pc, return_type);

    s->pc += 1;
  } break;

  case SIR_condbr: {
    SIrCondbr *condbr = sir_chunk_extra(f->chunk, pc);

    IRef cond = resolve(f, condbr->cond);

    if (iref_is_some_value(cond)) {
      if (key_eq(iref_to_value(cond), VAL_BOOL_TRUE)) {
        s->pc += 1;
      } else {
        s->pc = condbr->otherwise;
      }
    } else {
      InstructionOffset inst_condbr = iir_builder_add(builder, IIR_condbr, f->chunk->sources[pc]);
      iir_builder_set_type(builder, inst_condbr, TYPE_NEVER);

      store_inst_value(f, pc, iref_from_instruction(inst_condbr));

      s->pc = condbr->otherwise;
      frame_push_scope(ctx, f, Scope_condbr, pc, condbr->otherwise - pc);
    }
  } break;

  case SIR_call: {
    SIrCall *call = sir_chunk_extra(f->chunk, pc);
    b32 is_comptime = frame_is_comptime(f);
    MessageLocation loc = {
      .kind = MessageLocation_ir_instruction,
      .decl_idx = f->decl,
      .data.offset = pc,
    };

    TypeKey type_func = get_sref_type(ctx, f, call->func);
    Type *type = types_get(ctx->types, type_func);

    if (type->kind != Type_function) {
      Message_error(ctx->msg_sink, loc, string_lit("Cannot call a value of type %type"), type_func);
      return (StepResult){ .kind = Step_error };
    }

    ValueKey func;
    b32 needs_known_function = is_comptime || type->data.function.comptime_params != 0;
    if (needs_known_function && !expect_some_comptime_value(ctx, state, call->func, &func)) {
      return (StepResult){ .kind = Step_error };
    }

    u32 param_count = type->data.function.param_count;
    if (param_count != call->arg_count) {
      Message_error(
        ctx->msg_sink,
        loc,
        string_lit("Wrong number of arguments for function of type %type: expected %u64, but got %u64"),
        type_func,
        Cast(u64, param_count),
        Cast(u64, call->arg_count)
      );
      return (StepResult){ .kind = Step_error };
    }

    if (!is_comptime && is_type_comptime(ctx->types, type->data.function.return_type)) {
      Message_error(ctx->msg_sink, loc, string_lit("A function of type %type can only be called at comptime"), type_func);
      return (StepResult){ .kind = Step_error };
    }

    s->pc += call->instruction_count;

    Scope *call_scope = frame_push_scope(ctx, f, is_comptime ? Scope_comptime_call : Scope_call, pc, call->instruction_count);
    call_scope->pc = call_scope->end;

    InstructionOffset end = call_scope->end;
    for (u32 i = call->arg_count; i-- > 0;) {
      InstructionOffset start = pc + 1;
      if (i > 0) {
        start = call->args[i - 1].end;
      }

      if (start < end) {
        b32 is_comptime_arg = is_comptime || is_param_comptime(type->data.function.comptime_params, i);
        Scope *arg = frame_push_scope(ctx, f, is_comptime_arg ? Scope_comptime_arg : Scope_arg, start, end - start);
        arg->pc = start;
        arg->data.destination_type = type->data.function.param_types[i];
      }

      end = start;
    }
  } break;

  case SIR_builtin_len: {
    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};
    TypeKey type = get_sref_type(ctx, f, ref);

    Type *t = types_get(ctx->types, type);

    store_inst_type(f, pc, TYPE_USIZE);

    // An array carries its length in its type, so #len is comptime known even when the array
    // itself is not.
    if (t->kind == Type_array) {
      store_inst_value(f, pc, iref_from_value(val_from_usize(ctx, t->data.array.size)));
      s->pc += 1;
      break;
    }

    if (t->kind != Type_slice) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("#len expects an array or a slice, but got a value of type %type"),
        type
      );

      return (StepResult){ .kind = Step_error };
    }

    IRef val = resolve(f, ref);

    if (iref_is_some_value(val)) {
      Value *v = values_get(ctx->values, iref_to_value(val));
      store_inst_value(f, pc, iref_from_value(val_from_usize(ctx, Cast(ValueSlice *, v->data)->len)));
      s->pc += 1;
      break;
    }

    InstructionOffset inst = iir_builder_add(builder, IIR_builtin_len, f->chunk->sources[pc]);
    iir_builder_set_type(builder, inst, TYPE_USIZE);
    iir_builder_set_data(builder, inst, iref_to_u32(val));

    store_inst_value(f, pc, iref_from_instruction(inst));

    s->pc += 1;
  } break;

  case SIR_dbg: {
    if (frame_is_comptime(f)) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = pc,
        },
        string_lit("dbg cannot be used at comptime")
      );
      return (StepResult){ .kind = Step_error };
    }

    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};

    TypeKey type = get_sref_type(ctx, f, ref);

    f->inst_types[pc] = type;

    IRef val = resolve(f, ref);

    InstructionOffset inst = iir_builder_add(builder, IIR_dbg, f->chunk->sources[pc]);
    iir_builder_set_type(builder, inst, type);
    iir_builder_set_data(builder, inst, iref_to_u32(val));

    store_inst_value(f, pc, iref_from_instruction(inst));

    s->pc += 1;
  } break;

  case SIR_load: {
    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};
    IRef val = resolve(f, ref);

    // TODO make sure it is a pionter

    if (iref_is_some_value(val)) {
      Value *v = values_get(ctx->values, iref_to_value(val));
      ValuePointer *p = Cast(ValuePointer *, v->data);
      Assert(p->offset == 0);

      store_inst_value(f, pc, iref_from_value(vref_to_value(p->base)));

      TypeKey type_idx = get_value_type(ctx, iref_to_value(val));
      Type *t = types_get(ctx->types, type_idx);
      Assert(t->kind == Type_pointer);

      f->inst_types[pc] = t->data.pointer.base_type;
    } else {
      TypeKey type_idx = get_sref_type(ctx, f, ref);

      Type *t = types_get(ctx->types, type_idx);
      Assert(t->kind == Type_pointer);

      TypeKey type = t->data.pointer.base_type;

      if (iref_is_offset(val)) {
        void *data = ptr_offset(ctx->memory->base, iref_to_offset(val));
        store_inst_value(f, pc, iref_from_value(values_intern_data(ctx->values, type, data)));
      } else {
        InstructionOffset inst = iir_builder_add(builder, IIR_load, f->chunk->sources[pc]);
        iir_builder_set_type(builder, inst, type);
        iir_builder_set_data(builder, inst, iref_to_u32(val));

        store_inst_value(f, pc, iref_from_instruction(inst));
      }

      f->inst_types[pc] = type;
    }

    s->pc += 1;
  } break;

  case SIR_store: {
    SIrStore *store = sir_chunk_extra(f->chunk, pc);
    IRef dst = resolve(f, store->dst);
    b32 is_comptime = frame_is_comptime(f);

    if (iref_is_some_value(dst)) {
      Todo();
    }

    if (is_comptime && iref_is_instruction(dst)) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = f->decl,
          .data.offset = pc,
        },
        string_lit("This value is not known at comptime")
      );
      return (StepResult){ .kind = Step_error };
    }

    s->pc += store->instruction_count;

    Type *type_ptr = types_get(ctx->types, get_sref_type(ctx, f, store->dst));
    Assert(type_ptr->kind == Type_pointer);

    Scope *scope = frame_push_scope(ctx, f, is_comptime ? Scope_comptime_store : Scope_store, pc, store->instruction_count);
    scope->data.destination_type = type_ptr->data.pointer.base_type;
  } break;

  case SIR_alloc: {
    TypeKey type;
    b32 ok = expect_some_type_value(ctx, state, (SRef){sir_chunk_data(f->chunk, pc)}, &type);
    if (!ok) {
      Todo();
    }

    if (!frame_is_comptime(f) && is_type_comptime(ctx->types, type)) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("A mutable variable at runtime cannot have comptime-only type %type"),
        type
      );
      return (StepResult){ .kind = Step_error };
    }

    TypeKey ptr_type = types_add_pointer(ctx->types, type);

    IRef ptr;
    if (frame_is_comptime(f)) {
      TypeSizeInfo size_info = types_value_layout_by_key(ctx->types, type);
      void *data = arena_push(ctx->memory, size_info.size, size_info.align);
      ptr = iref_from_offset(Cast(ValueOffset, ptr_diff(data, ctx->memory->base)));
    } else {
      InstructionOffset inst = iir_builder_add(builder, IIR_alloc, f->chunk->sources[pc]);
      iir_builder_set_type(builder, inst, ptr_type);
      ptr = iref_from_instruction(inst);
    }

    store_inst_value(f, pc, ptr);

    f->inst_types[pc] = ptr_type;

    s->pc += 1;
  } break;

  case SIR_base_type: {
    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};

    TypeKey type;
    b32 ok = expect_type_value_or_nil(ctx, state, ref, &type);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    if (key_is_nil(type)) {
      store_inst_value(f, pc, IREF_NIL);
      s->pc += 1;
      break;
    }

    Type *t = types_get(ctx->types, type);

    TypeKey base_type;
    // clang-format off
    switch (t->kind) {
    case Type_array: base_type = t->data.array.base_type; break;
    case Type_slice: base_type = t->data.slice.base_type; break;
    default: {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Cannot coerce an array literal to type %type"),
        type
      );
      return (StepResult){ .kind = Step_error };
    } break;
    }
    // clang-format on

    store_inst_comptime(ctx, f, pc, val_from_type(ctx, base_type));

    s->pc += 1;
  } break;

  case SIR_typeof: {
    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};
    store_inst_comptime(ctx, f, pc, val_from_type(ctx, get_sref_type(ctx, f, ref)));
    s->pc += 1;
  } break;

  case SIR_destination_type: {
    switch (Cast(ScopeKind, s->scope_kind)) {
    case Scope_arg:
    case Scope_comptime_arg:
    case Scope_store:
    case Scope_comptime_store: break;
    default: Unreachable();
    }

    store_inst_comptime(ctx, f, pc, val_from_type(ctx, s->data.destination_type));
    s->pc += 1;
  } break;

  case SIR_bitshift_left:
  case SIR_bitshift_right: {
    Todo();
  } break;

  case SIR_bit_and:
  case SIR_bit_or:
  case SIR_bit_xor:
  case SIR_mul:
  case SIR_div:
  case SIR_mod:
  case SIR_sub:
  case SIR_add: {
    SIrBinary *bin = sir_chunk_extra(f->chunk, pc);

    TypeKey type_lhs = get_sref_type(ctx, f, bin->lhs);
    TypeKey type_rhs = get_sref_type(ctx, f, bin->rhs);

    TypeKey type_unified;
    u32 err = eval_unify(ctx->scratch, ctx->types, type_lhs, type_rhs, &type_unified);
    if (err != UnifyResult_ok) {
      Todo();
    }

    b32 ok;
    switch (op) {
    case SIR_bit_and:
    case SIR_bit_or:
    case SIR_bit_xor:
      ok = check_type_for_op_bitwise(type_unified);
      break;
    case SIR_mul:
    case SIR_div:
    case SIR_mod:
    case SIR_sub:
    case SIR_add: 
      ok = check_type_for_op_arithmetic(type_unified);
      break;
    default:
      Unreachable();
    }

    if (!ok) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Type %type does not support operator"),
        type_lhs
      );

      return (StepResult){ .kind = Step_error };
    }

    store_inst_type(f, pc, type_unified);

    IRef lhs = resolve(f, bin->lhs);
    if (!key_eq(type_lhs, type_unified)) {
      ok = coerce(ctx, state, lhs, type_unified, pc, &lhs);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }
    }

    IRef rhs = resolve(f, bin->rhs);
    if (!key_eq(type_rhs, type_unified)) {
      ok = coerce(ctx, state, rhs, type_unified, pc, &rhs);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }
    }

    u8 iir_op;
    // clang-format off
    switch (op) {
    case SIR_mul: iir_op = IIR_int_mul; break;
    case SIR_div: iir_op = IIR_int_div; break;
    case SIR_mod: iir_op = IIR_int_mod; break;
    case SIR_sub: iir_op = IIR_int_sub; break;
    case SIR_add: iir_op = IIR_int_add; break;
    case SIR_bit_and: iir_op = IIR_bit_and; break;
    case SIR_bit_or: iir_op = IIR_bit_or; break;
    case SIR_bit_xor: iir_op = IIR_bit_xor; break;
    default: Unreachable();
    }
    // clang-format on

    if (iref_is_some_value(lhs) && iref_is_some_value(rhs)) {
      TypeInteger int_type = type_int_repr(ctx->types, type_unified);

      u64 data = 0;
      u32 err = eval_int_binary(
        iir_op,
        int_type,
        values_get(ctx->values, iref_to_value(lhs))->data,
        values_get(ctx->values, iref_to_value(rhs))->data,
        &data
      );

      if (err != IntOp_ok) {
        String msg;
        switch (Cast(IntOpResult, err)) {
        case IntOp_zero_division: msg = string_lit("Division by zero"); break;
        case IntOp_overflow: msg = string_lit("Result of this operation overflows its type %type"); break;
        case IntOp_ok: Unreachable();
        }

        Message_error(
          ctx->msg_sink,
          (MessageLocation){
            .kind = MessageLocation_ir_instruction,
            .decl_idx = state->frame->decl,
            .data.offset = s->pc,
          },
          msg,
          type_unified
        );

        return (StepResult){ .kind = Step_error };
      }

      ValueKey res = values_intern_data(ctx->values, type_unified, &data);
      store_inst_value(f, pc, iref_from_value(res));

      s->pc += 1;
      break;
    }

    InstructionOffset inst = iir_builder_add(builder, iir_op, f->chunk->sources[pc]);
    IIrBinary *data = iir_builder_push_data(builder, inst, IIrBinary);
    *data = (IIrBinary){ .lhs = lhs, .rhs = rhs, };

    iir_builder_set_type(builder, inst, type_unified);

    store_inst_value(f, pc, iref_from_instruction(inst));

    s->pc += 1;
  } break;


  case SIR_repeat: {
    InstructionOffset loop = sir_chunk_data(f->chunk, pc);

    store_inst_type(f, pc, TYPE_NEVER);

    if (frame_is_comptime(f)) {
      Scope *target = find_scope(&f->scopes, loop);

      if (!expect_comptime_break_target(ctx, f, target, pc)) {
        return (StepResult){ .kind = Step_error };
      }

      while (scopes_peek_ptr_unchecked(&f->scopes) != target) {
        frame_pop_scope(f);
      }

      target->pc = loop + 1;
      break;
    }

    InstructionOffset inst = iir_builder_add(builder, IIR_repeat, f->chunk->sources[pc]);
    iir_builder_set_data(builder, inst, expect_residual_at_instruction_index(f, loop));
    iir_builder_set_type(builder, inst, TYPE_NEVER);

    store_inst_value(f, pc, iref_from_instruction(inst));

    skip_unreachable(f);
  } break;

  case SIR_cmp_eq:
  case SIR_cmp_ne:
  case SIR_cmp_gt:
  case SIR_cmp_ge:
  case SIR_cmp_lt:
  case SIR_cmp_le: {
    SIrBinary *bin = sir_chunk_extra(f->chunk, pc);

    TypeKey type_lhs = get_sref_type(ctx, f, bin->lhs);
    TypeKey type_rhs = get_sref_type(ctx, f, bin->rhs);

    TypeKey type_unified;
    u32 err = eval_unify(ctx->scratch, ctx->types, type_lhs, type_rhs, &type_unified);
    if (err != UnifyResult_ok) {
      Todo();
    }

    b32 ok = check_type_for_op_cmp(type_unified);
    if (!ok) {
      Todo();
    }

    store_inst_type(f, pc, TYPE_BOOL);

    IRef lhs = resolve(f, bin->lhs);
    if (!key_eq(type_lhs, type_unified)) {
      ok = coerce(ctx, state, lhs, type_unified, pc, &lhs);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }
    }

    IRef rhs = resolve(f, bin->rhs);
    if (!key_eq(type_rhs, type_unified)) {
      ok = coerce(ctx, state, rhs, type_unified, pc, &rhs);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }
    }

    u8 iir_op;
    // clang-format off
    switch (op) {
    case SIR_cmp_eq: iir_op = IIR_int_cmp_eq; break;
    case SIR_cmp_ne: iir_op = IIR_int_cmp_ne; break;
    case SIR_cmp_gt: iir_op = IIR_int_cmp_gt; break;
    case SIR_cmp_ge: iir_op = IIR_int_cmp_ge; break;
    case SIR_cmp_lt: iir_op = IIR_int_cmp_lt; break;
    case SIR_cmp_le: iir_op = IIR_int_cmp_le; break;
    default: Unreachable();
    }
    // clang-format on

    if (iref_is_some_value(lhs) && iref_is_some_value(rhs)) {
      b32 res = eval_int_cmp(
        iir_op,
        type_int_repr(ctx->types, type_unified),
        values_get(ctx->values, iref_to_value(lhs))->data,
        values_get(ctx->values, iref_to_value(rhs))->data
      );

      store_inst_value(f, pc, iref_from_value(res ? VAL_BOOL_TRUE : VAL_BOOL_FALSE));
      s->pc += 1;
      break;
    }

    InstructionOffset inst = iir_builder_add(builder, iir_op, f->chunk->sources[pc]);
    IIrBinary *data = iir_builder_push_data(builder, inst, IIrBinary);
    *data = (IIrBinary){
      .lhs = lhs,
      .rhs = rhs,
    };

    iir_builder_set_type(builder, inst, TYPE_BOOL);

    store_inst_value(f, pc, iref_from_instruction(inst));

    s->pc += 1;
  } break;

  case SIR_index: {
    SIrBinary *bin = sir_chunk_extra(f->chunk, pc);

    TypeKey type_indexable = get_sref_type(ctx, f, bin->lhs);
    Type *t = types_get(ctx->types, type_indexable);

    if (t->kind != Type_array && t->kind != Type_slice) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Cannot index a value of type %type, expected an array or a slice"),
        type_indexable
      );

      return (StepResult){ .kind = Step_error };
    }

    b32 is_array = t->kind == Type_array;
    TypeKey base_type = is_array ? t->data.array.base_type : t->data.slice.base_type;

    store_inst_type(f, pc, base_type);

    IRef indexable = resolve(f, bin->lhs);
    IRef index;
    if (!coerce(ctx, state, resolve(f, bin->rhs), TYPE_USIZE, pc, &index)) {
      return (StepResult){ .kind = Step_error };
    }

    if (iref_is_some_value(indexable) && iref_is_some_value(index)) {
      Value *v_indexable = values_get(ctx->values, iref_to_value(indexable));

      u8 *base;
      u64 len;
      if (is_array) {
        base = v_indexable->data;
        len = t->data.array.size;
      } else {
        ValueSlice *slice = Cast(ValueSlice *, v_indexable->data);
        base = Cast(u8 *, values_get(ctx->values, vref_to_value(slice->ptr.base))->data) + slice->ptr.offset;
        len = slice->len;
      }

      u64 at = read_int_zero_extend(64, values_get(ctx->values, iref_to_value(index))->data);

      if (at >= len) {
        Message_error(
          ctx->msg_sink,
          (MessageLocation){
            .kind = MessageLocation_ir_instruction,
            .decl_idx = state->frame->decl,
            .data.offset = s->pc,
          },
          string_lit("Index is out of bounds")
        );

        return (StepResult){ .kind = Step_error };
      }

      u32 stride = types_value_layout_by_key(ctx->types, base_type).stride;

      ValueKey res = values_intern_data(ctx->values, base_type, base + at * stride);

      store_inst_value(f, pc, iref_from_value(res));

      s->pc += 1;
      break;
    }

    InstructionOffset inst = iir_builder_add(builder, IIR_index, f->chunk->sources[pc]);
    IIrBinary *data = iir_builder_push_data(builder, inst, IIrBinary);
    *data = (IIrBinary){
      .lhs = indexable,
      .rhs = index,
    };

    iir_builder_set_type(builder, inst, base_type);

    store_inst_value(f, pc, iref_from_instruction(inst));

    s->pc += 1;
  } break;

  case SIR_array: {
    if (!step_array(ctx, state, pc)) {
      return (StepResult){ .kind = Step_error };
    }

    s->pc += 1;
  } break;

  case SIR_negate: {
    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};

    TypeKey type = get_sref_type(ctx, f, ref);

    if (!check_type_for_op_negate(type)) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Type %type does not support negation"),
        type
      );

      return (StepResult){ .kind = Step_error };
    }

    TypeInteger int_type = type_int_repr(ctx->types, type);

    store_inst_type(f, pc, type);

    IRef val = resolve(f, ref);

    // Negation is 0 - x, which gets subtraction's overflow checking for free. Negating the
    // most negative value of a signed type overflows, as does negating any non-zero unsigned.
    if (iref_is_some_value(val)) {
      u8 zero[sizeof(u64)] = {0};
      Assert(int_byte_size(int_type) <= sizeof(zero));

      u64 data = 0;

      b32 ok = eval_int_sub_safe(
        int_type,
        zero,
        values_get(ctx->values, iref_to_value(val))->data,
        &data
      );
      if (!ok) {
        Message_error(
          ctx->msg_sink,
          (MessageLocation){
            .kind = MessageLocation_ir_instruction,
            .decl_idx = state->frame->decl,
            .data.offset = s->pc,
          },
          string_lit("Negating this value overflows its type %type"),
          type
        );

        return (StepResult){ .kind = Step_error };
      }

      ValueKey res = values_intern_data(ctx->values, type, &data);

      store_inst_value(f, pc, iref_from_value(res));

      s->pc += 1;
      break;
    }

    u64 data_zero = 0;
    Assert(int_byte_size(int_type) <= sizeof(data_zero));
    ValueKey zero = values_intern_data(ctx->values, type, &data_zero);

    InstructionOffset inst = iir_builder_add(builder, IIR_int_sub, f->chunk->sources[pc]);
    IIrBinary *data = iir_builder_push_data(builder, inst, IIrBinary);
    *data = (IIrBinary){
      .lhs = iref_from_value(zero),
      .rhs = val,
    };

    iir_builder_set_type(builder, inst, type);

    store_inst_value(f, pc, iref_from_instruction(inst));

    s->pc += 1;
  } break;

  case SIR_not: {
    SRef val = (SRef){sir_chunk_data(f->chunk, pc)};
    TypeKey type = get_sref_type(ctx, f, val);

    if (!key_eq(type, TYPE_BOOL)) {
      Todo();
    }

    store_inst_type(f, pc, type);

    IRef res = resolve(f, val);

    if (iref_is_some_value(res)) {
      b32 b = *Cast(u8 *, values_get(ctx->values, iref_to_value(res))->data);
      store_inst_value(f, pc, iref_from_value(b ? VAL_BOOL_FALSE : VAL_BOOL_TRUE));
    } else {
      InstructionOffset inst = iir_builder_add(builder, IIR_bit_not, f->chunk->sources[pc]);
      iir_builder_set_data(builder, inst, iref_to_u32(res));
      iir_builder_set_type(builder, inst, type);

      store_inst_value(f, pc, iref_from_instruction(inst));
    }

    s->pc += 1;
  } break;
  }

  return (StepResult){ .kind = Step_next_step };
}

internal StepResult step(SpecializerContext *ctx, Specializer *state) {
  StepResult res = pop_finished_scopes(ctx, state);
  if (res.kind != Step_next_step) {
    return res;
  }

  Frame *f = state->frame;

  MessageLocation loc = {
    .kind = MessageLocation_ir_instruction,
    .decl_idx = f->decl,
    .data.offset = scopes_peek_ptr_unchecked(&f->scopes)->pc,
  };
  b32 is_comptime = frame_is_comptime(f);
  u32 residual_count = state->function.builder.kinds.len;

  res = step_instruction(ctx, state);

  if (res.kind == Step_next_step && is_comptime && state->function.builder.kinds.len != residual_count) {
    Message_error(ctx->msg_sink, loc, string_lit("This value is not known at comptime"));
    return (StepResult){ .kind = Step_error };
  }

  return res;
}

StepResult run_toplevel_block(SpecializerContext *ctx, Specializer *state) {
  while (True) {
    StepResult res = step(ctx, state);

    switch (res.kind) {
    case Step_next_step: continue;
    case Step_finished:
    case Step_error:
    case Step_resolve_declaration_value:
    case Step_register_function:
      return res;
    }

    Unreachable();
  }

  Unreachable();
}

