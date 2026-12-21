# This file is a part of Julia. License is MIT: https://julialang.org/license

# The runner receives host options, a module and Julia's arguments, from base/.
ifeq ($(origin WASI_RUNNER),undefined)
WASI_RUNNER = $(wasi_host_dir)/launcher.sh --node $(WASI_NODE) $(wasi_host_dir)/run.mjs
WASI_RUNNER_DEPENDENCIES ?= $(shell command -v "$(WASI_NODE)" 2>/dev/null)
endif

wasi_image_stage_goals := wasm-lowered wasm-kernel wasm-compiler wasm-base wasm-image-fixture \
	check-wasm-lowered check-wasm-kernel check-wasm-compiler check-wasm-base check-wasm-image-fixture \
	wasm-image wasm-image-manifest check-wasm-image

ifdef wasi_output
WASI_IMAGE_RUNNER_FLAGS ?= --reproducible-image
WASI_IMAGE_FEATURES ?= +exception-handling,+tail-call
WASI_IMAGE_OPTLEVEL ?= 2
WASI_IMAGE_GUEST_FLAGS ?=

ifeq ($(wasi_image_tool),)
$(error Set WASI_JULIA_IMAGE to the native julia-image executable from a separate build)
endif

wasi_image_rules := $(SRCDIR)/wasm-image.mk
wasi_stage_helper := $(wasi_contrib)/wasm-image-stage.py
wasi_stage_run := $(WASI_PYTHON) $(wasi_stage_helper)
wasi_host_sources := $(wasi_host_input) $(addprefix $(wasi_host_dir)/,launcher.sh node-inputs $(file <$(wasi_host_dir)/node-inputs))
wasi_runner_exe := $(shell command -v "$(firstword $(WASI_RUNNER))" 2>/dev/null)
# Files a custom WASI_RUNNER reads beyond its first word, such as a script given to an interpreter.
WASI_RUNNER_DEPENDENCIES ?=
wasi_stage_dir = $(wasi_work)/stage$1
wasi_missing_sides = $(if $(strip $(call wasi_stale_sides,$1)),wasm-link-config-force)
wasi_stage_module = $(call wasi_stage_dir,$1)/julia.wasm
wasi_stage_dry_run = $(findstring n,$(filter-out --%,$(firstword $(MAKEFLAGS))))

# Compare signatures without writing files while Make plans the graph.
wasi_stage_signature_changed = $(shell printf '%s\n' $2 | cmp -s - "$1" || printf '%s' wasm-link-config-force)

define wasi_stage_signature
$1: $(call wasi_stage_signature_changed,$1,$2) | $3
	@printf '%s\n' $2 > "$1.tmp"
	@mv "$1.tmp" "$1"
endef

# The guest command of stage $1 in directory $2, from module $3 and optional heap $4.
# The stage helper replaces the placeholders with the staged sources and the candidate directory.
wasi_stage_guest = $(WASI_RUNNER) --env=JULIA_NUM_THREADS=1$(if $(wasi_stage_$1_root_mount), $(wasi_stage_$1_root_mount)) \
	--image-dir="@WASI_STAGE_SOURCES@::$(WASI_IMAGE_ROOT)" $(wasi_stage_$1_mounts) \
	--image-dir="@WASI_STAGE_OUTPUT@::$(WASI_IMAGE_ROOT)/output" $(wasi_stage_$1_runner_flags) \
	$(if $4,--image-dir="$(dir $4)::$(WASI_IMAGE_ROOT)/input") \
	$(if $(filter --reproducible-image,$(wasi_stage_$1_runner_flags)),--image-sources="$2/sources.list") "$3" \
	$(if $4,-J "$(WASI_IMAGE_ROOT)/input/$(notdir $4)") \
	--compile=min -C "native$(COMMA)$(WASI_IMAGE_FEATURES)" --startup-file=no \
	--compress-sysimage=no --warn-overwrite=yes --depwarn=error -g1 -O1 \
	$(WASI_IMAGE_GUEST_FLAGS) $(wasi_stage_$1_flags) \
	--output-unopt-bc "$(WASI_IMAGE_ROOT)/output/stage.a" --output-ji "$(WASI_IMAGE_ROOT)/output/stage.ji" \
	-- "$(wasi_stage_$1_guest_program)" $(wasi_stage_$1_args)

# Arguments: stage number, output directory, input module, optional input heap.
# Stages provide a program, its source files and options, and can supply a link source list.
# Each step depends on the configuration it records and its own inputs, not on these rules.
define wasi_image_stage
$2 $2/logs/$(ARCH):
	mkdir -p "$$@"

$(call wasi_stage_signature,$2/sources.list,$(sort $(wasi_stage_$1_guest_sources)),$2)
$(call wasi_stage_signature,$2/guest-config,$(ARCH) $(call shell_escape,$(wasi_stage_$1_source_dirs)) \
	$(call shell_escape,$(call wasi_stage_guest,$1,$2,$3,$4)),$2)

# The guest candidate is visible only to the emitter until verification commits it.
$2/.guest/stage.a $2/.guest/stage.ji &: $3 $4 $(wasi_side_products) $(wasi_stage_$1_program) $(wasi_stage_$1_sources) $(wasi_stage_$1_dependencies) \
		$(wasi_stage_helper) $(wasi_host_sources) $(wasi_runner_exe) $(WASI_RUNNER_DEPENDENCIES) \
		$2/guest-config $2/sources.list \
		$(if $(wildcard $2/.image),$(if $(filter 2,$(words $(wildcard $2/stage.a $2/stage.ji))),,wasm-link-config-force)) \
		| check-wasi-host $2/logs/$(ARCH)
	$(wasi_stage_run) guest "$2" "$2/logs/$(ARCH)/guest.log" $(wasi_stage_$1_source_dirs) \
		$(call wasi_stage_guest,$1,$2,$3,$4)

$(call wasi_stage_signature,$2/emitter-config, \
	$(call shell_escape,$(ARCH) $(wasi_image_tool) $(WASI_IMAGE_FEATURES) $(WASI_IMAGE_OPTLEVEL)),$2)

# Check the directory against the verified names. Only those names are link inputs.
wasi_stage_$1_members := $$(strip $$(file <$2/emitted/members.list))
wasi_stage_$1_objects := $$(wildcard $$(addprefix $2/emitted/,$$(wasi_stage_$1_members)))
$2/emitted/manifest.json $2/emitted/members.list &: $2/.guest/stage.a $2/.guest/stage.ji \
		$(wasi_layout) $(wasi_image_tool) $2/emitter-config $(wasi_stage_helper) \
		$$(if $$(strip $$(filter-out $$(wasi_stage_$1_members),$$(notdir $$(wildcard $2/emitted/*.o))) \
		       $$(filter-out $$(notdir $$(wasi_stage_$1_objects)),$$(wasi_stage_$1_members))),wasm-link-config-force) \
		| $2/logs/$(ARCH)
	$(wasi_stage_run) emit "$2" "$2/logs/$(ARCH)/emit.log" \
		"$(wasi_image_tool)" "$(wasi_layout)" $(ARCH) "$(WASI_IMAGE_FEATURES)" $(WASI_IMAGE_OPTLEVEL)

$2/stage.a $2/stage.ji: | $2/emitted/manifest.json $2/emitted/members.list

$2/image.o: $2/emitted/manifest.json $2/emitted/members.list $$(wasi_stage_$1_objects) \
		$(wasi_layout) $(wasi_image_tool) $(wasi_image_tools) $(wasi_contrib)/link-wasm-image.sh | $2/logs/$(ARCH)
	$(wasi_stage_run) relocate "$2" "$2/logs/$(ARCH)/relocate.log" \
		$(wasi_contrib)/link-wasm-image.sh "$(wasi_image_tool)" "$(LD)" $(ARCH) "$(wasi_layout)" "$$<" "$$@"

$(if $(wasi_stage_$1_link_sources),\
$2/link.sources: $2/emitted/manifest.json wasm-link-config-force | $2
	@$(WASI_PYTHON) $(call shell_escape,$(wasi_link_source_tool)) record \
		$(call shell_escape,$(abspath $(JULIAHOME))) $(call shell_escape,$(abspath $(build_datarootdir))) \
		$(call shell_escape,$(dir $(wasi_stdlib_extra_source))) $(call shell_escape,$(wasi_stdlib_extra_source)) \
		$$(foreach p,$$(sort $$(wasi_stage_$1_link_sources)),$$(call shell_escape,$$p)) > "$$@.tmp"
	@cmp -s "$$@.tmp" "$$@" && rm -f "$$@.tmp" || mv "$$@.tmp" "$$@",\
$(call wasi_stage_signature,$2/link.sources,,$2))
$(call wasi_stage_signature,$2/link-config, \
	$(foreach v,ARCH WASI_MODE CXX wasi_flags wasi_inputs wasi_side_libs wasi_generator_flags WASI_NODE WASI_PYTHON,$(call shell_escape,$($v))),$2)

$2/julia.wasm: $(wasi_side_products) $(wasi_side_interface) $(call wasi_missing_sides,$2) \
		$2/image.o $2/link-config $2/link.sources $(wasi_stage_$1_link_sources) $3 \
		$(wasi_stage_helper) $(SRCDIR)/wasm.mk $(wasi_side_tool) $(wasi_side_adapter) $(wasi_runtime) $(WASI_COMMAND_OBJECT) $(wasi_link_deps) | $2/logs/$(ARCH)
	+$$(if $$(wasi_stage_dry_run),,$(wasi_stage_run) link "$2" "$2/logs/$(ARCH)/link.log") \
		$$(MAKE) $$(QUIET_MAKE) $$(if $$(wasi_stage_dry_run),-o "$2/image.o") wasm-command \
		WASI_MODE=$(WASI_MODE) WASI_IMAGE_STAGE_DIR="$2" WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS="$2/image.o" \
		WASI_FFI_SOURCE_LIST="$(if $(strip $(wasi_stage_$1_link_sources)),$2/link.sources)"

.PRECIOUS: $2/.guest/stage.a $2/.guest/stage.ji $2/emitted/manifest.json $2/emitted/members.list $2/image.o
endef

wasi_stage_0_program := $(JULIAHOME)/base/Base_compiler.jl
wasi_stage_0_sources := $(wasi_seed_sources) $(JULIAHOME)/base/boot.jl $(JULIAHOME)/VERSION
wasi_stage_0_guest_program := $(notdir $(wasi_stage_0_program))
wasi_stage_0_guest_sources := $(patsubst $(JULIAHOME)/%,$(WASI_IMAGE_SOURCE_ROOT)/%, \
	$(filter-out $(wasi_seed_compiler)/%,$(wasi_stage_0_sources))) \
	$(patsubst $(wasi_seed_compiler)/%,$(WASI_IMAGE_SOURCE_ROOT)/Compiler/%, \
	$(filter $(wasi_seed_compiler)/%,$(wasi_stage_0_sources)))
wasi_stage_0_dependencies := $(build_datarootdir)/julia/Compiler
wasi_stage_0_source_dirs := "$(JULIAHOME)" "$(wasi_seed_compiler)"
wasi_stage_0_mounts := --image-dir="$(build_bindir)::$(WASI_IMAGE_ROOT)/bin" \
	--argv0="$(WASI_IMAGE_ROOT)/bin/$(notdir $(wasi_output))"
wasi_stage_0_runner_flags := $(WASI_IMAGE_RUNNER_FLAGS)
wasi_stage_0_flags := --output-wasm-seed
wasi_stage_0_args := --dataroot ../../ --compiler-preinfer no

$(eval $(call wasi_image_stage,0,$(call wasi_stage_dir,0),$(wasi_output)))

wasi_seed_dir := $(call wasi_stage_dir,0)
wasi_seed_manifest := $(wasi_seed_dir)/emitted/manifest.json
wasi_seed_check_module := $(wasi_seed_dir)/check/julia.wasm
wasi_seed_logs := $(wasi_seed_dir)/logs/$(ARCH)
wasi_seed_boot_runner = $(WASI_RUNNER) --dir=/ --env=JULIA_NUM_THREADS=1

$(wasi_seed_check_module): $(call wasi_stage_module,0) $(call wasi_missing_sides,$(wasi_seed_dir)/check) | $(wasi_seed_logs)
	+$(if $(wasi_stage_dry_run),,$(wasi_stage_run) link "$(wasi_seed_dir)" "$(wasi_seed_logs)/check-link.log") \
		$(MAKE) $(QUIET_MAKE) $(if $(wasi_stage_dry_run),-o "$(wasi_seed_manifest)" -o "$(dir $(wasi_seed_manifest))") \
		wasm-command JULIACODEGEN=none WASI_MODE=$(WASI_MODE) WASI_IMAGE_STAGE_DIR="$(@D)" \
		WASI_IMAGE_MANIFEST="$(wasi_seed_manifest)" WASI_IMAGE_OBJECTS= WASI_FFI_SOURCE_LIST=

.PHONY: wasm-seed check-wasm-seed wasm-seed-graph check-wasm-seed-graph
ifneq (,$(filter check-wasm-seed,$(MAKECMDGOALS)))
wasm-seed: check-wasm-seed
else
wasm-seed:
	+$(if $(wasi_stage_dry_run),,$(wasi_stage_run) lock "$(wasi_work)") $(MAKE) $(QUIET_MAKE) $@-graph
endif
check-wasm-seed:
	+$(if $(wasi_stage_dry_run),,$(wasi_stage_run) lock "$(wasi_work)") $(MAKE) $(QUIET_MAKE) $@-graph
wasm-seed-graph: $(call wasi_stage_module,0)
check-wasm-seed-graph: $(wasi_seed_check_module)
	cd "$(JULIAHOME)/base" && $(wasi_stage_run) boot "$(wasi_seed_dir)" "$(wasi_seed_logs)/boot.log" \
		$(SHELL) -ec $(call shell_escape,$(wasi_seed_boot_runner) "$(wasi_seed_check_module)" \
		--compile=min "$(wasi_contrib)/wasm-image/seed.jl"; \
		JULIA_WASI_REPRODUCIBLE_SEED=1 $(wasi_seed_boot_runner) "$(wasi_seed_check_module)" \
		--compile=min -- "$(wasi_contrib)/wasm-image/seed-arguments.jl" --output-wasm-seed --reproducible-image; \
		"$(WASI_NODE)" "$(wasi_contrib)/wasm-image/seed-manifest.mjs" \
		"$(wasi_image_tool)" $(ARCH) "$(wasi_layout)" "$(wasi_seed_manifest)")
	cat "$(wasi_seed_logs)/boot.log"

# Stages 1-3 run collect.jl in the previous stage's linked producer (contrib/wasm-image).
wasi_collect_dir := $(wasi_contrib)/wasm-image
wasi_collect_guest_dir := $(WASI_IMAGE_SOURCE_ROOT)/contrib/wasm-image
wasi_collect_mount := --image-dir="$(wasi_collect_dir)::$(wasi_collect_guest_dir)"
WASI_IMAGE_COMPILER_BATCH ?= 500

# Arguments: stage number, collect.jl arguments, further sources in the collector's directory.
define wasi_collect_stage
wasi_stage_$1_program := $(wasi_collect_dir)/collect.jl
wasi_stage_$1_sources := $(wasi_collect_dir)/collector.jl $(addprefix $(wasi_collect_dir)/,$3)
wasi_stage_$1_guest_program := $(wasi_collect_guest_dir)/collect.jl
wasi_stage_$1_guest_sources := $(addprefix $(wasi_collect_guest_dir)/,collect.jl collector.jl $3)
wasi_stage_$1_source_dirs := $(wasi_stage_0_source_dirs)
wasi_stage_$1_mounts := $(wasi_collect_mount)
wasi_stage_$1_runner_flags := $(WASI_IMAGE_RUNNER_FLAGS)
wasi_stage_$1_args := $2
endef
$(eval $(call wasi_collect_stage,1,lowered))
$(eval $(call wasi_collect_stage,2,kernel $(wasi_collect_guest_dir)/kernel-roots.jl,kernel-roots.jl))
$(eval $(call wasi_collect_stage,3,compiler $(WASI_IMAGE_COMPILER_BATCH)))
$(eval $(call wasi_image_stage,1,$(call wasi_stage_dir,1),$(call wasi_stage_module,0),$(call wasi_stage_dir,0)/stage.ji))
$(eval $(call wasi_image_stage,2,$(call wasi_stage_dir,2),$(call wasi_stage_module,1),$(call wasi_stage_dir,1)/stage.ji))
$(eval $(call wasi_image_stage,3,$(call wasi_stage_dir,3),$(call wasi_stage_module,2),$(call wasi_stage_dir,2)/stage.ji))

# Stage 4 runs Base's image program, base/sysimg.jl, in the stage 3 producer with the arguments
# the native build passes it and the build settings of an image without standard libraries
# (contrib/wasm-image/base-settings.jl). The guest's source tree holds Make's generated Base
# files at build/base and the frontend packages beside Compiler, where those arguments name them.
# The base collector then compiles the frontend roots of this width (frontend-roots-ARCH.txt).
WASI_IMAGE_BASE_BATCH ?= 8
# 1: stages 4 and 5 also compile every specialization their build called that no earlier stage compiled
# (contrib/wasm-image/held.jl); 0: those keep the boxed code.
WASI_IMAGE_HELD ?= 1
ifeq (,$(filter 0 1,$(WASI_IMAGE_HELD)))
$(error WASI_IMAGE_HELD must be 0 or 1)
endif
wasi_held_sources := $(if $(filter 1,$(WASI_IMAGE_HELD)),held.jl)
wasi_base_generated := $(addprefix $(BUILDROOT)/base/,build_h.jl version_git.jl pcre_h.jl errno_h.jl \
	features_h.jl file_constants.jl uv_constants.jl)
wasi_frontend_names := JuliaSyntax JuliaLowering
wasi_frontend_dir = $(or $(realpath $(build_datarootdir)/julia/$1),$(JULIAHOME)/$1)
wasi_frontend_sources = $(call wasi_frontend_dir,$1)/Project.toml \
	$(shell find $(call wasi_frontend_dir,$1)/src -type f -name '*.jl')
wasi_base_sources := $(shell find $(JULIAHOME)/base -type f -name '*.jl') $(JULIAHOME)/VERSION
wasi_base_compiler_sources := $(shell find $(wasi_seed_compiler)/src -type f -name '*.jl')
wasi_base_roots := frontend-roots-$(ARCH).txt
$(eval $(call wasi_collect_stage,4,base $(wasi_collect_guest_dir)/$(wasi_base_roots) $(WASI_IMAGE_BASE_BATCH) \
	$(wasi_collect_guest_dir)/base-settings.jl $(WASI_IMAGE_SOURCE_ROOT)/base/sysimg.jl \
	--buildroot ../../../build/base/ --dataroot ../../,base.jl $(wasi_held_sources) $(wasi_base_roots) base-settings.jl))
wasi_stage_4_sources += $(wasi_base_sources) $(wasi_base_generated) $(wasi_base_compiler_sources) \
	$(foreach p,$(wasi_frontend_names),$(call wasi_frontend_sources,$p))
wasi_stage_4_guest_sources += $(patsubst $(JULIAHOME)/%,$(WASI_IMAGE_SOURCE_ROOT)/%,$(wasi_base_sources)) \
	$(patsubst $(BUILDROOT)/%,$(WASI_IMAGE_ROOT)/build/%,$(wasi_base_generated)) \
	$(patsubst $(wasi_seed_compiler)/%,$(WASI_IMAGE_SOURCE_ROOT)/Compiler/%,$(wasi_base_compiler_sources)) \
	$(foreach p,$(wasi_frontend_names),$(patsubst $(call wasi_frontend_dir,$p)/%,$(WASI_IMAGE_SOURCE_ROOT)/$p/%, \
		$(call wasi_frontend_sources,$p)))
wasi_stage_4_source_dirs += $(foreach f,$(wasi_base_generated),"--copy=$f::build/base/$(notdir $f)") \
	$(foreach p,$(wasi_frontend_names),"--copy=$(call wasi_frontend_dir,$p)::share/julia/$p")
wasi_stage_4_mounts += $(wasi_stage_0_mounts)
ifneq (,$(wasi_held_sources))
wasi_stage_4_mounts += --env=WASI_IMAGE_HELD=1
endif
$(eval $(call wasi_image_stage,4,$(call wasi_stage_dir,4),$(call wasi_stage_module,3),$(call wasi_stage_dir,3)/stage.ji))

# The image fixture: a few methods of a program run in the seed producer, boxed or inferred
# with the collector's functions (contrib/wasm-image/image-fixture.jl).
wasi_fixture_dir := $(wasi_work)/fixture
wasi_stage_fixture_program := $(wasi_collect_dir)/image-fixture.jl
wasi_stage_fixture_sources := $(wasi_collect_dir)/collector.jl $(wasi_collect_dir)/base.jl
wasi_stage_fixture_guest_program := $(wasi_collect_guest_dir)/image-fixture.jl
wasi_stage_fixture_guest_sources := $(wasi_collect_guest_dir)/image-fixture.jl $(wasi_collect_guest_dir)/collector.jl $(wasi_collect_guest_dir)/base.jl
wasi_stage_fixture_source_dirs := $(wasi_stage_0_source_dirs)
wasi_stage_fixture_mounts := $(wasi_collect_mount)
wasi_stage_fixture_runner_flags := $(WASI_IMAGE_RUNNER_FLAGS)
wasi_stage_fixture_args := $(wasi_collect_guest_dir)/collector.jl $(wasi_collect_guest_dir)/base.jl
$(eval $(call wasi_image_stage,fixture,$(wasi_fixture_dir),$(call wasi_stage_module,0),$(call wasi_stage_dir,0)/stage.ji))

# Arguments: stage directory, goal, boot program and its arguments, further commands, and the boot
# runner if not the seed's.
# The check boots the stage's image in a compiler-free command and has invalid member sets rejected.
define wasi_stage_check
$1/check/julia.wasm: $1/julia.wasm $(call wasi_missing_sides,$1/check) | $1/logs/$(ARCH)
	+$$(if $$(wasi_stage_dry_run),,$(wasi_stage_run) link "$1" "$1/logs/$(ARCH)/check-link.log") \
		$$(MAKE) $$(QUIET_MAKE) $$(if $$(wasi_stage_dry_run),-o "$1/emitted/manifest.json" -o "$1/emitted/") \
		wasm-command JULIACODEGEN=none WASI_MODE=$(WASI_MODE) WASI_IMAGE_STAGE_DIR="$1/check" \
		WASI_IMAGE_MANIFEST="$1/emitted/manifest.json" WASI_IMAGE_OBJECTS= WASI_FFI_SOURCE_LIST=

.PHONY: $2-graph
$2-graph: $1/check/julia.wasm
	cd "$(JULIAHOME)/base" && $(wasi_stage_run) boot "$1" "$1/logs/$(ARCH)/boot.log" \
		$(SHELL) -ec $(call shell_escape,$(or $5,$(wasi_seed_boot_runner)) "$1/check/julia.wasm" --compile=min -- $3; \
		"$(WASI_NODE)" "$(wasi_collect_dir)/seed-manifest.mjs" \
		"$(wasi_image_tool)" $(ARCH) "$(wasi_layout)" "$1/emitted/manifest.json"$(if $4,; $4))
	cat "$1/logs/$(ARCH)/boot.log"
endef
wasi_stage_boot := "$(wasi_collect_dir)/image-stage.jl"
$(eval $(call wasi_stage_check,$(call wasi_stage_dir,1),check-wasm-lowered,$(wasi_stage_boot) lowered))
$(eval $(call wasi_stage_check,$(call wasi_stage_dir,2),check-wasm-kernel,$(wasi_stage_boot) kernel))
$(eval $(call wasi_stage_check,$(call wasi_stage_dir,3),check-wasm-compiler,$(wasi_stage_boot) compiler \
	"$(wasi_collect_dir)/kernel-roots.jl" "$(wasi_collect_dir)/collector.jl"))
# The Base image runs as the installed command does: its directory is the build's bin directory, so
# the standard libraries are found where an installation keeps them. It prints exactly 2 for
# println(1+1) with the default options, and runs inference compiled (image-base.jl).
wasi_base_dir := $(call wasi_stage_dir,4)
wasi_base_boot_runner = $(wasi_seed_boot_runner) --argv0="$(abspath $(build_bindir))/julia"
$(eval $(call wasi_stage_check,$(wasi_base_dir),check-wasm-base,"$(wasi_collect_dir)/image-base.jl" \
	"$(abspath $(build_datarootdir))/julia/stdlib/v$(JULIA_MAJOR_VERSION).$(JULIA_MINOR_VERSION)" \
	"$(wasi_collect_dir)/$(wasi_base_roots)", \
	out=$$$$($(wasi_base_boot_runner) "$(wasi_base_dir)/check/julia.wasm" -e 'println(1+1)'); \
	printf 'base boot: println(1+1) printed %s\n' "$$$$out"; test "$$$$out" = 2,$(wasi_base_boot_runner)))
$(eval $(call wasi_stage_check,$(wasi_fixture_dir),check-wasm-image-fixture,"$(wasi_collect_dir)/image-fixture-check.jl", \
	$(WASI_PYTHON) "$(wasi_collect_dir)/image-publish.py" "$(wasi_stage_helper)" "$(wasi_fixture_dir)" \
	"$(JULIAHOME)" "$(wasi_seed_compiler)" "$(wasi_image_tool)" "$(wasi_layout)" $(ARCH) \
	"$(WASI_IMAGE_FEATURES)" $(WASI_IMAGE_OPTLEVEL)))

.PHONY: wasm-lowered-graph wasm-kernel-graph wasm-compiler-graph wasm-base-graph wasm-image-fixture-graph
wasm-lowered-graph: $(call wasi_stage_module,1)
wasm-kernel-graph: $(call wasi_stage_module,2)
wasm-compiler-graph: $(call wasi_stage_module,3)
wasm-base-graph: $(call wasi_stage_module,4)
wasm-image-fixture-graph: $(wasi_fixture_dir)/julia.wasm

ifneq (,$(filter wasm-image wasm-image-manifest check-wasm-image wasm-image-graph wasm-image-manifest-graph \
		check-wasm-image-graph wasm-image-preflight-graph wasm-image-emit-graph wasm-image-emit-staged-graph,$(MAKECMDGOALS)))
include $(SRCDIR)/wasm-image-stdlib.mk
endif

# One locked submake builds every requested stage goal.
.PHONY: $(wasi_image_stage_goals) wasm-image-stages
$(wasi_image_stage_goals): wasm-image-stages
wasm-image-stages:
	+$(if $(wasi_stage_dry_run),,$(wasi_stage_run) lock "$(wasi_work)") $(MAKE) $(QUIET_MAKE) \
		$(addsuffix -graph,$(or $(filter $(wasi_image_stage_goals),$(MAKECMDGOALS)),wasm-compiler))

else
wasi_stage_top := $(addprefix julia-,$(filter wasm-%,$(wasi_image_stage_goals))) \
	$(filter check-%,$(wasi_image_stage_goals))
wasi_stage_repro := check-wasm-stages-reproducible
.PHONY: $(wasi_stage_top) $(wasi_stage_repro) julia-wasm-image-stages
ifeq ($(JULIACODEGEN)_$(WASM_RUNTIME_CODEGEN),LLVM_0)
# Without WASI_LLVM_PREFIX the producer's dependencies include a source build of target LLVM.
ifneq (,$(and $(filter $(wasi_stage_top) $(wasi_stage_repro),$(MAKECMDGOALS)),$(if $(strip $(WASI_LLVM_PREFIX)),,1)))
$(error The WASI image stages need WASI_LLVM_PREFIX set to an LLVM installation for $(XC_HOST); \
	see doc/src/devdocs/build/wasi.md)
endif
$(wasi_stage_top): julia-wasm-image-stages
# Base reads Make's generated Base files and the frontend packages; its check finds the staged
# standard libraries.
ifneq (,$(filter julia-wasm-base check-wasm-base julia-wasm-image julia-wasm-image-manifest check-wasm-image,$(MAKECMDGOALS)))
julia-wasm-image-stages: julia-base $(TOP_LEVEL_PKG_LINK_TARGETS) julia-stdlib
endif
# Each request takes the build directory's lock, so seed goals requested alongside run first.
julia-wasm-image-stages: julia-wasm-build $(build_datarootdir)/julia/Compiler \
		| $(filter julia-wasm-seed check-wasm-seed,$(MAKECMDGOALS))
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli \
		$(patsubst julia-%,%,$(or $(filter $(wasi_stage_top),$(MAKECMDGOALS)),julia-wasm-compiler)) \
		WASI_MODE=$(JULIA_BUILD_MODE) WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS=

# Two fresh builds of stages 0 to 3 at the same paths compare byte for byte. A failed comparison
# keeps both builds.
$(wasi_stage_repro): julia-wasm-build $(build_datarootdir)/julia/Compiler \
		| $(filter julia-wasm-seed check-wasm-seed $(wasi_stage_top),$(MAKECMDGOALS))
	+@set -eu; \
	dir=$$(mktemp -d "$(BUILDROOT)/stages-repro.XXXXXX"); \
	trap 'rm -rf -- "$$dir"' EXIT; \
	for run in 1 2; do \
		printf 'Building WASI stages 0 to 3, run %s of 2\n' "$$run"; \
		$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-compiler WASI_MODE=$(JULIA_BUILD_MODE) \
			WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= "wasi_stage_dir=$$dir/stage\$$1"; \
		if [ "$$run" = 1 ]; then \
			mkdir "$$dir/first"; \
			for n in 0 1 2 3; do mv "$$dir/stage$$n" "$$dir/first/"; done; \
		else \
			for n in 0 1 2 3; do \
				for file in stage.ji stage.a emitted/manifest.json emitted/members.list julia.wasm $(addsuffix .wasm,$(wasi_side_libs)); do \
					if cmp "$$dir/first/stage$$n/$$file" "$$dir/stage$$n/$$file"; then :; else \
						status=$$?; \
						trap - EXIT; \
						printf 'WASI stage %s comparison failed. Stages retained at:\n  %s\n  %s\n' \
							"$$n" "$$dir/first" "$$dir" >&2; \
						exit "$$status"; \
					fi; \
				done; \
			done; \
		fi; \
	done; \
	printf '%s\n' 'WASI stage 0 to 3 artifacts match byte for byte'
else ifneq ($(filter none_0 LLVM_1,$(JULIACODEGEN)_$(WASM_RUNTIME_CODEGEN)),)
$(wasi_stage_top): wasm-image-producer-goals
$(wasi_stage_repro):
	@echo "$@ requires a build directory with JULIACODEGEN=LLVM" >&2; exit 1
else
$(wasi_stage_top) $(wasi_stage_repro):
	@echo "$@ requires a build directory with JULIACODEGEN=LLVM" >&2; exit 1
endif
.PHONY: julia-wasm-seed check-wasm-seed
ifeq ($(JULIACODEGEN)_$(WASM_RUNTIME_CODEGEN),LLVM_0)
julia-wasm-seed: julia-wasm-build $(build_datarootdir)/julia/Compiler
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-seed \
		WASI_MODE=$(JULIA_BUILD_MODE) WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS=
check-wasm-seed: julia-wasm-seed
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli $@ \
		WASI_MODE=$(JULIA_BUILD_MODE) WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS=
else ifneq ($(filter none_0 LLVM_1,$(JULIACODEGEN)_$(WASM_RUNTIME_CODEGEN)),)
julia-wasm-seed check-wasm-seed: wasm-image-producer-goals
else
julia-wasm-seed check-wasm-seed:
	@echo "$@ requires a build directory with JULIACODEGEN=LLVM" >&2; exit 1
endif
endif

ifndef wasi_output
.PHONY: check-wasm-seed-reproducible
ifeq ($(JULIACODEGEN),LLVM)
ifeq (,$(findstring n,$(filter-out --%,$(firstword $(MAKEFLAGS)))))
check-wasm-seed-reproducible: julia-wasm-build $(build_datarootdir)/julia/Compiler
	+@set -eu; \
	dir=$$(mktemp -d "$(BUILDROOT)/seed-repro.XXXXXX"); \
	trap 'rm -rf -- "$$dir"' EXIT; \
	for run in 1 2 3; do \
		printf 'Building WASI seed %s of 3\n' "$$run"; \
		runner=$(call shell_escape,$(WASI_RUNNER)); \
		if [ "$$run" = 3 ]; then runner="$$runner --dir=\"$(BUILDROOT)\""; fi; \
		$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-seed WASI_MODE=$(JULIA_BUILD_MODE) \
			WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= "wasi_stage_dir=$$dir/stage" \
			"WASI_RUNNER=$$runner"; \
		if [ "$$run" = 1 ]; then \
			mv "$$dir/stage" "$$dir/first"; \
		else \
			for file in stage.ji stage.a emitted/manifest.json julia.wasm $(addsuffix .wasm,$(wasi_side_libs)); do \
				if cmp "$$dir/first/$$file" "$$dir/stage/$$file"; then :; else \
					status=$$?; \
					trap - EXIT; \
					printf 'WASI seed comparison failed on run %s. Stages retained at:\n  %s\n  %s\n' \
						"$$run" "$$dir/first" "$$dir/stage" >&2; \
					exit "$$status"; \
				fi; \
			done; \
			rm -rf -- "$$dir/stage"; \
		fi; \
	done; \
	printf '%s\n' 'WASI seed artifacts match byte for byte'
else
check-wasm-seed-reproducible:
	@echo 'Rebuild and compare three fresh WASI seed stages'
endif
else
check-wasm-seed-reproducible:
	@echo "$@ requires a build directory with JULIACODEGEN=LLVM" >&2; exit 1
endif
endif
