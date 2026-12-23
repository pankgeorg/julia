// This file is a part of Julia. License is MIT: https://julialang.org/license

//===----------------------------------------------------------------------===//
//
// The ABI implementation used for WebAssembly targets (wasm32 and wasm64).
//
//===----------------------------------------------------------------------===//
//
// The C ABI is the one clang implements for WebAssembly (the "basic" C ABI of
// https://github.com/WebAssembly/tool-conventions/blob/main/BasicCABI.md;
// clang's WebAssemblyABIInfo):
// - a struct whose only non-empty element, after unwrapping structs and arrays
//   of length one, is a scalar of the struct's size is passed and returned as
//   that scalar;
// - an empty struct is ignored;
// - any other struct is passed as a pointer to a copy the caller makes (byval)
//   and returned through a pointer the caller passes first (sret);
// - scalars, including 128-bit integers and vectors, are passed as their LLVM
//   type; the backend splits what has no wasm value type into wasm values;
// - integers narrower than 32 bits are extended by the caller as arguments and
//   by the callee as results, according to their signedness;
// - variable arguments go to a buffer whose address is the last argument; the
//   backend lays it out from the IR call.
//
//===----------------------------------------------------------------------===//

struct ABI_WasmLayout : AbiLayout {

// A field holding a reference to a Julia object is a pointer to C, and
// mutability does not matter: a mutable struct passed by value is copied.

// The type a value of type `dt` is passed as in place of the struct, or NULL
// if it is not a single-element struct: a primitive type (Ptr{Cvoid} for a
// reference), or a tuple of VecElement lowered as an LLVM vector.
static jl_datatype_t *single_element(jl_datatype_t *dt) JL_CANSAFEPOINT
{
    size_t size = jl_datatype_size(dt);
    if (!jl_is_structtype(dt) || size == 0)
        return NULL;
    while (!jl_is_primitivetype(dt) && !is_vector_type(dt)) {
        if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout))
            return NULL;
        jl_value_t *found = NULL;
        for (size_t i = 0; i < jl_datatype_nfields(dt); i++) {
            if (jl_field_size(dt, i) == 0)
                continue;
            if (found != NULL)
                return NULL;
            found = jl_field_isptr(dt, i) ? (jl_value_t*)jl_voidpointer_type : jl_field_type(dt, i);
        }
        if (found == NULL || !jl_is_datatype(found))
            return NULL;
        dt = (jl_datatype_t*)found;
    }
    return jl_datatype_size(dt) == size ? dt : NULL;
}

// Whether `dt` is a struct passed through memory: byval as an argument, sret
// as a result.
static bool in_memory(jl_datatype_t *dt) JL_CANSAFEPOINT
{
    if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout) ||
        jl_datatype_size(dt) == 0 || is_vector_type(dt))
        return false;
    return single_element(dt) == NULL;
}

static bool is_half_type(jl_value_t *t) JL_CANSAFEPOINT
{
    return t == (jl_value_t*)jl_float16_type || t == (jl_value_t*)jl_bfloat16_type;
}

// Why C has no type for the scalar or vector `elt` passed by value, or "".
static std::string scalar_error(jl_datatype_t *elt) JL_CANSAFEPOINT
{
    if (is_half_type((jl_value_t*)elt))
        return std::string(jl_symbol_name(elt->name->name)) + " has no C type on this target";
    if (is_vector_type(elt)) {
        jl_value_t *et = jl_tparam0(jl_field_type(elt, 0));
        if (is_half_type(et))
            return std::string(jl_symbol_name(((jl_datatype_t*)et)->name->name)) + " has no C type on this target";
    }
    return "";
}

static std::string field_name(jl_datatype_t *dt, size_t i) JL_CANSAFEPOINT
{
    jl_svec_t *names = jl_field_names(dt);
    jl_value_t *name = i < jl_svec_len(names) ? jl_svecref(names, i) : NULL;
    std::string field = name != NULL && jl_is_symbol(name) ? jl_symbol_name((jl_sym_t*)name) : std::to_string(i + 1);
    return field + " of " + jl_symbol_name(dt->name->name);
}

// C's size and alignment of field `i` of `dt` in a struct passed in memory: a
// reference is a pointer, a primitive type is aligned to its size, a SIMD
// vector to its size, and a struct is laid out by `c_struct_layout`.
// Returns false, with `why` set, if C has no such type.
static bool c_field_layout(jl_datatype_t *dt, size_t i, size_t *size, size_t *align, std::string &why) JL_CANSAFEPOINT
{
    if (jl_field_isptr(dt, i)) {
        *size = *align = sizeof(void*);
        return true;
    }
    jl_value_t *ft = jl_field_type(dt, i);
    if (jl_is_uniontype(ft)) {
        why = "its field " + field_name(dt, i) + " is an inline union, which has no C layout";
        return false;
    }
    if (!jl_is_datatype(ft)) {
        why = "the type of its field " + field_name(dt, i) + " is not known";
        return false;
    }
    jl_datatype_t *fdt = (jl_datatype_t*)ft;
    size_t sz = jl_datatype_size(fdt);
    if (jl_is_primitivetype(fdt) || is_vector_type(fdt)) {
        if (is_vector_type(fdt)) {
            std::string err = scalar_error(fdt);
            if (!err.empty()) {
                why = "its field " + field_name(dt, i) + ": " + err;
                return false;
            }
        }
        size_t al = 1;
        while (al < sz && (al < 16 || is_vector_type(fdt)))
            al *= 2;
        *size = sz;
        *align = al;
        return true;
    }
    return c_struct_layout(fdt, size, align, why);
}

// C's layout of the struct `dt`. Returns false, with `why` set, unless its
// size, the offset of every field and its alignment are Julia's.
static bool c_struct_layout(jl_datatype_t *dt, size_t *size, size_t *align, std::string &why) JL_CANSAFEPOINT
{
    if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout)) {
        why = std::string(jl_symbol_name(dt->name->name)) + " has no C layout";
        return false;
    }
    size_t off = 0, maxalign = 1;
    for (size_t i = 0; i < jl_datatype_nfields(dt); i++) {
        size_t fs = 0, fa = 1;
        if (!c_field_layout(dt, i, &fs, &fa, why))
            return false;
        off = LLT_ALIGN(off, fa);
        if (off != jl_field_offset(dt, i)) {
            why = "its field " + field_name(dt, i) + " is at offset " +
                  std::to_string(jl_field_offset(dt, i)) + " in Julia and " + std::to_string(off) + " in C";
            return false;
        }
        off += fs;
        if (fa > maxalign)
            maxalign = fa;
    }
    *size = LLT_ALIGN(off, maxalign);
    *align = maxalign;
    std::string name = jl_symbol_name(dt->name->name);
    if (*size != jl_datatype_size(dt)) {
        why = "the size of " + name + " is " + std::to_string(jl_datatype_size(dt)) +
              " bytes in Julia and " + std::to_string(*size) + " in C";
        return false;
    }
    if (*align != jl_datatype_align(dt)) {
        why = "the alignment of " + name + " is " + std::to_string(jl_datatype_align(dt)) +
              " bytes in Julia and " + std::to_string(*align) + " in C";
        return false;
    }
    return true;
}

bool use_sret(jl_datatype_t *dt, LLVMContext &ctx) override JL_CANSAFEPOINT
{
    return in_memory(dt);
}

bool needPassByRef(jl_datatype_t *dt, AttrBuilder &ab, LLVMContext &ctx, Type *Ty) override JL_CANSAFEPOINT
{
    if (!in_memory(dt))
        return false;
    ab.addByValAttr(Ty);
    ab.addAlignmentAttr(Align(julia_alignment((jl_value_t*)dt)));
    return true;
}

Type *preferred_llvm_type(jl_datatype_t *dt, bool isret, LLVMContext &ctx) const override JL_CANSAFEPOINT
{
    if (!jl_is_structtype(dt) || jl_is_primitivetype(dt) || is_vector_type(dt))
        return NULL;
    jl_datatype_t *elt = single_element(dt);
    if (elt == NULL)
        return NULL;
    bool isboxed;
    // a VecElement is already lowered as its element
    if (!_julia_struct_to_llvm(NULL, ctx, (jl_value_t*)dt, &isboxed)->isAggregateType())
        return NULL;
    // a pointer is passed as the integer of its size, which has the same wasm
    // type and, unlike a pointer, can be rewritten from the struct
    if (jl_is_cpointer_type((jl_value_t*)elt) || jl_is_llvmpointer_type((jl_value_t*)elt))
        return Type::getIntNTy(ctx, 8 * jl_datatype_size(elt));
    if (jl_is_primitivetype(elt))
        return bitstype_to_llvm((jl_value_t*)elt, ctx);
    Type *t = _julia_struct_to_llvm(NULL, ctx, (jl_value_t*)elt, &isboxed);
    assert(!isboxed && t->isVectorTy());
    return t;
}

std::string by_value_error(jl_datatype_t *dt) const override JL_CANSAFEPOINT
{
    if (jl_is_primitivetype(dt) || is_vector_type(dt))
        return scalar_error(dt);
    if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout) ||
        jl_datatype_size(dt) == 0)
        return "";
    if (jl_datatype_t *elt = single_element(dt)) {
        std::string err = scalar_error(elt);
        return err.empty() ? err : "its element " + err;
    }
    size_t size, align;
    std::string why;
    if (!c_struct_layout(dt, &size, &align, why))
        return why;
    return "";
}

bool caller_extends_param(unsigned nbits, const Triple &TT) const override
{
    return nbits < 32;
}

bool callee_extends_return(unsigned nbits, const Triple &TT) const override
{
    return nbits < 32;
}

};
