#include "types.h"
#include "value_interner.h"
#include "eval.h"
#include "iir.h"

i64 read_int_sign_extend(u16 bitwidth, void *payload) {
  i64 res;

  // clang-format off
  switch (bitwidth) {
  case  8: { i8  x; memcpy(&x, payload, 1); res = x; } break;
  case 16: { i16 x; memcpy(&x, payload, 2); res = x; } break;
  case 32: { i32 x; memcpy(&x, payload, 4); res = x; } break;
  case 64: { i64 x; memcpy(&x, payload, 8); res = x; } break;
  default: Unreachable();
  }
  // clang-format on

  return res;
}

u64 read_int_zero_extend(u16 bitwidth, void *payload) {
  u64 res = 0;
  memcpy(&res, payload, bitwidth / 8);

  return res;
}

internal i64 int_value_min(u16 bitwidth) {
  // clang-format off
  switch (bitwidth) {
  case 8:  return INT8_MIN;
  case 16: return INT16_MIN;
  case 32: return INT32_MIN;
  case 64: return INT64_MIN;
  default: Unreachable();
  }
  // clang-format on
}

internal i64 int_value_max(u16 bitwidth) {
  // clang-format off
  switch (bitwidth) {
  case 8:  return INT8_MAX;
  case 16: return INT16_MAX;
  case 32: return INT32_MAX;
  case 64: return INT64_MAX;
  default: Unreachable();
  }
  // clang-format on
}

internal u64 uint_value_max(u16 bitwidth) {
  // clang-format off
  switch (bitwidth) {
  case 8:  return UINT8_MAX;
  case 16: return UINT16_MAX;
  case 32: return UINT32_MAX;
  case 64: return UINT64_MAX;
  default: Unreachable();
  }
  // clang-format on
}

// ASSUME: the cast of `type_idx_src` to `type_idx_dst` is valid.
// ASSUME: the bitwidth of the integers is a multiple of 8.
u32 eval_cast_int(
  TypeInteger type_src, void *payload_src,
  TypeInteger type_dst, void *payload_dst
) {
  if (type_src.signedness == type_dst.signedness && type_src.bitwidth == type_dst.bitwidth) {
    memcpy(payload_dst, payload_src, int_byte_size(type_dst));
    return CastResult_ok;
  }

  if (type_dst.signedness == Signed && type_src.signedness == Signed) {
    i64 i = read_int_sign_extend(type_src.bitwidth, payload_src);

    i64 lo = int_value_min(type_dst.bitwidth);
    i64 hi = int_value_max(type_dst.bitwidth);

    if (i < lo || i > hi) {
      return CastResult_integer_value_out_of_range;
    }

    memcpy(payload_dst, &i, int_byte_size(type_dst));

    return CastResult_ok;
  }

  if (type_dst.signedness == Unsigned && type_src.signedness == Signed) {
    i64 i = read_int_sign_extend(type_src.bitwidth, payload_src);

    if (i < 0) {
      return CastResult_integer_value_out_of_range;
    }

    if (type_src.bitwidth > type_dst.bitwidth) {
      u64 u = Cast(u64, i);

      u64 hi = uint_value_max(type_dst.bitwidth);

      if (u > hi) {
        return CastResult_integer_value_out_of_range;
      }
    }

    memcpy(payload_dst, &i, int_byte_size(type_dst));

    return CastResult_ok;
  }

  if (type_dst.signedness == Signed && type_src.signedness == Unsigned) {
    u64 i = read_int_zero_extend(type_src.bitwidth, payload_src);

    u64 hi = Cast(u64, int_value_max(type_dst.bitwidth));

    if (i > hi) {
      return CastResult_integer_value_out_of_range;
    }

    memcpy(payload_dst, &i, int_byte_size(type_dst));

    return CastResult_ok;
  }

  if (type_dst.signedness == Unsigned && type_src.signedness == Unsigned) {
    u64 i = read_int_zero_extend(type_src.bitwidth, payload_src);

    u64 hi = uint_value_max(type_dst.bitwidth);

    if (i > hi) {
      return CastResult_integer_value_out_of_range;
    }

    memcpy(payload_dst, &i, int_byte_size(type_dst));

    return CastResult_ok;
  }

  Unreachable();

  return CastResult_ok;
}

internal b32 is_type_complete(TypeInterner *types, TypeKey idx) {
  Type *t = types_get(types, idx);

  switch (Cast(TypeKind, t->kind)) {
  case Type_stub:
  case Type_integer:
  case Type_bool:
  case Type_comptime_int:
  case Type_never:
  case Type_nil:
  case Type_type:
    return True;
  case Type_array: return key_is_some(t->data.array.base_type);
  case Type_slice: return key_is_some(t->data.slice.base_type);
  case Type_pointer: return key_is_some(t->data.pointer.base_type);
  case Type_function: {
    if (key_is_nil(t->data.function.return_type)) {
      return False;
    }

    for (u32 i = 0; i < t->data.function.param_count; i++) {
      if (key_is_nil(t->data.function.param_types[i])) {
        return False;
      }
    }
  } break;
  }

  return True;
}

u32 eval_unify(Arena *scratch, TypeInterner *types, TypeKey a, TypeKey b, TypeKey *unified) {
  if (key_is_nil(a) && key_is_nil(b)) {
    return UnifyResult_type_is_incomplete;
  }

  if (key_eq(a, b)) {
    *unified = a;
    return UnifyResult_ok;
  }

  if (key_is_nil(a)) {
    if (!is_type_complete(types, b)) {
      return UnifyResult_type_is_incomplete;
    }

    *unified = b;
    return UnifyResult_ok;
  }

  if (key_is_nil(b)) {
    if (!is_type_complete(types, a)) {
      return UnifyResult_type_is_incomplete;
    }

    *unified = a;
    return UnifyResult_ok;
  }

  if (key_eq(a, TYPE_NEVER)) {
    *unified = b;
    return UnifyResult_ok;
  }

  Type *type_a = types_get(types, a);
  Type *type_b = types_get(types, b);

  if (classify_type_coercion(types, a, b) != Coercion_invalid) {
    *unified = a;
    return UnifyResult_ok;
  }

  if (classify_type_coercion(types, b, a) != Coercion_invalid) {
    *unified = b;
    return UnifyResult_ok;
  }

  if (type_a->kind == Type_function && type_b->kind == Type_function) {
    TypeFunction *fa = &type_a->data.function;
    TypeFunction *fb = &type_b->data.function;

    if (fa->param_count != fb->param_count) {
      return UnifyResult_types_cannot_be_unified;
    }

    ArenaSnapshot snapshot = arena_scope_begin(scratch);

    Type *t = arena_push_type_function(scratch, fa->param_count);
    t->kind = Type_function;
    t->data.function.param_count = fa->param_count;
    t->data.function.comptime_params = fa->comptime_params | fb->comptime_params;

    t->data.function.return_type = key_is_some(fa->return_type) ? fa->return_type : fb->return_type;

    b32 is_match = key_is_nil(fb->return_type) || key_eq(fb->return_type, t->data.function.return_type);

    for (u32 i = 0; i < fa->param_count; i++) {
      TypeFunction *from = key_is_some(fa->param_types[i]) ? fa : fb;
      TypeFunction *other = (from == fa) ? fb : fa;
      TypeKey type = from->param_types[i];

      is_match &= is_param_comptime(from->comptime_params, i) == is_param_comptime(t->data.function.comptime_params, i);

      if (key_is_some(other->param_types[i])) {
        is_match &= key_eq(type, other->param_types[i]);
        is_match &= is_param_comptime(from->comptime_params, i) == is_param_comptime(other->comptime_params, i);
      }

      t->data.function.param_types[i] = type;
    }

    if (!is_match) {
      arena_scope_end(scratch, snapshot);
      return UnifyResult_types_cannot_be_unified;
    }

    *unified = types_intern(types, t);

    arena_scope_end(scratch, snapshot);

    return is_type_complete(types, *unified) ? UnifyResult_ok : UnifyResult_type_is_incomplete;
  }

  return UnifyResult_types_cannot_be_unified;
}

internal u32 eval_coerce_elements(TypeInterner *types, ValueInterner *values, TypeKey dst, Value *v, ValueKey *res) {
  Type *type_dst = types_get(types, dst);
  Type *type_src = types_get(types, v->type);

  void *src = v->data;
  TypeKey base_src = type_src->data.array.base_type;
  u64 count = type_src->data.array.size;

  if (type_src->kind == Type_slice) {
    ValueSlice *slice = src;
    src = ptr_offset(values_get(values, vref_to_value(slice->ptr.base))->data, slice->ptr.offset);
    base_src = type_src->data.slice.base_type;
    count = slice->len;
  }

  b32 is_slice = type_dst->kind == Type_slice;
  TypeKey base_dst = is_slice ? type_dst->data.slice.base_type : type_dst->data.array.base_type;

  TypeKey type_array = types_intern(types, &(Type){
    .kind = Type_array,
    .data.array = { .base_type = base_dst, .size = count },
  });

  TypeSizeInfo layout = types_value_layout_by_key(types, type_array);
  u32 stride_dst = types_value_layout_by_key(types, base_dst).stride;
  u32 stride_src = types_value_layout_by_key(types, base_src).stride;

  Arena *scratch = values->context.scratch;
  ArenaSnapshot snapshot = arena_scope_begin(scratch);
  void *data = arena_push(scratch, layout.size, layout.align);

  for (u64 i = 0; i < count; i++) {
    ValueKey item = values_intern_data(values, base_src, ptr_offset(src, i * stride_src));

    u32 err = eval_coerce(types, values, base_dst, item, &item);
    if (err) {
      arena_scope_end(scratch, snapshot);
      return err;
    }

    memcpy(ptr_offset(data, i * stride_dst), values_get(values, item)->data, stride_dst);
  }

  *res = values_intern_data(values, type_array, data);
  arena_scope_end(scratch, snapshot);

  return eval_coerce(types, values, dst, *res, res);
}

u32 eval_coerce(TypeInterner *types, ValueInterner *values, TypeKey dst, ValueKey val, ValueKey *res) {
  Value *v = values_get(values, val);

  u32 coercion = classify_type_coercion(types, dst, v->type);

  Type *type_dst = types_get(types, dst);
  Type *type_val = types_get(types, v->type);

  switch (Cast(CoercionResult, coercion)) {
  case Coercion_invalid: return CoerceResult_invalid_coercion_types;
  case Coercion_identical_types: {
    *res = val;
    return CoerceResult_ok;
  }
  case Coercion_int_widen: {
    TypeInteger int_src = type_val->data.integer;
    TypeInteger int_dst = type_dst->data.integer;

    u64 data = 0;
    Assert(int_byte_size(int_dst) <= sizeof(data));

    u32 err = eval_cast_int(int_src, v->data, int_dst, &data);
    Assert(err == CastResult_ok);

    *res = values_intern_data(values, dst, &data);

    return CoerceResult_ok;
  }
  case Coercion_comptime: {
    if (type_dst->kind == Type_integer && key_eq(v->type, TYPE_COMPTIME_INT)) {
      TypeInteger comptime_int = type_int_repr(types, TYPE_COMPTIME_INT);

      u64 data = 0;
      Assert(int_byte_size(type_dst->data.integer) <= sizeof(data));

      u32 err = eval_cast_int(comptime_int, v->data, type_dst->data.integer, &data);
      if (err) {
        return CoerceResult_comptime_int_value_out_of_range;
      }

      *res = values_intern_data(values, dst, &data);

      return CoerceResult_ok;
    }

    return eval_coerce_elements(types, values, dst, v, res);
  }
  case Coercion_array_to_slice: {
    ValueSlice slice = {
      .len = type_val->data.array.size,
      .ptr = { .base = vref_from_value(val), .offset = 0 },
    };

    *res = values_intern_data(values, dst, &slice);
    return CoerceResult_ok;
  }
  }
}

u32 eval_int_mod_safe(TypeInteger int_type, void *lhs, void *rhs, void *res) {
  Assert(int_type.bitwidth % 8 == 0);

  // x % -1 is 0 for every x, and computing it directly traps for MIN % -1, so it is a
  // special case rather than the overflow that division reports for the same operands.
  if (int_type.signedness == Signed) {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { if (*Cast(i8*,rhs)  == 0) return IntOp_zero_division; if (*Cast(i8*,rhs)  == -1) { *Cast(i8*,res)  = 0; break; } *Cast(i8*,res)  = *Cast(i8*,lhs)  % *Cast(i8*,rhs);  } break;
    case 16: { if (*Cast(i16*,rhs) == 0) return IntOp_zero_division; if (*Cast(i16*,rhs) == -1) { *Cast(i16*,res) = 0; break; } *Cast(i16*,res) = *Cast(i16*,lhs) % *Cast(i16*,rhs); } break;
    case 32: { if (*Cast(i32*,rhs) == 0) return IntOp_zero_division; if (*Cast(i32*,rhs) == -1) { *Cast(i32*,res) = 0; break; } *Cast(i32*,res) = *Cast(i32*,lhs) % *Cast(i32*,rhs); } break;
    case 64: { if (*Cast(i64*,rhs) == 0) return IntOp_zero_division; if (*Cast(i64*,rhs) == -1) { *Cast(i64*,res) = 0; break; } *Cast(i64*,res) = *Cast(i64*,lhs) % *Cast(i64*,rhs); } break;
    default: Unreachable();
    }
    // clang-format on
  } else {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { if (*Cast(u8*,rhs)  == 0) return IntOp_zero_division; *Cast(u8*,res)  = *Cast(u8*,lhs)  % *Cast(u8*,rhs);  } break;
    case 16: { if (*Cast(u16*,rhs) == 0) return IntOp_zero_division; *Cast(u16*,res) = *Cast(u16*,lhs) % *Cast(u16*,rhs); } break;
    case 32: { if (*Cast(u32*,rhs) == 0) return IntOp_zero_division; *Cast(u32*,res) = *Cast(u32*,lhs) % *Cast(u32*,rhs); } break;
    case 64: { if (*Cast(u64*,rhs) == 0) return IntOp_zero_division; *Cast(u64*,res) = *Cast(u64*,lhs) % *Cast(u64*,rhs); } break;
    default: Unreachable();
    }
    // clang-format on
  }

  return IntOp_ok;
}

b32 eval_int_add_safe(TypeInteger int_type, void *lhs, void *rhs, void *res) {
  Assert(int_type.bitwidth % 8 == 0);

  b32 overflow;

  if (int_type.signedness == Signed) {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { overflow = __builtin_add_overflow(*Cast(i8*,lhs),  *Cast(i8*,rhs),  Cast(i8*,res));  } break;
    case 16: { overflow = __builtin_add_overflow(*Cast(i16*,lhs), *Cast(i16*,rhs), Cast(i16*,res)); } break;
    case 32: { overflow = __builtin_add_overflow(*Cast(i32*,lhs), *Cast(i32*,rhs), Cast(i32*,res)); } break;
    case 64: { overflow = __builtin_add_overflow(*Cast(i64*,lhs), *Cast(i64*,rhs), Cast(i64*,res)); } break;
    default: Unreachable();
    }
    // clang-format on
  } else {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { overflow = __builtin_add_overflow(*Cast(u8*,lhs),  *Cast(u8*,rhs),  Cast(u8*,res));  } break;
    case 16: { overflow = __builtin_add_overflow(*Cast(u16*,lhs), *Cast(u16*,rhs), Cast(u16*,res)); } break;
    case 32: { overflow = __builtin_add_overflow(*Cast(u32*,lhs), *Cast(u32*,rhs), Cast(u32*,res)); } break;
    case 64: { overflow = __builtin_add_overflow(*Cast(u64*,lhs), *Cast(u64*,rhs), Cast(u64*,res)); } break;
    default: Unreachable();
    }
    // clang-format on
  }

  return !overflow;
}

b32 eval_int_sub_safe(TypeInteger int_type, void *lhs, void *rhs, void *res) {
  Assert(int_type.bitwidth % 8 == 0);

  b32 overflow;

  if (int_type.signedness == Signed) {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { overflow = __builtin_sub_overflow(*Cast(i8*,lhs),  *Cast(i8*,rhs),  Cast(i8*,res));  } break;
    case 16: { overflow = __builtin_sub_overflow(*Cast(i16*,lhs), *Cast(i16*,rhs), Cast(i16*,res)); } break;
    case 32: { overflow = __builtin_sub_overflow(*Cast(i32*,lhs), *Cast(i32*,rhs), Cast(i32*,res)); } break;
    case 64: { overflow = __builtin_sub_overflow(*Cast(i64*,lhs), *Cast(i64*,rhs), Cast(i64*,res)); } break;
    default: Unreachable();
    }
    // clang-format on
  } else {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { overflow = __builtin_sub_overflow(*Cast(u8*,lhs),  *Cast(u8*,rhs),  Cast(u8*,res));  } break;
    case 16: { overflow = __builtin_sub_overflow(*Cast(u16*,lhs), *Cast(u16*,rhs), Cast(u16*,res)); } break;
    case 32: { overflow = __builtin_sub_overflow(*Cast(u32*,lhs), *Cast(u32*,rhs), Cast(u32*,res)); } break;
    case 64: { overflow = __builtin_sub_overflow(*Cast(u64*,lhs), *Cast(u64*,rhs), Cast(u64*,res)); } break;
    default: Unreachable();
    }
    // clang-format on
  }

  return !overflow;
}

b32 eval_int_mul_safe(TypeInteger int_type, void *lhs, void *rhs, void *res) {
  Assert(int_type.bitwidth % 8 == 0);

  b32 overflow;

  if (int_type.signedness == Signed) {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { overflow = __builtin_mul_overflow(*Cast(i8*,lhs),  *Cast(i8*,rhs),  Cast(i8*,res));  } break;
    case 16: { overflow = __builtin_mul_overflow(*Cast(i16*,lhs), *Cast(i16*,rhs), Cast(i16*,res)); } break;
    case 32: { overflow = __builtin_mul_overflow(*Cast(i32*,lhs), *Cast(i32*,rhs), Cast(i32*,res)); } break;
    case 64: { overflow = __builtin_mul_overflow(*Cast(i64*,lhs), *Cast(i64*,rhs), Cast(i64*,res)); } break;
    default: Unreachable();
    }
    // clang-format on
  } else {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { overflow = __builtin_mul_overflow(*Cast(u8*,lhs),  *Cast(u8*,rhs),  Cast(u8*,res));  } break;
    case 16: { overflow = __builtin_mul_overflow(*Cast(u16*,lhs), *Cast(u16*,rhs), Cast(u16*,res)); } break;
    case 32: { overflow = __builtin_mul_overflow(*Cast(u32*,lhs), *Cast(u32*,rhs), Cast(u32*,res)); } break;
    case 64: { overflow = __builtin_mul_overflow(*Cast(u64*,lhs), *Cast(u64*,rhs), Cast(u64*,res)); } break;
    default: Unreachable();
    }
    // clang-format on
  }

  return !overflow;
}

u32 eval_int_div_safe(TypeInteger int_type, void *lhs, void *rhs, void *res) {
  Assert(int_type.bitwidth % 8 == 0);

  if (int_type.signedness == Signed) {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { if (*Cast(i8*,rhs)  == 0) return IntOp_zero_division; if (*Cast(i8*,rhs)  == -1 && *Cast(i8*,lhs)  == INT8_MIN)  return IntOp_overflow; *Cast(i8*,res)  = *Cast(i8*,lhs)  / *Cast(i8*,rhs);  } break;
    case 16: { if (*Cast(i16*,rhs) == 0) return IntOp_zero_division; if (*Cast(i16*,rhs) == -1 && *Cast(i16*,lhs) == INT16_MIN) return IntOp_overflow; *Cast(i16*,res) = *Cast(i16*,lhs) / *Cast(i16*,rhs); } break;
    case 32: { if (*Cast(i32*,rhs) == 0) return IntOp_zero_division; if (*Cast(i32*,rhs) == -1 && *Cast(i32*,lhs) == INT32_MIN) return IntOp_overflow; *Cast(i32*,res) = *Cast(i32*,lhs) / *Cast(i32*,rhs); } break;
    case 64: { if (*Cast(i64*,rhs) == 0) return IntOp_zero_division; if (*Cast(i64*,rhs) == -1 && *Cast(i64*,lhs) == INT64_MIN) return IntOp_overflow; *Cast(i64*,res) = *Cast(i64*,lhs) / *Cast(i64*,rhs); } break;
    default: Unreachable();
    }
    // clang-format on
  } else {
    // clang-format off
    switch (int_type.bitwidth) {
    case 8:  { if (*Cast(u8*,rhs)  == 0) return IntOp_zero_division; *Cast(u8*,res)  = *Cast(u8*,lhs)  / *Cast(u8*,rhs);  } break;
    case 16: { if (*Cast(u16*,rhs) == 0) return IntOp_zero_division; *Cast(u16*,res) = *Cast(u16*,lhs) / *Cast(u16*,rhs); } break;
    case 32: { if (*Cast(u32*,rhs) == 0) return IntOp_zero_division; *Cast(u32*,res) = *Cast(u32*,lhs) / *Cast(u32*,rhs); } break;
    case 64: { if (*Cast(u64*,rhs) == 0) return IntOp_zero_division; *Cast(u64*,res) = *Cast(u64*,lhs) / *Cast(u64*,rhs); } break;
    default: Unreachable();
    }
    // clang-format on
  }

  return IntOp_ok;
}

b32 eval_int_cmp(u8 op, TypeInteger int_type, void *lhs, void *rhs) {
  i32 ord;
  if (int_type.signedness == Signed) {
    i64 l = read_int_sign_extend(int_type.bitwidth, lhs);
    i64 r = read_int_sign_extend(int_type.bitwidth, rhs);
    ord = (l > r) - (l < r);
  } else {
    u64 l = read_int_zero_extend(int_type.bitwidth, lhs);
    u64 r = read_int_zero_extend(int_type.bitwidth, rhs);
    ord = (l > r) - (l < r);
  }

  // clang-format off
  switch (op) {
  case IIR_int_cmp_eq: return ord == 0;
  case IIR_int_cmp_ne: return ord != 0;
  case IIR_int_cmp_gt: return ord >  0;
  case IIR_int_cmp_ge: return ord >= 0;
  case IIR_int_cmp_lt: return ord <  0;
  case IIR_int_cmp_le: return ord <= 0;
  default: Unreachable();
  }
  // clang-format on
}

u32 eval_int_binary(u8 op, TypeInteger int_type, void *lhs, void *rhs, void *res) {
  switch (op) {
  case IIR_int_add: return eval_int_add_safe(int_type, lhs, rhs, res) ? IntOp_ok : IntOp_overflow;
  case IIR_int_sub: return eval_int_sub_safe(int_type, lhs, rhs, res) ? IntOp_ok : IntOp_overflow;
  case IIR_int_mul: return eval_int_mul_safe(int_type, lhs, rhs, res) ? IntOp_ok : IntOp_overflow;
  case IIR_int_div: return eval_int_div_safe(int_type, lhs, rhs, res);
  case IIR_int_mod: return eval_int_mod_safe(int_type, lhs, rhs, res);
  case IIR_bit_and:
  case IIR_bit_or:
  case IIR_bit_xor: {
    u64 l = read_int_zero_extend(int_type.bitwidth, lhs);
    u64 r = read_int_zero_extend(int_type.bitwidth, rhs);
    u64 x;
    switch (op) {
    case IIR_bit_and: x = l & r; break;
    case IIR_bit_or:  x = l | r; break;
    case IIR_bit_xor: x = l ^ r; break;
    default: Unreachable();
    }
    memcpy(res, &x, int_byte_size(int_type));
    return IntOp_ok;
  }
  default: Unreachable();
  }
}
