// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "julia_gcext.h"
#include "wasm-pkgimage.h"

extern int jl_repl_entrypoint(int argc, char **argv);
static jl_wasm_pkg_t *leaf, *mid;
static jl_wasm_pkg_key_t caller;
static jl_wasm_pkg_key_t key;
static jl_code_instance_t *frame;

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "failed: %s\n", #test); abort(); } } while (0)

static void mark_leaf(int full) JL_NOTSAFEPOINT
{
    if (mid)
        jl_gc_mark_queue_obj(jl_current_task->ptls, (jl_value_t*)mid);
    if (leaf)
        jl_gc_mark_queue_obj(jl_current_task->ptls, (jl_value_t*)leaf);
}

static void record(int save)
{
    FILE *f = fopen("identity", save ? "wb" : "rb");
    CHECK(f);
#define FIELD(x) CHECK((save ? fwrite(&(x), sizeof(x), 1, f) : fread(&(x), sizeof(x), 1, f)) == 1)
    FIELD(key.digest);
    FIELD(key.witness);
    FIELD(key.uuid.hi);
    FIELD(key.uuid.lo);
    FIELD(key.build.hi);
    FIELD(key.build.lo);
    FIELD(key.ordinal);
    FIELD(key.width);
    FIELD(key.return_abi);
    FIELD(key.invoke);
#undef FIELD
    CHECK(save || fgetc(f) == EOF);
    CHECK(!fclose(f));
}

static jl_code_instance_t *resolve(void)
{
    jl_code_instance_t *ci = NULL;
    CHECK(jl_wasm_pkg_lookup(leaf, &key, &ci) == JL_WASM_PKG_OK && ci);
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    CHECK(jl_atomic_load_relaxed(&mi->cache) == ci);
    CHECK(jl_atomic_load_relaxed(&ci->invoke) == NULL && jl_atomic_load_relaxed(&ci->specptr.fptr) == NULL);
    CHECK(!strcmp(jl_symbol_name(mi->def.method->name), "sumsq"));
    CHECK(jl_typeof(jl_get_function(jl_wasm_pkg_module(leaf), "sumsq")) == jl_tparam0(mi->specTypes));
    CHECK(jl_wasm_pkg_frame(leaf, &key, (jl_value_t*)ci) == JL_WASM_PKG_OK);
    return ci;
}

static void reject(jl_wasm_pkg_key_t bad, jl_wasm_pkg_status_t expected)
{
    jl_code_instance_t *out = frame;
    CHECK(jl_wasm_pkg_lookup(leaf, &bad, &out) == expected && !out);
}

static void test_leaf(void)
{
    frame = resolve();
    printf("resolved ordinal=%u width=%u world=%zu ci=%p\n",
           key.ordinal, key.width, jl_get_world_counter(), (void*)frame);
    jl_gc_collect(JL_GC_FULL);
    CHECK(resolve() == frame);
    jl_wasm_pkg_key_t bad = key;
    bad.ordinal = 0;
    reject(bad, JL_WASM_PKG_INDEX);
    bad.ordinal = UINT32_MAX;
    reject(bad, JL_WASM_PKG_INDEX);
    bad = key;
    bad.return_abi = 1;
    reject(bad, JL_WASM_PKG_ABI);
    bad = key;
    bad.build.hi ^= 1;
    reject(bad, JL_WASM_PKG_BUILD);
    bad = key;
    bad.uuid.lo ^= 1;
    reject(bad, JL_WASM_PKG_BUILD);
    bad = key;
    bad.digest[0] ^= 1;
    reject(bad, JL_WASM_PKG_DIGEST);
    bad = key;
    bad.witness[31] ^= 1;
    reject(bad, JL_WASM_PKG_SOURCE);
    bad = key;
    bad.width = 96 - key.width;
    reject(bad, JL_WASM_PKG_ABI);
    bad = key;
    bad.invoke = JL_INVOKE_ARGS;
    reject(bad, JL_WASM_PKG_ABI);
    jl_method_instance_t *mi = jl_get_ci_mi(frame);
    CHECK(jl_wasm_pkg_frame(leaf, &key, (jl_value_t*)mi) == JL_WASM_PKG_ROOT);
    jl_code_instance_t *foreign = jl_new_codeinst_uninit(mi, jl_true);
    JL_GC_PUSH1(&foreign);
    CHECK(jl_wasm_pkg_identify(leaf, foreign, &bad) == JL_WASM_PKG_OWNER);
    CHECK(jl_wasm_pkg_frame(leaf, &key, (jl_value_t*)foreign) == JL_WASM_PKG_ROOT);
    CHECK(jl_wasm_pkg_identify(leaf, frame, &bad) == JL_WASM_PKG_OK && bad.ordinal == key.ordinal);
    JL_GC_POP();
    puts("rejected ordinal return-abi build uuid digest witness width invoke unknown-root foreign-owner");
#ifdef _P64
    CHECK(jl_wasm_pkg_entry_abi(&key, "jjjj", "jjjij"));
    const char *word = "j", *poll = "vj", *box = "jj", *mul = "vjjjjj", *box_name = "ijl_box_int64";
#else
    CHECK(jl_wasm_pkg_entry_abi(&key, "iiii", "iiiii"));
    const char *word = "i", *poll = "vi", *box = "ii", *mul = "vijjjj", *box_name = "ijl_box_int32";
#endif
    CHECK(!jl_wasm_pkg_entry_abi(&key, word, box));
    CHECK(jl_wasm_pkg_helper("jl_wasm_stack_check", "v"));
    CHECK(jl_wasm_pkg_helper("jl_wasm_safepoint_poll", poll));
    CHECK(jl_wasm_pkg_helper("ijl_get_pgcstack", word) == (uintptr_t)&jl_get_pgcstack);
    CHECK(jl_wasm_pkg_helper(box_name, box));
    CHECK(jl_wasm_pkg_helper("__multi3", mul));
    CHECK(!jl_wasm_pkg_helper("jl_wasm_stack_check", word));
    CHECK(!jl_wasm_pkg_helper("jl_gc_collect", "vi"));
    CHECK(!jl_wasm_pkg_helper("jl_nothing", word));
    puts("helpers stack_check safepoint_poll get_pgcstack box_int multi3; rejected signature unknown data");
}

static void inspect(jl_wasm_pkg_t *pkg)
{
    jl_module_t *mod = jl_wasm_pkg_module(pkg);
    const char *name = jl_symbol_name(mod->name);
    printf("hook %s fixups=%u\n", name, jl_wasm_pkg_count(pkg));
    if (!strcmp(name, "PCLeaf")) {
        CHECK(!leaf);
        jl_gc_set_cb_root_scanner(mark_leaf, 1);
        leaf = pkg;
        int save = !strcmp(getenv("IDENTITY_MODE"), "save");
        if (save) {
            unsigned found = 0;
            for (uint32_t i = 1; i <= jl_wasm_pkg_count(pkg); i++) {
                jl_wasm_pkg_key_t entry;
                jl_wasm_pkg_status_t status = jl_wasm_pkg_describe(pkg, i, &entry);
                if (status == JL_WASM_PKG_OK) {
                    key = entry;
                    found++;
                    printf("eligible %u\n", i);
                }
                else if (status != JL_WASM_PKG_INDEX)
                    printf("omit %u reason=%s\n", i, status == JL_WASM_PKG_ABI ? "ABI" :
                           status == JL_WASM_PKG_METHOD ? "METHOD" : "OTHER");
            }
            CHECK(found == 1);
        }
        record(save);
        CHECK(!memcmp(key.digest, jl_wasm_pkg_digest(pkg), 32));
        test_leaf();
    }
    else if (!strcmp(name, "PCMid")) {
        CHECK(leaf && resolve() == frame);
        jl_value_t *count = jl_get_global(mod, jl_symbol("INIT_COUNT"));
        CHECK(count && jl_unbox_long(jl_get_nth_field(count, 0)) == 0);
        mid = pkg;
        for (uint32_t i = 1; i <= jl_wasm_pkg_count(pkg); i++) {
            if (jl_wasm_pkg_describe(pkg, i, &caller) == JL_WASM_PKG_OK)
                break;
        }
        jl_code_instance_t *ci;
        CHECK(jl_wasm_pkg_lookup(mid, &caller, &ci) == JL_WASM_PKG_OK);
        CHECK(!strcmp(jl_symbol_name(jl_get_ci_mi(ci)->def.method->name), "total"));
        CHECK(jl_wasm_pkg_frame(leaf, &key, (jl_value_t*)ci) == JL_WASM_PKG_ROOT);
        puts("before initializer count=0");
    }
    else if (!strcmp(name, "PCNoise")) {
        jl_wasm_pkg_key_t entries[2];
        unsigned found = 0;
        for (uint32_t i = 1; i <= jl_wasm_pkg_count(pkg) && found < 2; i++)
            if (jl_wasm_pkg_describe(pkg, i, &entries[found]) == JL_WASM_PKG_OK)
                found++;
        CHECK(found == 2);
        entries[0].ordinal = entries[1].ordinal;
        jl_code_instance_t *ci;
        CHECK(jl_wasm_pkg_lookup(pkg, &entries[0], &ci) == JL_WASM_PKG_SOURCE && !ci);
        puts("rejected swapped ordinal");
    }
    else if (!strcmp(name, "PCWitness")) {
        CHECK(leaf);
        reject(key, JL_WASM_PKG_METHOD);
        puts("rejected stale method");
        jl_code_instance_t *ci;
        CHECK(mid && jl_wasm_pkg_lookup(mid, &caller, &ci) == JL_WASM_PKG_WORLD && !ci);
        puts("rejected invalidated caller");
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getenv("IDENTITY_MODE"))
        jl_wasm_pkg_hook = inspect;
    return jl_repl_entrypoint(argc, argv);
}
