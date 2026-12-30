#ifndef SPECIALIZE_H
#define SPECIALIZE_H

#include "blu.h"
#include "compiler.h"

#define BREAK_LIST_MIN_SIZE_LOG_2 4
#define BREAK_LIST_SEGMENT_COUNT  12
#define BREAK_LIST_NAME BreakList
#define BREAK_LIST_TYPE InstructionOffset
#define SEGMENTLIST_NAME BREAK_LIST_NAME
#define SEGMENTLIST_TYPE BREAK_LIST_TYPE
#define SEGMENTLIST_MIN_SIZE_LOG2 BREAK_LIST_MIN_SIZE_LOG_2
#define SEGMENTLIST_SEGMENT_COUNT BREAK_LIST_SEGMENT_COUNT
#define SEGMENTLIST_OUTPUT_TYPES
#define SEGMENTLIST_OUTPUT_DECLARATIONS
#include "segment_list.h"

typedef enum {
  Scope_comptime,
  Scope_signature_of_function,
  Scope_function,
  Scope_comptime_function,
  Scope_comptime_call,
  Scope_call,
  Scope_arg,
  Scope_comptime_arg,
  Scope_store,
  Scope_comptime_store,
  Scope_block,
  Scope_condbr,
} ScopeKind;

typedef struct {
  u8 scope_kind;

  InstructionOffset start;
  InstructionOffset end;
  InstructionOffset pc;

  union {
    TypeKey destination_type;

    struct {
      TypeKey result_type;
      ArenaSnapshot memory_snapshot;
    } comptime;

    struct {
      StubKey stub;
    } signature_of_function;

    struct {
      TypeKey function_type;
      TypeKey return_type;
    } function;

    struct {
      InstructionOffset residual;
      TypeKey result_type;
      BreakList breaks;
    } block;
  } data;
} Scope;

b8 scope_kind_is_comptime(ScopeKind kind);

#define SCOPE_STACK_MIN_SIZE_LOG_2 4
#define SCOPE_STACK_SEGMENT_COUNT  12
#define SCOPE_STACK_NAME ScopeStack
#define SCOPE_STACK_TYPE Scope
#define SEGMENTLIST_NAME SCOPE_STACK_NAME
#define SEGMENTLIST_TYPE SCOPE_STACK_TYPE
#define SEGMENTLIST_MIN_SIZE_LOG2 SCOPE_STACK_MIN_SIZE_LOG_2
#define SEGMENTLIST_SEGMENT_COUNT SCOPE_STACK_SEGMENT_COUNT
#define SEGMENTLIST_OUTPUT_TYPES
#define SEGMENTLIST_OUTPUT_DECLARATIONS
#include "segment_list.h"

#define MAX_COMPTIME_CALL_DEPTH 1024
#define MAX_SPECIALIZATION_DEPTH 1024

typedef struct Frame {
  struct Frame *caller;

  DeclarationKey decl;
  SIrChunk *chunk;

  IRef *inst_map;
  TypeKey *inst_types;

  ScopeStack scopes;

  InstructionOffset return_value;
  CallKey *call_key;
  ArenaSnapshot scratch_snapshot;
} Frame;

b32    frame_is_comptime(Frame *frame);
Scope  frame_pop_scope(Frame *frame);
Scope *frame_get_func_scope(Frame *f);

typedef struct {
  Frame *frame;
  u32 frame_count;
  u32 specialization_depth;
  struct {
    IIrBuilder builder;
  } function;
} Specializer;

typedef struct {
  Arena               *perm;
  Arena               *scratch;
  Arena               *memory;

  MessageSink         *msg_sink;

  DeclarationInterner *declarations;
  TypeInterner        *types;
  ValueInterner       *values;
  Compiler            *compiler;
} SpecializerContext;

Frame *frame_push(SpecializerContext *ctx, Specializer *state, Declaration *decl);
void   frame_pop(Specializer *state);
Scope *frame_push_scope(SpecializerContext *ctx, Frame *frame, ScopeKind kind, InstructionOffset start, u32 count);

typedef enum {
  Step_next_step,
  Step_finished,
  Step_error,
  Step_resolve_declaration_value,
  Step_register_function,
} StepResultKind;

typedef struct {
  StepResultKind kind;
  union {
    struct {
      ValueKey val;
    } finished;
    struct {
      DeclarationKey decl;
    } resolve_decl;
    struct {
      StubKey stub;
      u32 specialization_depth;
    } register_function;
  } data;
} StepResult;

void specializer_init_function(SpecializerContext *sp, Specializer *state, StubKey stub_key, u32 specialization_depth);

StepResult run_toplevel_block(SpecializerContext *sp, Specializer *state);
void specializer_resolve_decl(Specializer *state, ValueKey decl_val);

#endif // SPECIALIZE_H

