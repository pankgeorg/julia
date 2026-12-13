// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "wasm-jit-template.h"

using namespace jl_wasm_jit;

extern "C" int jl_static_symbol_find(void *, const char *, jl_static_symbol_info_t *)
{
    abort();
}

static const unsigned char object[] = {
#embed "control.o"
};

int main()
{
    Template r;
    r.roots.push_back({1, 1, "cell"});
    auto status = make_template({reinterpret_cast<const char *>(object), sizeof(object)}, {"entry"}, r);
    if (status != Status::Ok || r.slots != 2 || r.entries.size() != 1 || r.entries[0].signature != "ii" ||
        r.alignment < sizeof(void*) || r.data.empty())
        abort();
    unsigned targets = 0;
    for (auto &fix : r.fixups) {
        printf("area=%u offset=%u encoding=%u target=%u index=%u addend=%lld\n", fix.area, fix.offset,
               unsigned(fix.encoding), unsigned(fix.target), fix.index, (long long)fix.addend);
        if (fix.area == 3) {
            if (fix.encoding != Template::Fixed || fix.offset + sizeof(void*) > r.data.size())
                abort();
            for (size_t i = 0; i < sizeof(void*); i++)
                if (r.data[fix.offset + i])
                    abort();
            if (fix.target == Template::ImportSlot && r.imports[fix.index].name != "helper")
                abort();
            if (fix.target == Template::DataAddress && (fix.addend != 4 || r.data[fix.index + 4] != 12))
                abort();
        }
        else if (fix.target != Template::RootCell && fix.target != Template::ElementBase)
            continue;
        targets |= 1u << fix.target;
    }
    if (targets != 0x3e)
        abort();
    puts("table, cell and private data template passed");
    return 0;
}
