# This file is a part of Julia. License is MIT: https://julialang.org/license

wasi_bootstrap := $(BUILDROOT)/wasm-bootstrap/$(ARCH)/$(JULIA_BUILD_MODE)
wasi_shared_producer := $(abspath $(WASI_IMAGE_PRODUCER))
wasi_producer := $(or $(wasi_shared_producer),$(wasi_bootstrap)/producer)
wasi_image_host := $(wasi_bootstrap)/host
wasi_host_user := Make.wasi-image-host.user
wasi_producer_user := Make.wasi-image-producer.user
wasi_input_env_vars := PATH HOME USER LOGNAME TMPDIR TMP TEMP LANG LANGUAGE \
	$(filter LC_%,$(.VARIABLES)) LD_LIBRARY_PATH DYLD_LIBRARY_PATH SYSTEMROOT SystemRoot COMSPEC PATHEXT \
	http_proxy https_proxy all_proxy no_proxy HTTP_PROXY HTTPS_PROXY ALL_PROXY NO_PROXY \
	SSL_CERT_FILE SSL_CERT_DIR CURL_CA_BUNDLE
# Start each submake with ambient process settings and the shared jobserver.
wasi_image_input_env = env -i $(foreach v,$(wasi_input_env_vars),\
	$(if $(filter environment,$(origin $v)),$${$v+$v="$$$v"})) \
	MAKELEVEL="$$MAKELEVEL" MAKEFLAGS="$${MAKEFLAGS%% -- *}"
wasi_input_dry_run = $(findstring n,$(filter-out --%,$(firstword $(MAKEFLAGS))))
# A dry configure prints the Makefile recipes without creating the submake directory.
wasi_unconfigured_dry_run = $(if $(wasi_input_dry_run),$(if $(wildcard $1/Makefile),,true))
wasi_native_options = MAKE_USER_FNAME=$(wasi_host_user) XC_HOST= JULIACODEGEN=LLVM \
	CC=$(call shell_escape,$(HOSTCC)) CXX=$(call shell_escape,$(HOSTCXX)) VERBOSE=$(VERBOSE)
wasi_producer_build_vars := XC_HOST HOSTCC HOSTCXX USE_SYSTEM_WASI_SDK WASI_TOOLCHAIN_BINDIR \
	WASI_LLVM_PREFIX LLVM_HOST_TABLEGEN LLVM_ASSERTIONS USE_SYSTEM_LLVM WASI_EH_FLAGS \
	AR LD RANLIB OBJCOPY READELF \
	WASI_NODE WASI_PYTHON PYTHON \
	WASI_STACK_SIZE WASI_INITIAL_MEMORY WASI_MAX_MEMORY WASI_EXPORTS JULIA_BUILD_MODE \
	MARCH MCPU MTUNE JULIA_CPU_TARGET USE_BINARYBUILDER $(filter USE_BINARYBUILDER_%,$(.VARIABLES)) \
	$(filter USE_SYSTEM_%,$(.VARIABLES)) USE_GPL_LIBS USE_BLAS64 \
	FORCE_ASSERTIONS BOOTSTRAP_DEBUG_LEVEL RUNTIME_DEBUG_LEVEL JL_STACK_SIZE \
	WITH_GC_VERIFY WITH_GC_DEBUG_ENV USE_THIRD_PARTY_GC SANITIZE SANITIZE_ADDRESS SANITIZE_MEMORY SANITIZE_THREAD \
	USECCACHE CMAKE CMAKE_GENERATOR JL_CFLAGS JL_CXXFLAGS JL_CPPFLAGS JL_LDFLAGS
ifeq ($(USE_SYSTEM_WASI_SDK),1)
wasi_producer_build_vars += WASI_SYSROOT WASI_RESOURCE_DIR
endif
# Image settings (WASI_IMAGE_*) reach the stages; the image inputs and paths are the producer's own.
wasi_producer_image_vars = $(filter-out WASI_IMAGE_MANIFEST WASI_IMAGE_OBJECTS WASI_IMAGE_PRODUCER WASI_IMAGE_STAGE_DIR \
	WASI_IMAGE_ROOT WASI_IMAGE_SOURCE_ROOT,$(filter WASI_IMAGE_%,$(.VARIABLES)))
wasi_producer_vars = $(sort $(wasi_producer_build_vars) WASI_RUNNER WASI_RUNNER_DEPENDENCIES \
	WASI_IMAGE_FEATURES WASI_IMAGE_OPTLEVEL WASI_IMAGE_GUEST_FLAGS WASI_IMAGE_RUNNER_FLAGS $(wasi_producer_image_vars) VERBOSE)
# Dependency Makefiles get their configured compiler and flags before environment defaults.
wasi_target_env_vars := CPPFLAGS CFLAGS CXXFLAGS LDFLAGS CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH LIBRARY_PATH
wasi_target_env = $(foreach v,$(wasi_target_env_vars),\
	$(if $(filter-out undefined,$(origin $v)),$(call shell_escape,$v=$($v))))
wasi_producer_make = $(wasi_image_input_env) $(wasi_target_env) $(MAKE)
wasi_producer_options = MAKE_USER_FNAME=$(wasi_producer_user) JULIACODEGEN=LLVM WASM_RUNTIME_CODEGEN=0 \
	WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= WASI_IMAGE_STAGE_DIR= WASI_FFI_SOURCE_LIST= \
	WASI_CC=$(call shell_escape,$(WASI_CC)) WASI_CXX=$(call shell_escape,$(WASI_CXX)) \
	$(foreach v,$(wasi_producer_vars),$(if $(filter-out undefined,$(origin $v)),$(call shell_escape,$v=$($v))))

wasi_managed_emitter = $(WASI_JULIA_IMAGE)
ifeq ($(wasi_default_image_tool),1)
ifeq ($(wasi_shared_producer),)
wasi_managed_emitter = $(wasi_image_host)/usr/bin/julia-image$(BUILD_EXE)
wasm-image-inputs wasm-image-full wasm-image-producer-goals: | wasm-image-host-tool
else
wasi_managed_emitter = $(dir $(wasi_producer))host/usr/bin/julia-image$(BUILD_EXE)
endif
endif

wasi_producer_input_goals := wasm-image-inputs wasm-image-base-files wasm-image-full wasm-image-producer-goals
wasi_input_goals := wasm-image-host-tool
ifeq ($(wasi_shared_producer),)
wasi_input_goals += $(wasi_producer_input_goals)
endif
.PHONY: $(wasi_input_goals) $(addsuffix -locked,$(wasi_input_goals)) wasm-image-layout \
	wasm-image-producer-config wasm-image-producer-inputs wasm-image-producer-base-files

$(wasi_image_host)/Makefile:
	+$(wasi_image_input_env) $(MAKE) $(QUIET_MAKE) -C $(JULIAHOME) O=$(wasi_image_host) $(wasi_native_options) configure-y

ifeq ($(wasi_shared_producer),)
wasm-image-producer-config:
	@set -eu; \
	config="$(wasi_producer)/build-config"; \
	mkdir -p "$(wasi_producer)"; \
	pending=$$(mktemp "$$config.XXXXXX"); \
	trap 'rm -f -- "$$pending"' EXIT; \
	{ printf '%s\n' $(foreach v,$(sort WASI_CC WASI_CXX $(wasi_producer_build_vars) $(wasi_target_env_vars)),\
		$(if $(filter-out undefined,$(origin $v)),$(call shell_escape,$v=$($v)))); \
	  printf 'sysroot=%s\nLLVM prefix=%s\n' $(call shell_escape,$(if $(filter 1,$(USE_SYSTEM_WASI_SDK)),$(realpath $(WASI_SYSROOT)))) \
		$(call shell_escape,$(realpath $(WASI_LLVM_PREFIX))); \
	  command -v $(call shell_escape,$(firstword $(WASI_CC))); $(WASI_CC) --version; \
	  command -v $(call shell_escape,$(firstword $(WASI_CXX))); $(WASI_CXX) --version; \
	  for f in "$(JULIAHOME)/$(wasi_producer_user)" "$(wasi_producer)/$(wasi_producer_user)"; do \
		if [ -f "$$f" ]; then cksum "$$f"; fi; \
	  done; } > "$$pending"; \
	if [ -f "$$config" ] && cmp -s "$$config" "$$pending"; then exit 0; fi; \
	if [ -e "$$config" ] || [ -e "$(wasi_producer)/Makefile" ]; then \
		printf '%s\n' "WASI producer configuration differs from the recorded build configuration." \
			"Use a fresh build directory or remove $(wasi_producer) before retrying." >&2; \
		exit 1; \
	fi; \
	mv "$$pending" "$$config"

$(wasi_producer)/Makefile: | wasm-image-producer-config
	+$(wasi_producer_make) $(QUIET_MAKE) -C $(JULIAHOME) O=$(wasi_producer) $(wasi_producer_options) configure-y
endif

wasm-image-host-tool-locked: | $(wasi_image_host)/Makefile
	+$(call wasi_unconfigured_dry_run,$(wasi_image_host)) $(wasi_image_input_env) $(MAKE) $(QUIET_MAKE) \
		-C $(wasi_image_host) $(wasi_native_options) julia-image

ifeq ($(wasi_shared_producer),)
ifneq (,$(filter wasm-image-host-tool,$(MAKECMDGOALS)))
wasm-image-inputs: | wasm-image-host-tool
endif
ifneq (,$(filter wasm-image-inputs,$(MAKECMDGOALS)))
wasm-image-base-files: | wasm-image-inputs
else ifneq (,$(filter wasm-image-host-tool,$(MAKECMDGOALS)))
wasm-image-base-files: | wasm-image-host-tool
endif
endif

$(wasi_input_goals):
	+$(if $(wasi_input_dry_run),, \
		$(WASI_PYTHON) $(JULIAHOME)/contrib/wasm-image-stage.py lock $(wasi_bootstrap)) \
		$(MAKE) $(QUIET_MAKE) $@-locked $(if $(filter wasm-image-producer-goals,$@),\
		wasi_producer_goals=$(call shell_escape,$(wasi_producer_goals)))

ifeq ($(wasi_shared_producer),)
wasm-image-inputs-locked wasm-image-base-files-locked: | $(wasi_producer)/Makefile
	+$(call wasi_unconfigured_dry_run,$(wasi_producer)) $(wasi_producer_make) $(QUIET_MAKE) \
		-C $(wasi_producer) $(wasi_producer_options) \
		WASI_JULIA_IMAGE=$(call shell_escape,$(wasi_managed_emitter)) $(@:wasm-image-%-locked=wasm-image-producer-%)

wasi_producer_run = +$(call wasi_unconfigured_dry_run,$(wasi_producer)) $(wasi_producer_make) $(QUIET_MAKE) \
	-C $(wasi_producer) $(wasi_producer_options) WASI_JULIA_IMAGE=$(call shell_escape,$(wasi_managed_emitter)) $1

wasm-image-full-locked: | $(wasi_producer)/Makefile
	$(call wasi_producer_run,julia-wasm-image-manifest)

# The developer goals of a command build run in its local producer.
wasi_producer_goals ?= $(filter $(wasi_stage_top) julia-wasm-seed check-wasm-seed julia-wasm-build,$(MAKECMDGOALS))
wasm-image-producer-goals-locked: | $(wasi_producer)/Makefile
	$(call wasi_producer_run,$(wasi_producer_goals))

wasm-image-producer-inputs: julia-wasm-build $(build_datarootdir)/julia/Compiler
	@tool=$$(command -v $(call shell_escape,$(WASI_JULIA_IMAGE))); \
		if [ ! -x "$$tool" ]; then \
			printf '%s\n' $(call shell_escape,WASI_JULIA_IMAGE is not executable: $(WASI_JULIA_IMAGE)) >&2; exit 1; \
		fi
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-runtime-layout WASI_MODE=$(JULIA_BUILD_MODE)

wasi_generated_base := $(addprefix $(BUILDROOT)/base/, \
	build_h.jl version_git.jl pcre_h.jl errno_h.jl features_h.jl file_constants.jl uv_constants.jl)
wasi_cpu_tables := $(addprefix $(build_includedir)/cpufeatures/target_tables_,x86_64.h aarch64.h riscv64.h)
wasi_base_inventory := $(BUILDROOT)/base/wasm-image-inputs.list

wasm-image-producer-base-files: julia-base $(TOP_LEVEL_PKG_LINK_TARGETS)
	@set -e; \
		for f in $(wasi_generated_base) $(wasi_cpu_tables); do test -s "$$f"; done; \
		grep -Fx 'const MACHINE = "$(XC_HOST)"' $(BUILDROOT)/base/build_h.jl; \
		grep -E '^const BUILD_TRIPLET = "$(ARCH)-.*wasi' $(BUILDROOT)/base/build_h.jl; \
		{ printf '%s\n' $(wasi_generated_base) $(wasi_cpu_tables); \
		  find $(JULIAHOME)/base -type f -name '*.jl' && \
		  find -L $(TOP_LEVEL_PKG_LINK_TARGETS) -type f \( -name '*.jl' -o -name Project.toml \); \
		} > $(wasi_base_inventory).tmp; \
		LC_ALL=C sort -u -o $(wasi_base_inventory).tmp $(wasi_base_inventory).tmp; \
		cmp -s $(wasi_base_inventory).tmp $(wasi_base_inventory) && rm -f $(wasi_base_inventory).tmp || \
			mv $(wasi_base_inventory).tmp $(wasi_base_inventory)
else
wasi_shared_blocked_goals := $(filter-out wasm-image-full,$(wasi_producer_input_goals))
.PHONY: $(wasi_shared_blocked_goals) $(addsuffix -locked,$(wasi_producer_input_goals)) wasm-image-full
$(wasi_shared_blocked_goals) $(addsuffix -locked,$(wasi_producer_input_goals)) \
		wasm-image-producer-config wasm-image-producer-inputs wasm-image-producer-base-files:
	@echo "Build the image stages in the producer's owning build directory when WASI_IMAGE_PRODUCER is set." >&2; exit 1

define wasi_check_shared_image
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

stage, arch, emitter, *layouts = sys.argv[1:]
stage = Path(stage)
manifest = stage / "emitted/manifest.json"

def fail(message):
    sys.exit(f"WASI_IMAGE_PRODUCER: {message}")

def require_file(path, kind):
    if not path.is_file() or not os.access(path, os.R_OK):
        fail(f"missing or unreadable {kind}: {path}")

try:
    require_file(manifest, "manifest")
    bundle = json.loads(manifest.read_text())
    header = bundle["header"]
    fingerprint = header["runtime_layout_fingerprint"]
    if not re.fullmatch("[0-9a-f]{16}", fingerprint):
        fail(f"invalid runtime-layout fingerprint in {manifest}: {fingerprint}")
    if layouts:
        layout = Path(layouts[0]).read_text().strip()
        if fingerprint != layout:
            fail(f"runtime-layout fingerprint mismatch: {manifest} has {fingerprint}, consumer runtime has {layout}")
    else:
        if header["triple"].split("-", 1)[0] != arch:
            fail(f"target mismatch: {manifest} targets {header['triple']}, consumer targets {arch}")
        for member in bundle["members"]:
            require_file(manifest.parent / member["name"], "manifest member")
        sources = stage / "link.sources"
        require_file(sources, "source list")
        paths = sources.read_text().split()
        if not paths:
            fail(f"empty source list: {sources}")
        for source in map(Path, paths):
            require_file(source, "source listed in link.sources")
        if not shutil.which(emitter):
            fail(f"WASI_JULIA_IMAGE is not executable: {emitter}")
        sys.exit(subprocess.run([emitter, "verify", manifest], stdout=subprocess.DEVNULL).returncode)
except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
    fail(f"cannot check {manifest}: {error}")
endef

wasi_check_image = printf '%b\n' $(call shell_escape,$(subst $(newline),\n,$(subst \,\\,$(wasi_check_shared_image)))) | \
	$(WASI_PYTHON) - $(call shell_escape,$(wasi_full_stage)) $(ARCH) $(call shell_escape,$(wasi_managed_emitter))
wasm-image-full:
	@cd "$(BUILDROOT)/cli" && $(wasi_check_image)
endif

# The command links the full image with the calling build's runtime.
wasi_full_stage := $(wasi_producer)/cli/wasm-$(JULIA_BUILD_MODE)/stage5
.PHONY: wasm-image-command
wasm-image-command: wasm-image-full
ifneq ($(wasi_shared_producer),)
	+$(MAKE) $(QUIET_MAKE) julia-src-$(JULIA_BUILD_MODE) julia-base julia-stdlib $(TOP_LEVEL_PKG_LINK_TARGETS)
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-runtime-layout WASI_MODE=$(JULIA_BUILD_MODE) \
		WASI_IMAGE_OBJECTS= WASI_IMAGE_PRODUCER= WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST="$(wasi_full_stage)/emitted/manifest.json" \
		WASI_JULIA_IMAGE=$(call shell_escape,$(wasi_managed_emitter))
	@$(wasi_check_image) "$(BUILDROOT)/cli/wasm-$(JULIA_BUILD_MODE)/runtime-layout.txt"
endif
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-command WASI_MODE=$(JULIA_BUILD_MODE) \
		$(if $(wasi_input_dry_run),-o "$(wasi_full_stage)/emitted/manifest.json" -o "$(wasi_full_stage)/emitted/") \
		WASI_IMAGE_OBJECTS=$(if $(wasi_shared_producer), WASI_IMAGE_PRODUCER= WASI_IMAGE_STAGE_DIR=) WASI_IMAGE_MANIFEST="$(wasi_full_stage)/emitted/manifest.json" \
		WASI_FFI_SOURCE_LIST="$(wasi_full_stage)/link.sources" \
		WASI_JULIA_IMAGE=$(call shell_escape,$(wasi_managed_emitter))

wasm-image-layout: julia-src-$(JULIA_BUILD_MODE)
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-runtime-layout WASI_MODE=$(JULIA_BUILD_MODE)
