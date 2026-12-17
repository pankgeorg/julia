#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

// Interpreter counters belong to a CodeInstance. A boxed template can serve many signatures,
// so its counters belong to the concrete MethodInstances instead. A counter whose compiled
// code was invalidated counts again from its next entry.
//
// Failures during tier decisions leave the original entry callable. An interrupt stays
// pending for the next poll.
// A nonincremental producer under --compile=min can still need a body the interpreter cannot run.

#include "julia.h"
#include "julia_internal.h"
#include "julia_gcext.h"
#include "wasm-jit.h"
#include "wasm-jit-tier.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace jl_wasm_jit;

extern "C" {
JL_DLLEXPORT jl_wasm_tier_config_t jl_wasm_tier_config = {
    3,          // threshold
    1,          // eager_loops
    2000,       // max_statements
    10000,      // budget_initial_ms
    50,         // budget_share
    3,          // retries
    32 * 1024,  // min_stack
    16384,      // max_counters
    0,          // trace
    1,          // image_methods
};
JL_DLLEXPORT jl_wasm_tier_stats_t jl_wasm_tier_stats;
}

namespace {

enum class Policy : uint8_t { Off, Required, Automatic, Force };
enum Shape : uint8_t { Plain, Eager, Boxed };

// Give a repeatedly expensive caller a chance to eliminate its interpreted callees.
constexpr uint32_t BoxedThresholdFactor = 4;
constexpr uint32_t ImageThresholdFactor = 2 * BoxedThresholdFactor;
constexpr uint64_t BoxedSampleNs = 1000000;

// Retries after transient failures are at most this many per counter, whatever is configured:
// the backoff doubles with each, and the failure count is a byte.
constexpr uint32_t MaxRetries = 16;
// Consecutive TableFull results, with no request succeeding in between, after which the
// process makes no more requests: one object can be refused for its own size while a
// smaller one still fits, but a run of them means the table is spent.
constexpr uint32_t TableFullRun = 8;

struct Counter {
    jl_value_t *key = nullptr;              // CodeInstance or concrete MethodInstance
    jl_code_instance_t *compiled = nullptr; // the code a request gave it
    uint32_t entries = 0;
    uint32_t retry_at = 0;                  // entries before which no request is made again
    uintptr_t room = 0;                     // stack left above the limit when a request last ran out
    uint32_t statements = 0;
    uint32_t visits = 0;                   // boxed calls since the last expensive sample
    uint8_t state = JL_WASM_TIER_COUNTING;
    uint8_t failures = 0;
    uint8_t last_status = 0;
    uint8_t shape = Plain;
    int8_t module_option = -1;              // the module's own setting, when it is no or min
    bool forced = false;                    // JULIA_WASM_COMPILE_ALL names the method's module
    bool required = false;                  // a body the interpreter cannot run
    bool image = false;                     // an interpreted method the image brought
};

// Open addressing on the key's address, with at most max_counters entries. The collector
// keeps every key alive while it is in the table (mark_counters), so an address is never
// reused for another key; the table is rebuilt without the entries sweep() drops.
Counter *table = nullptr;
size_t capacity = 0;
size_t used = 0;

bool configured = false;
uint64_t first_decision_ns = 0;
uint64_t spent_ns = 0;
uint32_t table_full_run = 0;

size_t slot_of(jl_value_t *key, size_t cap) JL_NOTSAFEPOINT
{
    uintptr_t h = reinterpret_cast<uintptr_t>(key) >> 4;
    h *= UINT64_C(0x9E3779B97F4A7C15) & UINTPTR_MAX;
    return h & (cap - 1);
}

Counter *find(jl_value_t *key) JL_NOTSAFEPOINT
{
    if (used == 0)
        return nullptr;
    for (size_t i = slot_of(key, capacity);; i = (i + 1) & (capacity - 1)) {
        if (table[i].key == key)
            return &table[i];
        if (table[i].key == nullptr)
            return nullptr;
    }
}

void mark_counters(int) JL_NOTSAFEPOINT
{
    if (used == 0)
        return;
    jl_ptls_t ptls = jl_current_task->ptls;
    for (size_t i = 0; i < capacity; ++i) {
        if (table[i].key) {
            jl_gc_mark_queue_obj(ptls, table[i].key);
            if (table[i].compiled)
                jl_gc_mark_queue_obj(ptls, reinterpret_cast<jl_value_t *>(table[i].compiled));
        }
    }
}

bool valid_in(jl_code_instance_t *ci, size_t world) JL_NOTSAFEPOINT
{
    return jl_atomic_load_relaxed(&ci->min_world) <= world && world <= jl_atomic_load_relaxed(&ci->max_world);
}

// Whether an entry is worth its slot in the latest world: promoted code still valid there,
// and the failures and counts of code dispatch can still choose; under `pressure`, only
// what a request produced or refused. A dropped entry is counted afresh if its code is
// entered again.
bool keep(const Counter &e, size_t world, bool pressure) JL_NOTSAFEPOINT
{
    if (e.state == JL_WASM_TIER_PROMOTED)
        return jl_atomic_load_relaxed(&e.compiled->max_world) >= world;
    if (jl_is_code_instance(e.key) &&
        jl_atomic_load_relaxed(&reinterpret_cast<jl_code_instance_t *>(e.key)->max_world) < world)
        return false;
    return !pressure || e.state == JL_WASM_TIER_NEVER;
}

// Rebuilds the table into `cap` slots, with the entries kept when sweeping.
bool rebuild(size_t cap, size_t world, bool sweeping, bool pressure) JL_NOTSAFEPOINT
{
    auto *fresh = static_cast<Counter *>(calloc(cap, sizeof(Counter)));
    if (fresh == nullptr)
        return false;
    size_t kept = 0;
    for (size_t i = 0; i < capacity; ++i) {
        const Counter &e = table[i];
        if (e.key == nullptr || (sweeping && !keep(e, world, pressure)))
            continue;
        size_t j = slot_of(e.key, cap);
        while (fresh[j].key)
            j = (j + 1) & (cap - 1);
        fresh[j] = e;
        ++kept;
    }
    free(table);
    jl_wasm_tier_stats.swept += used - kept;
    jl_wasm_tier_stats.live = kept;
    table = fresh;
    capacity = cap;
    used = kept;
    return true;
}

void sweep() JL_NOTSAFEPOINT
{
    size_t world = jl_get_world_counter();
    size_t kept = 0;
    for (size_t i = 0; i < capacity; ++i)
        if (table[i].key && keep(table[i], world, false))
            ++kept;
    bool pressure = 2 * kept > jl_wasm_tier_config.max_counters;
    ++jl_wasm_tier_stats.sweeps;
    rebuild(capacity, world, true, pressure);
}

// A counter for `init.key`; null when the table is full of entries worth keeping, or cannot
// grow, and the code is then not counted.
Counter *insert(const Counter &init) JL_NOTSAFEPOINT
{
    auto &stats = jl_wasm_tier_stats;
    size_t limit = std::max<size_t>(jl_wasm_tier_config.max_counters, 1);
    if (used >= limit)
        sweep();
    if (used >= limit) {
        ++stats.uncounted;
        return nullptr;
    }
    if (2 * (used + 1) > capacity) {
        size_t cap = capacity ? 2 * capacity : 64;
        while (2 * (used + 1) > cap)
            cap *= 2;
        if (!rebuild(cap, 0, false, false)) {
            ++stats.uncounted;
            return nullptr;
        }
    }
    size_t j = slot_of(init.key, capacity);
    while (table[j].key)
        j = (j + 1) & (capacity - 1);
    table[j] = init;
    ++used;
    ++stats.counters;
    stats.live = used;
    return &table[j];
}

uint32_t env_number(const char *name, uint32_t value)
{
    const char *v = getenv(name);
    if (v == nullptr || *v == 0)
        return value;
    char *end;
    unsigned long n = strtoul(v, &end, 10);
    return *end == 0 && n <= UINT32_MAX ? uint32_t(n) : value;
}

std::string compile_all;

void configure()
{
    if (configured)
        return;
    configured = true;
    auto &c = jl_wasm_tier_config;
    c.threshold = env_number("JULIA_WASM_TIER_THRESHOLD", c.threshold);
    c.eager_loops = env_number("JULIA_WASM_TIER_LOOPS", c.eager_loops);
    c.max_statements = env_number("JULIA_WASM_TIER_MAX_STATEMENTS", c.max_statements);
    c.budget_initial_ms = env_number("JULIA_WASM_TIER_BUDGET_MS", c.budget_initial_ms);
    c.budget_share = env_number("JULIA_WASM_TIER_BUDGET_SHARE", c.budget_share);
    c.retries = env_number("JULIA_WASM_TIER_RETRIES", c.retries);
    c.min_stack = env_number("JULIA_WASM_TIER_MIN_STACK", c.min_stack);
    c.max_counters = env_number("JULIA_WASM_TIER_MAX_COUNTERS", c.max_counters);
    c.trace = env_number("JULIA_WASM_TIER_TRACE", c.trace);
    c.image_methods = env_number("JULIA_WASM_TIER_IMAGE", c.image_methods);
    // For tests: "1", or the name of one module, whose methods are compiled on their first
    // call wherever the setting is yes.
    if (const char *v = getenv("JULIA_WASM_COMPILE_ALL"))
        compile_all = v;
    first_decision_ns = jl_hrtime();
    jl_gc_set_cb_root_scanner(mark_counters, 1);
}

// --compile=no is absolute; otherwise a module's own no or min applies to its methods.
Policy policy_of(const Counter &c) JL_NOTSAFEPOINT
{
    int option = jl_options.compile_enabled;
    if (option != JL_OPTIONS_COMPILE_OFF &&
        (c.module_option == JL_OPTIONS_COMPILE_OFF || c.module_option == JL_OPTIONS_COMPILE_MIN))
        option = c.module_option;
    switch (option) {
    case JL_OPTIONS_COMPILE_OFF:
        return Policy::Off;
    case JL_OPTIONS_COMPILE_MIN:
        return Policy::Required;
    case JL_OPTIONS_COMPILE_ALL:
        return Policy::Force;
    default:
        return c.forced ? Policy::Force : Policy::Automatic;
    }
}

// Inference or a request is running: what it runs is not counted, so the compiler never
// asks for itself while it works.
bool compiler_running(jl_task_t *ct) JL_NOTSAFEPOINT
{
    return compiler_busy() || (ct->reentrant_timing >> 1) != 0;
}

uintptr_t stack_room(jl_task_t *ct) JL_NOTSAFEPOINT
{
    uintptr_t sp = reinterpret_cast<uintptr_t>(__stack_pointer);
    uintptr_t limit = reinterpret_cast<uintptr_t>(ct->ptls->stack_limit);
    return sp > limit ? sp - limit : 0;
}

bool memory_low() JL_NOTSAFEPOINT
{
    void *volatile probe = malloc(8 * 1024 * 1024);
    if (probe == nullptr)
        return true;
    free(probe);
    return false;
}

bool within_budget() JL_NOTSAFEPOINT
{
    const auto &c = jl_wasm_tier_config;
    uint64_t now = jl_hrtime();
    uint64_t allowance = uint64_t(c.budget_initial_ms) * 1000000 +
                         (now - first_decision_ns) / 100 * std::min<uint32_t>(c.budget_share, 100000);
    return spent_ns < allowance;
}

uint32_t threshold() JL_NOTSAFEPOINT
{
    return std::max<uint32_t>(jl_wasm_tier_config.threshold, 1);
}

uint32_t saturating_add(uint32_t a, uint64_t b) JL_NOTSAFEPOINT
{
    return uint32_t(std::min<uint64_t>(uint64_t(a) + b, UINT32_MAX));
}

void count(Counter &c) JL_NOTSAFEPOINT
{
    if (c.entries != UINT32_MAX)
        ++c.entries;
}

bool has_backward_branch(jl_array_t *code) JL_NOTSAFEPOINT
{
    size_t n = jl_array_nrows(code);
    for (size_t i = 0; i < n; ++i) {
        jl_value_t *stmt = jl_array_ptr_ref(code, i);
        if (jl_is_gotonode(stmt) && size_t(jl_gotonode_label(stmt)) <= i + 1)
            return true;
        if (jl_is_gotoifnot(stmt) && size_t(jl_gotoifnot_label(stmt)) <= i + 1)
            return true;
    }
    return false;
}

Counter describe(jl_value_t *key, jl_method_t *def) JL_NOTSAFEPOINT
{
    Counter c;
    c.key = key;
    int option = jl_get_module_compile(def->module);
    if (option == JL_OPTIONS_COMPILE_OFF || option == JL_OPTIONS_COMPILE_MIN)
        c.module_option = int8_t(option);
    c.forced = !compile_all.empty() && (compile_all == "1" || compile_all == jl_symbol_name(def->module->name));
    return c;
}

const char *reason_name(int reason) JL_NOTSAFEPOINT
{
    static const char *const names[] = {"threshold", "loop", "required", "force"};
    return names[reason];
}

void trace(jl_method_instance_t *mi, int reason, uint32_t entries, Status status, uint64_t ns,
           const CompileStats &s, bool raised) JL_NOTSAFEPOINT
{
    jl_safe_printf("tier: request reason=%s entries=%u status=%s%s total_ms=%.3f inference_ms=%.3f ir_ms=%.3f"
                   " passes_ms=%.3f emission_ms=%.3f link_ms=%.3f engine_ms=%.3f instantiate_ms=%.3f"
                   " object=%zu module=%zu method=",
                   reason_name(reason), entries, status_message(status), raised ? " raised" : "", ns / 1e6,
                   s.inference_ns / 1e6, s.ir_ns / 1e6, s.passes_ns / 1e6, s.emission_ns / 1e6,
                   s.link.prepare_ns / 1e6, s.link.host_compile_ns / 1e6, s.link.host_instantiate_ns / 1e6,
                   s.link.object_bytes, s.link.module_bytes);
    jl_static_show_func_sig(JL_STDERR, mi->specTypes);
    if (s.link.symbol[0])
        jl_safe_printf(" symbol=%s", s.link.symbol);
    jl_safe_printf("\n");
}

// An exception the hooks caught: an interrupt stays pending, to be raised at the next poll
// of the code the call runs; anything else concerns the request only.
void caught(jl_value_t *e) JL_NOTSAFEPOINT
{
    ++jl_wasm_tier_stats.caught;
    if (e == jl_interrupt_exception)
        jl_safepoint_enable_sigint();
}

// The JL_TRY of each guarded step is in a function of its own, which writes its results
// through pointers into its caller's frame: no local of a function that calls setjmp is
// read after the longjmp.
NOINLINE void guarded_compile(jl_method_instance_t *mi, size_t world, Entry *entry, CompileStats *cs,
                                 Status *status, jl_value_t **error)
{
    JL_TRY {
        *status = jl_wasm_compile_method(mi, world, entry, cs);
    }
    JL_CATCH {
        *error = jl_current_exception(jl_current_task);
    }
}

NOINLINE void guarded_source(jl_method_instance_t *mi, size_t world, jl_code_info_t **src, jl_value_t **error)
{
    JL_TRY {
        *src = jl_code_for_interpreter(mi, world);
    }
    JL_CATCH {
        *error = jl_current_exception(jl_current_task);
    }
}

// The specialization of `def` a call with these arguments dispatches to, as dispatch
// re-acquires it from a template (jl_compile_method_very_internal).
NOINLINE void guarded_specialization(jl_method_t *def, jl_value_t *f, jl_value_t **args, uint32_t nargs,
                                        jl_method_instance_t **mi, jl_value_t **error)
{
    JL_TRY {
        jl_tupletype_t *tt = arg_type_tuple(f, args, nargs + 1);
        jl_svec_t *env = nullptr;
        JL_GC_PUSH2(&tt, &env);
        jl_value_t *ti = jl_type_intersection_env((jl_value_t *)tt, def->sig, &env);
        if (ti != jl_bottom_type)
            *mi = jl_specializations_get_linfo(def, (jl_value_t *)tt, env);
        JL_GC_POP();
    }
    JL_CATCH {
        *error = jl_current_exception(jl_current_task);
    }
}

// Observing a shared template must not intern a signature or extend the
// method's specializations. Only an existing specialization can be observed.
NOINLINE void guarded_lookup(jl_method_t *def, jl_value_t *f, jl_value_t **args, uint32_t nargs,
                             jl_method_instance_t **mi, jl_value_t **error) JL_CANSAFEPOINT
{
    JL_TRY {
        jl_tupletype_t *tt = jl_lookup_arg_tuple_type(f, args, nargs + 1, 1);
        if (tt) {
            JL_GC_PUSH1(&tt);
            *mi = jl_specializations_get_linfo(def, (jl_value_t *)tt, nullptr);
            JL_GC_POP();
        }
    }
    JL_CATCH {
        *error = jl_current_exception(jl_current_task);
    }
}

// Records a request's result in the counter of `key`.
void record(jl_value_t *key, Status status, jl_code_instance_t *code, uintptr_t room, const CompileStats &cs)
{
    auto &stats = jl_wasm_tier_stats;
    const auto &config = jl_wasm_tier_config;
    Counter *c = find(key);
    if (code) {
        ++stats.promotions;
        table_full_run = 0;
    }
    if (c == nullptr)
        return;
    c->last_status = uint8_t(status);
    if (code) {
        c->state = JL_WASM_TIER_PROMOTED;
        c->compiled = code;
        return;
    }
    bool transient = false;
    switch (status) {
    case Status::OutOfMemory:
    case Status::Instantiate:
    case Status::Busy:
    case Status::World:
        transient = true;
        break;
    case Status::NoIR:
        // Inference fails without saying why: for want of stack or memory, the request
        // is made again from a better state, with more stack than this one had.
        if (room < 256 * 1024) {
            transient = true;
            c->room = room;
        }
        else {
            transient = memory_low();
        }
        break;
    case Status::Unsupported:
        // The task's stack ran out before code generation: as for NoIR.
        if (cs.task_stack) {
            transient = true;
            c->room = room;
        }
        break;
    case Status::TableFull:
        if (++table_full_run >= TableFullRun)
            stats.disabled = int32_t(status);
        break;
    case Status::Unavailable:
    case Status::Protocol:
    case Status::Stack:
        stats.disabled = int32_t(status);
        break;
    default:
        break;
    }
    if (transient && c->failures < std::min(config.retries, MaxRetries)) {
        ++c->failures;
        c->retry_at = saturating_add(c->entries, uint64_t(threshold()) << c->failures);
    }
    else {
        ++stats.never;
        c->state = JL_WASM_TIER_NEVER;
    }
}

// Asks the compiler for `mi`'s code in `world` on behalf of the counter of `key`, and records
// the result there. Returns the CodeInstance the request published or found compiled, or
// null. Raises nothing, and leaves errno and the allocation count as it found them.
jl_code_instance_t *request(jl_value_t *key, jl_method_instance_t *mi, size_t world, int reason)
{
    const int last_errno = errno;
    const int64_t last_alloc = jl_options.malloc_log ? jl_gc_diff_total_bytes() : 0;
    jl_task_t *ct = jl_current_task;
    auto &stats = jl_wasm_tier_stats;
    const uintptr_t room = stack_room(ct);
    uint32_t entries = 0;
    if (Counter *c = find(key)) {
        if (c->failures)
            ++stats.retried;
        entries = c->entries;
    }
    ++stats.requests;
    ++stats.reasons[reason];
    Entry entry;
    CompileStats cs;
    Status status = Status::Unavailable;
    jl_value_t *error = nullptr;
    JL_GC_PUSH1(&error);
    const uint64_t start = jl_hrtime();
    guarded_compile(mi, world, &entry, &cs, &status, &error);
    const uint64_t ns = jl_hrtime() - start;
    spent_ns += ns;
    stats.request_ns += ns;
    stats.max_request_ns = std::max(stats.max_request_ns, ns);
    jl_code_instance_t *code = nullptr;
    if (entry.ci && jl_is_compiled_codeinst(entry.ci)) {
        code = entry.ci;
        status = Status::Ok;
    }
    else if (error) {
        // Raised once the compiler was released without code: an interrupt forced through
        // the deferral.
        status = Status::Busy;
    }
    ++stats.statuses[int(status) & 31];
    if (jl_wasm_tier_config.trace)
        trace(mi, reason, entries, status, ns, cs, error != nullptr);
    record(key, status, code, room, cs);
    if (error)
        caught(error);
    JL_GC_POP();
    if (jl_options.malloc_log)
        jl_gc_sync_total_bytes(last_alloc);
    errno = last_errno;
    return code;
}

// The system image is the first image loaded; a package's cache file is another.
bool in_system_image(jl_method_t *def) JL_NOTSAFEPOINT
{
    return jl_object_in_image((jl_value_t *)def) && jl_external_blob_index((jl_value_t *)def) == 0;
}

// The counter of `ci` on its first entry: null if it is not counted.
Counter *first_entry(jl_code_instance_t *ci, jl_task_t *ct)
{
    const auto &config = jl_wasm_tier_config;
    if (ci->owner != jl_nothing || jl_wasm_tier_stats.disabled)
        return nullptr;
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    jl_method_t *def = mi->def.method;
    if (!jl_is_method(def) || def->is_for_opaque_closure)
        return nullptr;
    jl_value_t *key = reinterpret_cast<jl_value_t *>(ci);
    Counter init = describe(key, def);
    bool tmpl = mi == jl_atomic_load_relaxed(&def->unspecialized);
    Policy policy = policy_of(init);
    // Under min, only a template or inferred code can stand for a body the interpreter cannot
    // run: the interpreter's own entries are made for interpretable bodies.
    if (policy == Policy::Off ||
        (policy == Policy::Required && !tmpl && jl_atomic_load_relaxed(&ci->inferred) == nullptr))
        return nullptr;
    // The interpreter takes the same source next, and keeps it uncompressed; if producing it
    // raises, the interpreter raises the same.
    jl_code_info_t *src = nullptr;
    jl_value_t *error = nullptr;
    JL_GC_PUSH2(&src, &error);
    guarded_source(mi, ct->world_age, &src, &error);
    if (error)
        caught(error);
    if (src == nullptr) {
        JL_GC_POP();
        return nullptr;
    }
    // Dispatch falls back to the interpreter for a body it cannot run when a request failed
    // or was not made: its calls make the request (required_entry).
    init.required = jl_code_requires_compiler(src, 0);
    if (tmpl || (policy == Policy::Required && !init.required)) {
        // Counted per signature a template would need the specialization of each call, and
        // compiling it would infer the widest signature.
        init.state = JL_WASM_TIER_UNCOUNTED;
    }
    else if (policy == Policy::Automatic && !init.required && !config.image_methods &&
             in_system_image(def)) {
        init.state = JL_WASM_TIER_UNCOUNTED;
        init.image = true;
    }
    else {
        init.statements = uint32_t(jl_array_nrows(src->code));
        // A loop in a method the image brought is compiled at the threshold like any other
        // body: the image's methods are many, and their inference costs the most.
        init.image = in_system_image(def);
        bool loops = config.eager_loops > 1 || (config.eager_loops == 1 && !init.image);
        if ((loops && has_backward_branch(src->code)) || jl_has_meta(src->code, jl_force_compile_sym))
            init.shape = Eager;
    }
    JL_GC_POP();
    Counter *c = find(key);
    return c ? c : insert(init);
}

// A request for a body the interpreter cannot run, inferred as `ci`, in `world`: made on its
// first call and after transient failures, under every setting but no. Returns the code
// that runs `ci`'s MethodInstance in `world`, or null.
jl_code_instance_t *required_request(jl_code_instance_t *ci, size_t world, jl_task_t *ct)
{
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    jl_value_t *key = reinterpret_cast<jl_value_t *>(ci);
    Counter *c = find(key);
    if (c == nullptr) {
        c = insert(describe(key, mi->def.method));
        if (c == nullptr)
            return nullptr;
    }
    if (policy_of(*c) == Policy::Off)
        return nullptr;
    if (c->state == JL_WASM_TIER_PROMOTED) {
        if (valid_in(c->compiled, world))
            return c->compiled;
        if (world < jl_atomic_load_relaxed(&c->compiled->min_world))
            return nullptr;
        ++jl_wasm_tier_stats.reset;
        c->state = JL_WASM_TIER_COUNTING;
        c->compiled = nullptr;
        c->entries = c->failures = c->retry_at = 0;
        c->room = 0;
    }
    if (c->state != JL_WASM_TIER_COUNTING)
        return nullptr;
    count(*c);
    if (c->entries < c->retry_at)
        return nullptr;
    if (c->room && stack_room(ct) <= c->room) {
        ++jl_wasm_tier_stats.deferred_stack;
        c->retry_at = saturating_add(c->entries, 1);
        return nullptr;
    }
    jl_code_instance_t *code = nullptr;
    JL_GC_PUSH2(&key, &code);
    code = request(key, mi, world, JL_WASM_TIER_REQUIRED);
    JL_GC_POP();
    return code && valid_in(code, world) ? code : nullptr;
}

// A call that dispatch sent to the interpreter for a body the interpreter cannot run:
// dispatch caches the inferred code, or the method's template, with the interpreter's entry
// when a required request failed or was not made, and later calls reach it, not the
// compiler. The request is made from here, for the inferred code of the call's
// specialization, in the caller's world.
jl_code_instance_t *required_entry(Counter &t, jl_value_t *f, jl_value_t **args, uint32_t nargs,
                                   jl_code_instance_t *ci, jl_task_t *ct)
{
    if (policy_of(t) == Policy::Off)
        return nullptr;
    size_t world = ct->world_age;
    if (t.state != JL_WASM_TIER_UNCOUNTED) {
        jl_code_instance_t *code = required_request(ci, world, ct);
        if (code)
            ++jl_wasm_tier_stats.promoted_calls;
        return code;
    }
    jl_method_t *def = jl_get_ci_mi(ci)->def.method;
    jl_method_instance_t *mi = nullptr;
    jl_value_t *error = nullptr;
    jl_code_instance_t *inferred = nullptr;
    JL_GC_PUSH3(&mi, &error, &inferred);
    guarded_specialization(def, f, args, nargs, &mi, &error);
    if (error)
        caught(error);
    jl_value_t *found = mi ? jl_rettype_inferred_native(mi, world, world) : jl_nothing;
    if (found != jl_nothing)
        inferred = reinterpret_cast<jl_code_instance_t *>(found);
    jl_code_instance_t *code = nullptr;
    if (inferred && jl_is_compiled_codeinst(inferred))
        code = inferred;
    else if (inferred)
        code = required_request(inferred, world, ct);
    JL_GC_POP();
    if (code)
        ++jl_wasm_tier_stats.promoted_calls;
    return code;
}

jl_code_instance_t *counted_entry(Counter *c, jl_method_instance_t *mi, jl_task_t *ct,
                                  jl_value_t **sample = nullptr)
{
    auto &stats = jl_wasm_tier_stats;
    const auto &config = jl_wasm_tier_config;
    jl_value_t *key = c->key;
    size_t world = ct->world_age;
    if (c->state == JL_WASM_TIER_PROMOTED) {
        // Reached in a world its code was not dispatched for, or by a caller that holds
        // this CodeInstance: the code runs where it is valid. Past its last world, the
        // compiled code was invalidated and this entry is counted as new code.
        jl_code_instance_t *code = c->compiled;
        if (valid_in(code, world)) {
            ++stats.promoted_calls;
            return code;
        }
        if (world < jl_atomic_load_relaxed(&code->min_world))
            return nullptr;
        ++stats.reset;
        c->state = JL_WASM_TIER_COUNTING;
        c->compiled = nullptr;
        c->entries = 0;
        c->visits = 0;
        c->failures = 0;
        c->retry_at = 0;
        c->room = 0;
        c->last_status = 0;
    }
    Policy policy = policy_of(*c);
    if (c->state != JL_WASM_TIER_COUNTING || stats.disabled ||
        (policy != Policy::Automatic && policy != Policy::Force))
        return nullptr;
    ++stats.entries;
    int reason;
    uint32_t due;
    if (policy == Policy::Force) {
        reason = JL_WASM_TIER_FORCE;
        due = 1;
    }
    else if (c->shape == Eager) {
        reason = JL_WASM_TIER_LOOP;
        due = 1;
    }
    else {
        reason = JL_WASM_TIER_THRESHOLD;
        uint32_t factor = c->shape == Boxed ? BoxedThresholdFactor : c->image ? ImageThresholdFactor : 1;
        due = saturating_add(0, uint64_t(threshold()) * factor);
        if (c->shape == Boxed && c->entries < due - 1) {
            // Back off the clock reads after each threshold of cheap samples.
            // An expensive sample restores observation on every entry.
            uint32_t visits = ++c->visits;
            if (visits > due) {
                uint64_t window = uint64_t(due) * due;
                if (visits % (visits > window ? window : due) != 0)
                    return nullptr;
            }
            *sample = key;
            return nullptr;
        }
    }
    count(*c);
    if (c->entries < std::max(due, c->retry_at))
        return nullptr;
    uintptr_t room = stack_room(ct);
    if ((policy == Policy::Automatic && room < config.min_stack) || (c->room && room <= c->room)) {
        ++stats.deferred_stack;
        c->retry_at = saturating_add(c->entries, threshold());
        return nullptr;
    }
    if (policy == Policy::Automatic) {
        if (c->statements > config.max_statements) {
            ++stats.refused_size;
            ++stats.never;
            c->state = JL_WASM_TIER_NEVER;
            return nullptr;
        }
        if (!within_budget()) {
            ++stats.refused_budget;
            return nullptr;
        }
    }
    JL_GC_PUSH1(&key);
    jl_code_instance_t *code = request(key, mi, world, reason);
    JL_GC_POP();
    if (code == nullptr || !valid_in(code, world))
        return nullptr;
    ++stats.promoted_calls;
    return code;
}

Counter *boxed_counter(jl_method_instance_t *mi, jl_task_t *ct)
{
    jl_value_t *key = reinterpret_cast<jl_value_t *>(mi);
    if (Counter *c = find(key))
        return c;
    jl_method_t *def = mi->def.method;
    Counter init = describe(key, def);
    Policy policy = policy_of(init);
    if (policy != Policy::Force && (policy != Policy::Automatic ||
        (!jl_wasm_tier_config.image_methods && in_system_image(def))))
        return nullptr;
    jl_code_info_t *src = nullptr;
    jl_value_t *error = nullptr;
    JL_GC_PUSH2(&src, &error);
    guarded_source(mi, ct->world_age, &src, &error);
    if (error)
        caught(error);
    if (src) {
        init.shape = Boxed;
        init.statements = uint32_t(jl_array_nrows(src->code));
    }
    JL_GC_POP();
    if (!src)
        return nullptr;
    Counter *c = find(key);
    return c ? c : insert(init);
}

} // namespace

extern "C" jl_value_t *jl_wasm_tier_boxed(jl_value_t *f, jl_value_t **args, uint32_t nargs,
                                          jl_code_instance_t *ci, int sparam)
{
    jl_task_t *ct = jl_current_task;
    if (jl_options.compile_enabled != JL_OPTIONS_COMPILE_ON || jl_generating_output() ||
        compiler_running(ct) || jl_wasm_tier_stats.disabled || ci->owner != jl_nothing)
        return nullptr;
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    jl_method_t *def = mi->def.method;
    if (!jl_is_method(def) || !def->source || def->source == jl_nothing || def->is_for_opaque_closure)
        return nullptr;
    auto *tmpl = jl_atomic_load_relaxed(&def->unspecialized);
    if (!tmpl)
        return nullptr;
    if (mi != tmpl) {
        // A normalized specialization can also lend its entry to a different signature.
        auto *origin = jl_atomic_load_relaxed(&tmpl->cache);
        auto *ptr = jl_atomic_load_relaxed(&ci->specptr.fptr);
        while (origin && jl_atomic_load_relaxed(&origin->specptr.fptr) != ptr)
            origin = jl_atomic_load_relaxed(&origin->next);
        if (!origin)
            return nullptr;
    }

    const int last_errno = errno;
    configure();
    jl_value_t *sample = nullptr;
    jl_value_t *error = nullptr;
    jl_code_instance_t *code = nullptr;
    JL_GC_PUSH5(&mi, &ci, &sample, &error, &code);
    if (mi == tmpl || !jl_is_dispatch_tupletype(mi->specTypes)) {
        mi = nullptr;
        guarded_lookup(def, f, args, nargs, &mi, &error);
        if (error)
            caught(error);
    }
    if (mi && mi != tmpl && jl_is_dispatch_tupletype(mi->specTypes)) {
        if (Counter *c = boxed_counter(mi, ct))
            code = counted_entry(c, mi, ct, &sample);
    }
    errno = last_errno;
    jl_value_t *result = nullptr;
    if (code && code != ci)
        result = jl_atomic_load_acquire(&code->invoke)(f, args, nargs, code);
    else if (sample) {
        // Count completed calls, excluding nested compiler time. Reacquire the
        // counter after the call because nested dispatch may rebuild the table.
        uint64_t start = jl_hrtime();
        uint64_t spent = spent_ns;
        if (sparam)
            result = jl_atomic_load_relaxed(&ci->specptr.fptr3)(f, args, nargs, jl_get_ci_mi(ci)->sparam_vals);
        else
            result = jl_atomic_load_relaxed(&ci->specptr.fptr1)(f, args, nargs);
        if (jl_hrtime() - start >= BoxedSampleNs + (spent_ns - spent)) {
            Counter *c = find(sample);
            if (c && c->state == JL_WASM_TIER_COUNTING) {
                c->visits = 0;
                count(*c);
            }
        }
    }
    JL_GC_POP();
    return result;
}

// An image producer infers at dispatch. A package's cache file is written without code, and
// its precompile process runs as the command without a compiler does: interpreted, nothing
// inferred at dispatch, nothing asked for.
extern "C" JL_DLLEXPORT int jl_wasm_tier_interprets_first(int option)
{
    return (!jl_generating_output() || jl_options.incremental) &&
           (option == JL_OPTIONS_COMPILE_ON || option == JL_OPTIONS_COMPILE_ALL);
}

extern "C" JL_DLLEXPORT jl_code_instance_t *jl_wasm_tier_entry(jl_value_t *f, jl_value_t **args, uint32_t nargs,
                                                               jl_code_instance_t *ci)
{
    int option = jl_options.compile_enabled;
    if (option == JL_OPTIONS_COMPILE_OFF || jl_generating_output())
        return nullptr;
    if (option == JL_OPTIONS_COMPILE_MIN && jl_atomic_load_relaxed(&ci->inferred) == nullptr) {
        // Only a template or inferred code can stand for a body the interpreter cannot run.
        jl_method_instance_t *mi = jl_get_ci_mi(ci);
        if (!jl_is_method(mi->def.method) || mi != jl_atomic_load_relaxed(&mi->def.method->unspecialized))
            return nullptr;
    }
    auto &stats = jl_wasm_tier_stats;
    jl_task_t *ct = jl_current_task;
    if (compiler_running(ct)) {
        ++stats.suppressed;
        return nullptr;
    }
    configure();
    jl_value_t *key = reinterpret_cast<jl_value_t *>(ci);
    Counter *c = find(key);
    if (c == nullptr) {
        JL_GC_PUSH1(&key);
        c = first_entry(ci, ct);
        JL_GC_POP();
        if (c == nullptr)
            return nullptr;
    }
    if (c->required) {
        JL_GC_PUSH1(&key);
        jl_code_instance_t *code = required_entry(*c, f, args, nargs, ci, ct);
        JL_GC_POP();
        return code;
    }
    if (c->state == JL_WASM_TIER_UNCOUNTED) {
        ++(c->image ? stats.image : stats.templates);
        return nullptr;
    }
    return counted_entry(c, jl_get_ci_mi(ci), ct);
}

extern "C" int jl_wasm_tier_compile_codeinst(jl_code_instance_t *ci, jl_method_instance_t *required)
{
    jl_task_t *ct = jl_current_task;
    if (jl_options.compile_enabled == JL_OPTIONS_COMPILE_OFF || compiler_running(ct) ||
        ci->owner != jl_nothing || jl_is_compiled_codeinst(ci) || !jl_is_method(jl_get_ci_mi(ci)->def.method))
        return 0;
    if (jl_generating_output()) {
        if (jl_options.incremental || jl_options.compile_enabled != JL_OPTIONS_COMPILE_MIN ||
            !required || required != jl_get_ci_mi(ci) || required->def.method->is_for_opaque_closure ||
            !valid_in(ci, ct->world_age))
            return 0;
    }
    configure();
    if (jl_wasm_tier_stats.disabled)
        return 0;
    // The world of the call that needs the code, where dispatch inferred `ci`; an explicit
    // request outside its range compiles it for the latest world it is valid in.
    size_t world = ct->world_age;
    if (!valid_in(ci, world))
        world = std::min<size_t>(jl_atomic_load_relaxed(&ci->max_world), jl_get_world_counter());
    JL_GC_PUSH1(&ci);
    required_request(ci, world, ct);
    JL_GC_POP();
    return jl_is_compiled_codeinst(ci);
}

extern "C" JL_DLLEXPORT jl_wasm_tier_counter_t jl_wasm_tier_counter(jl_value_t *code)
{
    jl_wasm_tier_counter_t r = {0, JL_WASM_TIER_ABSENT, 0, 0, nullptr};
    if (Counter *c = find(code)) {
        r.entries = c->entries;
        r.state = c->state;
        r.failures = c->failures;
        r.last_status = c->last_status;
        r.compiled = c->compiled;
    }
    return r;
}

#endif
