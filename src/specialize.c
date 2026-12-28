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

void specializer_init_function(SpecializerContext *ctx, Specializer *state, StubKey stub_key);

internal IRef resolve(Frame *f, SRef ref);

internal InstructionOffset expect_residual_at_instruction_index(Frame *f, InstructionOffset inst);
internal b32 expect_comptime_value_or_nil(SpecializerContext *ctx, Specializer *state, SRef ref, ValueKey *out);
internal b32 expect_some_comptime_value(SpecializerContext *sp, Specializer *state, SRef ref, ValueKey *out);
internal b32 _get_value_expect_type(SpecializerContext *sp, Specializer *state, ValueKey val, TypeKey *out);
internal b32 expect_some_type_value(SpecializerContext *sp, Specializer *state, SRef ref, TypeKey *out);
internal b32 expect_type_value_or_nil(SpecializerContext *sp, Specializer *state, SRef ref, TypeKey *out);
internal TypeKey type_of_val(SpecializerContext *ctx, ValueKey v);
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

  case Coercion_array_to_slice: Todo();
  case Coercion_comptime: Unreachable();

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
    return False;
  case Scope_comptime:
  case Scope_comptime_function:
  case Scope_comptime_call:
  case Scope_signature_of_function:
    return True;
  }
}

Scope *find_scope(ScopeStack *scopes, InstructionOffset start_of_block) {
  for (u32 i = 0; i < scopes->len; i++) {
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

  if (kind == Scope_comptime_call) {
    span->data.comptime_call.scratch_snapshot = arena_scope_begin(ctx->scratch);
  }

  return span;
}

Scope frame_pop_scope(Frame *frame) {
  Scope *top = scopes_peek_ptr_unchecked(&frame->scopes);
  if (top->scope_kind == Scope_comptime) {
    ArenaSnapshot snapshot = top->data.comptime.memory_snapshot;
    arena_scope_end(snapshot.arena, snapshot);
  }

  if (top->scope_kind == Scope_comptime_call) {
    ArenaSnapshot snapshot = top->data.comptime_call.scratch_snapshot;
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
  store_inst_type(f, idx, type_of_val(ctx, val));
}

internal TypeKey get_sref_type(SpecializerContext *ctx, Frame *f, SRef ref) {
  if (sref_is_some_value(ref)) {
    Value *v = values_get(ctx->values, sref_to_value(ref));
    return v->type;
  }

  TypeKey type = f->inst_types[sref_to_instruction(ref)];
  ttld_assert_safe(key_is_some(type));
  return type;
}

internal TypeKey get_iref_type(SpecializerContext *ctx, Specializer *sp, IRef ref) {
  if (iref_is_some_value(ref)) {
    Value *v = values_get(ctx->values, iref_to_value(ref));
    return v->type;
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

    case Scope_comptime_call: {
      frame_pop_scope(f);
    } break;

    case Scope_block: {
      b32 ok = finalize_residual_block(ctx, builder, f, span);
      if (!ok) {
        Todo();
      }

      frame_pop_scope(f);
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
    string_lit("Value must be comptime known")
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

internal TypeKey type_of_val(SpecializerContext *ctx, ValueKey v) {
  Assert(key_is_some(v));

  Value *val = values_get(ctx->values, v);
  return val->type;
}

internal ValueKey val_from_type(SpecializerContext *ctx, TypeKey t) {
  return values_intern_data(ctx->values, TYPE_TYPE, &t);
}

internal ValueKey val_from_usize(SpecializerContext *ctx, usize x) {
  return values_intern_data(ctx->values, TYPE_USIZE, &x);
}

internal ValueKey create_value_pointer(SpecializerContext *sp, ValueKey idx) {
  TypeKey type_ptr = types_add_pointer(sp->types, values_get(sp->values, idx)->type);

  ValuePointer data = {
    .base = vref_from_value(idx),
    .offset = 0,
  };

  return values_intern_data(sp->values, type_ptr, &data);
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
  type_value->data.function.param_count = func->param_count;

  InstructionOffset at = pc + 1;
  for (u32 i = 0; i < 1 + func->param_count; i++) {
    TypeKey *dst = (i == 0) ? &type_value->data.function.return_type : &type_value->data.function.param_types[i - 1];

    b32 ok = expect_type_value_or_nil(ctx, state, sref_from_instruction(at), dst);
    if (!ok) {
      arena_scope_end(ctx->scratch, snapshot);
      return False;
    }

    at += sir_chunk_block_count(f->chunk, at);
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

internal InstructionOffset push_function_frame(SpecializerContext *ctx, Specializer *state, Stub *stub, ScopeKind kind) {
  Declaration *decl = decls_extra_get_ptr(ctx->declarations, stub->decl);
  Frame *f = frame_push(ctx, state, decl);

  SIrFunc *ir_func = sir_chunk_extra(f->chunk, stub->inst);
  Scope *scope = frame_push_scope(ctx, f, kind, stub->inst, ir_func->instruction_count);

  TypeFunction *type = &types_get(ctx->types, stub->type_hint)->data.function;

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

void specializer_init_function(SpecializerContext *ctx, Specializer *state, StubKey stub_key) {
  Stub *stub = compiler_get_stub(ctx->compiler, stub_key);

  zero_struct(Specializer, state);

  IIrBuilder *builder = &state->function.builder;
  builder->scratch = ctx->scratch;

  InstructionOffset params = push_function_frame(ctx, state, stub, Scope_function);
  Frame *f = state->frame;

  InstructionOffset inst_func = iir_builder_add(builder, IIR_func, f->chunk->sources[stub->inst]);
  iir_builder_set_type(builder, inst_func, stub->type_hint);

  u32 param_count = types_get(ctx->types, stub->type_hint)->data.function.param_count;
  for (u32 i = 0; i < param_count; i++) {
    InstructionOffset inst_param = iir_builder_add(builder, IIR_param, f->chunk->sources[params + i]);
    iir_builder_set_type(builder, inst_param, f->inst_types[params + i]);
    store_inst_value(f, params + i, iref_from_instruction(inst_param));
  }
}

internal StepResult step(SpecializerContext *ctx, Specializer *state) {
  Frame *f = state->frame;
  IIrBuilder *builder = &state->function.builder;

  {
    StepResult res = pop_finished_scopes(ctx, state);
    if (res.kind != Step_next_step) {
      return res;
    }
  }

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

          TypeKey ptr_type = types_add_pointer(ctx->types, type_of_val(ctx, stub->val));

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
      Assert(target->scope_kind == Scope_comptime);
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
        f->inst_types[br->block] = type_of_val(ctx, val);
      }

      store_inst_value(f, br->block, iref_from_value(val));

      for (u32 i = f->scopes.len; i-- > 0;) {
        Scope *scope = scopes_ptr_at_unchecked(&f->scopes, i);
        scope->pc = scope->end;
        if (scope->start == br->block) {
          break;
        }
      }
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

    s->pc += 1;
  } break;

  case SIR_type: {
    SIrType *type = sir_chunk_extra(f->chunk, pc);

    TypeKey t;
    switch (Cast(TypeKind, type->kind)) {
    case Type_function: {
      Assert(type->arg_count != 0);

      u32 param_count = type->arg_count - 1;

      TypeKey return_type;
      b32 ok = expect_type_value_or_nil(ctx, state, type->args[0], &return_type);
      Assert(ok);

      ArenaSnapshot snapshot = arena_scope_begin(ctx->scratch);

      Type *func = arena_push_type_function(ctx->scratch, param_count);
      func->kind = Type_function;
      func->data.function.return_type = return_type;
      func->data.function.param_count = param_count;

      for (u32 i = 0; i < param_count; i++) {
        ok = expect_type_value_or_nil(ctx, state, type->args[1 + i], &func->data.function.param_types[i]);
        Assert(ok);
      }

      t = types_intern(ctx->types, func);

      arena_scope_end(ctx->scratch, snapshot);
    } break;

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

      Scope *call = scopes_peek_ptr_unchecked(&state->frame->scopes);
      Assert(call->scope_kind == Scope_comptime_call);
      store_inst_value(state->frame, call->start, val);
      store_inst_type(state->frame, call->start, return_type);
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

    IRef func = resolve(f, call->func);

    if (!iref_is_some_value(func)) {
      Todo();
    }

    TypeKey type_func = get_value_type(ctx, iref_to_value(func));

    if (types_get(ctx->types, type_func)->kind != Type_function) {
      Message_error(ctx->msg_sink, loc, string_lit("Cannot call a value of type %type"), type_func);
      return (StepResult){ .kind = Step_error };
    }

    u32 param_count = types_get(ctx->types, type_func)->data.function.param_count;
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

    if (!is_comptime && is_type_comptime(ctx->types, type_func)) {
      Message_error(ctx->msg_sink, loc, string_lit("A function of type %type can only be called at comptime"), type_func);
      return (StepResult){ .kind = Step_error };
    }

    if (is_comptime && state->frame_count > MAX_COMPTIME_CALL_DEPTH) {
      Message_error(
        ctx->msg_sink,
        loc,
        string_lit("Comptime calls are nested more than %u64 levels deep"),
        Cast(u64, MAX_COMPTIME_CALL_DEPTH)
      );
      return (StepResult){ .kind = Step_error };
    }

    if (is_comptime) {
      frame_push_scope(ctx, f, Scope_comptime_call, pc, 1);
    }

    IRef *args = arena_push_array(IRef, ctx->scratch, call->arg_count);

    for (u32 i = 0; i < call->arg_count; i++) {
      IRef arg = resolve(f, call->args[i]);
      TypeKey type_param = types_get(ctx->types, type_func)->data.function.param_types[i];

      if (key_is_nil(type_param)) {
        args[i] = arg;
        continue;
      }

      b32 ok = coerce(ctx, state, arg, type_param, pc, &args[i]);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }
    }

    if (is_comptime) {
      Value *v = values_get(ctx->values, iref_to_value(func));
      Assert(key_eq(v->type, TYPE_STUB));

      Stub *stub = compiler_get_stub(ctx->compiler, Cast(ValueStubRef *, v->data)->stub);
      InstructionOffset params = push_function_frame(ctx, state, stub, Scope_comptime_function);

      for (u32 i = 0; i < param_count; i++) {
        store_inst_value(state->frame, params + i, args[i]);
      }

      s->pc += 1;
      break;
    }

    TypeKey return_type = types_get(ctx->types, type_func)->data.function.return_type;

    InstructionOffset inst_call = iir_builder_add(builder, IIR_call, f->chunk->sources[pc]);

    IIrCall *data_call = iir_builder_push_data_raw(
      builder,
      inst_call,
      sizeof(IIrCall) + call->arg_count * sizeof(IRef),
      Align_of(IIrCall)
    );

    *data_call = (IIrCall){
      .func_ptr = func,
      .arg_count = call->arg_count,
    };

    for (u32 i = 0; i < call->arg_count; i++) {
      data_call->args[i] = args[i];
    }

    store_inst_type(f, pc, return_type);
    iir_builder_set_type(builder, inst_call, return_type);

    store_inst_value(f, pc, iref_from_instruction(inst_call));

    s->pc += 1;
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

  case SIR_comptime_capture: {
    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};
    IRef val = resolve(f, ref);

    if (iref_is_instruction(val)) {
      String reason;
      switch (sir_chunk_op(f->chunk, sref_to_instruction(ref))) {
      case SIR_param: reason = string_lit("Parameter '%string' is not known at comptime"); break;
      case SIR_alloc: reason = string_lit("Runtime variable '%string' cannot be used at comptime"); break;
      default: reason = string_lit("'%string' is computed at runtime and cannot be used at comptime"); break;
      }

      AstAndSourceKey src = f->chunk->sources[pc];
      Source *source = compiler_get_source(ctx->compiler, src.source_idx);
      TokenOffset *name = ast_data(&source->ast, src.ast_idx);

      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = pc,
        },
        reason,
        token_string(&source->tokens, source->text, *name)
      );
      return (StepResult){ .kind = Step_error };
    }

    store_inst_value(f, pc, val);
    store_inst_type(f, pc, get_sref_type(ctx, f, ref));

    s->pc += 1;
  } break;

  case SIR_builtin_debug: {
    if (frame_is_comptime(f)) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = pc,
        },
        string_lit("#debug cannot be used at comptime")
      );
      return (StepResult){ .kind = Step_error };
    }

    SRef ref = (SRef){sir_chunk_data(f->chunk, pc)};

    TypeKey type = get_sref_type(ctx, f, ref);

    f->inst_types[pc] = type;

    IRef val = resolve(f, ref);

    InstructionOffset inst = iir_builder_add(builder, IIR_builtin_debug, f->chunk->sources[pc]);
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

      TypeKey type_idx = type_of_val(ctx, iref_to_value(val));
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

    if (iref_is_some_value(dst)) {
      Todo();
    } else {
      IRef val = resolve(f, store->value);

      TypeKey type_dst;
      {
        TypeKey type_dst_ptr = get_sref_type(ctx, f, store->dst);
        Type *t = types_get(ctx->types, type_dst_ptr);
        Assert(t->kind == Type_pointer);
        type_dst = t->data.pointer.base_type;
      }

      ValueKey comptime_val;
      if (iref_is_offset(dst) && !expect_some_comptime_value(ctx, state, store->value, &comptime_val)) {
        return (StepResult){ .kind = Step_error };
      }

      b32 ok = coerce(ctx, state, val, type_dst, pc, &val);
      if (!ok) {
        return (StepResult){ .kind = Step_error };
      }

      if (iref_is_offset(dst)) {
        TypeSizeInfo size_info = types_value_layout_by_key(ctx->types, type_dst);
        memcpy(ptr_offset(ctx->memory->base, iref_to_offset(dst)), values_get(ctx->values, iref_to_value(val))->data, size_info.size);
      } else {
        InstructionOffset inst = iir_builder_add(builder, IIR_store, f->chunk->sources[pc]);
        IIrStore *data = iir_builder_push_data(builder, inst, IIrStore);

        *data = (IIrStore){
          .ptr = dst,
          .value = val,
        };

        iir_builder_set_type(builder, inst, type_dst);
      }
    }

    s->pc += 1;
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
    b32 ok = expect_some_type_value(ctx, state, ref, &type);
    if (!ok) {
      Todo();
    }

    Type *t = types_get(ctx->types, type);

    TypeKey base_type;
    // clang-format off
    switch (t->kind) {
    case Type_pointer: base_type = t->data.pointer.base_type; break;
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
        string_lit("Tried to get base type of type %type that is not a pointer, array or slice. This is likely a compiler bug"),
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

  case SIR_typeof_param: {
    SIrTypeofParam *typeof_param = sir_chunk_extra(f->chunk, pc);

    TypeKey type;
    b32 ok = expect_some_type_value(ctx, state, typeof_param->function_type, &type);
    if (!ok) {
      return (StepResult){ .kind = Step_error };
    }

    Type *t = types_get(ctx->types, type);

    if (t->kind != Type_function) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Cannot call a value of type %type"),
        type
      );

      return (StepResult){ .kind = Step_error };
    }

    if (typeof_param->param_index >= t->data.function.param_count) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ir_instruction,
          .decl_idx = state->frame->decl,
          .data.offset = s->pc,
        },
        string_lit("Too many arguments for function of type %type"),
        type
      );

      return (StepResult){ .kind = Step_error };
    }

    store_inst_comptime(ctx, f, pc, val_from_type(ctx, t->data.function.param_types[typeof_param->param_index]));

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
      while (scopes_peek_ptr_unchecked(&f->scopes)->start != loop) {
        Assert(scopes_peek_ptr_unchecked(&f->scopes)->scope_kind == Scope_comptime);
        frame_pop_scope(f);
      }

      scopes_peek_ptr_unchecked(&f->scopes)->pc = loop + 1;
      break;
    }

    InstructionOffset inst = iir_builder_add(builder, IIR_repeat, f->chunk->sources[pc]);
    iir_builder_set_data(builder, inst, expect_residual_at_instruction_index(f, loop));
    iir_builder_set_type(builder, inst, TYPE_NEVER);

    store_inst_value(f, pc, iref_from_instruction(inst));

    s->pc += 1;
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

