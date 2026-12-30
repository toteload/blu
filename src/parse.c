#include "blu.h"
#include "ast.h"
#include "tokens.h"
#include "source_file.h"

#define SEGMENTLIST_NAME            AstKeyList
#define SEGMENTLIST_TYPE            AstKey
#define SEGMENTLIST_FUNCTION_PREFIX list
#define SEGMENTLIST_MIN_SIZE_LOG2   3
#define SEGMENTLIST_SEGMENT_COUNT   24
#define SEGMENTLIST_LINKAGE         internal
#define SEGMENTLIST_OUTPUT_TYPES
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

#define SEGMENTLIST_NAME            KindList
#define SEGMENTLIST_TYPE            u8
#define SEGMENTLIST_FUNCTION_PREFIX kindlist
#define SEGMENTLIST_LINKAGE         internal
#define SEGMENTLIST_MIN_SIZE_LOG2   8
#define SEGMENTLIST_SEGMENT_COUNT   24
#define SEGMENTLIST_OUTPUT_TYPES
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

#define SEGMENTLIST_NAME            SpanList
#define SEGMENTLIST_TYPE            SpanToken
#define SEGMENTLIST_FUNCTION_PREFIX spanlist
#define SEGMENTLIST_LINKAGE         internal
#define SEGMENTLIST_MIN_SIZE_LOG2   8
#define SEGMENTLIST_SEGMENT_COUNT   24
#define SEGMENTLIST_OUTPUT_TYPES
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

typedef void *VoidPtr;

#define SEGMENTLIST_NAME            TmpList
#define SEGMENTLIST_TYPE            VoidPtr
#define SEGMENTLIST_FUNCTION_PREFIX tmplist
#define SEGMENTLIST_LINKAGE         internal
#define SEGMENTLIST_MIN_SIZE_LOG2   8
#define SEGMENTLIST_SEGMENT_COUNT   24
#define SEGMENTLIST_OUTPUT_TYPES
#define SEGMENTLIST_OUTPUT_DEFINITIONS
#include "segment_list.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wflexible-array-extensions"

typedef struct {
  AstKeyList items;
  AstSource    base;
} AstSourceTmp;

typedef struct {
  AstKeyList  items;
  AstModSection base;
} AstModSectionTmp;

typedef struct {
  AstKeyList items;
  AstBlock     base;
} AstBlockTmp;

typedef struct {
  AstKeyList args;
  AstBuiltin   base;
} AstBuiltinTmp;

typedef struct {
  AstKeyList    param_types;
  AstTypeFunction base;
} AstTypeFunctionTmp;

typedef struct {
  AstKeyList params;
  AstFunction  base;
} AstFunctionTmp;

typedef struct {
  AstKeyList args;
  AstCall      base;
} AstCallTmp;

typedef struct {
  AstKeyList items;
  AstLiteralArray base;
} AstLiteralArrayTmp;

#pragma clang diagnostic pop

_Static_assert(Offsetof(AstSourceTmp, items)             == 0, "List must be at offset 0.");
_Static_assert(Offsetof(AstModSectionTmp, items)         == 0, "List must be at offset 0.");
_Static_assert(Offsetof(AstBlockTmp, items)              == 0, "List must be at offset 0.");
_Static_assert(Offsetof(AstBuiltinTmp, args)             == 0, "List must be at offset 0.");
_Static_assert(Offsetof(AstTypeFunctionTmp, param_types) == 0, "List must be at offset 0.");
_Static_assert(Offsetof(AstFunctionTmp, params)          == 0, "List must be at offset 0.");
_Static_assert(Offsetof(AstCallTmp, args)                == 0, "List must be at offset 0.");
_Static_assert(Offsetof(AstLiteralArrayTmp, items)       == 0, "List must be at offset 0.");

#define Tmp_base_offset sizeof(AstKeyList)

_Static_assert(Offsetof(AstSourceTmp, base)       == Tmp_base_offset, "Base must be at a common offset.");
_Static_assert(Offsetof(AstModSectionTmp, base)   == Tmp_base_offset, "Base must be at a common offset.");
_Static_assert(Offsetof(AstBlockTmp, base)        == Tmp_base_offset, "Base must be at a common offset.");
_Static_assert(Offsetof(AstBuiltinTmp, base)      == Tmp_base_offset, "Base must be at a common offset.");
_Static_assert(Offsetof(AstTypeFunctionTmp, base) == Tmp_base_offset, "Base must be at a common offset.");
_Static_assert(Offsetof(AstFunctionTmp, base)     == Tmp_base_offset, "Base must be at a common offset.");
_Static_assert(Offsetof(AstLiteralArrayTmp, base) == Tmp_base_offset, "Base must be at a common offset.");

#define Try(e)                                                                                     \
  if (!(e)) {                                                                                      \
    return False;                                                                                  \
  }

typedef struct {
  Tokens      *tokens;
  TokenOffset   at;

  MessageSink *msg_sink;

  KindList     kinds;
  SpanList     spans;
  TmpList      tmp;

  Arena *arena;
  Arena *scratch;
} Parser;

internal AstKey node_alloc(Parser *parser) {
  AstKey idx = { Cast(u32, parser->kinds.len) };
  kindlist_append(&parser->kinds, parser->scratch, 0);
  spanlist_append(&parser->spans, parser->scratch, (SpanToken){0});
  tmplist_append(&parser->tmp, parser->scratch, Null);
  return idx;
}

internal u8 *node_kind(Parser *parser, AstKey idx) {
  return kindlist_ptr_at_unchecked(&parser->kinds, idx.x);
}

internal SpanToken *node_span(Parser *parser, AstKey idx) {
  return spanlist_ptr_at_unchecked(&parser->spans, idx.x);
}

internal void *node_push_data_raw(Parser *parser, AstKey idx, usize size, u32 align) {
  void *p = arena_push(parser->scratch, size, align);
  *tmplist_ptr_at_unchecked(&parser->tmp, idx.x) = p;
  return p;
}

#define node_push_data(parser, type, idx) node_push_data_raw(parser, idx, sizeof(type), Align_of(type))

internal b32 parse_source(Parser *parser, AstKey *out);
internal b32 parse_mod_section(Parser *parser, AstKey *out);
internal b32 parse_declaration(Parser *parser, AstKey *out);
internal b32 parse_block(Parser *parser, AstKey label, AstKey *out);
internal b32 parse_type(Parser *parser, AstKey *out);
internal b32 parse_function(Parser *parser, AstKey *out);
internal b32 parse_break_or_continue(Parser *parser, u8 keyword, AstKind kind, AstKey *out);
internal b32 parse_label(Parser *parser, AstKey *out);
internal b32 parse_if_else(Parser *parser, AstKey *out);
internal b32 parse_base_expression(Parser *parser, AstKey *out);
internal b32 parse_expression(Parser *parser, AstKey *out);
internal b32 parse_literal(Parser *parser, AstKey *out, AstKind kind);
internal b32 parse_while(Parser *parser, AstKey label, AstKey *out);
internal b32 parse_identifier(Parser *parser, AstKey *out);
internal b32 parse_param(Parser *parser, AstKey *out);

internal b32 parse_expression_impl(Parser *parser, AstKey *out, u32 prev_op);

internal b32 is_token_index_past_end(Tokens *tokens, TokenOffset idx) {
  return idx >= tokens->tok_count;
}

internal b32 is_parser_past_end(Parser *parser) {
  return is_token_index_past_end(parser->tokens, parser->at);
}

internal b32 next(Parser *parser, u8 *token_kind) {
  if (is_parser_past_end(parser)) {
    return False;
  }

  *token_kind = parser->tokens->kinds[parser->at];

  parser->at += 1;

  return True;
}

internal b32 expect_token(Parser *parser, u8 expected_token_kind) {
  u8 tok;
  b32 has_next = next(parser, &tok);

  if (!has_next) {
    Message_error(
      parser->msg_sink,
      (MessageLocation){ 
        .kind = MessageLocation_byte_offset,
        .data.offset = parser->tokens->lines[parser->tokens->line_count-1],
      },
      string_lit("Expected a token but encountered end of source")
    );
    return False;
  }

  if (tok != expected_token_kind) {
    Message_error(
      parser->msg_sink,
      (MessageLocation){ .kind = MessageLocation_token_index, .data.token_index = parser->at - 1 },
      string_lit("Expected token '%tokenkind' but got token '%tokenkind'"), expected_token_kind, tok
    );
    return False;
  }

  return True;
}

internal b32 _peek(Parser *parser, u8 *token_kind) {
  if (is_parser_past_end(parser)) {
    return False;
  }

  *token_kind = parser->tokens->kinds[parser->at];

  return True;
}

// Same as `_peek`, but also logs an error message.
internal b32 peek_or_error(Parser *parser, u8 *token_kind) {
  b32 has_peeked = _peek(parser, token_kind);
  if (!has_peeked) {
    Message_error(
      parser->msg_sink,
      (MessageLocation){ 
        .kind = MessageLocation_byte_offset,
        .data.offset = parser->tokens->lines[parser->tokens->line_count-1],
      },
      string_lit("Expected a token but got end of source")
    );
    return False;
  }

  return True;
}

internal b32 peek2(Parser *parser, u8 *token_kind) {
  TokenOffset lookahead = parser->at + 1;

  if (is_token_index_past_end(parser->tokens, lookahead)) {
    return False;
  }

  *token_kind = parser->tokens->kinds[lookahead];

  return True;
}

internal b32 consume_if_match(Parser *parser, u8 token_kind_match) {
  u8 tok;
  Try(_peek(parser, &tok));

  if (tok == token_kind_match) {
    next(parser, &tok);
    return True;
  }

  return False;
}

typedef b32 (*ParseItemFn)(Parser *parser, AstKey *out);

internal b32 parse_param_qualifier(Parser *parser, u32 param_index, u32 *comptime_params) {
  if (param_index >= MAX_PARAM_COUNT) {
    Message_error(
      parser->msg_sink,
      (MessageLocation){ .kind = MessageLocation_token_index, .data.token_index = parser->at },
      string_lit("A function cannot have more than %u64 parameters"),
      Cast(u64, MAX_PARAM_COUNT)
    );
    return False;
  }

  TokenOffset qualifier = parser->at;
  if (!consume_if_match(parser, Tok_keyword_comptime)) {
    return True;
  }

  if (param_index >= MAX_COMPTIME_PARAM_COUNT) {
    Message_error(
      parser->msg_sink,
      (MessageLocation){ .kind = MessageLocation_token_index, .data.token_index = qualifier },
      string_lit("Only the first %u64 parameters of a function can be 'comptime'"),
      Cast(u64, MAX_COMPTIME_PARAM_COUNT)
    );
    return False;
  }

  *comptime_params |= 1u << param_index;

  return True;
}

// Allows for an optional trailing comma
internal b32 parse_comma_separated_items_until(
  Parser *parser, AstKeyList *items, ParseItemFn parse, u8 terminator, u32 *comptime_params
) {
  u8 tok;
  Try(peek_or_error(parser, &tok));

  if (tok == terminator) {
    next(parser, &tok);
    return True;
  }

  while (True) {
    if (!is_null(comptime_params)) {
      Try(parse_param_qualifier(parser, items->len, comptime_params));
    }

    AstKey *item = list_push(items, parser->scratch);
    Try(parse(parser, item));

    b32 has_comma = consume_if_match(parser, Tok_comma);

    Try(peek_or_error(parser, &tok));

    if (tok == terminator) {
      next(parser, &tok);
      return True;
    }

    if (!has_comma) {
      Todo(); // There is another argument (or something else) but there was no comma.
      return False;
    }
  }
}

internal b32 parse_source(Parser *parser, AstKey *out) {
  AstKey idx = node_alloc(parser);
  TokenOffset start = parser->at;

  AstSourceTmp *source = node_push_data(parser, AstSourceTmp, idx);
  zero_struct(AstSourceTmp, source);

  while (!is_parser_past_end(parser)) {
    AstKey *section = list_push(&source->items, parser->scratch);
    Try(parse_mod_section(parser, section));
  }

  *node_kind(parser, idx) = Ast_source;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_mod_section(Parser *parser, AstKey *out) {
  AstKey idx = node_alloc(parser);
  TokenOffset start = parser->at;

  Try(expect_token(parser, Tok_keyword_mod));

  AstModSectionTmp *section = node_push_data(parser, AstModSectionTmp, idx);
  zero_struct(AstModSectionTmp, section);

  TokenOffset name = parser->at;

  Try(expect_token(parser, Tok_identifier));

  section->base.name = name;

  while (!is_parser_past_end(parser)) {
    u8 tok;
    _peek(parser, &tok);
    if (tok == Tok_keyword_mod) {
      break;
    }

    AstKey *decl = list_push(&section->items, parser->scratch);
    Try(parse_declaration(parser, decl));
  }

  *node_kind(parser, idx) = Ast_mod_section;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_builtin(Parser *parser, u8 tok, u8 kind, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  Try(expect_token(parser, tok));

  AstBuiltinTmp *builtin = node_push_data(parser, AstBuiltinTmp, idx);
  zero_struct(AstBuiltinTmp, builtin);
  builtin->base.kind = kind;

  Try(expect_token(parser, Tok_paren_open));
  AstKey *e = list_push(&builtin->args, parser->scratch);
  Try(parse_expression(parser, e));
  Try(expect_token(parser, Tok_paren_close));

  *node_kind(parser, idx) = Ast_builtin;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_block(Parser *parser, AstKey label, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  AstBlockTmp *block = node_push_data(parser, AstBlockTmp, idx);
  zero_struct(AstBlockTmp, block);
  block->base.label = label;

  Try(expect_token(parser, Tok_brace_open));

  while (!is_parser_past_end(parser)) {
    u8 tok;
    _peek(parser, &tok);
    if (tok == Tok_brace_close) {
      break;
    }

    AstKey *e = list_push(&block->items, parser->scratch);
    Try(parse_expression(parser, e));
  }

  Try(expect_token(parser, Tok_brace_close));

  *node_kind(parser, idx) = Ast_block;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_type(Parser *parser, AstKey *out) {
  u8 tok;
  Try(peek_or_error(parser, &tok));

  if (tok == Tok_brace_open) {
    u8 ignored;
    next(parser, &ignored);

    Try(parse_type(parser, out));

    Try(expect_token(parser, Tok_brace_close));

    return True;
  }

  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  switch (tok) {
  case Tok_bracket_open: {
    u8 ignored;
    next(parser, &ignored);

    Try(peek_or_error(parser, &tok));

    if (tok == Tok_bracket_close) {
      next(parser, &ignored);

      AstTypeSlice *type_slice = node_push_data(parser, AstTypeSlice, idx);
      Try(parse_type(parser, &type_slice->base));

      *node_kind(parser, idx) = Ast_type_slice;
    } else {
      AstTypeArray *type_array = node_push_data(parser, AstTypeArray, idx);
      Try(parse_expression(parser, &type_array->size));
      Try(expect_token(parser, Tok_bracket_close));
      Try(parse_type(parser, &type_array->base));

      *node_kind(parser, idx) = Ast_type_array;
    }
  } break;
  case Tok_paren_open: {
    u8 ignored;
    next(parser, &ignored);

    AstTypeFunctionTmp *type_function = node_push_data(parser, AstTypeFunctionTmp, idx);
    zero_struct(AstTypeFunctionTmp, type_function);

    Try(parse_comma_separated_items_until(parser, &type_function->param_types, parse_type, Tok_paren_close, &type_function->base.comptime_params));

    Try(parse_type(parser, &type_function->base.return_type));

    *node_kind(parser, idx) = Ast_type_function;
  } break;
  case Tok_identifier: {
    TokenOffset identifier = parser->at;

    u8 ignored;
    next(parser, &ignored);

    TokenOffset *p = node_push_data(parser, TokenOffset, idx);
    *p = identifier;

    *node_kind(parser, idx) = Ast_identifier;
  } break;
  case Tok_star: {
    Todo(); // pointer
  } break;
  default:
    Message_error(
      parser->msg_sink,
      (MessageLocation){ .kind = MessageLocation_token_index, .data.token_index = parser->at },
      string_lit("Unexpected token '%tokenkind' encountered in type expression"), tok
    );
    return False;
  }

  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_declaration(Parser *parser, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  AstDeclaration *declaration = node_push_data(parser, AstDeclaration, idx);
  zero_struct(AstDeclaration, declaration);
  declaration->is_mut = consume_if_match(parser, Tok_keyword_mut);
  declaration->name = parser->at;

  Try(expect_token(parser, Tok_identifier));

  Try(expect_token(parser, Tok_colon));

  u8 tok;
  Try(peek_or_error(parser, &tok));

  if (tok != Tok_equals) {
    Try(parse_type(parser, &declaration->type));
  } else {
    declaration->type = (AstKey){0};
  }

  Try(expect_token(parser, Tok_equals));

  Try(parse_expression(parser, &declaration->value));

  *node_kind(parser, idx) = Ast_declaration;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_literal(Parser *parser, AstKey *out, AstKind kind) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  TokenOffset literal = parser->at;

  u8 ignored;
  next(parser, &ignored);

  TokenOffset *p = node_push_data(parser, TokenOffset, idx);
  *p = literal;

  *node_kind(parser, idx) = kind;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_param(Parser *parser, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  AstParam *param = node_push_data(parser, AstParam, idx);
  zero_struct(AstParam, param);
  param->name = parser->at;

  Try(expect_token(parser, Tok_identifier));

  if (consume_if_match(parser, Tok_colon)) {
    Try(parse_type(parser, &param->type));
  }

  *node_kind(parser, idx) = Ast_param;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_function(Parser *parser, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  AstFunctionTmp *function = node_push_data(parser, AstFunctionTmp, idx);
  zero_struct(AstFunctionTmp, function);

  Try(expect_token(parser, Tok_bar));
  Try(parse_comma_separated_items_until(parser, &function->params, parse_param, Tok_bar, &function->base.comptime_params));

  if (consume_if_match(parser, Tok_colon)) {
    Try(parse_type(parser, &function->base.return_type));
  }

  Try(parse_expression(parser, &function->base.body));

  *node_kind(parser, idx) = Ast_function;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_while(Parser *parser, AstKey label, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  Try(expect_token(parser, Tok_keyword_while));

  AstWhile *data = node_push_data(parser, AstWhile, idx);

  data->label = label;

  Try(parse_expression(parser, &data->cond));

  Try(parse_block(parser, (AstKey){0}, &data->body));

  *node_kind(parser, idx) = Ast_while;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_if_else(Parser *parser, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  Try(expect_token(parser, Tok_keyword_if));

  AstIfElse *if_else = node_push_data(parser, AstIfElse, idx);

  Try(parse_expression(parser, &if_else->cond));

  b32 has_do = consume_if_match(parser, Tok_keyword_do);

  if (has_do) {
    Try(parse_expression(parser, &if_else->then));
  } else {
    Try(parse_block(parser, (AstKey){0}, &if_else->then));
  }

  u8 tok;
  Try(peek_or_error(parser, &tok));
  if (tok != Tok_keyword_else) {
    if (has_do) {
      Message_error(
        parser->msg_sink,
        (MessageLocation){ 
          .kind = MessageLocation_token_index,
          .data.token_index = parser->at,
        },
        string_lit("'if' expression has 'do' but no 'else'")
      );
      return False;
    }

    if_else->otherwise = (AstKey){0};

    *node_kind(parser, idx) = Ast_if_else;
    *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

    *out = idx;

    return True;
  }

  u8 ignored;
  next(parser, &ignored);

  if (has_do) {
    Try(parse_expression(parser, &if_else->otherwise));
  } else {
    Try(parse_block(parser, (AstKey){0}, &if_else->otherwise));
  }

  *node_kind(parser, idx) = Ast_if_else;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_break_or_continue(Parser *parser, u8 keyword, AstKind kind, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  Try(expect_token(parser, keyword));

  AstBreak *data = node_push_data(parser, AstBreak, idx);
  *data = (AstBreak){ 0 };

  u8 tok;
  Try(peek_or_error(parser, &tok));
  if (tok == Tok_label) {
    Try(parse_label(parser, &data->label));
  }

  Try(peek_or_error(parser, &tok));
  if (kind == Ast_break && tok != Tok_brace_close && tok != Tok_keyword_else) {
    Try(parse_expression(parser, &data->value));
  }

  *node_kind(parser, idx) = kind;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_label(Parser *parser, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  TokenOffset label = parser->at;

  Try(expect_token(parser, Tok_label));

  TokenOffset *p = node_push_data(parser, TokenOffset, idx);
  *p = label;

  *node_kind(parser, idx) = Ast_label;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_identifier(Parser *parser, AstKey *out) {
  AstKey    idx   = node_alloc(parser);
  TokenOffset start = parser->at;

  TokenOffset identifier = parser->at;

  Try(expect_token(parser, Tok_identifier));

  TokenOffset *p = node_push_data(parser, TokenOffset, idx);
  *p = identifier;

  *node_kind(parser, idx) = Ast_identifier;
  *node_span(parser, idx) = (SpanToken){ .start = start, .end = parser->at, };

  *out = idx;

  return True;
}

internal b32 parse_base_expression(Parser *parser, AstKey *out) {
  u8  tok;
  Try(peek_or_error(parser, &tok));

  AstKey base;
  switch (tok) {
    // clang-format off
  case Tok_keyword_while:  Try(parse_while(parser, (AstKey){0}, &base));       break;
  case Tok_keyword_if:     Try(parse_if_else(parser, &base));        break;
  case Tok_literal_int:    Try(parse_literal(parser, &base, Ast_literal_int));    break;
  case Tok_literal_string: Try(parse_literal(parser, &base, Ast_literal_string)); break;
  case Tok_literal_u8_string: Try(parse_literal(parser, &base, Ast_literal_u8_string)); break;
  case Tok_bar:            Try(parse_function(parser, &base));       break;
  case Tok_builtin_len:    Try(parse_builtin(parser, Tok_builtin_len, Builtin_len, &base));  break;
  case Tok_keyword_break:  Try(parse_break_or_continue(parser, Tok_keyword_break, Ast_break, &base));          break;
  case Tok_keyword_continue: Try(parse_break_or_continue(parser, Tok_keyword_continue, Ast_continue, &base));    break;
  case Tok_brace_open:     Try(parse_block(parser, (AstKey){0}, &base));       break;
    // clang-format on

  case Tok_label: {
    AstKey label;
    Try(parse_label(parser, &label));

    Try(peek_or_error(parser, &tok));
    // clang-format off
    switch (tok) {
    case Tok_brace_open:    Try(parse_block(parser, label, &base)); break;
    case Tok_keyword_while: Try(parse_while(parser, label, &base)); break;
    default: {
      Message_error(
        parser->msg_sink,
        (MessageLocation){
          .kind = MessageLocation_token_index,
          .data.token_index = parser->at,
        },
        string_lit("Unexpected token '%tokenkind' encountered after label."), tok);
      return False;
    }
    }
    // clang-format on
  } break;

  case Tok_dot: {
    TokenOffset start = parser->at;

    u8 ignored;
    next(parser, &ignored);
    Try(peek_or_error(parser, &tok));
    switch (tok) {
    case Tok_bracket_open: {
      next(parser, &ignored);

      base = node_alloc(parser);
      AstLiteralArrayTmp *array = node_push_data(parser, AstLiteralArrayTmp, base);
      zero_struct(AstLiteralArrayTmp, array);

      Try(parse_comma_separated_items_until(parser, &array->items, parse_expression, Tok_bracket_close, Null));

      *node_kind(parser, base) = Ast_literal_array;
      *node_span(parser, base) = (SpanToken){ .start = start, .end = parser->at, };
    } break;
    default:
      Message_error(
        parser->msg_sink,
        (MessageLocation){ .kind = MessageLocation_token_index, .data.token_index = parser->at },
        string_lit("Unexpected token '%tokenkind' encountered after '.' in expression"), tok
      );
      return False;
    }
  } break;

  case Tok_keyword_mut: {
    Try(parse_declaration(parser, &base));
  } break;

  case Tok_identifier: {
    u8 tok2;
    if (peek2(parser, &tok2) && tok2 == Tok_colon) {
      Try(parse_declaration(parser, &base));
    } else {
      Try(parse_identifier(parser, &base));
    }
  } break;

  case Tok_star:
  case Tok_bracket_open: {
    Try(parse_type(parser, &base));
  } break;

  case Tok_keyword_dbg:
  case Tok_keyword_comptime: {
    AstKey ast_index = node_alloc(parser);
    TokenOffset start = parser->at;
    AstKey *value = node_push_data(parser, AstKey, ast_index);

    u8 ignored;
    next(parser, &ignored);

    Try(parse_expression(parser, value));

    *node_kind(parser, ast_index) = (tok == Tok_keyword_dbg) ? Ast_dbg : Ast_comptime;
    *node_span(parser, ast_index) = (SpanToken){ .start = start, .end = parser->at, };

    base = ast_index;
  } break;

  case Tok_keyword_as:
  case Tok_keyword_cast: {
    u8 ignored;
    next(parser, &ignored);

    AstKey    ast_index = node_alloc(parser);
    TokenOffset start     = parser->at;
    AstCast   *cast      = node_push_data(parser, AstCast, ast_index);

    Try(expect_token(parser, Tok_paren_open));

    Try(parse_type(parser, &cast->type));

    Try(expect_token(parser, Tok_paren_close));

    Try(parse_expression(parser, &cast->value));

    *node_kind(parser, ast_index) = (tok == Tok_keyword_as) ? Ast_as : Ast_cast;
    *node_span(parser, ast_index) = (SpanToken){ .start = start, .end = parser->at, };

    base = ast_index;
  } break;

  case Tok_exclamation:
  case Tok_minus: {
    AstKey    ast_index = node_alloc(parser);
    TokenOffset start     = parser->at;

    u8 ignored;
    next(parser, &ignored);

    AstUnaryOp *unary_op = node_push_data(parser, AstUnaryOp, ast_index);

    // clang-format off
    switch (tok) {
    case Tok_exclamation: unary_op->op_kind = Logical_not; break;
    case Tok_tilde:       unary_op->op_kind = Bit_not;     break;
    case Tok_minus:       unary_op->op_kind = Negate;      break;

    default: { Unreachable(); } break;
    }
    // clang-format on

    Try(parse_base_expression(parser, &unary_op->value));

    *node_kind(parser, ast_index) = Ast_unary_op;
    *node_span(parser, ast_index) = (SpanToken){ .start = start, .end = parser->at, };

    base = ast_index;
  } break;

  default:
    Message_error(
      parser->msg_sink,
      (MessageLocation){ .kind = MessageLocation_token_index, .data.token_index = parser->at },
      string_lit("Unexpected token '%tokenkind' encountered at start of expression"), tok
    );
    return False;
  }

  while (!is_parser_past_end(parser)) {
    u8 tok;
    _peek(parser, &tok);

    if (tok == Tok_bracket_open) {
      AstKey    ast_index = node_alloc(parser);
      TokenOffset start     = parser->at;

      u8 ignored;
      next(parser, &ignored);

      AstIndexData *index = node_push_data(parser, AstIndexData, ast_index);
      index->indexable = base;
      Try(parse_expression(parser, &index->index_at));

      Try(expect_token(parser, Tok_bracket_close));

      *node_kind(parser, ast_index) = Ast_index;
      *node_span(parser, ast_index) = (SpanToken){ .start = start, .end = parser->at, };

      base = ast_index;

      continue;
    }

    if (tok == Tok_paren_open) {
      AstKey    ast_index = node_alloc(parser);
      TokenOffset start     = parser->at;

      u8 ignored;
      next(parser, &ignored);

      AstCallTmp *call = node_push_data(parser, AstCallTmp, ast_index);
      call->base.callee = base;
      call->args        = (AstKeyList){0};
      Try(parse_comma_separated_items_until(parser, &call->args, parse_expression, Tok_paren_close, Null));

      *node_kind(parser, ast_index) = Ast_call;
      *node_span(parser, ast_index) = (SpanToken){ .start = start, .end = parser->at, };

      base = ast_index;

      continue;
    }

    break;
  }

  *out = base;

  return True;
}

typedef enum {
#define X(name, _0, _1, _2, _3) P_##name,
#include "x_binops.h"
#undef X
} ParserBinaryOp;

typedef enum {
  ASSOC_INVALID,
  ASSOC_LEFT,
  ASSOC_LEFT_IF_SAME_OP,
} Associativity;

internal const u8 op_assoc[] = {
#define X(name, kind, _0, _1, assoc) [P_##name] = assoc,
#include "x_binops.h"
#undef X
};

enum {
#define WHEN_OP(...) __VA_ARGS__
#define WHEN_ASSIGN(...)
#define X(name, kind, _1, _2, _3) WHEN_##kind(P_IGNORE__##name,)
#include "x_binops.h"
  BINARY_OP_KIND_COUNT,
#undef X
};

internal const u8 op_precedence[] = {
#define X(name, _kind, _0, precedence, _1) [P_##name] = precedence,
#include "x_binops.h"
#undef X
};

enum Precedence {
  Prec_left,
  Prec_right,
  Prec_ambiguous,
  Prec_invalid,
};

internal enum Precedence determine_precedence(u32 op_lhs, u32 op_rhs) {
  u8 left_group  = op_precedence[op_lhs];
  u8 right_group = op_precedence[op_rhs];

  if (left_group < right_group) {
    return Prec_left;
  }

  if (left_group > right_group) {
    return Prec_right;
  }

  switch (Cast(Associativity, op_assoc[op_lhs])) {
  case ASSOC_INVALID: return Prec_invalid;
  case ASSOC_LEFT: return Prec_left;
  case ASSOC_LEFT_IF_SAME_OP: return (op_lhs == op_rhs) ? Prec_left : Prec_ambiguous;
  }

  return Prec_invalid;
}

#define BINARY_OP_INVALID UINT32_MAX

internal b32 parse_expression_impl(Parser *parser, AstKey *out, u32 prev_op) {
  AstKey lhs;
  Try(parse_base_expression(parser, &lhs));

  while (True) {
    u8  tok;
    b32 has_peeked = _peek(parser, &tok);
    if (!has_peeked) {
      *out = lhs;
      return True;
    }

    u32 op = BINARY_OP_INVALID;

    // clang-format off
    switch (tok) {
    case Tok_minus:       op = P_Sub;               break;
    case Tok_plus:        op = P_Add;               break;
    case Tok_star:        op = P_Mul;               break;
    case Tok_slash:       op = P_Div;               break;
    case Tok_percent:     op = P_Mod;               break;
    case Tok_cmp_eq:      op = P_Cmp_equal;         break;
    case Tok_cmp_ne:      op = P_Cmp_not_equal;     break;
    case Tok_cmp_gt:      op = P_Cmp_greater_than;  break;
    case Tok_cmp_ge:      op = P_Cmp_greater_equal; break;
    case Tok_cmp_lt:      op = P_Cmp_less_than;     break;
    case Tok_cmp_le:      op = P_Cmp_less_equal;    break;
    case Tok_keyword_and: op = P_Logical_and;       break;
    case Tok_keyword_or:  op = P_Logical_or;        break;
    case Tok_ampersand:   op = P_Bit_and;           break;
    case Tok_bar:         op = P_Bit_or;            break;
    case Tok_tilde:       op = P_Bit_xor;           break;
    case Tok_left_shift:  op = P_Bit_shift_left;    break;
    case Tok_right_shift: op = P_Bit_shift_right;   break;

    case Tok_equals:         op = P_Assign_normal; break;
    case Tok_minus_equals:   op = P_Assign_sub;    break;
    case Tok_plus_equals:    op = P_Assign_add;    break;
    case Tok_star_equals:    op = P_Assign_mul;    break;
    case Tok_percent_equals: op = P_Assign_mod;    break;

    default: { *out = lhs; return True; }
    }
    // clang-format on

    enum Precedence precedence = Prec_right;
    if (prev_op != BINARY_OP_INVALID) {
      precedence = determine_precedence(prev_op, op);
    }

    if (precedence == Prec_left) {
      *out = lhs;
      return True;
    }

    AstKey    ast_index = node_alloc(parser);
    TokenOffset start     = parser->at;

    u8 ignored;
    next(parser, &ignored);

    AstKey rhs;
    Try(parse_expression_impl(parser, &rhs, op));

    if (op >= BINARY_OP_KIND_COUNT) {
      AstAssign *assign = node_push_data(parser, AstAssign, ast_index);

      assign->kind  = op - BINARY_OP_KIND_COUNT;
      assign->lhs   = lhs;
      assign->value = rhs;

      *node_kind(parser, ast_index) = Ast_assign;
      *node_span(parser, ast_index) = (SpanToken){ .start = start, .end = parser->at, };
    } else {
      AstBinaryOp *binary_op = node_push_data(parser, AstBinaryOp, ast_index);

      binary_op->op_kind = op;
      binary_op->lhs     = lhs;
      binary_op->rhs     = rhs;

      *node_kind(parser, ast_index) = Ast_binary_op;
      *node_span(parser, ast_index) = (SpanToken){ .start = start, .end = parser->at, };
    }

    lhs = ast_index;
  }

  *out = lhs;

  return True;
}

internal b32 parse_expression(Parser *parser, AstKey *out) {
  return parse_expression_impl(parser, out, BINARY_OP_INVALID);
}

void *ast_data(AstNodes *ast, AstKey idx) {
  return ptr_offset(ast->extra, ast->datas[idx.x]);
}

AstKind ast_kind(AstNodes *ast, AstKey idx) {
  return ast->kinds[idx.x];
}

SpanToken ast_span(AstNodes *ast, AstKey idx) {
  return ast->spans[idx.x];
}

internal b32 has_variable_length_payload(u8 kind) {
  switch (kind) {
  case Ast_source:
  case Ast_mod_section:
  case Ast_block:
  case Ast_type_function:
  case Ast_builtin:
  case Ast_call:
  case Ast_function:
  case Ast_literal_array:
    return True;
  default:
    return False;
  }
}

internal u32 base_payload_size(u8 kind) {
  switch (Cast(AstKind, kind)) {
#define X(k,d,s) case k: return sizeof(d);
#include "x_ast_kinds.h"
#undef X
  }

  Unreachable();
}

internal u32 payload_align(u8 kind) {
  switch (Cast(AstKind, kind)) {
#define X(k,d,s) case k: return Align_of(d);
#include "x_ast_kinds.h"
#undef X
  }

  Unreachable();
}

internal void *push_data(void *base, Arena *extra, u32 *datas, u32 i, u32 size, u32 align) {
  void *p = arena_push(extra, size, align);
  u32 offset = ptr_diff(p, base);
  datas[i] = offset;
  return p;
}

b32 parse(ParseContext *context, Tokens *tokens, AstNodes *ast) {
  ArenaSnapshot scope = arena_scope_begin(context->scratch);

  Parser parser = {
    .tokens   = tokens,
    .at       = 0,
    .msg_sink = context->msg_sink,
    .arena    = context->arena,
    .scratch  = context->scratch,
  };

  // Reserve the zero index
  node_alloc(&parser);

  AstKey root;
  b32 ok = parse_source(&parser, &root);

  if (!ok) {
    arena_scope_end(context->scratch, scope);
    return False;
  }

  u32 count = Cast(u32, parser.kinds.len);

  u8        *kinds = arena_push_array(u8,        context->arena, count);
  SpanToken *spans = arena_push_array(SpanToken, context->arena, count);
  u32       *datas = arena_push_array(u32,       context->arena, count);

  kindlist_copy_to_array(&parser.kinds, kinds);
  spanlist_copy_to_array(&parser.spans, spans);

  void *extra = context->arena->at;

  for (u32 i = 1; i < count; i++) {
    u8 kind = kinds[i];
    u32 size = base_payload_size(kind);
    u32 align = payload_align(kind);
    void *payload = tmplist_at_unchecked(&parser.tmp, i);

    if (!has_variable_length_payload(kind)) {
      void *mem = push_data(extra, context->arena, datas, i, size, align);
      memcpy(mem, payload, size);
    } else {
      AstKeyList *list = payload;
      u32 n = list->len;
      void *mem = push_data(extra, context->arena, datas, i, size + n * sizeof(AstKey), align);
      void *base = ptr_offset(payload, Tmp_base_offset);
      memcpy(mem, base, size);
      // TODO: change the way the count pointer is computed, because this feels a bit fragile.
      // It is assumed here that the count is a u32, and that it is the last 4 bytes of the base payload.
      // These assumptions are not checked/enforced anywhere.
      u32 *count = Cast(u32*, ptr_offset(mem, size - sizeof(u32)));
      *count = n;
      list_copy_to_array(list, ptr_offset(mem, size));
    }
  }

  *ast = (AstNodes){
    .count = count,
    .kinds = kinds,
    .spans = spans,
    .datas = datas,
    .extra = extra,
  };

  arena_scope_end(context->scratch, scope);

  return ok;
}

const String ast_string[] = {
#define X(k,d,s) [k] = string_lit(s),
#include "x_ast_kinds.h"
#undef X
};

String ast_kind_string(AstKind kind) {
  if (kind >= Ast_kind_max) {
    return string_lit("<illegal-ast-kind>");
  }

  return ast_string[kind];
}
