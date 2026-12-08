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

// The type a value of type `dt` is passed as in place of the struct, or NULL
// if it is not a single-element struct: a primitive type, or a tuple of
// VecElement lowered as an LLVM vector.
static jl_datatype_t *single_element(jl_datatype_t *dt) JL_CANSAFEPOINT
{
    size_t size = jl_datatype_size(dt);
    if (!jl_is_structtype(dt) || size == 0)
        return NULL;
    while (!jl_is_primitivetype(dt) && !is_vector_type(dt)) {
        if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout) ||
            dt->layout->npointers != 0)
            return NULL;
        jl_value_t *found = NULL;
        for (size_t i = 0; i < jl_datatype_nfields(dt); i++) {
            if (jl_field_size(dt, i) == 0)
                continue;
            if (found != NULL)
                return NULL;
            found = jl_field_type(dt, i);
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
    if (!jl_is_structtype(dt) || jl_is_mutable(dt) || dt->layout == NULL ||
        jl_is_layout_opaque(dt->layout) || jl_datatype_size(dt) == 0)
        return false;
    if (is_vector_type(dt))
        return false;
    return single_element(dt) == NULL;
}

// C's size and alignment of the field type `ft` in a struct passed in memory,
// where a primitive type is aligned to its size, an inline union has the
// alignment Julia gives it, and a struct is laid out by `c_struct_layout`.
// Returns false, with `why` set, if C has no such type or lays it out
// otherwise than Julia.
static bool c_field_layout(jl_value_t *ft, size_t fsize, size_t *size, size_t *align, std::string &why) JL_CANSAFEPOINT
{
    if (jl_is_uniontype(ft)) {
        size_t usz = 0, ual = 0;
        if (!jl_islayout_inline(ft, &usz, &ual)) {
            why = "it holds a reference to a Julia object";
            return false;
        }
        *size = fsize;
        *align = ual ? ual : 1;
        return true;
    }
    if (!jl_is_datatype(ft)) {
        why = "a field type is not known";
        return false;
    }
    jl_datatype_t *dt = (jl_datatype_t*)ft;
    if (jl_is_primitivetype(dt)) {
        size_t sz = jl_datatype_size(dt);
        size_t al = 1;
        while (al < sz && al < 16)
            al *= 2;
        *size = sz;
        *align = al;
        return true;
    }
    if (is_vector_type(dt)) {
        why = "it holds a SIMD vector";
        return false;
    }
    return c_struct_layout(dt, size, align, why);
}

static bool c_struct_layout(jl_datatype_t *dt, size_t *size, size_t *align, std::string &why) JL_CANSAFEPOINT
{
    if (!jl_is_structtype(dt) || dt->layout == NULL || jl_is_layout_opaque(dt->layout)) {
        why = "it has no C layout";
        return false;
    }
    if (dt->layout->npointers != 0) {
        why = "it holds a reference to a Julia object";
        return false;
    }
    size_t off = 0, maxalign = 1;
    for (size_t i = 0; i < jl_datatype_nfields(dt); i++) {
        size_t fs = 0, fa = 1;
        if (!c_field_layout(jl_field_type(dt, i), jl_field_size(dt, i), &fs, &fa, why))
            return false;
        off = LLT_ALIGN(off, fa);
        if (off != jl_field_offset(dt, i)) {
            jl_svec_t *names = jl_field_names(dt);
            jl_value_t *name = i < jl_svec_len(names) ? jl_svecref(names, i) : NULL;
            why = "its field ";
            if (name != NULL && jl_is_symbol(name))
                why += jl_symbol_name((jl_sym_t*)name);
            else
                why += std::to_string(i + 1);
            why += " of " + std::string(jl_symbol_name(dt->name->name)) + " is at offset " +
                   std::to_string(jl_field_offset(dt, i)) + " in Julia and " + std::to_string(off) + " in C";
            return false;
        }
        off += fs;
        if (fa > maxalign)
            maxalign = fa;
    }
    *size = LLT_ALIGN(off, maxalign);
    *align = maxalign;
    if (*size != jl_datatype_size(dt)) {
        why = "the size of " + std::string(jl_symbol_name(dt->name->name)) + " is " +
              std::to_string(jl_datatype_size(dt)) + " bytes in Julia and " + std::to_string(*size) + " in C";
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
    // a pointer is passed as the integer of its size, which has the same wasm
    // type and, unlike a pointer, can be rewritten from the struct
    if (jl_is_cpointer_type((jl_value_t*)elt) || jl_is_llvmpointer_type((jl_value_t*)elt))
        return Type::getIntNTy(ctx, 8 * jl_datatype_size(elt));
    if (jl_is_primitivetype(elt))
        return bitstype_to_llvm((jl_value_t*)elt, ctx);
    bool isboxed;
    Type *t = _julia_struct_to_llvm(NULL, ctx, (jl_value_t*)elt, &isboxed);
    assert(!isboxed && t->isVectorTy());
    return t;
}

std::string by_value_error(jl_datatype_t *dt) const override JL_CANSAFEPOINT
{
    if (!jl_is_structtype(dt) || jl_is_mutable(dt) || dt->layout == NULL ||
        jl_is_layout_opaque(dt->layout) || jl_datatype_size(dt) == 0 || is_vector_type(dt))
        return "";
    if (dt->layout->npointers != 0) {
        // a single reference is passed as a pointer, as C passes a struct
        // holding one pointer
        if (jl_datatype_nfields(dt) == 1 && jl_field_isptr(dt, 0))
            return "";
        return "it holds references to Julia objects";
    }
    if (single_element(dt) != NULL)
        return "";
    size_t size, align;
    std::string why;
    if (!c_struct_layout(dt, &size, &align, why))
        return why;
    return "";
}

};
