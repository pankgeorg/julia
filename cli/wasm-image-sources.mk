# This file is a part of Julia. License is MIT: https://julialang.org/license

WASI_FFI_SOURCE_ROOT ?= $(JULIAHOME)
WASI_FFI_DATA_ROOT ?= $(build_datarootdir)
WASI_FFI_EXTRA_ROOT ?= $(if $(strip $(WASI_IMAGE_STDLIB_SOURCE)),$(dir $(abspath $(WASI_IMAGE_STDLIB_SOURCE))))

wasi_link_source_tool := $(JULIAHOME)/contrib/wasm-image-sources.py
wasi_resolve_link_sources = $(WASI_PYTHON) $(call shell_escape,$(wasi_link_source_tool)) resolve \
	$(foreach v,WASI_FFI_SOURCE_ROOT WASI_FFI_DATA_ROOT WASI_FFI_EXTRA_ROOT,\
		$(call shell_escape,$(abspath $($v)))) $(call shell_escape,$1)
