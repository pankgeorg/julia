# This file is a part of Julia. License is MIT: https://julialang.org/license

wasi_side_adapter := $(JULIAHOME)/contrib/wasm-gmp.c
wasi_side_tool := $(JULIAHOME)/contrib/wasi-app-tools/link-library.sh
wasi_side_files := $(addsuffix .wasm,$(wasi_side_libs))
wasi_side_products := $(addprefix $(build_bindir)/,$(wasi_side_files))
$(wasi_side_products): $(build_bindir)/%.wasm: $(build_libdir)/%.a $(wasi_side_tool) $(JULIAHOME)/deps/wasi-libraries.mk
	@set -e; mkdir -p "$(@D)"; tmp=$$(mktemp -d "$@.XXXXXX"); trap 'rm -rf "$$tmp"' EXIT; \
	$(if $(filter libgmp,$*),$(CC) -O2 -fPIC -c $(wasi_side_adapter) -o "$$tmp/shim.o";) \
	bash $(wasi_side_tool) "$(LD)" $(ARCH) "$<" "$$tmp/out" \
		$(if $(filter libgmp,$*),"$$tmp/shim.o" $$(grep '^--wrap=__gmp_' $(wasi_wrap_response))); \
	mv -f "$$tmp/out" "$@"
$(build_bindir)/libgmp.wasm: $(wasi_side_adapter) $(wasi_wrap_response)
