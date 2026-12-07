// This file is a part of Julia. License is MIT: https://julialang.org/license

// Static build of libjulia-internal (JL_LIBRARY_STATIC): the public symbols
// that libjulia (cli/) provides in the shared build.
#ifdef JL_LIBRARY_STATIC

#include "libsupport.h"
#include "jloptions.h"

// Public data symbols (shared with cli/jl_exports.h). Must precede julia.h,
// which redefines these names as macros for the internal copies.
#include "jl_exported_data_defs.inc"

// Their addresses, in list order, for export_jl_sysimg_globals (jltypes.c).
#define XX(name, type) &jl_##name,
JL_HIDDEN const void **const jl_static_exported_data_ptrs[] = {
    JL_EXPORTED_DATA_POINTERS(XX)
    JL_CONST_GLOBAL_VARS(XX)
};
#undef XX

#ifdef _OS_WASI_
#define XX(name, type) "jl_" #name,
static const char *const jl_static_exported_data_names[] = {
    JL_EXPORTED_DATA_POINTERS(XX)
    JL_CONST_GLOBAL_VARS(XX)
};
#undef XX
#endif

#ifdef _OS_DARWIN_
// the public `jl_*` names, as indirect symbols (see julia.h)
#ifdef _COMPILER_CLANG_
// julia.h redeclares the data symbols defined above
#pragma clang diagnostic ignored "-Wtentative-definition-compat"
#endif
#include "julia.h"
#include "jl_exported_funcs.inc"
JL_RUNTIME_EXPORTED_FUNCS(JL_STATIC_ALIAS)
#endif

#ifdef _OS_WASI_
// Without a dynamic loader, `dlsym` of the runtime's public names is answered
// from these tables (jl_static_symbol_lookup). Symbols of other libraries
// linked into the module need a table the linker emits.
#ifdef _COMPILER_CLANG_
#pragma clang diagnostic ignored "-Wtentative-definition-compat"
#endif
#include "static_exports.h"
#include "julia_gcext.h"
#include "jl_exported_funcs.inc"

// No loader library: its public copy of the small-typeof table (cli/jl_exports.h).
JL_DLLEXPORT jl_datatype_t *jl_small_typeof[(jl_max_tags << 4) / sizeof(jl_datatype_t*)];

typedef struct {
    const char *name;
    void *address;
} jl_static_symbol_t;

// julia.h makes jl_egal a function-like macro; the exported function is
// ijl_egal (jlapi.c)
JL_DLLEXPORT int ijl_egal(jl_value_t *a, jl_value_t *b);
#undef jl_egal
#define jl_egal ijl_egal
#define XX(name) { #name, (void*)&name },
static const jl_static_symbol_t jl_static_exported_funcs[] = {
    JL_RUNTIME_EXPORTED_FUNCS(XX)
};
#undef XX
#define XX(name, type) { #name, (void*)&name },
static const jl_static_symbol_t jl_static_exported_data_symbols[] = {
    JL_EXPORTED_DATA_SYMBOLS(XX)
};
#undef XX

// The symbols of every library linked into the module, sorted by name as
// strcmp orders them, if the link step emitted the table: `signature` is a
// function's wasm type (the result, then each parameter: 'v' none, 'i' i32,
// 'j' i64, 'f' f32, 'd' f64; a variadic function ends in '.'), NULL for data.
typedef struct {
    const char *name;
    void *address;
    const char *signature;
} jl_linked_symbol_t;
extern const jl_linked_symbol_t jl_linked_symbols[] __attribute__((weak));
extern const size_t jl_linked_symbol_count __attribute__((weak));

int jl_has_linked_symbols(void) JL_NOTSAFEPOINT
{
    return &jl_linked_symbol_count != NULL;
}

static const jl_linked_symbol_t *jl_find_linked_symbol(const char *name) JL_NOTSAFEPOINT
{
    if (!jl_has_linked_symbols())
        return NULL;
    size_t lo = 0, hi = jl_linked_symbol_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int order = strcmp(name, jl_linked_symbols[mid].name);
        if (order == 0)
            return &jl_linked_symbols[mid];
        if (order < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

void *jl_static_symbol_lookup(const char *name) JL_NOTSAFEPOINT
{
    size_t nfuncs = sizeof(jl_static_exported_funcs) / sizeof(jl_static_exported_funcs[0]);
    for (size_t i = 0; i < nfuncs; i++) {
        if (strcmp(jl_static_exported_funcs[i].name, name) == 0)
            return jl_static_exported_funcs[i].address;
    }
    size_t nsyms = sizeof(jl_static_exported_data_symbols) / sizeof(jl_static_exported_data_symbols[0]);
    for (size_t i = 0; i < nsyms; i++) {
        if (strcmp(jl_static_exported_data_symbols[i].name, name) == 0)
            return jl_static_exported_data_symbols[i].address;
    }
    size_t ndata = sizeof(jl_static_exported_data_names) / sizeof(jl_static_exported_data_names[0]);
    for (size_t i = 0; i < ndata; i++) {
        if (strcmp(jl_static_exported_data_names[i], name) == 0)
            return (void*)jl_static_exported_data_ptrs[i];
    }
    const jl_linked_symbol_t *sym = jl_find_linked_symbol(name);
    return sym ? sym->address : NULL;
}

// The wasm type of a linked function, or NULL if it is unknown. A runtime
// function may be linked only under its internal name (ijl_ for jl_).
const char *jl_static_symbol_signature(const char *name) JL_NOTSAFEPOINT
{
    const jl_linked_symbol_t *sym = jl_find_linked_symbol(name);
    if (sym == NULL && strncmp(name, "jl_", 3) == 0 && strlen(name) < 256) {
        char internal[257];
        internal[0] = 'i';
        strcpy(internal + 1, name);
        sym = jl_find_linked_symbol(internal);
    }
    return sym ? sym->signature : NULL;
}

int jl_static_symbol_is_data(const char *name) JL_NOTSAFEPOINT
{
    size_t nsyms = sizeof(jl_static_exported_data_symbols) / sizeof(jl_static_exported_data_symbols[0]);
    for (size_t i = 0; i < nsyms; i++) {
        if (strcmp(jl_static_exported_data_symbols[i].name, name) == 0)
            return 1;
    }
    size_t ndata = sizeof(jl_static_exported_data_names) / sizeof(jl_static_exported_data_names[0]);
    for (size_t i = 0; i < ndata; i++) {
        if (strcmp(jl_static_exported_data_names[i], name) == 0)
            return 1;
    }
    const jl_linked_symbol_t *sym = jl_find_linked_symbol(name);
    return sym != NULL && sym->signature == NULL;
}
#endif

#endif // JL_LIBRARY_STATIC
