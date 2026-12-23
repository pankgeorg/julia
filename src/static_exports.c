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
// julia.h makes jl_genericmemory_owner an inline function; the exported function is
// ijl_genericmemory_owner (genericmemory.c)
JL_DLLEXPORT jl_value_t *ijl_genericmemory_owner(jl_genericmemory_t *m JL_PROPAGATES_ROOT) JL_NOTSAFEPOINT;
#undef jl_genericmemory_owner
#define jl_genericmemory_owner ijl_genericmemory_owner
JL_DLLEXPORT int jl_read_verify_incremental_header(ios_t *s, struct _jl_ji_header_t *header) JL_NOTSAFEPOINT;
void jl_wasi_signal_wait_begin(void);
void jl_wasi_signal_wait_end(void);

#define XX(name) { #name, (void*)&name },
static const jl_static_symbol_t jl_static_exported_funcs[] = {
    JL_RUNTIME_EXPORTED_FUNCS(XX)
    XX(jl_wasi_signal_wait_begin)
    XX(jl_wasi_signal_wait_end)
};
#undef XX
#define XX(name, type) { #name, (void*)&name },
static const jl_static_symbol_t jl_static_exported_data_symbols[] = {
    JL_EXPORTED_DATA_SYMBOLS(XX)
};
#undef XX

// The libraries linked into the module, if the link step described them.
// Each library answers to the file names in `names` (NULL-terminated; a name
// is a file name without directory, ".so" suffix or version) and lists its
// symbols sorted by name as strcmp orders them, each at most once. A symbol's
// `signature` is a function's wasm type, NULL for data: the result, then each
// parameter, with 'v' none, 'i' i32, 'j' i64, 'f' f32, 'd' f64; a variadic
// function ends in '.' in place of the parameter its variable arguments are
// passed through, and one whose C declaration the link step did not find ends
// in '?', since whether it is variadic is not known. A function's `pointers`,
// NULL where its C declaration is not known, has a letter for each of the
// signature's: 'p' where the C declaration has a pointer, '-' elsewhere. The
// descriptor is absent from a module linked without it. Public aliases for
// isolated symbols participate only in library-qualified lookup.
typedef struct {
    const char *name;
    void *address;
    const char *signature;
    const char *pointers;
    int qualified_only;
} jl_linked_symbol_t;
typedef struct {
    const jl_linked_symbol_t *symbols;
    size_t nsymbols;
} jl_linked_extra_t;
typedef struct {
    const char *const *names;
    const jl_linked_symbol_t *symbols;
    size_t nsymbols;
    const jl_linked_extra_t *extra;
} jl_linked_library_t;
typedef struct {
    const jl_linked_library_t *libraries;
    size_t nlibraries;
} jl_linked_libraries_t;
extern const jl_linked_libraries_t jl_linked_libraries __attribute__((weak));

static size_t jl_nlinked_libraries(void) JL_NOTSAFEPOINT
{
    return &jl_linked_libraries == NULL ? 0 : jl_linked_libraries.nlibraries;
}

static const jl_linked_symbol_t *jl_find_linked_symbol(const jl_linked_library_t *lib, const char *name) JL_NOTSAFEPOINT
{
    size_t lo = 0, hi = lib->nsymbols;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int order = strcmp(name, lib->symbols[mid].name);
        if (order == 0)
            return &lib->symbols[mid];
        if (order < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

// Whether `filename` names the library called `name`: its last path component
// is `name`, alone or followed by ".so" and an optional version.
static int jl_linked_library_name_matches(const char *name, const char *filename) JL_NOTSAFEPOINT
{
    const char *base = strrchr(filename, '/');
    base = base ? base + 1 : filename;
    size_t n = strlen(name);
    if (strncmp(base, name, n) != 0)
        return 0;
    base += n;
    return base[0] == '\0' || (strncmp(base, ".so", 3) == 0 && (base[3] == '\0' || base[3] == '.'));
}

// The handle of the linked library `filename` names, or NULL.
void *jl_linked_library_open(const char *filename) JL_NOTSAFEPOINT
{
    size_t nlibs = jl_nlinked_libraries();
    for (size_t i = 0; i < nlibs; i++) {
        const jl_linked_library_t *lib = &jl_linked_libraries.libraries[i];
        for (const char *const *name = lib->names; name && *name; name++) {
            if (jl_linked_library_name_matches(*name, filename))
                return (void*)lib;
        }
    }
    return NULL;
}

int jl_linked_library_is_handle(void *handle) JL_NOTSAFEPOINT
{
    size_t nlibs = jl_nlinked_libraries();
    for (size_t i = 0; i < nlibs; i++) {
        if (handle == (void*)&jl_linked_libraries.libraries[i])
            return 1;
    }
    return 0;
}

const char *jl_linked_library_path(void *handle) JL_NOTSAFEPOINT
{
    static char **paths;
    if (!jl_linked_library_is_handle(handle))
        return NULL;
    const jl_linked_library_t *lib = handle;
    const char *file = lib->names[1];
    if (!file || !strstr(file, ".wasm"))
        return NULL;
    const char *dir = jl_options.julia_bindir;
    if (!dir)
        return file;
    if (!paths)
        paths = (char **)calloc(jl_nlinked_libraries(), sizeof(char *));
    if (!paths)
        return file;
    char **path = &paths[lib - jl_linked_libraries.libraries];
    if (!*path) {
        size_t size = strlen(dir) + strlen(file) + 2;
        *path = (char *)malloc(size);
        if (!*path)
            return file;
        snprintf(*path, size, "%s/%s", dir, file);
    }
    return *path;
}

static int jl_linked_symbol_info(const jl_linked_symbol_t *sym, jl_static_symbol_info_t *info) JL_NOTSAFEPOINT
{
    if (sym->address == NULL)
        return 0;
    info->address = sym->address;
    info->signature = sym->signature;
    info->is_function = sym->signature != NULL;
    return 1;
}

static const jl_linked_symbol_t *jl_linked_function(void *address) JL_NOTSAFEPOINT
{
    if (!address)
        return NULL;
    size_t nlibs = jl_nlinked_libraries();
    for (size_t i = 0; i < nlibs; i++) {
        const jl_linked_library_t *lib = &jl_linked_libraries.libraries[i];
        jl_linked_extra_t stock = { lib->symbols, lib->nsymbols };
        for (const jl_linked_extra_t *set = &stock; set; set = set == &stock ? lib->extra : NULL) {
            for (size_t k = 0; k < set->nsymbols; k++) {
                const jl_linked_symbol_t *sym = &set->symbols[k];
                if (sym->signature && sym->address == address)
                    return sym;
            }
        }
    }
    return NULL;
}

const char *jl_linked_function_signature(void *address) JL_NOTSAFEPOINT
{
    const jl_linked_symbol_t *sym = jl_linked_function(address);
    return sym ? sym->signature : NULL;
}

const char *jl_linked_function_pointers(void *address) JL_NOTSAFEPOINT
{
    const jl_linked_symbol_t *sym = jl_linked_function(address);
    return sym ? sym->pointers : NULL;
}

// The wasm type of the runtime's public function `name` at `address`: that of
// the linked function at the address, which is usually linked under the
// internal name (ijl_ for jl_).
static const char *jl_public_function_signature(const char *name, void *address) JL_NOTSAFEPOINT
{
    char internal[256];
    size_t n = strlen(name);
    if (n + 2 <= sizeof(internal)) {
        internal[0] = 'i';
        memcpy(internal + 1, name, n + 1);
        size_t nlibs = jl_nlinked_libraries();
        for (size_t i = 0; i < nlibs; i++) {
            const jl_linked_symbol_t *sym = jl_find_linked_symbol(&jl_linked_libraries.libraries[i], internal);
            if (sym != NULL && !sym->qualified_only && sym->address == address && sym->signature != NULL)
                return sym->signature;
        }
    }
    return jl_linked_function_signature(address);
}

// The symbol `name` of the library with handle `library`, or with NULL of the
// whole module: the runtime's public names, then every linked library in
// order. A public function of the runtime has the wasm type of the linked
// function at its address.
int jl_static_symbol_find(void *library, const char *name, jl_static_symbol_info_t *info) JL_NOTSAFEPOINT
{
    if (library != NULL) {
        const jl_linked_library_t *lib = library;
        const jl_linked_symbol_t *sym = jl_find_linked_symbol(lib, name);
        if (!sym && lib->extra) {
            for (size_t i = 0; i < lib->extra->nsymbols; i++) {
                if (strcmp(lib->extra->symbols[i].name, name) == 0)
                    return jl_linked_symbol_info(&lib->extra->symbols[i], info);
            }
        }
        return sym != NULL && jl_linked_symbol_info(sym, info);
    }
    size_t nfuncs = sizeof(jl_static_exported_funcs) / sizeof(jl_static_exported_funcs[0]);
    for (size_t i = 0; i < nfuncs; i++) {
        if (strcmp(jl_static_exported_funcs[i].name, name) == 0) {
            info->address = jl_static_exported_funcs[i].address;
            info->signature = jl_public_function_signature(name, info->address);
            info->is_function = 1;
            return 1;
        }
    }
    size_t nsyms = sizeof(jl_static_exported_data_symbols) / sizeof(jl_static_exported_data_symbols[0]);
    for (size_t i = 0; i < nsyms; i++) {
        if (strcmp(jl_static_exported_data_symbols[i].name, name) == 0) {
            info->address = jl_static_exported_data_symbols[i].address;
            info->signature = NULL;
            info->is_function = 0;
            return 1;
        }
    }
    size_t ndata = sizeof(jl_static_exported_data_names) / sizeof(jl_static_exported_data_names[0]);
    for (size_t i = 0; i < ndata; i++) {
        if (strcmp(jl_static_exported_data_names[i], name) == 0) {
            info->address = (void*)jl_static_exported_data_ptrs[i];
            info->signature = NULL;
            info->is_function = 0;
            return 1;
        }
    }
    size_t nlibs = jl_nlinked_libraries();
    for (size_t i = 0; i < nlibs; i++) {
        const jl_linked_symbol_t *sym = jl_find_linked_symbol(&jl_linked_libraries.libraries[i], name);
        if (sym != NULL && sym->address && !sym->qualified_only)
            return jl_linked_symbol_info(sym, info);
    }
    return 0;
}

void *jl_static_symbol_lookup(const char *name) JL_NOTSAFEPOINT
{
    jl_static_symbol_info_t info;
    return jl_static_symbol_find(NULL, name, &info) ? info.address : NULL;
}
#endif

#endif // JL_LIBRARY_STATIC
