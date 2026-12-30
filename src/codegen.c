#include "blu.h"
#include "tokens.h"
#include "messages.h"
#include "string_interner.h"
#include "source_file.h"
#include "compiler.h"
#include "codegen.h"
#include "sir.h"
#include "symbol_map.h"

typedef struct {
  b32 has_error;
  ArenaSnapshot scope_scratch;

  SIrBuilder builder;
  SymbolMap syms;

  Source *source;

  DeclarationKey parent_mod;
} CodeGen;

internal StringKey intern_ast_label_string(CodeGenContext *ctx, Source *source, AstKey idx) {
  if (key_is_nil(idx)) {
    return (StringKey){0};
  }

  TokenOffset *label = ast_data(&source->ast, idx);
  String str = token_string(&source->tokens, source->text, *label);
  return strings_add(ctx->strings, str);
}

b32 codegen_init(CodeGen *gen, CodeGenContext *context, Source *source, u32 tree_idx) {
  *gen = (CodeGen){
    .has_error = False,
    .scope_scratch = arena_scope_begin(context->scratch),
    .builder = (SIrBuilder){.scratch = context->scratch},
    .source = source,
  };

  symbols_init(&gen->syms, context->gpa, context->scratch);

  u32 parent_idx = source->decls[tree_idx].parent;
  gen->parent_mod = source->decl_keys[parent_idx];

  return True;
}

void codegen_deinit(CodeGen *gen, CodeGenContext *ctx) {
  symbols_deinit(&gen->syms);
  arena_scope_end(ctx->scratch, gen->scope_scratch);
}

typedef enum {
  LOOKUP_BINDING,
  LOOKUP_LOCAL,
  LOOKUP_DECL,
} LookupResultKind;

typedef struct {
  u32 kind;
  union {
    SRef ref;
    DeclarationKey decl_idx;
  } data;
} LookupResult;

// - Assumes that `name` is not a label
internal b32 lookup(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast, LookupResult *res) {
  TokenOffset *tok = ast_data(&gen->source->ast, idx_ast);
  String s = token_string(&gen->source->tokens, gen->source->text, *tok);
  StringKey name = strings_add(ctx->strings, s);

  ScopeEntry *entry = symbols_find(&gen->syms, name);
  if (entry) {
    if (symbols_is_outside_function(&gen->syms, entry)) {
      gen->has_error = True;
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ast_index,
          .source_idx = gen->source->idx,
          .data.ast_index = idx_ast,
        },
        string_lit("Cannot capture '%string' from an enclosing function"),
        s
      );
      return False;
    }

    *res = (LookupResult){
      .kind = (entry->kind == ScopeEntry_binding) ? LOOKUP_BINDING : LOOKUP_LOCAL,
      .data.ref = entry->ref,
    };

    return True;
  }

  DeclarationKey decl = {0};
  b32 found = lookup_identifier(ctx->decls, gen->parent_mod, name, &decl);
  if (!found) {
    gen->has_error = True;
    Message_error(
      ctx->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ast_index,
        .source_idx = gen->source->idx,
        .data.ast_index = idx_ast,
      },
      string_lit("Undeclared name '%string'"),
      s
    );
    return False;
  }

  *res = (LookupResult){ .kind = LOOKUP_DECL, .data.decl_idx = decl };

  return True;
}

b32 sref_is_terminator_instruction(SIrBuilder *builder, SRef ref) {
  if (!sref_is_instruction(ref)) {
    return False;
  }

  InstructionOffset inst = sref_to_instruction(ref);
  SIrOpcode op = sir_builder_get_opcode(builder, inst);

  switch (op) {
  case SIR_br:
  case SIR_repeat:
  case SIR_ret:
    return True;
  default:
  return False;
  }
}

internal b32 find_jump_target(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast, InstructionOffset *out) {
  AstNodes *ast = &gen->source->ast;
  AstBreak *b = ast_data(ast, idx_ast);
  b32 is_continue = ast_kind(ast, idx_ast) == Ast_continue;

  MessageLocation loc = {
    .kind = MessageLocation_ast_index,
    .source_idx = gen->source->idx,
    .data.ast_index = idx_ast,
  };

  String keyword = token_string(&gen->source->tokens, gen->source->text, ast_span(ast, idx_ast).start);

  ScopeEntry *entry;
  if (key_is_some(b->label)) {
    entry = symbols_find(&gen->syms, intern_ast_label_string(ctx, gen->source, b->label));
    if (!entry) {
      gen->has_error = True;
      TokenOffset *label = ast_data(ast, b->label);
      Message_error(ctx->msg_sink, loc, string_lit("Undeclared label '%string'"), token_string(&gen->source->tokens, gen->source->text, *label));
      return False;
    }

    if (is_continue && entry->kind != ScopeEntry_loop) {
      gen->has_error = True;
      Message_error(ctx->msg_sink, loc, string_lit("Cannot continue a block that is not a loop"));
      return False;
    }
  } else {
    entry = symbols_get_enclosing_loop(&gen->syms);
    if (!entry) {
      gen->has_error = True;
      Message_error(ctx->msg_sink, loc, string_lit("'%string' outside of a loop"), keyword);
      return False;
    }
  }

  if (symbols_is_outside_function(&gen->syms, entry)) {
    gen->has_error = True;
    Message_error(ctx->msg_sink, loc, string_lit("Cannot '%string' out of a function"), keyword);
    return False;
  }

  if (symbols_is_outside_comptime(&gen->syms, entry)) {
    gen->has_error = True;
    Message_error(ctx->msg_sink, loc, string_lit("Cannot '%string' out of a comptime expression"), keyword);
    return False;
  }

  *out = sref_to_instruction(entry->ref);
  return True;
}

SRef gen_code_for_ptr(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast) {
  AstNodes *ast = &gen->source->ast;
  AstKind kind = ast_kind(ast, idx_ast);

  switch (kind) {
  case Ast_identifier: {
    LookupResult res;
    b32 ok = lookup(gen, ctx, idx_ast, &res);
    if (!ok) {
      return SREF_NIL;
    }

    switch (Cast(LookupResultKind, res.kind)) {
    case LOOKUP_BINDING: {
      gen->has_error = True;
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ast_index,
          .source_idx = gen->source->idx,
          .data.ast_index = idx_ast,
        },
        string_lit("Cannot assign to an immutable variable")
      );
      return SREF_NIL;
    }
    case LOOKUP_DECL: {
      Declaration *decl = decls_extra_get_ptr(ctx->decls, res.data.decl_idx);
      if (decl->kind != Declaration_decl || !decl->data.decl.is_mut) {
        gen->has_error = True;
        Message_error(
          ctx->msg_sink,
          (MessageLocation){
            .kind = MessageLocation_ast_index,
            .source_idx = gen->source->idx,
            .data.ast_index = idx_ast,
          },
          string_lit("Cannot assign to an immutable declaration")
        );
        return SREF_NIL;
      }

      InstructionOffset inst = sir_builder_add(&gen->builder, SIR_get_decl_value, gen->source->idx, idx_ast);
      sir_builder_set_data(&gen->builder, inst, res.data.decl_idx.x);
      return sref_from_instruction(inst);
    }
    case LOOKUP_LOCAL: return res.data.ref;
    }

    Unreachable();
  } break;
  default: Panic();
  }

  Unreachable();

  return SREF_NIL;
}

internal b32 binary_op_is_cmp(BinaryOpKind op) {
  switch (op) {
  case Cmp_equal:
  case Cmp_not_equal:
  case Cmp_greater_than:
  case Cmp_greater_equal:
  case Cmp_less_than:
  case Cmp_less_equal:
    return True;
  default:
    return False;
  }
}

internal InstructionOffset gen_code_for_binary_op(SIrBuilder *builder, BinaryOpKind op, SRef lhs, SRef rhs, SourceKey source_idx, AstKey ast_idx) {
  // clang-format on
  u8 sir_op;
  switch (op) {
  case Logical_and: Panic();
  case Logical_or: Panic();

  case Mul: sir_op = SIR_mul; break;
  case Div: sir_op = SIR_div; break;
  case Mod: sir_op = SIR_mod; break;
  case Sub: sir_op = SIR_sub; break;
  case Add: sir_op = SIR_add; break;
  case Cmp_equal: sir_op = SIR_cmp_eq; break;
  case Cmp_not_equal: sir_op = SIR_cmp_ne; break;
  case Cmp_greater_than: sir_op = SIR_cmp_gt; break;
  case Cmp_greater_equal: sir_op = SIR_cmp_ge; break;
  case Cmp_less_than: sir_op = SIR_cmp_lt; break;
  case Cmp_less_equal: sir_op = SIR_cmp_le; break;
  case Bit_shift_left: sir_op = SIR_bitshift_left; break;
  case Bit_shift_right: sir_op = SIR_bitshift_right; break;
  case Bit_and: sir_op = SIR_bit_and; break;
  case Bit_xor: sir_op = SIR_bit_xor; break;
  case Bit_or: sir_op = SIR_bit_or; break;
  }
  // clang-format off

  InstructionOffset inst = sir_builder_add(builder, sir_op, source_idx, ast_idx);
  SIrBinary *data = sir_builder_push_data(builder, inst, SIrBinary);
  *data = (SIrBinary){
    .lhs = lhs,
    .rhs = rhs,
  };

  return inst;
}

SRef gen_code(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast, SRef type_destination);

SRef gen_comptime_code(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast, SRef type_destination) {
  SIrBuilder *builder = &gen->builder;
  SourceKey source_idx = gen->source->idx;
  InstructionOffset inst_block = sir_builder_add(builder, SIR_comptime_block, source_idx, idx_ast);
  ScopeKey scope = symbols_push_scope(&gen->syms, ScopeEntry_comptime, inst_block, (StringKey){0}).data.scope_key;
  SRef ref = gen_code(gen, ctx, idx_ast, type_destination);
  symbols_pop_scope(&gen->syms, scope);
  sir_builder_end_block_with(builder, inst_block, inst_block, ref, source_idx, idx_ast);
  return sref_from_instruction(inst_block);
}

internal SRef gen_scoped_value(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast) {
  switch (ast_kind(&gen->source->ast, idx_ast)) {
  case Ast_block:
  case Ast_if_else:
  case Ast_function:
  case Ast_comptime:
  case Ast_literal_array:
  case Ast_dbg: {
    InstructionOffset type = sir_builder_add(&gen->builder, SIR_destination_type, gen->source->idx, idx_ast);
    return gen_code(gen, ctx, idx_ast, sref_from_instruction(type));
  }

  default: return gen_code(gen, ctx, idx_ast, SREF_NIL);
  }
}

internal SRef gen_branch(CodeGen *gen, CodeGenContext *ctx, AstKey branch, SRef fallback, SRef type_destination) {
  if (sref_is_nil(fallback)) {
    return gen_code(gen, ctx, branch, type_destination);
  }

  if (key_is_some(branch)) {
    gen_code(gen, ctx, branch, SREF_NIL);
  }

  return fallback;
}

internal SRef gen_if_else(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast, AstKey cond, AstKey then, SRef then_fallback, AstKey otherwise, SRef otherwise_fallback, SRef type_destination) {
  SIrBuilder *builder = &gen->builder;
  SourceKey source_idx = gen->source->idx;

  InstructionOffset block = sir_builder_add_block(builder, type_destination, source_idx, idx_ast);

  SRef cond_val = gen_code(gen, ctx, cond, sref_from_value(VAL_TYPE_BOOL));

  InstructionOffset condbr = sir_builder_add(builder, SIR_condbr, source_idx, cond);
  SIrCondbr *condbr_data = sir_builder_push_data(builder, condbr, SIrCondbr);

  SRef then_val = gen_branch(gen, ctx, then, then_fallback, type_destination);
  InstructionOffset then_br = sir_builder_add(builder, SIR_br, source_idx, then);
  SIrBr *then_data = sir_builder_push_data(builder, then_br, SIrBr);
  *then_data = (SIrBr){
    .block = block,
    .value = then_val,
  };

  SRef else_val = gen_branch(gen, ctx, otherwise, otherwise_fallback, type_destination);
  sir_builder_end_block_with(builder, block, block, else_val, source_idx, otherwise);

  *condbr_data = (SIrCondbr){
    .cond = cond_val,
    .otherwise = then_br + 1,
  };

  return sref_from_instruction(block);
}

internal BinaryOpKind compound_assign_kind_to_binary_op_kind(AssignKind kind) {
  switch (kind) {
  case Assign_normal: Panic();
  case Assign_mul: return Mul;
  case Assign_div: return Div;
  case Assign_mod: return Mod;
  case Assign_sub: return Sub;
  case Assign_add: return Add;
  case Assign_bit_shift_left: return Bit_shift_left;
  case Assign_bit_shift_right: return Bit_shift_right;
  case Assign_bit_and: return Bit_and;
  case Assign_bit_xor: return Bit_xor;
  case Assign_bit_or: return Bit_or;
  }
}

SRef gen_code(CodeGen *gen, CodeGenContext *ctx, AstKey idx_ast, SRef type_destination) {
  String text = gen->source->text;
  Tokens *tokens = &gen->source->tokens;
  AstNodes *ast = &gen->source->ast;
  SIrBuilder *builder = &gen->builder;
  SourceKey source_idx = gen->source->idx;
  SymbolMap *syms = &gen->syms;

  AstKind kind = ast_kind(ast, idx_ast);
  switch (kind) {
  case Ast_source:      { PanicMsg("Encountered 'Ast_source' in gen_code, which should never happen."); } break;
  case Ast_mod_section: { PanicMsg("Encountered 'Ast_mod_section' in gen_code, which should never happen."); } break;
  case Ast_param:       { PanicMsg("Encountered 'Ast_param' in gen_code, which should never happen."); } break;
  case Ast_label:       { PanicMsg("Encountered 'Ast_label' in gen_code, which should never happen."); } break;

  case Ast_comptime: {
    AstKey *value = ast_data(ast, idx_ast);
    return gen_comptime_code(gen, ctx, *value, type_destination);
  } break;

  case Ast_dbg: {
    AstKey e = *Cast(AstKey *, ast_data(ast, idx_ast));
    SRef val = sir_builder_add_as(builder, type_destination, gen_code(gen, ctx, e, type_destination), source_idx, e);

    InstructionOffset inst = sir_builder_add(builder, SIR_dbg, source_idx, idx_ast);
    sir_builder_set_data(builder, inst, sref_to_u32(val));

    return sref_from_instruction(inst);
  } break;

  case Ast_as:
  case Ast_cast: {
    AstCast *cast = ast_data(ast, idx_ast);

    SRef ref_type = gen_code(gen, ctx, cast->type, sref_from_value(VAL_TYPE_TYPE));
    SRef ref_val = gen_code(gen, ctx, cast->value, (kind == Ast_as) ? ref_type : SREF_NIL);

    InstructionOffset inst = sir_builder_add(builder, (kind == Ast_as) ? SIR_as : SIR_cast, source_idx, idx_ast);
    SIrCast *data = sir_builder_push_data(builder, inst, SIrCast);
    *data = (SIrCast){
      .type_dst = ref_type,
      .val = ref_val,
    };

    return sref_from_instruction(inst);
  } break;

  case Ast_identifier: {
    LookupResult res;
    b32 ok = lookup(gen, ctx, idx_ast, &res);
    if (!ok) {
      return sref_from_value(VAL_NIL_NIL);
    }

    SRef ptr;
    switch (Cast(LookupResultKind, res.kind)) {
    case LOOKUP_BINDING: return res.data.ref;
    case LOOKUP_DECL: {
      InstructionOffset inst_lookup_decl = sir_builder_add(builder, SIR_get_decl_value, source_idx, idx_ast);
      sir_builder_set_data(builder, inst_lookup_decl, res.data.decl_idx.x);

      ptr = sref_from_instruction(inst_lookup_decl);
    } break;
    case LOOKUP_LOCAL: ptr = res.data.ref; break;
    }

    InstructionOffset inst_load = sir_builder_add(builder, SIR_load, source_idx, idx_ast);
    sir_builder_set_data(builder, inst_load, sref_to_u32(ptr));

    return sref_from_instruction(inst_load);
  } break;

  case Ast_block: {
    AstBlock *block = ast_data(ast, idx_ast);
    u32 count = block->count;
    if (count == 0) {
      return sref_from_value(VAL_NIL_NIL);
    }

    InstructionOffset inst_block = sir_builder_add_block(builder, type_destination, source_idx, idx_ast);

    StringKey block_label = intern_ast_label_string(ctx, gen->source, block->label);

    ScopeKey scope_key;
    {
      SymbolsPushScopeResult res = symbols_push_scope(&gen->syms, ScopeEntry_block, inst_block, block_label);
      if (res.err != SYMBOLS_OK) {
        Todo();
      }

      scope_key = res.data.scope_key;
    }

    for (u32 i = 0; i < count-1; i++) {
      gen_code(gen, ctx, block->items[i], SREF_NIL);
    }

    SRef res = gen_code(gen, ctx, block->items[count-1], type_destination);

    if (sref_is_terminator_instruction(builder, res)) {
      sir_builder_end_block(builder, inst_block);
    } else {
      sir_builder_end_block_with(builder, inst_block, inst_block, res, source_idx, idx_ast);
    }

    symbols_pop_scope(&gen->syms, scope_key);

    return sref_from_instruction(inst_block);
  } break;

  case Ast_if_else: {
    AstIfElse *if_else = ast_data(ast, idx_ast);

    SRef fallback = SREF_NIL;
    if (key_is_nil(if_else->otherwise)) {
      fallback = sref_from_value(VAL_NIL_NIL);
    }

    return gen_if_else(gen, ctx, idx_ast, if_else->cond, if_else->then, fallback, if_else->otherwise, fallback, type_destination);
  } break;

  case Ast_type_function: {
    AstTypeFunction *func = ast_data(ast, idx_ast);
    SRef ref_ret_type = gen_code(gen, ctx, func->return_type, SREF_NIL);

    SRef *param_types = arena_push_array(SRef, ctx->scratch, func->count);

    for (u32 i = 0; i < func->count; i++) {
      param_types[i] = gen_code(gen, ctx, func->param_types[i], SREF_NIL);
    }

    InstructionOffset inst_type = sir_builder_add(builder, SIR_type_function, source_idx, idx_ast);

    SIrTypeFunction *data_type = sir_builder_push_data_raw(
      builder,
      inst_type,
      sizeof(SIrTypeFunction) + func->count * sizeof(SRef),
      Align_of(SIrTypeFunction)
    );
    *data_type = (SIrTypeFunction){
      .return_type = ref_ret_type,
      .comptime_params = func->comptime_params,
      .param_count = func->count,
    };

    memcpy(data_type->param_types, param_types, func->count * sizeof(SRef));

    return sref_from_instruction(inst_type);
  } break;

  case Ast_function: {
    AstFunction *func = ast_data(ast, idx_ast);

    InstructionOffset inst_func = sir_builder_add(builder, SIR_func, source_idx, idx_ast);
    SIrFunc *data_func = sir_builder_push_data(builder, inst_func, SIrFunc);

    {
      {
        InstructionOffset return_type_inst = sir_builder_add(builder, SIR_comptime_block, source_idx, func->return_type);
        SRef return_type_ref = SREF_NIL;
        if (key_is_some(func->return_type)) {
          return_type_ref = gen_code(gen, ctx, func->return_type, SREF_NIL);
        }

        sir_builder_end_block_with(builder, return_type_inst, return_type_inst, return_type_ref, source_idx, func->return_type);
      }

      for (u32 i = 0; i < func->count; i++) {
        AstParam *ast_param = ast_data(ast, func->params[i]);

        InstructionOffset param_inst = sir_builder_add(builder, SIR_comptime_block, source_idx, func->params[i]);
        SRef param_type_ref = SREF_NIL;
        if (key_is_some(ast_param->type)) {
          param_type_ref = gen_code(gen, ctx, ast_param->type, SREF_NIL);
        }

        sir_builder_end_block_with(builder, param_inst, param_inst, param_type_ref, source_idx, ast_param->type);
      }
    }

    InstructionOffset param_start = sir_builder_offset(builder, 0);

    ScopeKey scope = symbols_push_scope(&gen->syms, ScopeEntry_function, inst_func, (StringKey){0}).data.scope_key;

    for (u32 i = 0; i < func->count; i++) {
      AstParam *ast_param = ast_data(ast, func->params[i]);

      InstructionOffset param_inst = sir_builder_add(builder, SIR_param, source_idx, func->params[i]);

      StringKey str = strings_add(ctx->strings, token_string(tokens, text, ast_param->name));
      SymbolsPushLocalResult res = symbols_push_local(&gen->syms, ScopeEntry_binding, str, sref_from_instruction(param_inst));
      if (res.err != SYMBOLS_OK) {
        Todo();
      }
    }

    InstructionOffset inst_return_type = sir_builder_add(builder, SIR_return_type, source_idx, idx_ast);

    SRef inst_body = gen_code(gen, ctx, func->body, sref_from_instruction(inst_return_type));

    symbols_pop_scope(syms, scope);

    InstructionOffset inst_ret = sir_builder_add(&gen->builder, SIR_ret, source_idx, func->body);
    sir_builder_set_data(&gen->builder, inst_ret, sref_to_u32(inst_body));

    u32 func_instruction_count = sir_builder_offset(&gen->builder, inst_func);

    *data_func = (SIrFunc){
      .instruction_count = func_instruction_count,
      .comptime_params = func->comptime_params,
      .param_count = func->count,
      .body = param_start,
      .type_hint = type_destination,
    };

    return sref_from_instruction(inst_func);
  } break;

  case Ast_declaration: {
    AstDeclaration *decl = ast_data(ast, idx_ast);

    StringKey str = strings_add(ctx->strings, token_string(&gen->source->tokens, gen->source->text, decl->name));

    SRef ref_decl_type = SREF_NIL;
    if (key_is_some(decl->type)) {
      ref_decl_type = gen_code(gen, ctx, decl->type, sref_from_value(VAL_TYPE_TYPE));
    }

    SRef ref_decl_val = gen_code(gen, ctx, decl->value, ref_decl_type);

    ScopeEntryKind entry_kind;
    SRef ref_entry;
    if (decl->is_mut) {
      if (key_is_nil(decl->type)) {
        InstructionOffset inst_typeof = sir_builder_add(builder, SIR_typeof, source_idx, decl->value);
        sir_builder_set_data(builder, inst_typeof, sref_to_u32(ref_decl_val));
        ref_decl_type = sref_from_instruction(inst_typeof);
      }

      InstructionOffset inst_var = sir_builder_add(builder, SIR_alloc, source_idx, idx_ast);
      sir_builder_set_data(builder, inst_var, sref_to_u32(ref_decl_type));

      InstructionOffset inst_store = sir_builder_add(builder, SIR_store, source_idx, decl->value);
      SIrStore *store = sir_builder_push_data(builder, inst_store, SIrStore);
      *store = (SIrStore){
        .instruction_count = 1,
        .dst = sref_from_instruction(inst_var),
        .value = ref_decl_val,
      };

      entry_kind = ScopeEntry_local;
      ref_entry = sref_from_instruction(inst_var);
    } else {
      entry_kind = ScopeEntry_binding;
      ref_entry = sir_builder_add_as(builder, ref_decl_type, ref_decl_val, source_idx, decl->value);
    }

    SymbolsPushLocalResult res = symbols_push_local(syms, entry_kind, str, ref_entry);
    if (res.err != SYMBOLS_OK) {
      gen->has_error = True;
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ast_index,
          .source_idx = source_idx,
          .data.ast_index = idx_ast,
        },
        string_lit("Variable has already been declared")
      );
    }

    return sref_from_value(VAL_NIL_NIL);
  } break;

  case Ast_literal_u8_string: {
    TokenOffset *tok = ast_data(ast, idx_ast);
    String s = token_string(tokens, text, *tok);

    // s is of the form `u8"x"` and for now we only support strings containing a single character,
    // so no escape codes.
    if (s.len - 4 > 1) {
      Todo();
    }

    u8 data = s.str[3];
    ValueKey idx = values_intern_data(ctx->values, TYPE_U8, &data);

    return sref_from_value(idx);
  } break;

  case Ast_literal_int: {
    TokenOffset *tok = ast_data(ast, idx_ast);
    u64 value;
    u32 err = parse_u64(token_string(tokens, text, *tok), &value);
    if (err == PARSE_U64_OVERFLOW) {
      Message_error(
        ctx->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_ast_index,
          .source_idx = source_idx,
          .data.ast_index = idx_ast,
        },
        string_lit("Integer literal does not fit in u64."));
      gen->has_error = True;
      return sref_from_value(VAL_NIL_NIL);
    }

    if (value > INT64_MAX) {
      Todo();
    }

    ComptimeInt data = Cast(ComptimeInt, value);
    ValueKey idx = values_intern_data(ctx->values, TYPE_COMPTIME_INT, &data);

    return sref_from_value(idx);
  } break;

  case Ast_call: {
    AstCall *ast_call = ast_data(ast, idx_ast);

    SRef callee = gen_code(gen, ctx, ast_call->callee, SREF_NIL);

    InstructionOffset inst_call = sir_builder_add(builder, SIR_call, source_idx, idx_ast);

    SIrCall *call = sir_builder_push_data_raw(
      builder,
      inst_call,
      sizeof(SIrCall) + ast_call->count * sizeof(SIrArg),
      Align_of(SIrCall)
    );
    *call = (SIrCall){
      .func = callee,
      .arg_count = ast_call->count,
    };

    for (u32 i = 0; i < ast_call->count; i++) {
      SRef value = gen_scoped_value(gen, ctx, ast_call->args[i]);
      call->args[i] = (SIrArg){ .end = sir_builder_offset(builder, 0), .value = value };
    }

    call->instruction_count = sir_builder_offset(builder, inst_call);

    return sref_from_instruction(inst_call);
  } break;

  case Ast_builtin: {
    AstBuiltin *builtin = ast_data(ast, idx_ast);
    switch (Cast(BuiltinKind, builtin->kind)) {
    case Builtin_len: {
      SRef val = gen_code(gen, ctx, builtin->args[0], SREF_NIL);

      InstructionOffset inst_len = sir_builder_add(builder, SIR_builtin_len, source_idx, idx_ast);
      sir_builder_set_data(builder, inst_len, sref_to_u32(val));

      return sref_from_instruction(inst_len);
    } break;
    }
  } break;

  case Ast_literal_string: {
    TokenOffset *name = ast_data(ast, idx_ast);
    
    String s = token_string(&gen->source->tokens, gen->source->text, *name);

    ArenaSnapshot snapshot = arena_scope_begin(ctx->scratch);

    u8 *data = arena_push(ctx->scratch, s.len, 1);
    u32 len;
    decode_string_literal(s, data, &len);

    TypeKey type = types_intern(ctx->types, &(Type){
      .kind = Type_array,
      .data.array = {
        .base_type = TYPE_U8,
        .size = len,
      },
    });

    ValueKey idx = values_intern_data(ctx->values, type, data);

    arena_scope_end(ctx->scratch, snapshot);

    return sref_from_value(idx);
  } break;

  case Ast_literal_array: {
    AstLiteralArray *array = ast_data(ast, idx_ast);

    SRef base_type = SREF_NIL;
    if (!sref_is_nil(type_destination)) {
      InstructionOffset inst_base_type = sir_builder_add(builder, SIR_base_type, source_idx, idx_ast);
      sir_builder_set_data(builder, inst_base_type, sref_to_u32(type_destination));
      base_type = sref_from_instruction(inst_base_type);
    }

    u32 size = sizeof(SIrArray) + array->count * sizeof(SRef);
    SIrArray *data = arena_push(ctx->scratch, size, Align_of(SIrArray));
    *data = (SIrArray){ .base_type = base_type, .count = array->count };

    for (u32 i = 0; i < array->count; i++) {
      data->items[i] = gen_code(gen, ctx, array->items[i], base_type);
    }

    InstructionOffset inst = sir_builder_add(builder, SIR_array, source_idx, idx_ast);
    memcpy(sir_builder_push_data_raw(builder, inst, size, Align_of(SIrArray)), data, size);

    return sref_from_instruction(inst);
  } break;

  case Ast_type_slice: {
    AstTypeSlice *slice = ast_data(ast, idx_ast);
    SRef base_type = gen_code(gen, ctx, slice->base, sref_from_value(VAL_TYPE_TYPE));
    InstructionOffset inst = sir_builder_add(builder, SIR_type, source_idx, idx_ast);
    SIrType *data = sir_builder_push_data_raw(builder, inst, sizeof(SIrType) + sizeof(SRef), Align_of(SIrType));
    data->kind = Type_slice;
    data->arg_count = 1;
    data->args[0] = base_type;
    return sref_from_instruction(inst);
  } break;

  case Ast_type_array: {
    AstTypeArray *array = ast_data(ast, idx_ast);

    SRef array_size = gen_comptime_code(gen, ctx, array->size, sref_from_value(VAL_TYPE_USIZE));

    SRef base_type = gen_code(gen, ctx, array->base, sref_from_value(VAL_TYPE_TYPE));

    InstructionOffset inst = sir_builder_add(builder, SIR_type, source_idx, idx_ast);
    SIrType *data = sir_builder_push_data_raw(builder, inst, sizeof(SIrType) + 2 * sizeof(SRef), Align_of(SIrType));
    data->kind = Type_array;
    data->arg_count = 2;
    data->args[SIR_TYPE_ARG_ARRAY_SIZE] = array_size;
    data->args[SIR_TYPE_ARG_ARRAY_BASE_TYPE] = base_type;
    return sref_from_instruction(inst);
  } break;

  case Ast_assign: { 
    AstAssign *assign = ast_data(ast, idx_ast);

    SRef lhs_ptr = gen_code_for_ptr(gen, ctx, assign->lhs);

    InstructionOffset inst_store = sir_builder_add(builder, SIR_store, source_idx, idx_ast);
    SIrStore *store = sir_builder_push_data(builder, inst_store, SIrStore);

    SRef value;
    AssignKind kind = assign->kind;
    if (kind != Assign_normal) {
      BinaryOpKind binop = compound_assign_kind_to_binary_op_kind(kind);

      InstructionOffset lhs = sir_builder_add(builder, SIR_load, source_idx, assign->lhs);
      sir_builder_set_data(builder, lhs, sref_to_u32(lhs_ptr));

      SRef lhs_val = sref_from_instruction(lhs);
      SRef rhs = gen_code(gen, ctx, assign->value, SREF_NIL);

      value = sref_from_instruction(gen_code_for_binary_op(&gen->builder, binop, lhs_val, rhs, source_idx, idx_ast));
    } else {
      value = gen_scoped_value(gen, ctx, assign->value);
    }

    *store = (SIrStore){
      .instruction_count = sir_builder_offset(builder, inst_store),
      .dst = lhs_ptr,
      .value = value,
    };

    return sref_from_value(VAL_NIL_NIL);
  } break;

  case Ast_index: {
    AstIndexData *index = ast_data(ast, idx_ast);
    SRef indexable = gen_code(gen, ctx, index->indexable, SREF_NIL);
    SRef index_at = gen_code(gen, ctx, index->index_at, sref_from_value(VAL_TYPE_USIZE));

    InstructionOffset inst = sir_builder_add(builder, SIR_index, source_idx, idx_ast);
    SIrBinary *data = sir_builder_push_data(builder, inst, SIrBinary);
    *data = (SIrBinary){
      .lhs = indexable,
      .rhs = index_at,
    };

    return sref_from_instruction(inst);
  } break;

  case Ast_unary_op: {
    AstUnaryOp *unary = ast_data(ast, idx_ast);
    UnaryOpKind op = unary->op_kind;

    SRef e = gen_code(gen, ctx, unary->value, SREF_NIL);

    u8 sir_op;
    switch (op) {
    case Negate: sir_op = SIR_negate; break;
    case Logical_not: sir_op = SIR_not; break;
    case Bit_not: Todo(); break;
    }

    InstructionOffset inst = sir_builder_add(builder, sir_op, source_idx, idx_ast);
    sir_builder_set_data(builder, inst, sref_to_u32(e));

    return sref_from_instruction(inst);
  } break;

  case Ast_binary_op: {
    AstBinaryOp *binary = ast_data(ast, idx_ast);

    if (binary->op_kind == Logical_and) {
      return gen_if_else(gen, ctx, idx_ast, binary->lhs, binary->rhs, SREF_NIL, (AstKey){0}, sref_from_value(VAL_BOOL_FALSE), sref_from_value(VAL_TYPE_BOOL));
    }

    if (binary->op_kind == Logical_or) {
      return gen_if_else(gen, ctx, idx_ast, binary->lhs, (AstKey){0}, sref_from_value(VAL_BOOL_TRUE), binary->rhs, SREF_NIL, sref_from_value(VAL_TYPE_BOOL));
    }

    SRef lhs = gen_code(gen, ctx, binary->lhs, SREF_NIL);
    SRef rhs = gen_code(gen, ctx, binary->rhs, SREF_NIL);
    
    InstructionOffset x = gen_code_for_binary_op(&gen->builder, binary->op_kind, lhs, rhs, source_idx, idx_ast);

    return sref_from_instruction(x);
  } break;

  case Ast_while: { 
    AstWhile *ast_while = ast_data(ast, idx_ast);

    InstructionOffset loop = sir_builder_add(builder, SIR_loop, source_idx, idx_ast);

    SRef cond_val = gen_code(gen, ctx, ast_while->cond, sref_from_value(VAL_TYPE_BOOL));

    InstructionOffset condbr_inst = sir_builder_add(builder, SIR_condbr, source_idx, ast_while->cond);
    SIrCondbr *condbr_data = sir_builder_push_data(builder, condbr_inst, SIrCondbr);

    ScopeKey scope_key;
    {
      StringKey loop_label = intern_ast_label_string(ctx, gen->source, ast_while->label);
      SymbolsPushScopeResult res = symbols_push_scope(syms, ScopeEntry_loop, loop, loop_label);
      if (res.err != SYMBOLS_OK) {
        Todo();
      }

      scope_key = res.data.scope_key;
    }

    SRef body = gen_code(gen, ctx, ast_while->body, SREF_NIL);
    Unused(body);

    InstructionOffset repeat_inst = sir_builder_add(builder, SIR_repeat, source_idx, idx_ast);
    sir_builder_set_data(builder, repeat_inst, loop);

    InstructionOffset exit_br_inst = sir_builder_add(builder, SIR_br, source_idx, ast_while->cond);
    SIrBr *exit_br_data = sir_builder_push_data(builder, exit_br_inst, SIrBr);
    *exit_br_data = (SIrBr){
      .block = loop,
      .value = sref_from_value(VAL_NIL_NIL),
    };

    sir_builder_end_block(builder, loop);

    *condbr_data = (SIrCondbr){
      .cond = cond_val,
      .otherwise = exit_br_inst,
    };

    symbols_pop_scope(syms, scope_key);

    return sref_from_instruction(loop);
  } break;

  case Ast_break:
  case Ast_continue: {
    AstBreak *b = ast_data(ast, idx_ast);

    InstructionOffset target;
    if (!find_jump_target(gen, ctx, idx_ast, &target)) {
      return sref_from_value(VAL_NIL_NIL);
    }

    if (kind == Ast_continue) {
      InstructionOffset repeat = sir_builder_add(builder, SIR_repeat, source_idx, idx_ast);
      sir_builder_set_data(builder, repeat, target);
      return sref_from_instruction(repeat);
    }

    SRef value = key_is_some(b->value) ? gen_code(gen, ctx, b->value, sir_builder_get_result_type(builder, target)) : sref_from_value(VAL_NIL_NIL);

    InstructionOffset br = sir_builder_add(builder, SIR_br, source_idx, idx_ast);
    SIrBr *data = sir_builder_push_data(builder, br, SIrBr);
    *data = (SIrBr){
      .block = target,
      .value = value,
    };

    return sref_from_instruction(br);
  } break;
  }

  Unreachable();
}

b32 generate_code(CodeGenContext *ctx, Declaration *decl) {
  Source *source = decl->data.decl.source;

  CodeGen gen;
  b32 ok = codegen_init(&gen, ctx, source, decl->data.decl.tree_idx);
  if (!ok) {
    Todo();
  }

  AstKey ast_idx_decl = source->decls[decl->data.decl.tree_idx].node;
  AstDeclaration *ast_decl = ast_data(&source->ast, ast_idx_decl);

  Assert(ast_kind(&gen.source->ast, ast_idx_decl) == Ast_declaration);

  SIrBuilder *builder = &gen.builder;
  InstructionOffset block_decl = sir_builder_add(builder, SIR_comptime_block, source->idx, ast_idx_decl);

  SRef decl_type;
  {
    InstructionOffset block = sir_builder_add(builder, SIR_comptime_block, source->idx, ast_decl->type);

    SRef ref_decl_type = SREF_NIL;
    if (key_is_some(ast_decl->type)) {
      ref_decl_type = gen_code(&gen, ctx, ast_decl->type, sref_from_value(VAL_TYPE_TYPE));
    }

    sir_builder_end_block_with(builder, block, block, ref_decl_type, source->idx, ast_decl->type);
    decl_type = sref_from_instruction(block);
  }
  
  SRef decl_val;
  {
    InstructionOffset block = sir_builder_add_block(builder, decl_type, source->idx, ast_decl->value);

    SRef ref_decl_val = gen_code(&gen, ctx, ast_decl->value, decl_type);

    sir_builder_end_block_with(builder, block, block, ref_decl_val, source->idx, ast_idx_decl);
    decl_val = sref_from_instruction(block);
  }

  sir_builder_end_block_with(builder, block_decl, block_decl, decl_val, source->idx, ast_idx_decl);

  sir_builder_flatten(builder, ctx->perm, &decl->data.decl.chunk);

  codegen_deinit(&gen, ctx);

  return !gen.has_error;
}
