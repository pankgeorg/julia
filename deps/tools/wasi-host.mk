include $(JULIAHOME)/deps/wasi-host.version
include $(JULIAHOME)/deps/tools/wasi-source.mk
SRCCACHE ?= $(JULIAHOME)/deps/srccache

ifeq ($(strip $(WASI_HOST_DIR)),)
$(eval $(call wasi-source,wasi-host,HOST,$(SRCCACHE)))
wasi_host_dir := $(SRCCACHE)/$(HOST_SRC_DIR)
wasi_host_input := $(wasi_host_dir)/source-extracted
$(wasi_host_dir)/%: | $(wasi_host_input)
	@test -f "$@"
else
wasi_host_dir := $(abspath $(WASI_HOST_DIR))
endif

.PHONY: check-wasi-host
check-wasi-host: $(wasi_host_input)
ifneq ($(wasi_side_libs),)
	@grep -qs '^export const libraryABI = 3;' "$(wasi_host_dir)/dylibs.mjs" || { \
		echo "WASI shared libraries require loader ABI 3. Set WASI_HOST_DIR to a matching checkout or build with WASI_STATIC_LIBS=1." >&2; exit 1; }
endif
	"$(WASI_NODE)" "$(wasi_host_dir)/tools/contract.mjs" "$(JULIAHOME)/cli/wasm-host.json"
