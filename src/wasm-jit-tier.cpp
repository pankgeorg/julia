#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

// When code is compiled at run time (wasm-jit-tier.h): the interpreter counts the entries of
// each CodeInstance it runs, and the policy decides when the run-time compiler is asked for
// code. Counters and failures belong to the CodeInstance that was counted: a redefined
// method, or a method whose compiled code was invalidated, is counted afresh by the new
// CodeInstance dispatch gives it.

#include "julia.h"
#include "julia_internal.h"
#include "julia_gcext.h"
#include "wasm-jit.h"
#include "wasm-jit-tier.h"

#include <cstdlib>
#include <cstring>
#include <string>

using namespace jl_wasm_jit;

extern "C" {
JL_DLLEXPORT jl_wasm_tier_config_t jl_wasm_tier_config = {
    30,         // threshold
    1,          // eager_loops
    2000,       // max_statements
    10000,      // budget_initial_ms
    50,         // budget_share
    3,          // retries
    32 * 1024,  // min_stack
    0,          // in_requests
    0,          // trace
};
JL_DLLEXPORT jl_wasm_tier_stats_t jl_wasm_tier_stats;
}

namespace {

enum class Policy : uint8_t { Off, Required, Automatic, Force };
enum Shape : uint8_t { Plain, Eager };

struct Counter {
    jl_value_t *key = nullptr;              // the CodeInstance counted
    jl_code_instance_t *compiled = nullptr; // the code a request gave it
    uint32_t entries = 0;
    uint32_t retry_at = 0;                  // entries before which no request is made again
    uintptr_t room = 0;                     // stack left above the limit when inference last failed for it
    uint32_t statements = 0;
    uint8_t state = JL_WASM_TIER_COUNTING;
    uint8_t failures = 0;
    uint8_t last_status = 0;
    uint8_t shape = Plain;
    int8_t module_option = -1;              // the module's own setting, when it is no or min
    bool forced = false;                    // JULIA_WASM_COMPILE_ALL names the method's module
    bool queued = false;
};

// Open addressing on the CodeInstance's address. Keys are never removed, and are kept alive
// by the collector (mark_counters), so an address is never reused for another key.
Counter *table = nullptr;
size_t capacity = 0;
size_t used = 0;

// What crossed the threshold during a request (in_requests), compiled once it is done.
jl_value_t **queue = nullptr;
size_t queue_len = 0, queue_cap = 0;
bool draining = false;

bool configured = false;
uint64_t first_decision_ns = 0;
uint64_t spent_ns = 0;

size_t slot_of(jl_value_t *key) JL_NOTSAFEPOINT
{
    uintptr_t h = reinterpret_cast<uintptr_t>(key) >> 4;
    h *= UINT64_C(0x9E3779B97F4A7C15) & UINTPTR_MAX;
    return h & (capacity - 1);
}

Counter *find(jl_value_t *key) JL_NOTSAFEPOINT
{
    if (capacity == 0)
        return nullptr;
    for (size_t i = slot_of(key);; i = (i + 1) & (capacity - 1)) {
        if (table[i].key == key)
            return &table[i];
        if (table[i].key == nullptr)
            return nullptr;
    }
}

void mark_counters(int) JL_NOTSAFEPOINT
{
    jl_ptls_t ptls = jl_current_task->ptls;
    for (size_t i = 0; i < capacity; ++i) {
        if (table[i].key) {
            jl_gc_mark_queue_obj(ptls, table[i].key);
            if (table[i].compiled)
                jl_gc_mark_queue_obj(ptls, reinterpret_cast<jl_value_t *>(table[i].compiled));
        }
    }
    for (size_t i = 0; i < queue_len; ++i)
        jl_gc_mark_queue_obj(ptls, queue[i]);
}

// A counter for `key`, initialized from `init`; null when the table cannot grow, and the
// code is then not counted.
Counter *insert(const Counter &init) JL_NOTSAFEPOINT
{
    if (2 * (used + 1) > capacity) {
        size_t grown = capacity ? 2 * capacity : 1024;
        auto *bigger = static_cast<Counter *>(calloc(grown, sizeof(Counter)));
        if (bigger == nullptr)
            return nullptr;
        Counter *old = table;
        size_t old_capacity = capacity;
        table = bigger;
        capacity = grown;
        for (size_t i = 0; i < old_capacity; ++i) {
            if (old[i].key) {
                size_t j = slot_of(old[i].key);
                while (table[j].key)
                    j = (j + 1) & (capacity - 1);
                table[j] = old[i];
            }
        }
        free(old);
    }
    size_t j = slot_of(init.key);
    while (table[j].key)
        j = (j + 1) & (capacity - 1);
    table[j] = init;
    ++used;
    ++jl_wasm_tier_stats.counters;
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
    c.in_requests = env_number("JULIA_WASM_TIER_IN_REQUESTS", c.in_requests);
    c.trace = env_number("JULIA_WASM_TIER_TRACE", c.trace);
    // For tests: "1", or the name of one module, whose methods are compiled on their first
    // call wherever the setting is yes.
    if (const char *v = getenv("JULIA_WASM_COMPILE_ALL"))
        compile_all = v;
    first_decision_ns = jl_hrtime();
    jl_gc_set_cb_root_scanner(mark_counters, 1);
}

Policy policy_of(const Counter &c) JL_NOTSAFEPOINT
{
    int option = jl_options.compile_enabled;
    if (c.module_option == JL_OPTIONS_COMPILE_OFF || c.module_option == JL_OPTIONS_COMPILE_MIN)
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
                         (now - first_decision_ns) / 100 * c.budget_share;
    return spent_ns < allowance;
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
    c.forced = compile_all == "1" || compile_all == jl_symbol_name(def->module->name);
    return c;
}

const char *reason_name(int reason) JL_NOTSAFEPOINT
{
    static const char *const names[] = {"threshold", "loop", "required", "force", "queued"};
    return names[reason];
}

void trace(jl_method_instance_t *mi, int reason, uint32_t entries, Status status, uint64_t ns,
           const CompileStats &s) JL_NOTSAFEPOINT
{
    jl_safe_printf("tier: request reason=%s entries=%u status=%s total_ms=%.3f inference_ms=%.3f ir_ms=%.3f"
                   " passes_ms=%.3f emission_ms=%.3f link_ms=%.3f engine_ms=%.3f instantiate_ms=%.3f"
                   " object=%zu module=%zu method=",
                   reason_name(reason), entries, status_message(status), ns / 1e6, s.inference_ns / 1e6,
                   s.ir_ns / 1e6, s.passes_ns / 1e6, s.emission_ns / 1e6, s.link.prepare_ns / 1e6,
                   s.link.host_compile_ns / 1e6, s.link.host_instantiate_ns / 1e6, s.link.object_bytes,
                   s.link.module_bytes);
    jl_static_show_func_sig(JL_STDERR, mi->specTypes);
    if (s.link.symbol[0])
        jl_safe_printf(" symbol=%s", s.link.symbol);
    jl_safe_printf("\n");
}

void drain_queue();

// Asks the compiler for `mi`'s code in `world` on behalf of the counter of `key`, and records
// the result there. Returns the CodeInstance that now runs `mi` in `world`, or null.
jl_code_instance_t *request(jl_value_t *key, jl_method_instance_t *mi, size_t world, int reason)
{
    jl_task_t *ct = jl_current_task;
    auto &stats = jl_wasm_tier_stats;
    const auto &config = jl_wasm_tier_config;
    const uintptr_t room = stack_room(ct);
    Counter *c = find(key);
    if (c->failures)
        ++stats.retried;
    ++stats.requests;
    ++stats.reasons[reason];
    Entry entry;
    CompileStats cs;
    volatile Status status = Status::Unavailable;
    jl_value_t *error = nullptr;
    JL_GC_PUSH1(&error);
    const uint64_t start = jl_hrtime();
    JL_TRY {
        status = jl_wasm_compile_method(mi, world, &entry, &cs);
    }
    JL_CATCH {
        // Raised once the compiler was released: an interrupt, or an error after publication.
        error = jl_current_exception(ct);
    }
    const bool thrown = error != nullptr;
    const uint64_t ns = jl_hrtime() - start;
    spent_ns += ns;
    stats.request_ns += ns;
    if (ns > stats.max_request_ns)
        stats.max_request_ns = ns;
    c = find(key);
    jl_code_instance_t *code = nullptr;
    if (entry.ci && jl_is_compiled_codeinst(entry.ci)) {
        code = entry.ci;
        status = Status::Ok;
    }
    else if (thrown) {
        status = Status::Busy;
    }
    ++stats.statuses[int(status) & 31];
    if (config.trace)
        trace(mi, reason, c->entries, status, ns, cs);
    c->last_status = uint8_t(status);
    c->queued = false;
    if (code) {
        ++stats.promotions;
        c->state = JL_WASM_TIER_PROMOTED;
        c->compiled = code;
    }
    else {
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
        case Status::Unavailable:
        case Status::TableFull:
        case Status::Protocol:
        case Status::Stack:
            stats.disabled = int32_t(status);
            break;
        default:
            break;
        }
        if (transient && c->failures < config.retries) {
            ++c->failures;
            uint32_t wait = (config.threshold ? config.threshold : 1) << c->failures;
            c->retry_at = c->entries + wait;
        }
        else {
            ++stats.never;
            c->state = JL_WASM_TIER_NEVER;
        }
    }
    if (thrown)
        jl_throw(error);
    JL_GC_POP();
    drain_queue();
    return code;
}

// Compiles what crossed the threshold during requests, one request after another, within
// the budget.
void drain_queue()
{
    if (draining || queue_len == 0)
        return;
    draining = true;
    jl_value_t *key = nullptr;
    jl_value_t *error = nullptr;
    JL_GC_PUSH2(&key, &error);
    while (queue_len > 0 && within_budget()) {
        key = queue[--queue_len];
        Counter *c = find(key);
        if (c == nullptr || c->state != JL_WASM_TIER_COUNTING || compiler_busy())
            continue;
        jl_method_instance_t *mi = jl_get_ci_mi(reinterpret_cast<jl_code_instance_t *>(key));
        JL_TRY {
            request(key, mi, jl_atomic_load_acquire(&jl_world_counter), JL_WASM_TIER_QUEUED);
        }
        JL_CATCH {
            error = jl_current_exception(jl_current_task);
        }
        if (error)
            break;
    }
    // What is left is counted again from where it stands.
    jl_wasm_tier_stats.refused_budget += queue_len;
    for (size_t i = 0; i < queue_len; ++i)
        if (Counter *c = find(queue[i]))
            c->queued = false;
    queue_len = 0;
    draining = false;
    if (error)
        jl_throw(error);
    JL_GC_POP();
}

void enqueue(Counter &c) JL_NOTSAFEPOINT
{
    if (c.queued)
        return;
    if (queue_len == queue_cap) {
        size_t cap = queue_cap ? 2 * queue_cap : 64;
        auto *grown = static_cast<jl_value_t **>(realloc(queue, cap * sizeof(jl_value_t *)));
        if (grown == nullptr)
            return;
        queue = grown;
        queue_cap = cap;
    }
    queue[queue_len++] = c.key;
    c.queued = true;
}

} // namespace

extern "C" JL_DLLEXPORT int jl_wasm_tier_interprets_first(int option)
{
    return option == JL_OPTIONS_COMPILE_ON || option == JL_OPTIONS_COMPILE_ALL;
}

extern "C" JL_DLLEXPORT jl_code_instance_t *jl_wasm_tier_entry(jl_value_t *f, jl_value_t **args, uint32_t nargs,
                                                               jl_code_instance_t *ci)
{
    (void)f;
    (void)args;
    (void)nargs;
    int option = jl_options.compile_enabled;
    if (option == JL_OPTIONS_COMPILE_OFF || option == JL_OPTIONS_COMPILE_MIN)
        return nullptr;
    auto &stats = jl_wasm_tier_stats;
    const auto &config = jl_wasm_tier_config;
    jl_task_t *ct = jl_current_task;
    bool during_request = compiler_running(ct);
    if (during_request && !config.in_requests) {
        ++stats.suppressed;
        return nullptr;
    }
    configure();
    jl_value_t *key = reinterpret_cast<jl_value_t *>(ci);
    Counter *c = find(key);
    if (c == nullptr) {
        if (ci->owner != jl_nothing)
            return nullptr;
        jl_method_instance_t *mi = jl_get_ci_mi(ci);
        jl_method_t *def = mi->def.method;
        if (!jl_is_method(def) || def->is_for_opaque_closure)
            return nullptr;
        if (mi == jl_atomic_load_relaxed(&def->unspecialized)) {
            // Counted per signature this would need the specialization of each call;
            // compiling the template would infer the widest signature.
            ++stats.templates;
            return nullptr;
        }
        Counter init = describe(key, def);
        // The interpreter takes the same source next, and keeps it uncompressed.
        jl_code_info_t *src = jl_code_for_interpreter(mi, ct->world_age);
        init.statements = uint32_t(jl_array_nrows(src->code));
        // A loop in a method the image brought is compiled at the threshold like any other
        // body: the image's methods are many, and their inference costs the most.
        bool loops = config.eager_loops > 1 || (config.eager_loops == 1 && !jl_object_in_image((jl_value_t *)def));
        if ((loops && has_backward_branch(src->code)) || jl_has_meta(src->code, jl_force_compile_sym))
            init.shape = Eager;
        c = find(key);
        if (c == nullptr)
            c = insert(init);
        if (c == nullptr)
            return nullptr;
    }
    Policy policy = policy_of(*c);
    if (policy == Policy::Off || policy == Policy::Required)
        return nullptr;
    if (during_request) {
        ++stats.suppressed;
        if (c->state == JL_WASM_TIER_COUNTING && ++c->entries >= config.threshold && c->entries >= c->retry_at)
            enqueue(*c);
        return nullptr;
    }
    ++stats.entries;
    ++c->entries;
    size_t world = ct->world_age;
    if (c->state == JL_WASM_TIER_PROMOTED) {
        // Reached in a world its code was not dispatched for, or by a caller that holds
        // this CodeInstance: the code runs where it is valid. Past its last world, the
        // compiled code was invalidated and this entry is counted as new code.
        jl_code_instance_t *code = c->compiled;
        if (jl_atomic_load_relaxed(&code->min_world) <= world && world <= jl_atomic_load_relaxed(&code->max_world)) {
            ++stats.promoted_calls;
            return code;
        }
        if (world < jl_atomic_load_relaxed(&code->min_world))
            return nullptr;
        ++stats.reset;
        c->state = JL_WASM_TIER_COUNTING;
        c->compiled = nullptr;
        c->entries = 1;
        c->failures = 0;
        c->retry_at = 0;
        c->room = 0;
        c->last_status = 0;
    }
    switch (c->state) {
    case JL_WASM_TIER_COUNTING:
        break;
    default:
        return nullptr;
    }
    if (stats.disabled)
        return nullptr;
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
        due = config.threshold ? config.threshold : 1;
    }
    if (c->retry_at > due)
        due = c->retry_at;
    if (c->entries < due)
        return nullptr;
    if (policy == Policy::Automatic) {
        if (c->statements > config.max_statements) {
            ++stats.refused_size;
            ++stats.never;
            c->state = JL_WASM_TIER_NEVER;
            return nullptr;
        }
        uintptr_t room = stack_room(ct);
        if (room < config.min_stack || (c->room && room <= c->room)) {
            ++stats.deferred_stack;
            c->retry_at = c->entries + (config.threshold ? config.threshold : 1);
            return nullptr;
        }
        if (!within_budget()) {
            ++stats.refused_budget;
            return nullptr;
        }
    }
    JL_GC_PUSH1(&key);
    jl_code_instance_t *code = request(key, jl_get_ci_mi(ci), world, reason);
    JL_GC_POP();
    if (code) {
        ++stats.promoted_calls;
        if (jl_atomic_load_relaxed(&code->min_world) > world || world > jl_atomic_load_relaxed(&code->max_world))
            return nullptr;
    }
    return code;
}

extern "C" int jl_wasm_tier_compile_codeinst(jl_code_instance_t *ci)
{
    jl_task_t *ct = jl_current_task;
    if (compiler_running(ct) || ci->owner != jl_nothing || jl_is_compiled_codeinst(ci))
        return 0;
    jl_method_instance_t *mi = jl_get_ci_mi(ci);
    jl_method_t *def = mi->def.method;
    if (!jl_is_method(def))
        return 0;
    configure();
    jl_value_t *key = reinterpret_cast<jl_value_t *>(ci);
    Counter *c = find(key);
    if (c == nullptr) {
        Counter init = describe(key, def);
        c = insert(init);
        if (c == nullptr)
            return 0;
    }
    if (policy_of(*c) == Policy::Off || c->state != JL_WASM_TIER_COUNTING || jl_wasm_tier_stats.disabled)
        return 0;
    ++c->entries;
    if (c->entries < c->retry_at)
        return 0;
    size_t world = jl_atomic_load_relaxed(&ci->max_world);
    size_t current = jl_get_world_counter();
    if (world > current)
        world = current;
    JL_GC_PUSH2(&ci, &key);
    request(key, mi, world, JL_WASM_TIER_REQUIRED);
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
