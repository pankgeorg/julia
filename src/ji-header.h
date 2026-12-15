// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifndef JL_JI_HEADER_H
#define JL_JI_HEADER_H

// "magic" string and version header of .ji file
static const int JI_FORMAT_VERSION = 19;
static const char JI_MAGIC[] = "\373jli\r\n\032\n"; // based on PNG signature
static const uint16_t BOM = 0xFEFF; // byte-order marker

typedef struct {
    uint64_t offset, size;
} jl_image_section_t;

#define JI_COMPAT_SIZE 128

// NOTE: This struct must be kept in sync with JIHeader in base/loading.jl
typedef struct _jl_ji_header_t {
    char magic[8];
    uint16_t format_version;
    uint16_t bom;
    uint8_t pointer_size;
    uint8_t reserved;
    uint16_t header_size;
    uint32_t flags;
    uint32_t checksum;
    char compat[JI_COMPAT_SIZE];
    uint64_t preferred_base;
    uint64_t payload_start;
    uint64_t payload_size;
    uint64_t heap_size;
    uint64_t pointer_free_offset;
    uint64_t gvar_objects;
    uint64_t world, typeinf_world, gensym_counter;
    jl_image_section_t imports, auxdata, strtab, binds, slides, specials, gvars, fixup_types, fixup_objs, fptrs;
} jl_ji_header_t;

// This .ji is for an incremental image and not a system image.
static const uint32_t JI_FLAG_INCREMENTAL = 1 << 0;
// This .ji must be loaded from the associated native image (.so/.dylib/.dll).
static const uint32_t JI_FLAG_SPLIT = 1 << 1;

#endif
