# This file is a part of Julia. License is MIT: https://julialang.org/license

WASI_IMAGE_STDLIB_PROFILE ?= full
ifeq (,$(filter full minimum,$(WASI_IMAGE_STDLIB_PROFILE)))
$(error WASI_IMAGE_STDLIB_PROFILE must be full or minimum)
endif
ifneq ($(words $(WASI_IMAGE_STDLIB_PROFILE)),1)
$(error WASI_IMAGE_STDLIB_PROFILE selects exactly one library set)
endif

wasi_stdlib_profile := stdlib-$(WASI_IMAGE_STDLIB_PROFILE).txt
wasi_stdlib_list := $(wasi_collect_dir)/$(wasi_stdlib_profile)
wasi_stdlib_names := $(strip $(file <$(wasi_stdlib_list)))
wasi_stdlib_subdir := julia/stdlib/v$(JULIA_MAJOR_VERSION).$(JULIA_MINOR_VERSION)
wasi_stdlib_root := $(abspath $(build_datarootdir))/$(wasi_stdlib_subdir)
wasi_stdlib_guest_root := $(WASI_IMAGE_SOURCE_ROOT)/stdlib/v$(JULIA_MAJOR_VERSION).$(JULIA_MINOR_VERSION)
wasi_stdlib_dirs := $(addprefix $(wasi_stdlib_root)/,$(wasi_stdlib_names))
wasi_stdlib_present := $(wildcard $(wasi_stdlib_dirs))
wasi_stdlib_files := $(if $(wasi_stdlib_present),$(shell find -H $(wasi_stdlib_present) -type f))
wasi_stdlib_pins := $(wildcard $(addprefix $(JULIAHOME)/stdlib/,$(addsuffix .version,$(wasi_stdlib_names))))
wasi_stdlib_ffi := $(filter %.jl,$(filter $(addsuffix /src/%,$(wasi_stdlib_dirs)) \
	$(addsuffix /ext/%,$(wasi_stdlib_dirs)),$(wasi_stdlib_files)))

WASI_IMAGE_STDLIB_SOURCE ?=
WASI_IMAGE_STDLIB_ROOTS ?=
WASI_IMAGE_STDLIB_PRECOMPILE ?= $(if $(filter full,$(WASI_IMAGE_STDLIB_PROFILE)),$(wasi_collect_dir)/stdlib-precompile.jl)
wasi_stdlib_precompile := $(abspath $(WASI_IMAGE_STDLIB_PRECOMPILE))
wasi_stdlib_extra_source := $(abspath $(WASI_IMAGE_STDLIB_SOURCE))
wasi_stdlib_extra_roots := $(abspath $(WASI_IMAGE_STDLIB_ROOTS))
wasi_stdlib_extra_files := $(wasi_stdlib_extra_source) $(wasi_stdlib_extra_roots)
wasi_stdlib_extra_dir := $(WASI_IMAGE_ROOT)/stdlib-extra
wasi_full_dir := $(call wasi_stage_dir,5)$(if $(strip $(wasi_stdlib_extra_files)),-variant)
wasi_full_manifest := $(wasi_full_dir)/emitted/manifest.json
wasi_full_command := $(wasi_full_dir)/command/julia.wasm
wasi_full_logs := $(wasi_full_dir)/logs/$(ARCH)
# With WASI_IMAGE_HELD=1 the stage also compiles what its build called, including the
# workloads for libraries in the selected profile.
wasi_stage_5_held := $(if $(wasi_held_sources),$(wasi_held_sources) \
	$(if $(filter REPL,$(wasi_stdlib_names)),repl-workload.jl) \
	$(if $(filter Pkg,$(wasi_stdlib_names)),pkg-workload.jl))
wasi_stage_5_program := $(wasi_collect_dir)/stdlib.jl
wasi_stage_5_sources := $(addprefix $(wasi_collect_dir)/,collector.jl base.jl $(wasi_stage_5_held) $(wasi_base_roots)) \
	$(wasi_stdlib_list) $(wasi_stdlib_files) $(wasi_stdlib_pins) $(wasi_stdlib_extra_files)
wasi_stage_5_guest_program := $(wasi_collect_guest_dir)/stdlib.jl
wasi_stage_5_guest_sources := $(addprefix $(wasi_collect_guest_dir)/,stdlib.jl collector.jl base.jl \
	$(wasi_stage_5_held) $(wasi_base_roots) $(wasi_stdlib_profile)) \
	$(patsubst $(wasi_stdlib_root)/%,$(wasi_stdlib_guest_root)/%,$(wasi_stdlib_files))
wasi_stage_5_source_dirs := $(wasi_stage_0_source_dirs) \
	$(foreach p,$(wasi_stdlib_names),"--copy=$(wasi_stdlib_root)/$p::$(patsubst $(WASI_IMAGE_ROOT)/%,%,$(wasi_stdlib_guest_root))/$p")
# Test needs /dev/null, and the staged sources keep their guest path under /julia.
wasi_stage_5_dependencies := $(wasi_full_dir)/guest-root
$(wasi_full_dir)/guest-root: | $(wasi_full_dir)
	mkdir -p "$@"
wasi_stage_5_root_mount := --image-dir="$(wasi_full_dir)/guest-root::/"
wasi_stage_5_mounts := $(wasi_collect_mount) $(wasi_stage_0_mounts) --image-dir="/dev::/dev" --env=JULIA_DEPOT_PATH=
ifneq (,$(wasi_stage_5_held))
wasi_stage_5_mounts += --env=WASI_IMAGE_HELD=1
endif
wasi_stage_5_runner_flags := $(WASI_IMAGE_RUNNER_FLAGS)
wasi_stage_5_flags := --compiled-modules=existing
wasi_stage_5_args := "$(wasi_collect_guest_dir)/$(wasi_stdlib_profile)" \
	"$(wasi_collect_guest_dir)/$(wasi_base_roots)" $(WASI_IMAGE_BASE_BATCH)
wasi_stage_5_link_sources := $(filter %.jl,$(wasi_base_sources) $(wasi_base_compiler_sources) \
	$(foreach p,$(wasi_frontend_names),$(call wasi_frontend_sources,$p)) $(wasi_stdlib_ffi))
ifneq (,$(strip $(wasi_stdlib_extra_files)))
wasi_stdlib_extra_guest_source := $(if $(wasi_stdlib_extra_source),$(wasi_stdlib_extra_dir)/source.jl)
wasi_stdlib_extra_guest_roots := $(if $(wasi_stdlib_extra_roots),$(wasi_stdlib_extra_dir)/roots.txt)
wasi_stage_5_guest_sources += $(wasi_stdlib_extra_guest_source) $(wasi_stdlib_extra_guest_roots)
wasi_stage_5_source_dirs += $(if $(wasi_stdlib_extra_source),"--copy=$(wasi_stdlib_extra_source)::stdlib-extra/source.jl") \
	$(if $(wasi_stdlib_extra_roots),"--copy=$(wasi_stdlib_extra_roots)::stdlib-extra/roots.txt")
wasi_stage_5_link_sources += $(wasi_stdlib_extra_source)
endif
ifneq (,$(wasi_stdlib_precompile))
wasi_stdlib_guest_precompile := $(WASI_IMAGE_ROOT)/stdlib-precompile.jl
wasi_stage_5_sources += $(wasi_stdlib_precompile) $(wasi_collect_dir)/precompile-roots.jl
wasi_stage_5_guest_sources += $(wasi_stdlib_guest_precompile) $(wasi_collect_guest_dir)/precompile-roots.jl
wasi_stage_5_source_dirs += "--copy=$(wasi_stdlib_precompile)::stdlib-precompile.jl"
endif
wasi_stage_5_args += "$(wasi_stdlib_extra_guest_source)" "$(wasi_stdlib_extra_guest_roots)" "$(wasi_stdlib_guest_precompile)"
$(eval $(call wasi_image_stage,5,$(wasi_full_dir),$(call wasi_stage_module,4),$(wasi_base_dir)/stage.ji))

.PHONY: wasm-image-stage5-stdlib-links
wasm-image-stage5-stdlib-links:
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/stdlib install-wasi-stdlibs

.PHONY: wasm-image-preflight-graph wasm-image-emit-graph wasm-image-emit-staged-graph wasm-image-publish-graph \
	wasm-image-graph wasm-image-manifest-graph check-wasm-image-graph
# The imageless command and the Base producer use the same default root inventory.
wasm-image-preflight-graph: $(wasi_work)/roots.rsp $(wasi_work)/dSFMT.functions | wasm-image-stage5-stdlib-links
	$(WASI_PYTHON) "$(wasi_collect_dir)/stdlib-preflight.py" "$(wasi_stdlib_list)" "$(wasi_stdlib_root)" $^

# The emission submake enumerates the guest and link sources when it reads these rules.
wasm-image-emit-graph: wasm-image-stage5-stdlib-links
	+$(MAKE) $(QUIET_MAKE) wasm-image-emit-staged-graph
wasm-image-emit-staged-graph: $(wasi_full_manifest) $(wasi_full_dir)/emitted/members.list $(wasi_full_dir)/link.sources

wasm-image-graph check-wasm-image-graph: wasm-image-publish-graph
# The verified manifest, its members and link source list, without the producer's own command.
wasm-image-manifest-graph:
	+$(MAKE) $(QUIET_MAKE) wasm-image-preflight-graph WASI_FFI_SOURCE_LIST=
	+$(MAKE) $(QUIET_MAKE) wasm-image-emit-staged-graph
wasm-image-publish-graph: wasm-image-manifest-graph
	+$(if $(wasi_stage_dry_run),,$(wasi_stage_run) link "$(wasi_full_dir)" "$(wasi_full_logs)/link.log") \
		$(MAKE) $(QUIET_MAKE) $(if $(wasi_stage_dry_run),-o "$(wasi_full_manifest)" -o "$(dir $(wasi_full_manifest))") \
		wasm-command JULIACODEGEN=none WASI_MODE=$(WASI_MODE) WASI_IMAGE_STAGE_DIR="$(dir $(wasi_full_command))" \
		WASI_IMAGE_MANIFEST="$(wasi_full_manifest)" WASI_IMAGE_OBJECTS= WASI_FFI_SOURCE_LIST="$(wasi_full_dir)/link.sources"

check-wasm-image-graph:
	cd "$(JULIAHOME)/base" && $(wasi_stage_run) boot "$(wasi_full_dir)" "$(wasi_full_logs)/boot.log" \
		$(SHELL) -ec $(call shell_escape,"$(wasi_image_tool)" limits "$(wasi_full_command)"; \
		$(wasi_base_boot_runner) "$(wasi_full_command)" \
		-e 'println(1+1)' > "$(wasi_full_logs)/println.stdout"; \
		printf '2\n' | cmp - "$(wasi_full_logs)/println.stdout"; \
		$(wasi_base_boot_runner) --env=JULIA_WASI_MEASURE_COMPILE_TIME=1 --env=JULIA_DEPOT_PATH= "$(wasi_full_command)" --startup-file=no -- "$(wasi_collect_dir)/image-lean.jl"; \
		$(wasi_base_boot_runner) "$(wasi_full_command)" --startup-file=no --compile=min -- \
		"$(wasi_collect_dir)/image-stdlib.jl" "$(wasi_stdlib_root)" "$(wasi_collect_dir)/$(wasi_base_roots)" \
		"$(wasi_stdlib_list)" "$(WASI_IMAGE_STDLIB_PROFILE)"; \
		"$(WASI_NODE)" "$(wasi_collect_dir)/seed-manifest.mjs" "$(wasi_image_tool)" $(ARCH) "$(wasi_layout)" "$(wasi_full_manifest)")
	cat "$(wasi_full_logs)/boot.log"
