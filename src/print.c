#include <string.h>
#include <inttypes.h>

#include "blu.h"
#include "types.h"
#include "value_interner.h"
#include "sir.h"
#include "iir.h"
#include "compiler.h"
#include "source_file.h"
#include "print.h"

void print_type(FILE *out, Compiler *compiler, TypeKey idx) {
  ArenaSnapshot snap = arena_scope_begin(&compiler->scratch);
  String s = write_type(&compiler->scratch, &compiler->types, idx);
  fprintf(out, "%.*s", Cast(int, s.len), s.str);
  arena_scope_end(&compiler->scratch, snap);
}

internal char const *resolve_status_string(ResolveStatus status) {
  switch (status) {
  case RESOLVE_STATUS_UNRESOLVED: return "unresolved";
  case RESOLVE_STATUS_RESOLVING: return "resolving";
  case RESOLVE_STATUS_FULLY_RESOLVED: return "fully_resolved";
  case RESOLVE_STATUS_ERROR: return "error";
  }
}

void print_value_raw(FILE *out, Compiler *compiler, u32 flags, TypeKey type, void *data) {
  print_type(out, compiler, type);
  fputs(" ", out);
  Type *t = types_get(&compiler->types, type);
  switch (Cast(TypeKind, t->kind)) {
  case Type_stub: {
    ValueStubRef *ref = data;
    Stub *stub = compiler_get_stub(compiler, ref->stub);
    Value *v = values_get(&compiler->values, stub->val);
    fprintf(out, "(stub_%u) ", ref->stub.x);
    print_value_raw(out, compiler, flags, v->type, v->data);
  } break;
  case Type_comptime_int: {
    fprintf(out, "%lld", Cast(long long, read_int_sign_extend(64, data)));
  } break;
  case Type_integer: {
    if (t->data.integer.signedness == Signed) {
      fprintf(out, "%" PRId64, Cast(i64, read_int_sign_extend(t->data.integer.bitwidth, data)));
    } else {
      fprintf(out, "%" PRIu64, Cast(u64, read_int_zero_extend(t->data.integer.bitwidth, data)));
    }
  } break;
  case Type_bool: {
    fputs((*Cast(u8 *, data)) ? "true" : "false", out);
  } break;
  case Type_type: {
    print_type(out, compiler, *Cast(TypeKey *, data));
  } break;
  case Type_function: {
    if (flags & PrintFlag_expand_function) {
      ValueResidualFunction *func = data;
      fputs("\n", out);
      print_iir_chunk(out, compiler, &compiler_get_function(compiler, func->key)->chunk);
    }
  } break;
  case Type_nil:
  case Type_never:
    break;
  case Type_pointer:
  case Type_slice:
  case Type_array: {
    fprintf(out, "0x%p", data);
  } break;
  }
}

internal void print_sref(FILE *out, Compiler *compiler, SRef ref) {
  if (sref_is_nil(ref)) {
    fprintf(out, "_");
    return;
  }

  if (sref_is_value(ref)) {
    Value *value = values_get(&compiler->values, sref_to_value(ref));
    print_value_raw(out, compiler, 0, value->type, value->data);
  } else {
    fprintf(out, "%%%u", sref_to_instruction(ref));
  }
}

internal void print_iref(FILE *out, Compiler *compiler, IRef ref) {
  if (iref_is_value(ref)) {
    Value *value = values_get(&compiler->values, iref_to_value(ref));
    print_value_raw(out, compiler, 0, value->type, value->data);
  } else {
    fprintf(out, "%%%u", iref_to_instruction(ref));
  }
}

internal char const* typekind_string(u8 kind) {
  switch (Cast(TypeKind, kind)) {
  case Type_stub:         return "stub";
  case Type_comptime_int: return "comptime_int";
  case Type_integer:      return "integer";
  case Type_bool:         return "bool";
  case Type_function:     return "function";
  case Type_nil:          return "nil";
  case Type_never:        return "never";
  case Type_slice:        return "slice";
  case Type_array:        return "array";
  case Type_type:         return "type";
  case Type_pointer:      return "pointer";
  }

  return "<invalid>";
}

internal void print_inst_source(FILE *out, Compiler *compiler, AstAndSourceKey src) {
  fputs(" ; ", out);

  if (key_is_nil(src.source_idx) || key_is_nil(src.ast_idx)) {
    fputs("_\n", out);
    return;
  }

  Source *source = compiler_get_source(compiler, src.source_idx);

  SpanToken span = ast_span(&source->ast, src.ast_idx);

  u32 start = source->tokens.spans[span.start].start;
  u32 end   = source->tokens.spans[span.end - 1].end;

  u8 const *s = source->text.str + start;

  b32 has_newline = False;
  u32 len = Min(end-start, 40);
  for (u32 j = 0; j < len; j++) {
    if (s[j] == '\n') {
      fputs(" ...", out);
      has_newline = True;
      break;
    }

    fputc(s[j], out);
  }

  if (!has_newline && (end-start) > 40) {
    fputs(" ...", out);
  }

  fputs("\n", out);
}

static char const *sir_opcode_names[] = {
#define X(k, name, a, b) [k] = name,
#include "x_sir.h"
#undef X
};

typedef struct {
  u32 count;
  u32 at;
} BlockPrint;

void print_sir_chunk(FILE *out, Compiler *compiler, SIrChunk *chunk) {
  ArenaSnapshot snapshot = arena_scope_begin(&compiler->scratch);

  Stack(BlockPrint) blocks;
  stack_init(&blocks, arena_push_array(BlockPrint, &compiler->scratch, chunk->opcode_count), chunk->opcode_count);

  for (InstructionOffset i = 0; i < chunk->opcode_count; i++) {
    SIrOpcode  op   = sir_chunk_op(chunk, i);

    u32 data = sir_chunk_data(chunk, i);

    u32 depth = blocks.len;

    if (!stack_is_empty(&blocks)) {
      BlockPrint *b = stack_peek_ptr_unchecked(&blocks);
      b->at += 1;
    }

    while (!stack_is_empty(&blocks)) {
      BlockPrint *b = stack_peek_ptr_unchecked(&blocks);
      if (b->at < b->count) {
        break;
      }

      u32 count = b->count;
      stack_pop_unchecked(&blocks);

      if (!stack_is_empty(&blocks)) {
        stack_peek_ptr_unchecked(&blocks)->at += count;
      }
    }

    fprintf(out, "%4u | \033[1m%*s%s\033[22m ", i, depth * 2, "", sir_opcode_names[op]);

    void *extra = sir_chunk_extra(chunk, i);

    switch (op) {
    case SIR_func: {
      SIrFunc *func = extra;
      fprintf(out, "instruction_count=%u comptime_params=0x%x body=%%%u type_hint=", func->instruction_count, func->comptime_params, func->body);
      print_sref(out, compiler, func->type_hint);
      stack_push(&blocks, ((BlockPrint){ .count = func->instruction_count - 1, .at = 0 }));
    } break;

    case SIR_condbr: {
      SIrCondbr *cond_br = extra;
      fputs("cond=", out);
      print_sref(out, compiler, cond_br->cond);
      fprintf(out, " otherwise=%%%u", cond_br->otherwise);
    } break;

    case SIR_index:
    case SIR_mul:
    case SIR_div:
    case SIR_mod:
    case SIR_sub:
    case SIR_add:
    case SIR_cmp_eq:
    case SIR_cmp_ne:
    case SIR_cmp_gt:
    case SIR_cmp_ge:
    case SIR_cmp_lt:
    case SIR_cmp_le:
    case SIR_bitshift_left: 
    case SIR_bitshift_right: 
    case SIR_bit_and: 
    case SIR_bit_or: 
    case SIR_bit_xor: {
      SIrBinary *binary = extra;
      print_sref(out, compiler, binary->lhs);
      fputs(", ", out);
      print_sref(out, compiler, binary->rhs);
    } break;

    case SIR_negate:
    case SIR_not: {
      print_sref(out, compiler, (SRef){data});
    } break;

    case SIR_block:
    case SIR_comptime_block:
    case SIR_loop: {
      u32 count = sir_chunk_block_count(chunk, i);
      fprintf(out, "count=%u", count);

      if (op == SIR_block) {
        SIrBlock *block = extra;
        if (!sref_is_nil(block->result_type)) {
          fputs(" result_type=", out);
          print_sref(out, compiler, block->result_type);
        }
      }

      stack_push(&blocks, ((BlockPrint){ .count = count - 1, .at = 0 }));
    } break;

    case SIR_br: {
      SIrBr *br = extra;
      fprintf(out, "block=%%%u ", br->block);
      print_sref(out, compiler, br->value);
    } break;

    case SIR_param:
    case SIR_destination_type:
    case SIR_return_type: break;

    case SIR_repeat: {
      fprintf(out, "%%%u", data);
    } break;

    case SIR_dbg:
    case SIR_builtin_len:
    case SIR_ret:
    case SIR_load:
    case SIR_typeof:
    case SIR_base_type:
    case SIR_alloc: {
      print_sref(out, compiler, (SRef){data});
    } break;

    case SIR_store: {
      SIrStore *store = extra;
      fprintf(out, "count=%u dst=", store->instruction_count);
      print_sref(out, compiler, store->dst);
      fputs(" value=", out);
      print_sref(out, compiler, store->value);

      if (store->instruction_count > 1) {
        stack_push(&blocks, ((BlockPrint){ .count = store->instruction_count - 1, .at = 0 }));
      }
    } break;

    case SIR_call: {
      SIrCall *call = extra;
      fprintf(out, "count=%u ", call->instruction_count);
      print_sref(out, compiler, call->func);
      if (call->arg_count) {
        fputs(" ", out);
      }
      for (u32 j = 0; j < call->arg_count; j++) {
        if (j != 0) {
          fputs(", ", out);
        }
        fprintf(out, "{end=%%%u value=", call->args[j].end);
        print_sref(out, compiler, call->args[j].value);
        fputs("}", out);
      }

      if (call->instruction_count > 1) {
        stack_push(&blocks, ((BlockPrint){ .count = call->instruction_count - 1, .at = 0 }));
      }
    } break;

    case SIR_get_decl_value: {
      fprintf(out, "decl=%u", data);
    } break;

    case SIR_as:
    case SIR_cast: {
      SIrCast *cast = extra;
      print_sref(out, compiler, cast->type_dst);
      fputs(" ", out);
      print_sref(out, compiler, cast->val);
    } break;

    case SIR_unify: {
      SIrUnify *unify = extra;
      print_sref(out, compiler, unify->type_lhs);
      fputs(" ", out);
      print_sref(out, compiler, unify->type_rhs);
    } break;

    case SIR_array: {
      SIrArray *array = extra;
      fputs("base_type=", out);
      print_sref(out, compiler, array->base_type);
      for (u32 j = 0; j < array->count; j++) {
        fputs(", ", out);
        print_sref(out, compiler, array->items[j]);
      }
    } break;

    case SIR_type: {
      SIrType *type = extra;
      fprintf(out, "%s ", typekind_string(type->kind));
      for (u32 j = 0; j < type->arg_count; j++) {
        if (j != 0) {
          fputs(", ", out);
        }
        print_sref(out, compiler, type->args[j]);
      }
    } break;

    case SIR_type_function: {
      SIrTypeFunction *type = extra;
      fputs("(", out);
      for (u32 j = 0; j < type->param_count; j++) {
        if (j != 0) {
          fputs(", ", out);
        }
        if (is_param_comptime(type->comptime_params, j)) {
          fputs("comptime ", out);
        }
        print_sref(out, compiler, type->param_types[j]);
      }
      fputs(") ", out);
      print_sref(out, compiler, type->return_type);
    } break;
    }

    print_inst_source(out, compiler, chunk->sources[i]);
  }

  arena_scope_end(&compiler->scratch, snapshot);
}

static char const *iir_opcode_names[] = {
#define X(k, name, a, b) [k] = name,
#include "x_iir.h"
#undef X
};

void print_iir_chunk(FILE *out, Compiler *compiler, IIrChunk *chunk) {
  ArenaSnapshot snapshot = arena_scope_begin(&compiler->scratch);

  Stack(BlockPrint) blocks;
  stack_init(&blocks, arena_push_array(BlockPrint, &compiler->scratch, chunk->opcode_count), chunk->opcode_count);

  for (InstructionOffset i = 0; i < chunk->opcode_count; i++) {
    IIrOpcode op = iir_chunk_op(chunk, i);

    u32 data = iir_chunk_data(chunk, i);

    u32 depth = blocks.len;

    if (!stack_is_empty(&blocks)) {
      BlockPrint *b = stack_peek_ptr_unchecked(&blocks);
      b->at += 1;
    }

    while (!stack_is_empty(&blocks)) {
      BlockPrint *b = stack_peek_ptr_unchecked(&blocks);
      if (b->at < b->count) {
        break;
      }

      u32 count = b->count;
      stack_pop_unchecked(&blocks);

      if (!stack_is_empty(&blocks)) {
        stack_peek_ptr_unchecked(&blocks)->at += count;
      }
    }

    fprintf(out, "%4u | \033[1m%*s%s\033[22m", i, depth * 2, "", iir_opcode_names[op]);

    switch (op) {
    case IIR_func:
    case IIR_block:
    case IIR_loop: {
      fprintf(out, " count=%u", data);
      stack_push(&blocks, ((BlockPrint){ .count = data - 1, .at = 0 }));
    } break;

    case IIR_param:
    case IIR_alloc: break;

    case IIR_global: {
      fprintf(out, " offset=%u", vref_to_offset((ValueRef){data}));
    } break;

    case IIR_bit_not:
    case IIR_int_extend:
    case IIR_int_cast_check:
    case IIR_load:
    case IIR_ret:
    case IIR_dbg:
    case IIR_builtin_len: {
      fputs(" ", out);
      print_iref(out, compiler, iir_chunk_ref(chunk, i));
    } break;

    case IIR_index:
    case IIR_index_ptr:
    case IIR_int_cmp_eq:
    case IIR_int_cmp_ne:
    case IIR_int_cmp_gt:
    case IIR_int_cmp_ge:
    case IIR_int_cmp_lt:
    case IIR_int_cmp_le:
    case IIR_bit_and:
    case IIR_bit_or:
    case IIR_bit_xor:
    case IIR_int_mod:
    case IIR_int_add:
    case IIR_int_sub:
    case IIR_int_mul:
    case IIR_int_div: {
      IIrBinary *bin = iir_chunk_extra(chunk, i);
      fputs(" ", out);
      print_iref(out, compiler, bin->lhs);
      fputs(", ", out);
      print_iref(out, compiler, bin->rhs);
    } break;

    case IIR_store: {
      IIrStore *store = iir_chunk_extra(chunk, i);
      fputs(" ptr=", out);
      print_iref(out, compiler, store->ptr);
      fputs(" value=", out);
      print_iref(out, compiler, store->value);
    } break;

    case IIR_condbr: {
      IIrCondbr *condbr = iir_chunk_extra(chunk, i);
      fputs(" cond=", out);
      print_iref(out, compiler, condbr->cond);
      fprintf(out, " otherwise=%%%u", condbr->otherwise);
    } break;

    case IIR_br: {
      IIrBr *br = iir_chunk_extra(chunk, i);
      fprintf(out, " block=%%%u ", br->block);
      print_iref(out, compiler, br->value);
    } break;

    case IIR_repeat: {
      fprintf(out, " %%%u", data);
    } break;

    case IIR_call: {
      IIrCall *call = iir_chunk_extra(chunk, i);
      fputs(" ", out);
      print_iref(out, compiler, call->func_ptr);
      if (call->arg_count) {
        fputs(" ", out);
      }
      for (u32 j = 0; j < call->arg_count; j++) {
        if (j != 0) {
          fputs(", ", out);
        }
        print_iref(out, compiler, call->args[j]);
      }
    } break;
    }

    fputs(" : ", out);
    print_type(out, compiler, iir_chunk_type(chunk, i));

    print_inst_source(out, compiler, chunk->sources[i]);
  }

  arena_scope_end(&compiler->scratch, snapshot);
}

void print_tokens(Tokens *tokens, String source) {
  for (u32 i = 0; i < tokens->tok_count; i++) {
    u8      kind = tokens->kinds[i];
    SpanU32 span = tokens->spans[i];

    char const *s = Cast(char const*, source.str + span.start);
    int len = Cast(int, span.end - span.start);

    char const *kind_string = token_kind_string(kind);

    printf("%5u | %5u:%5u - %s - \"%.*s\"\n", i, span.start, span.end, kind_string, len, s);
  }
}

void print_ast_nodes(AstNodes *nodes, Tokens *tokens, String source) {
  Unused(tokens, source);

  for (u32 i = 1; i < nodes->count; i++) {
    u8 kind = nodes->kinds[i];
    String kind_string = ast_kind_string(kind);

    printf("%.*s\n", Cast(int, kind_string.len), kind_string.str);
  }
}

