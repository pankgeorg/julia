#ifdef __wasi__
// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "wasm-pkgimage-reader.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum {
    WIDTH = 8 * sizeof(uintptr_t), WORD = WIDTH == 64 ? 0x7e : 0x7f,
    LEB_BYTES = (WIDTH + 6) / 7, MB = 1024 * 1024,
    WASM = 1, IMPORTS, DATA, FIXUPS, ROOTS, ENTRIES, STEPS,
    DIRECTORY_END = 128 + 16 * STEPS
};
enum { FUNCTION, TABLE, MEMORY, STACK, LONGJMP };
enum { FIXED = 1, SLEB, ULEB, PCREL };
enum { ELEMENT_BASE = 1, CHUNK_SLOT, IMPORT_SLOT, DATA_ADDRESS, ROOT_CELL, STATIC_DATA };

#define REQUIRE(test, reason) do { if (!(test)) return JL_PI_##reason; } while (0)
#define CHECK(call) do { jl_pi_reason_t failure = (call); if (failure) return failure; } while (0)

static uint16_t u16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

typedef struct {
    const uint8_t *p;
    uint32_t n, size;
} section_t;

typedef struct {
    uint32_t start, end;
    uint8_t type;
} range_t;

typedef struct {
    section_t sections[STEPS + 1];
    uint32_t element, nranges, data_size;
    range_t *ranges;
    char (*types)[66];
    uint32_t *defs;
    uint8_t *used;
} reader_t;

static int aligned(uint32_t n)
{
    return n && n <= 65536 && !(n & (n - 1));
}

static jl_pi_reason_t directory(reader_t *r, jl_pi_chunk_t *c, const uint8_t *p, size_t length,
                                const jl_pi_pair_t *pair, uint32_t ordinal, uintptr_t first)
{
    REQUIRE(length <= 4 * MB, LIMIT);
    REQUIRE(length >= DIRECTORY_END, LENGTH);
    REQUIRE(!memcmp(p, "JLPICHNK", 8), MAGIC);
    REQUIRE(u16(p + 8) == 1, VERSION);
    REQUIRE(u16(p + 10) == 128 && u16(p + 14) == STEPS && u32(p + 16) == length, LENGTH);
    REQUIRE(p[12] == WIDTH && p[13] == WIDTH, WIDTH);
    REQUIRE(u32(p + 20) == ordinal, ORDER);
    c->slots = u32(p + 24);
    REQUIRE(c->slots && c->slots <= JL_WASM_SLOT_LIMIT, LIMIT);
    REQUIRE(first && first <= UINTPTR_MAX - c->slots, OVERFLOW);
    c->first = first;
    REQUIRE(!u32(p + 28), FLAGS);
    REQUIRE(!memcmp(p + 32, pair->runtime, 32), RUNTIME);
    REQUIRE(!memcmp(p + 64, pair->request, 32), REQUEST);
    REQUIRE(!memcmp(p + 96, pair->ji, 32), JI);
    static const uint32_t caps[] = {0, 1, 4096, 1, 65536, 4096, 4096, 1};
    static const uint32_t sizes[] = {0, 0, 12, 0, 24, 8, 48, 8};
    uint32_t offset = DIRECTORY_END;
    for (unsigned i = 1; i <= STEPS; i++) {
        const uint8_t *d = p + 128 + 16 * (i - 1);
        uint32_t size = u32(d + 8), n = u32(d + 12);
        REQUIRE(u16(d) == i, ORDER);
        REQUIRE(!u16(d + 2), FLAGS);
        REQUIRE(u32(d + 4) == offset && size <= length - offset, LENGTH);
        REQUIRE(n <= caps[i], LIMIT);
        REQUIRE(!sizes[i] || size == sizes[i] * n, LENGTH);
        r->sections[i] = (section_t){p + offset, n, size};
        offset += size;
    }
    REQUIRE(offset == length, LENGTH);
    section_t *s = r->sections;
    REQUIRE(s[WASM].n == 1 && s[STEPS].n == 1 && s[ENTRIES].n, LENGTH);
    REQUIRE(s[WASM].size <= MB, LIMIT);
    c->bytes = s[WASM].size;
    c->nbindings = s[IMPORTS].n;
    c->nentries = s[ENTRIES].n;
    REQUIRE(c->nbindings >= 2 && c->nentries * 2 <= c->slots, RANGE);
    REQUIRE(c->nbindings <= JL_WASM_INSTALL_BINDINGS_MAX, LIMIT);
    c->step = u32(s[STEPS].p);
    c->step_out = u32(s[STEPS].p + 4);
    REQUIRE(c->step <= MB && c->step_out <= MB, LIMIT);
    REQUIRE(s[DATA].size >= 8, LENGTH);
    uint32_t align = u32(s[DATA].p), size = u32(s[DATA].p + 4);
    REQUIRE(size == s[DATA].size - 8 && s[DATA].n == !!size, LENGTH);
    REQUIRE(size <= MB && aligned(align) && (size || align == 1), LIMIT);
    r->data_size = size;
    if (size) {
        void *data;
        REQUIRE(!posix_memalign(&data, align < sizeof(void*) ? sizeof(void*) : align, size), OUT_OF_MEMORY);
        c->data = (uint8_t*)data;
        memcpy(c->data, s[DATA].p + 8, size);
    }
    c->module = (uint8_t*)malloc(c->bytes);
    c->wire = (uint8_t*)calloc(1, JL_WASM_INSTALL_WIRE_BYTES(c->nbindings));
    c->entries = (jl_pi_entry_t*)calloc(c->nentries, sizeof(*c->entries));
    REQUIRE(c->module && c->wire && c->entries, OUT_OF_MEMORY);
    c->bindings = (jl_wasm_binding_t*)(c->wire + JL_WASM_INSTALL_HEADER);
    memcpy(c->module, s[WASM].p, c->bytes);
    return JL_PI_OK;
}

typedef struct {
    const uint8_t *p, *end;
    int failed;
} cursor_t;

static unsigned byte(cursor_t *w)
{
    if (w->p == w->end) {
        w->failed = 1;
        return 0;
    }
    return *w->p++;
}

static uint32_t leb(cursor_t *w)
{
    uint32_t n = 0;
    for (unsigned shift = 0; shift < 32; shift += 7) {
        unsigned b = byte(w);
        if (shift == 28 && b >= 16) {
            w->failed = 1;
            return 0;
        }
        n |= (b & 127) << shift;
        if (b < 128)
            return n;
    }
    return 0;
}

static int take(cursor_t *w, cursor_t *body)
{
    uint32_t n = leb(w);
    if (w->failed || n > (size_t)(w->end - w->p))
        return 0;
    *body = (cursor_t){w->p, w->p + n, 0};
    w->p += n;
    return 1;
}

static int done(cursor_t *w)
{
    return !w->failed && w->p == w->end;
}

static int name(cursor_t *w, const char *str)
{
    cursor_t s;
    return take(w, &s) && (size_t)(s.end - s.p) == strlen(str) && !memcmp(s.p, str, strlen(str));
}

static int valtype(unsigned v)
{
    return (v >= 0x7b && v <= 0x7f) || v == 0x70 || v == 0x6f;
}

// Only integer signatures can name a v1 runtime helper or published entry.
static char scalar(unsigned v)
{
    return v == 0x7f ? 'i' : v == 0x7e ? 'j' : '?';
}

static jl_pi_reason_t imports(reader_t *r, jl_pi_chunk_t *c, const jl_pi_map_t *map,
                              cursor_t *w, uint32_t types, uint32_t *functions)
{
    REQUIRE(leb(w) == c->nbindings, WASM);
    unsigned seen = 0;
    const unsigned limits = WIDTH == 64 ? 4 : 0;
    for (uint32_t i = 0; i < c->nbindings; i++) {
        const uint8_t *p = r->sections[IMPORTS].p + 12 * i;
        uint32_t kind = u32(p), sym = u32(p + 4), type = u32(p + 8);
        char index[12];
        snprintf(index, sizeof(index), "%u", i);
        REQUIRE(kind <= LONGJMP && name(w, "jit") && name(w, index) && byte(w) == kind, WASM);
        c->bindings[i].kind = kind;
        if (kind == FUNCTION) {
            REQUIRE(type < types && leb(w) == type, SIGNATURE);
            REQUIRE(sym < map->count && map->symbols[sym].signature, UNRESOLVED);
            const jl_pi_binding_t *b = map->symbols + sym;
            REQUIRE(!strchr(r->types[type], '?') && !strcmp(b->signature, r->types[type]), SIGNATURE);
            REQUIRE(b->address && b->address < c->first, UNRESOLVED);
            c->bindings[i].slot = b->address;
            (*functions)++;
            continue;
        }
        REQUIRE(!(seen & (1u << kind)), DUPLICATE);
        seen |= 1u << kind;
        REQUIRE(sym == UINT32_MAX && (kind == LONGJMP || type == UINT32_MAX), RANGE);
        if (kind == TABLE || kind == MEMORY) {
            REQUIRE(kind != TABLE || byte(w) == 0x70, WASM);
            REQUIRE(byte(w) == limits && !leb(w), WIDTH);
        }
        else if (kind == STACK) {
            REQUIRE(byte(w) == WORD && byte(w) == 1, WASM);
        }
        else {
            REQUIRE(map->sjlj && !byte(w) && type < types && leb(w) == type &&
                    !strcmp(r->types[type], WIDTH == 64 ? "vj" : "vi"), SIGNATURE);
        }
    }
    REQUIRE(done(w) && (seen & (1u << TABLE)) && (seen & (1u << MEMORY)), WASM);
    return JL_PI_OK;
}

static jl_pi_reason_t wasm(reader_t *r, jl_pi_chunk_t *c, const jl_pi_map_t *map)
{
    cursor_t module = {c->module, c->module + c->bytes, 0}, w;
    REQUIRE(c->bytes >= 8 && !memcmp(c->module, "\0asm\1\0\0\0", 8), WASM);
    module.p += 8;
    REQUIRE(byte(&module) == 1 && take(&module, &w), WASM);
    uint32_t types = leb(&w);
    REQUIRE(types && types <= 8192 && types <= (size_t)(w.end - w.p) / 3, WASM);
    r->types = (char (*)[66])calloc(types, sizeof(*r->types));
    REQUIRE(r->types, OUT_OF_MEMORY);
    for (uint32_t i = 0; i < types; i++) {
        REQUIRE(byte(&w) == 0x60, WASM);
        uint32_t params = leb(&w);
        REQUIRE(params <= 64, LIMIT);
        char *sig = r->types[i];
        for (uint32_t j = 0; j < params; j++) {
            unsigned v = byte(&w);
            REQUIRE(valtype(v), TYPE);
            sig[j + 1] = scalar(v);
        }
        uint32_t results = leb(&w);
        REQUIRE(results <= 8, LIMIT);
        sig[0] = 'v';
        for (uint32_t j = 0; j < results; j++) {
            unsigned v = byte(&w);
            REQUIRE(valtype(v), TYPE);
            sig[0] = results == 1 ? scalar(v) : '?';
        }
    }
    REQUIRE(done(&w) && byte(&module) == 2 && take(&module, &w), WASM);
    uint32_t functions = 0;
    CHECK(imports(r, c, map, &w, types, &functions));
    REQUIRE(byte(&module) == 3 && take(&module, &w) && leb(&w) == c->slots, WASM);
    REQUIRE(c->slots <= (size_t)(w.end - w.p), WASM);
    r->defs = (uint32_t*)calloc(c->slots, sizeof(*r->defs));
    REQUIRE(r->defs, OUT_OF_MEMORY);
    for (uint32_t i = 0; i < c->slots; i++) {
        r->defs[i] = leb(&w);
        REQUIRE(r->defs[i] < types, SIGNATURE);
    }
    REQUIRE(done(&w), WASM);
    unsigned id = byte(&module);
    uint32_t globals = 0;
    if (id == 6) {
        REQUIRE(take(&module, &w), WASM);
        globals = leb(&w);
        REQUIRE(globals <= 8192 && globals <= (size_t)(w.end - w.p) / 5, WASM);
    }
    r->ranges = (range_t*)calloc(globals + c->slots, sizeof(*r->ranges));
    REQUIRE(r->ranges, OUT_OF_MEMORY);
    if (id == 6) {
        for (uint32_t i = 0; i < globals; i++) {
            unsigned v = byte(&w);
            REQUIRE(v >= 0x7c && v <= 0x7f && byte(&w) <= 1 && byte(&w) == 0x41 + (0x7f - v), WASM);
            range_t *g = r->ranges + r->nranges++;
            g->type = v;
            g->start = w.p - c->module;
            if (v >= 0x7e) {
                unsigned n = v == 0x7e ? 10 : 5;
                unsigned b;
                do {
                    b = byte(&w);
                    REQUIRE(--n || b <= (v == 0x7e ? 0 : 7) || (b >= (v == 0x7e ? 127 : 120) && b < 128), WASM);
                } while (b >= 128);
            }
            else {
                unsigned n = v == 0x7d ? 4 : 8;
                REQUIRE(w.end - w.p >= n, WASM);
                w.p += n;
            }
            g->end = w.p - c->module;
            REQUIRE(byte(&w) == 0x0b, WASM);
        }
        REQUIRE(done(&w), WASM);
        id = byte(&module);
    }
    REQUIRE(id == 9 && take(&module, &w) && leb(&w) == 1 && !leb(&w) &&
            byte(&w) == (WIDTH == 64 ? 0x42 : 0x41), WASM);
    r->element = w.p - c->module;
    for (unsigned i = 0; i < LEB_BYTES; i++)
        REQUIRE(byte(&w) == (i + 1 == LEB_BYTES ? 0 : 128), FIXUP);
    REQUIRE(byte(&w) == 0x0b && leb(&w) == c->slots, WASM);
    for (uint32_t i = 0; i < c->slots; i++)
        REQUIRE(leb(&w) == functions + i, WASM);
    REQUIRE(done(&w) && byte(&module) == 10 && take(&module, &w) && done(&module) &&
            leb(&w) == c->slots, WASM);
    for (uint32_t i = 0; i < c->slots; i++) {
        cursor_t body;
        REQUIRE(take(&w, &body), WASM);
        uint32_t groups = leb(&body);
        REQUIRE(groups <= 8192 && groups <= (size_t)(body.end - body.p) / 2, WASM);
        for (uint32_t j = 0; j < groups; j++) {
            leb(&body);
            REQUIRE(valtype(byte(&body)), WASM);
        }
        REQUIRE(!body.failed && body.p < body.end && body.end[-1] == 0x0b, WASM);
        r->ranges[r->nranges++] = (range_t){(uint32_t)(body.p - c->module), (uint32_t)(body.end - c->module - 1), 0};
    }
    REQUIRE(done(&w), WASM);
    return JL_PI_OK;
}

static jl_pi_reason_t entries(reader_t *r, jl_pi_chunk_t *c, const jl_pi_map_t *map)
{
    section_t roots = r->sections[ROOTS];
    c->nroots = roots.n;
    r->used = (uint8_t*)calloc(roots.n > c->slots ? roots.n : c->slots, 1);
    c->roots = (jl_pi_root_t*)calloc(roots.n + 1, sizeof(*c->roots));
    REQUIRE(r->used && c->roots, OUT_OF_MEMORY);
    uint32_t previous = 0, root = 0;
    for (uint32_t i = 0; i < c->nentries; i++) {
        const uint8_t *p = r->sections[ENTRIES].p + 48 * i;
        jl_pi_entry_t *entry = c->entries + i;
        entry->ordinal = u32(p);
        REQUIRE(previous < entry->ordinal && entry->ordinal <= 65536, ORDER);
        previous = entry->ordinal;
        REQUIRE(p[4] == 2 && p[5] == 5, SIGNATURE);
        REQUIRE(!u16(p + 6), FLAGS);
        uint32_t spec = u32(p + 8), invoke = u32(p + 12);
        REQUIRE(spec < c->slots && invoke < c->slots, RANGE);
        REQUIRE(spec != invoke && !r->used[spec] && !r->used[invoke], DUPLICATE);
        r->used[spec] = r->used[invoke] = 1;
        REQUIRE(map->entry_abi(r->types[r->defs[spec]], r->types[r->defs[invoke]]), SIGNATURE);
        entry->spec = c->first + spec;
        entry->invoke = c->first + invoke;
        memcpy(entry->witness, p + 16, 32);
        if (root < roots.n && u32(roots.p + root * 8) == 1 &&
            u32(roots.p + root * 8 + 4) == entry->ordinal) {
            c->roots[root++] = (jl_pi_root_t){1, i, NULL};
        }
    }
    if (root < roots.n) {
        REQUIRE(c->nentries == 1 && root == 1, ROOT);
        uint32_t kind = 1, index = 0;
        for (; root < roots.n; root++) {
            const uint8_t *p = roots.p + root * 8;
            jl_pi_root_t *cell = c->roots + root;
            cell->kind = u32(p);
            cell->index = u32(p + 4);
            REQUIRE(cell->kind >= 2 && cell->kind <= 4 && cell->index && cell->index <= 65536, ROOT);
            REQUIRE(cell->kind > kind || (cell->kind == kind && cell->index > index), ORDER);
            kind = cell->kind;
            index = cell->index;
        }
    }
    memset(r->used, 0, roots.n);
    return JL_PI_OK;
}

static void write_leb(uint8_t *dst, uintptr_t value, int sign)
{
    for (unsigned i = 0; i < LEB_BYTES; i++) {
        dst[i] = (value & 127) | (i + 1 < LEB_BYTES ? 128 : 0);
        value = sign ? (uintptr_t)((intptr_t)value >> 7) : value >> 7;
    }
}

static jl_pi_reason_t fixups(reader_t *r, jl_pi_chunk_t *c, const jl_pi_map_t *map, int patch)
{
    section_t fixes = r->sections[FIXUPS];
    unsigned last_area = 0, end = 0, element = 0, range = 0;
    for (uint32_t i = 0; i < fixes.n; i++) {
        const uint8_t *p = fixes.p + 24 * i;
        unsigned area = u16(p), encoding = p[2];
        uint32_t offset = u32(p + 4), target = u32(p + 8), index = u32(p + 12);
        int64_t addend;
        memcpy(&addend, p + 16, 8);
        REQUIRE(p[3] == WIDTH, WIDTH);
        REQUIRE(addend >= INTPTR_MIN && addend <= INTPTR_MAX, OVERFLOW);
        REQUIRE((area == WASM && (encoding == SLEB || encoding == ULEB)) ||
                (area == DATA && (encoding == FIXED || encoding == PCREL)), FIXUP);
        REQUIRE(area > last_area || (area == last_area && offset >= end), OVERLAP);
        uint32_t size = area == WASM ? c->bytes : r->data_size;
        unsigned n = area == WASM ? LEB_BYTES : sizeof(uintptr_t);
        REQUIRE(offset <= size && n <= size - offset, FIXUP);
        end = offset + n;
        last_area = area;
        uint8_t *dst = (area == WASM ? c->module : c->data) + offset;
        for (unsigned j = 0; j < n; j++)
            REQUIRE(dst[j] == (area == WASM && j + 1 < n ? 128 : 0), FIXUP);
        if (target == ELEMENT_BASE) {
            REQUIRE(!element && area == WASM && encoding == SLEB && offset == r->element && !index, FIXUP);
            element = 1;
        }
        else if (area == WASM) {
            while (range < r->nranges && r->ranges[range].end <= offset)
                range++;
            REQUIRE(range < r->nranges, FIXUP);
            range_t *span = r->ranges + range;
            REQUIRE(offset >= span->start && end <= span->end, FIXUP);
            REQUIRE(!span->type || (span->start == offset && end == span->end &&
                    span->type == WORD && encoding == SLEB), FIXUP);
        }
        REQUIRE(target > IMPORT_SLOT || encoding != PCREL, FIXUP);
        REQUIRE(target == DATA_ADDRESS || target == STATIC_DATA || !addend, FIXUP);
        uintptr_t value;
        switch (target) {
        case ELEMENT_BASE:
        case CHUNK_SLOT:
            REQUIRE(index < c->slots, RANGE);
            value = c->first + index;
            break;
        case IMPORT_SLOT:
            REQUIRE(index < c->nbindings && c->bindings[index].kind == FUNCTION, FIXUP);
            value = c->bindings[index].slot;
            break;
        case ROOT_CELL:
            REQUIRE(index < r->sections[ROOTS].n, ROOT);
            value = c->roots[index].kind == 1 ? (uintptr_t)&c->entries[c->roots[index].index].ci :
                                               (uintptr_t)&c->roots[index].value;
            r->used[index] = 1;
            break;
        case DATA_ADDRESS:
            REQUIRE(c->data && index <= r->data_size, RANGE);
            REQUIRE(addend >= -(int64_t)index && addend <= (int64_t)r->data_size - index, OVERFLOW);
            value = (uintptr_t)c->data;
            REQUIRE((uintptr_t)(index + addend) <= UINTPTR_MAX - value, OVERFLOW);
            value += index + addend;
            break;
        case STATIC_DATA: {
            REQUIRE(index < map->count, UNRESOLVED);
            const jl_pi_binding_t *b = map->symbols + index;
            REQUIRE(!b->signature && b->address && b->size && aligned(b->align) &&
                    !(b->address % b->align), UNRESOLVED);
            REQUIRE(b->size - 1 <= UINTPTR_MAX - b->address && addend >= 0 &&
                    addend <= b->size && (uintptr_t)addend <= UINTPTR_MAX - b->address, OVERFLOW);
            value = b->address + addend;
            break;
        }
        default:
            return JL_PI_FIXUP;
        }
        if (encoding == PCREL) {
            uintptr_t here = (uintptr_t)dst;
            REQUIRE(value >= here ? value - here <= INTPTR_MAX :
                    here - value <= (uintptr_t)INTPTR_MAX + 1, OVERFLOW);
            value -= here;
        }
        if (!patch)
            continue;
        if (area == WASM)
            write_leb(dst, value, encoding == SLEB);
        else
            memcpy(dst, &value, sizeof(value));
    }
    REQUIRE(element, FIXUP);
    for (uint32_t i = 0; i < r->sections[ROOTS].n; i++)
        REQUIRE(r->used[i], ROOT);
    return JL_PI_OK;
}

jl_pi_reason_t jl_pi_prepare(jl_pi_chunk_t *c, const uint8_t *bytes, size_t length,
                             const jl_pi_pair_t *pair, uint32_t ordinal, const jl_pi_map_t *map,
                             uintptr_t first)
{
    reader_t r = {0};
    jl_pi_reason_t status = directory(&r, c, bytes, length, pair, ordinal, first);
    if (!status)
        status = wasm(&r, c, map);
    if (!status)
        status = entries(&r, c, map);
    if (!status)
        status = fixups(&r, c, map, 0);
    if (!status)
        status = fixups(&r, c, map, 1);
    free(r.types);
    free(r.defs);
    free(r.ranges);
    free(r.used);
    return status;
}

jl_pi_reason_t jl_pi_status(jl_wasm_install_status_t status)
{
    switch (status) {
    case JL_WASM_INSTALL_OK: return JL_PI_OK;
    case JL_WASM_INSTALL_TABLE_FULL: return JL_PI_TABLE_FULL;
    case JL_WASM_INSTALL_UNAVAILABLE: return JL_PI_UNAVAILABLE;
    case JL_WASM_INSTALL_COMPILE: return JL_PI_COMPILE;
    case JL_WASM_INSTALL_INSTANTIATE: return JL_PI_INSTANTIATE;
    case JL_WASM_INSTALL_OOM: return JL_PI_OUT_OF_MEMORY;
    default: return JL_PI_PROTOCOL;
    }
}

jl_pi_reason_t jl_pi_stage(jl_pi_chunk_t *c)
{
    CHECK(jl_pi_status(jl_wasm_reserve(&c->reservation, c->first, c->slots)));
    jl_wasm_install_reply_t reply;
    return jl_pi_status(jl_wasm_install_code(&c->reservation, c->module, c->bytes,
                                             c->wire, c->nbindings, &reply));
}

void jl_pi_release(jl_pi_chunk_t *c, int committed)
{
    if (!committed) {
        jl_wasm_retire(&c->reservation);
        free(c->entries);
        free(c->roots);
        free(c->data);
    }
    free(c->module);
    free(c->wire);
    c->module = NULL;
    c->wire = NULL;
    c->bindings = NULL;
}
#endif
