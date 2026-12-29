#include "compiler.h"
#include "source_file.h"
#include "string_interner.h"
#include "codegen.h"
#include "specialize.h"
#include "resolver.h"
#include "interpret.h"
#include "iir.h"
#include "print.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <stdarg.h>

#define SEGMENTLIST_NAME SourceList
#define SEGMENTLIST_TYPE Source
#define SEGMENTLIST_FUNCTION_PREFIX sources
#define SEGMENTLIST_MIN_SIZE_LOG2 SOURCELIST_MIN_SIZE_LOG2
#define SEGMENTLIST_SEGMENT_COUNT SOURCELIST_SEGMENT_COUNT
#define SEGMENTLIST_LINKAGE internal
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

#define SEGMENTLIST_NAME DeclIdxList
#define SEGMENTLIST_TYPE DeclarationKey
#define SEGMENTLIST_FUNCTION_PREFIX user_decls
#define SEGMENTLIST_MIN_SIZE_LOG2 DECLIDXLIST_MIN_SIZE_LOG2
#define SEGMENTLIST_SEGMENT_COUNT DECLIDXLIST_SEGMENT_COUNT
#define SEGMENTLIST_LINKAGE internal
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

#define SEGMENTLIST_NAME STUB_LIST_NAME
#define SEGMENTLIST_TYPE STUB_LIST_TYPE
#define SEGMENTLIST_FUNCTION_PREFIX stubs
#define SEGMENTLIST_MIN_SIZE_LOG2 STUB_LIST_MIN_SIZE_LOG2
#define SEGMENTLIST_SEGMENT_COUNT STUB_LIST_SEGMENT_COUNT
#define SEGMENTLIST_LINKAGE internal
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

#define SEGMENTLIST_NAME RESIDUAL_FUNCTION_LIST_NAME
#define SEGMENTLIST_TYPE RESIDUAL_FUNCTION_LIST_TYPE
#define SEGMENTLIST_FUNCTION_PREFIX functions
#define SEGMENTLIST_MIN_SIZE_LOG2 RESIDUAL_FUNCTION_LIST_MIN_SIZE_LOG2
#define SEGMENTLIST_SEGMENT_COUNT RESIDUAL_FUNCTION_LIST_SEGMENT_COUNT
#define SEGMENTLIST_LINKAGE internal
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

internal usize call_key_size(CallKey *key) {
  return sizeof(CallKey) + key->arg_count * sizeof(ValueKey);
}

internal u32 hash_call_key(void *context, CallKey *key) {
  Unused(context);
  return XXH32(key, call_key_size(key), 0);
}

internal b32 cmp_call_key(void *context, CallKey *a, CallKey *b) {
  Unused(context);
  return a->arg_count == b->arg_count && memcmp(a, b, call_key_size(a)) == 0;
}

#define HASHMAP_NAME            CallCache
#define HASHMAP_KEY_TYPE        CallKeyPtr
#define HASHMAP_VALUE_TYPE      ValueKey
#define HASHMAP_FUNCTION_PREFIX calls
#define HASHMAP_LINKAGE         internal
#define HASHMAP_HASH_FN         hash_call_key
#define HASHMAP_KEY_COMPARE_FN  cmp_call_key
#define HASHMAP_OUTPUT_DEFINITIONS
#include "hashmap.h"

internal void *
cstd_alloc_fn(void *ctx, void *p, usize old_byte_size, usize new_byte_size, u32 align) {
  Unused(ctx);

  if (new_byte_size == 0) {
    if (!is_null(p)) {
      free(Cast(void **, p)[-1]);
    }
    return Null;
  }

  Assert(align != 0 && is_zero_or_power_of_two(align));

  usize a = Max(Cast(usize, align), Align_of(void *));
  u8 *raw = malloc(sizeof(void *) + a - 1 + new_byte_size);
  if (is_null(raw)) {
    return Null;
  }

  uintptr_t addr = (Cast(uintptr_t, raw) + sizeof(void *) + a - 1) & ~Cast(uintptr_t, a - 1);
  void **aligned = Cast(void **, addr);
  aligned[-1] = raw;

  if (!is_null(p)) {
    memcpy(aligned, p, Min(old_byte_size, new_byte_size));
    free(Cast(void **, p)[-1]);
  }

  return aligned;
}

Allocator const cstd_allocator = {
  .fn = cstd_alloc_fn,
};

internal void
compiler_add_message(void *user, u8 severity, MessageLocation location, String format, ...) {
  Compiler *compiler = user;

  u32 arg_count = message_format_arg_count(format);

  Message *msg = arena_push(
    &compiler->arena,
    sizeof(Message) + arg_count * sizeof(MessageArg),
    Align_of(Message)
  );

  msg->severity = severity;
  msg->location = location;
  msg->format = arena_copy_string(&compiler->arena, format);

  va_list vl;
  va_start(vl, format);
  message_collect_args(format, vl, msg->args, arg_count);
  va_end(vl);

  msglist_append(&compiler->msg_list, &compiler->arena, msg);
}

internal void add_primitive(Compiler *compiler, String name, ValueKey val) {
  DeclarationKey idx = decls_add(
    &compiler->decls,
    (DeclarationPath){.parent = {0}, .name = strings_add(&compiler->strings, name)});

  decls_set_extra(
    &compiler->decls,
    idx,
    (Declaration){.idx = idx, .kind = Declaration_primitive, .data.primitive = val});
}

void compiler_init(Compiler *compiler, CLIOptions *options) {
  zero_struct(Compiler, compiler);

  compiler->options = options;

  arena_init(
    &compiler->arena,
    &(ArenaOptions){
      .reserve_size = MiB(16),
      .initial_commit_size = MiB(1),
    });

  arena_init(
    &compiler->scratch,
    &(ArenaOptions){
      .reserve_size = GiB(1),
      .initial_commit_size = MiB(1),
    });

  arena_init(
    &compiler->memory,
    &(ArenaOptions){
      .reserve_size = GiB(1),
      .initial_commit_size = MiB(1),
    });

  compiler->msg_sink = (MessageSink){
    .user = compiler,
    .add_message = compiler_add_message,
  };

  // Reserve 0 index to be nil value
  sources_push(&compiler->sources, &compiler->arena);
  functions_push(&compiler->functions, &compiler->arena);
  stubs_push(&compiler->stubs, &compiler->arena);

  calls_init(&compiler->calls, &(HashMapOptions){
    .allocator = cstd_allocator,
    .initial_size = 32,
  });

  strings_init(
    &compiler->strings,
    &(InternerOptions){
      .arena = &compiler->arena,
      .map_allocator = cstd_allocator,
      .map_initial_size = 32,
    });

  types_init(
    &compiler->types,
    &(InternerOptions){
      .arena = &compiler->arena,
      .map_allocator = cstd_allocator,
      .map_initial_size = 32,
      .context = &compiler->scratch,
    });

  values_init(
    &compiler->values,
    &(ValueInternerInitOptions){
      .storage = &compiler->arena,
      .map_allocator = cstd_allocator,
      .scratch = &compiler->scratch,
      .types = &compiler->types,
    });

  decls_init(
    &compiler->decls,
    &(InternerOptions){
      .arena = &compiler->arena,
      .map_allocator = cstd_allocator,
      .map_initial_size = 32,
    });

  add_primitive(compiler, string_lit("true"), VAL_BOOL_TRUE);
  add_primitive(compiler, string_lit("false"), VAL_BOOL_FALSE);
  add_primitive(compiler, string_lit("type"), VAL_TYPE_TYPE);
  add_primitive(compiler, string_lit("nil"), VAL_TYPE_NIL);
  add_primitive(compiler, string_lit("bool"), VAL_TYPE_BOOL);
  add_primitive(compiler, string_lit("never"), VAL_TYPE_NEVER);
  add_primitive(compiler, string_lit("comptime_int"), VAL_TYPE_COMPTIME_INT);
  add_primitive(compiler, string_lit("i8"), VAL_TYPE_I8);
  add_primitive(compiler, string_lit("i16"), VAL_TYPE_I16);
  add_primitive(compiler, string_lit("i32"), VAL_TYPE_I32);
  add_primitive(compiler, string_lit("i64"), VAL_TYPE_I64);
  add_primitive(compiler, string_lit("u8"), VAL_TYPE_U8);
  add_primitive(compiler, string_lit("u16"), VAL_TYPE_U16);
  add_primitive(compiler, string_lit("u32"), VAL_TYPE_U32);
  add_primitive(compiler, string_lit("u64"), VAL_TYPE_U64);
  add_primitive(compiler, string_lit("usize"), VAL_TYPE_USIZE);
  add_primitive(compiler, string_lit("isize"), VAL_TYPE_ISIZE);
}

void compiler_deinit(Compiler *compiler) {
  calls_deinit(&compiler->calls);
  arena_deinit(&compiler->arena);
  arena_deinit(&compiler->scratch);
  arena_deinit(&compiler->memory);
}

void compiler_add_sourcefile(Compiler *compiler, String filename) {
  SourceKey idx = { compiler->sources.len };
  Source *source = sources_push(&compiler->sources, &compiler->arena);
  source_file_init(source, idx, filename);
}

Source *compiler_get_source(Compiler *compiler, SourceKey source_idx) {
  return sources_ptr_at_unchecked(&compiler->sources, source_idx.x);
}

ResidualFunctionKey compiler_add_function(Compiler *compiler, ResidualFunction **function) {
  ResidualFunctionKey key = { compiler->functions.len };
  *function = functions_push(&compiler->functions, &compiler->arena);
  return key;
}

ResidualFunction *compiler_get_function(Compiler *compiler, ResidualFunctionKey key) {
  return functions_ptr_at_unchecked(&compiler->functions, key.x);
}

StubKey compiler_add_stub(Compiler *compiler, DeclarationKey decl, InstructionOffset inst, TypeKey type) {
  StubKey key = {compiler->stubs.len};
  stubs_append(&compiler->stubs, &compiler->arena, (Stub){
    .resolve_status = RESOLVE_STATUS_UNRESOLVED,
    .decl = decl,
    .inst = inst,
    .type_hint = type,
    .val = {0}});

  return key;
}

Stub *compiler_get_stub(Compiler *compiler, StubKey key) {
  return stubs_ptr_at_unchecked(&compiler->stubs, key.x);
}

ValueKey compiler_find_call(Compiler *compiler, CallKey *key) {
  ValueKey *val = calls_find(&compiler->calls, key);
  return is_null(val) ? (ValueKey){0} : *val;
}

CallKey *compiler_cache_call(Compiler *compiler, CallKey *key, ValueKey val) {
  usize size = call_key_size(key);
  CallKey *copy = arena_push(&compiler->arena, size, Align_of(CallKey));
  memcpy(copy, key, size);

  calls_insert(&compiler->calls, copy, val);

  return copy;
}

void compiler_print_all_messages(Compiler *compiler) {
  for (u32 i = 1; i < compiler->sources.len; i++) {
    Source *source = sources_ptr_at_unchecked(&compiler->sources, i);
    source_print_all_messages(source, &compiler->types, &compiler->scratch);
  }

  u32 count = compiler->msg_list.len;
  for (u32 i = 0; i < count; i++) {
    Message *msg = msglist_at_unchecked(&compiler->msg_list, i);
    Source *source = Null;
    Declaration *decl = Null;

    if (key_is_some(msg->location.decl_idx)) {
      decl = decls_extra_get_ptr(&compiler->decls, msg->location.decl_idx);
    }

    if (key_is_some(msg->location.source_idx)) {
      source = sources_ptr_at_unchecked(&compiler->sources, msg->location.source_idx.x);
    }

    print_message(&compiler->scratch, &compiler->types, msg, source, decl);
  }
}

b32 lookup_identifier(
  DeclarationInterner *decl_keys,
  DeclarationKey mod,
  StringKey name,
  DeclarationKey *out)
{
  for (DeclarationKey parent = mod; ; parent = decls_get(decl_keys, parent).parent) {
    DeclarationPath key = {
      .parent = parent,
      .name = name,
    };

    if (decls_find(decl_keys, key, out)) {
      return True;
    }

    if (key_is_nil(parent)) {
      return False;
    }
  }
}

// -------------------------------------------------------------------------------------------------

typedef struct {
  DeclarationKey mod;
  u32 n;
} DeclFrame;

internal void place_mut_globals(Compiler *compiler);

b32 compile(Compiler *compiler) {
  b32 is_ok = True;
  for (u32 i = 1; i < compiler->sources.len; i++) {
    Source *source = sources_ptr_at_unchecked(&compiler->sources, i);

    b32 ok;
    ok = source_read_file(source);
    if (!ok) {
      is_ok = False;
      source->status = SourceStatus_failed_to_parse;
      continue;
    }

    ok = source_tokenize(source, &compiler->scratch);
    if (!ok) {
      is_ok = False;
      source->status = SourceStatus_failed_to_parse;
      continue;
    }

    if (compiler->options->print_tokens) {
      print_tokens(&source->tokens, source->text);
    }

    ok = source_parse(source, &compiler->scratch);
    if (!ok) {
      is_ok = False;
      source->status = SourceStatus_failed_to_parse;
      continue;
    }

    source_index_declarations(source, &compiler->strings);

    source->status = SourceStatus_parsed;
  }

  if (compiler->options->print_ast) {
    for (u32 i = 1; i < compiler->sources.len; i++) {
      Source *source = sources_ptr_at_unchecked(&compiler->sources, i);
      print_ast_nodes(&source->ast, &source->tokens, source->text);
    }
  }

  if (!is_ok) {
    return False;
  }

  // Add all source file declarations to the global declaration map
  for (u32 i = 1; i < compiler->sources.len; i++) {
    Source *source = sources_ptr_at_unchecked(&compiler->sources, i);

    // At the moment it is not possible to nest modules, so this stack will never grow beyond 2 (1.
    // root, 2. mod). BUT this will likely change in the future. At that point some checks need to
    // be inserted to ensure the stack doesn't overflow (and also make the stack a bit bigger :)).

    DeclFrame stackmem[4];
    Stack(DeclFrame) stack;
    stack_init(&stack, stackmem, 4);
    stack_push(&stack, ((DeclFrame){.mod = {0}, .n = source->decls[0].child_count}));

    source->decl_keys[0] = (DeclarationKey){0};

    u32 offset = 1;

    while (!stack_is_empty(&stack)) {
      DeclFrame *top = stack_peek_ptr_unchecked(&stack);

      if (top->n == 0) {
        stack_pop_unchecked(&stack);
        continue;
      }

      top->n -= 1;

      SourceDeclaration const *decl = &source->decls[offset];

      if (decl->kind == SourceDeclaration_mod) {
        b32 already_exists;
        DeclarationKey idx = decls_add_checked(
          &compiler->decls,
          (DeclarationPath){.parent = top->mod, .name = decl->name},
          &already_exists
        );

        if (already_exists) {
          Declaration val = decls_get_extra(&compiler->decls, idx);
          if (val.kind != Declaration_mod) {
            is_ok = False;

            Message_error(
              &compiler->msg_sink,
              (MessageLocation){
                .kind = MessageLocation_ast_index,
                .source_idx = source->idx,
                .data.ast_index = decl->node,
              },
              string_lit("Declaration already exists.")
            );

            Todo();

            continue;
          }

          Todo();
        }

        stack_push(&stack, ((DeclFrame){.mod = idx, .n = decl->child_count}));

        source->decl_keys[offset] = idx;

        decls_set_extra(
          &compiler->decls,
          idx,
          (Declaration){
            .idx = idx,
            .kind = Declaration_mod,
          });

        offset += 1;
      } else if (decl->kind == SourceDeclaration_declaration) {
        b32 already_exists;
        DeclarationKey idx = decls_add_checked(
          &compiler->decls,
          (DeclarationPath){.parent = top->mod, .name = decl->name},
          &already_exists
        );

        if (already_exists) {
          is_ok = False;

          Message_error(
            &compiler->msg_sink,
            (MessageLocation){
              .kind = MessageLocation_ast_index,
              .source_idx = source->idx,
              .data.ast_index = decl->node,
            },
            string_lit("Declaration already exists.")
          );

          offset += 1;

          continue;
        }

        user_decls_append(&compiler->user_decls, &compiler->arena, idx);

        source->decl_keys[offset] = idx;

        StubKey stub = compiler_add_stub(compiler, idx, 0, (TypeKey){0});

        decls_set_extra(
          &compiler->decls,
          idx,
          (Declaration){
            .idx = idx,
            .kind = Declaration_decl,
            .data.decl = {
              .source = source,
              .tree_idx = offset,
              .stub = stub,
              .is_mut = Cast(AstDeclaration *, ast_data(&source->ast, decl->node))->is_mut,
            },
          });

        offset += 1;
      }
    }
  }

  DeclarationKey *user_decls =
    arena_push_array(DeclarationKey, &compiler->scratch, compiler->user_decls.len);

  {
    CodeGenContext context = {
      .perm = &compiler->arena,
      .scratch = &compiler->scratch,
      .gpa = cstd_allocator,
      .msg_sink = &compiler->msg_sink,
      .strings = &compiler->strings,
      .decls = &compiler->decls,
      .values = &compiler->values,
      .types = &compiler->types,
    };

    for (u32 i = 0; i < compiler->user_decls.len; i++) {
      DeclarationKey declidx = user_decls_at_unchecked(&compiler->user_decls, i);

      user_decls[i] = declidx;

      Declaration *decl = decls_extra_get_ptr(&compiler->decls, declidx);
      is_ok &= generate_code(&context, decl);

      if (compiler->options->print_sir) {
        print_sir_chunk(stdout, compiler, &decl->data.decl.chunk);
      }
    }
  }

  if (!is_ok) {
    return False;
  }

  {
    ResolveContext resolve_context = {
      .perm = &compiler->arena,
      .scratch = &compiler->scratch,
      .msg_sink = &compiler->msg_sink,
      .decls = &compiler->decls,
      .types = &compiler->types,
      .values = &compiler->values,
      .compiler = compiler,
    };

    b32 ok = resolve_declarations(&resolve_context, compiler->user_decls.len, user_decls);

    if (!ok) {
      return False;
    }
  }

  place_mut_globals(compiler);

  if (compiler->options->print_iir) {
    for (u32 i = 0; i < compiler->user_decls.len; i++) {
      DeclarationKey idx = user_decls_at_unchecked(&compiler->user_decls, i);
      DeclarationPath key = decls_get(&compiler->decls, idx);
      Declaration *decl = decls_extra_get_ptr(&compiler->decls, idx);
      String name = strings_get(&compiler->strings, key.name);

      Stub *stub = compiler_get_stub(compiler, decl->data.decl.stub);
      ValueKey val = stub->val;

      printf("%.*s : ", Cast(int, name.len), name.str);
      print_type(stdout, compiler, values_get(&compiler->values, val)->type);
      printf(" = ");
      Value *v = values_get(&compiler->values, val);
      print_value_raw(stdout, compiler, PrintFlag_expand_function, v->type, v->data);
      printf("\n");
    }
  }

  return is_ok;
}

internal b32 get_decl_key_by_path(Compiler *compiler, String identifier, DeclarationKey *key) {
  u32 parts_count = 1;
  for (u32 i = 0; i < identifier.len; i++) {
    if (identifier.str[i] == '.') {
      parts_count++;
    }
  }

  ArenaSnapshot snapshot = arena_scope_begin(&compiler->scratch);
  String *names = arena_push_array(String, &compiler->scratch, parts_count);

  u32 offset = 0;
  for (u32 i = 0; i < parts_count; i++) {
    u32 at = offset;
    while (at < identifier.len && identifier.str[at] != '.') {
      at++;
    }

    names[i] = string_sub(identifier, offset, at);

    offset = at + 1;
  }

  DeclarationKey idx = {0};

  for (u32 i = 0; i < parts_count; i++) {
    DeclarationPath key = {
      .parent = idx,
      .name = strings_add(&compiler->strings, names[i]),
    };

    b32 found = decls_find(&compiler->decls, key, &idx);
    if (!found) {
      arena_scope_end(&compiler->scratch, snapshot);

      Message_error(
        &compiler->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_unspecified,
        },
        string_lit("Declaration '%string' not found"),
        names[i]);

      return False;
    }
  }

  *key = idx;

  arena_scope_end(&compiler->scratch, snapshot);

  return True;
}

internal b32 get_decl_val(Compiler *compiler, DeclarationKey key, ValueKey *val) {
  Declaration *decl = decls_extra_get_ptr(&compiler->decls, key);

  if (decl->kind != Declaration_decl) {
    Todo();
  }

  Stub *stub = compiler_get_stub(compiler, decl->data.decl.stub);
  Assert(stub->resolve_status == RESOLVE_STATUS_FULLY_RESOLVED);
  Value *v = values_get(&compiler->values, stub->val);

  while (key_eq(v->type, TYPE_STUB)) {
    StubKey ref = Cast(ValueStubRef*, v->data)->stub;
    stub = compiler_get_stub(compiler, ref);
    Assert(stub->resolve_status == RESOLVE_STATUS_FULLY_RESOLVED);
    v = values_get(&compiler->values, stub->val);
  }

  *val = stub->val;

  return True;
}

typedef struct {
  DeclarationKey decl;
  u32 *data;
} GlobalUse;

internal u32 collect_global_uses(Compiler *compiler, GlobalUse *out) {
  u32 count = 0;

  for (u32 i = 0; i < compiler->functions.len; i++) {
    IIrChunk *chunk = &compiler_get_function(compiler, (ResidualFunctionKey){i})->chunk;

    for (InstructionOffset inst = 0; inst < chunk->opcode_count; inst++) {
      if (iir_chunk_op(chunk, inst) != IIR_global) {
        continue;
      }

      if (out) {
        out[count] = (GlobalUse){ .decl = {chunk->data[inst]}, .data = &chunk->data[inst] };
      }

      count += 1;
    }
  }

  return count;
}

internal int compare_global_use(void const *a, void const *b) {
  u32 x = Cast(GlobalUse const *, a)->decl.x;
  u32 y = Cast(GlobalUse const *, b)->decl.x;
  return (x > y) - (x < y);
}

internal void place_mut_globals(Compiler *compiler) {
  ArenaSnapshot snapshot = arena_scope_begin(&compiler->scratch);

  u32 count = collect_global_uses(compiler, Null);
  GlobalUse *uses = arena_push_array(GlobalUse, &compiler->scratch, count);
  collect_global_uses(compiler, uses);

  qsort(uses, count, sizeof(GlobalUse), compare_global_use);

  ValueRef ref = {0};

  for (u32 i = 0; i < count; i++) {
    if (i == 0 || !key_eq(uses[i].decl, uses[i - 1].decl)) {
      ValueKey key;
      b32 ok = get_decl_val(compiler, uses[i].decl, &key);
      Assert(ok);

      Value *v = values_get(&compiler->values, key);
      TypeSizeInfo info = types_value_layout_by_key(&compiler->types, v->type);
      void *p = arena_push(&compiler->memory, info.size, info.align);
      memcpy(p, v->data, info.size);

      ref = vref_from_offset(Cast(ValueOffset, ptr_diff(p, compiler->memory.base)));
    }

    *uses[i].data = ref.x;
  }

  arena_scope_end(&compiler->scratch, snapshot);
}

b32 run_main(Compiler *compiler) {
  DeclarationKey fn_main;
  b32 ok = get_decl_key_by_path(compiler, string_lit("main.main"), &fn_main);
  if (!ok) {
    return False;
  }

  ValueKey v;
  ok = get_decl_val(compiler, fn_main, &v);
  if (!ok) {
    return False;
  }

  Value *vfunc = values_get(&compiler->values, v);

  Type *t = types_get(&compiler->types, vfunc->type);
  if (t->kind != Type_function || t->data.function.param_count != 0 || !key_eq(t->data.function.return_type, TYPE_I32)) {
    Declaration *decl = decls_extra_get_ptr(&compiler->decls, fn_main);
    Source *source = decl->data.decl.source;
    Message_error(
      &compiler->msg_sink,
      (MessageLocation){
        .kind = MessageLocation_ast_index,
        .source_idx = source->idx,
        .data.ast_index = source->decls[decl->data.decl.tree_idx].node,
      },
      string_lit("'main' must have type () i32, but it has type %type"),
      vfunc->type
    );
    return False;
  }

  ResidualFunctionKey func_key = Cast(ValueResidualFunction*, vfunc->data)->key;
  ResidualFunction *f = compiler_get_function(compiler, func_key);

  Interpreter in = {
    .memory = &compiler->memory,
    .msg_sink = &compiler->msg_sink,
    .compiler = compiler,
  };

  stack_init(&in.call_stack, arena_push_array(CallFrame2, &compiler->scratch, 64), 64);

  i32 result;
  u32 err = interpreter_call(&in, &f->chunk, Null, 0, &result);
  if (err) {
    return False;
  }

  return True;
}
