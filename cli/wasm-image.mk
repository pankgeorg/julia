# This file is a part of Julia. License is MIT: https://julialang.org/license

ifdef wasi_output
# The runner receives a module followed by Julia's arguments, from base/.
WASI_RUNNER ?= $(WASI_NODE) --stack-size=16384 --wasm-stack-switching-stack-size=16384 \
	$(wasi_contrib)/wasi-host/run.mjs --dir=/ --env=JULIA_NUM_THREADS=1
WASI_IMAGE_FEATURES ?= +exception-handling,+tail-call
WASI_IMAGE_OPTLEVEL ?= 2
WASI_IMAGE_GUEST_FLAGS ?=

ifeq ($(wasi_image_tool),)
$(error Set WASI_JULIA_IMAGE to the native julia-image executable from a separate build)
endif

wasi_image_rules := $(SRCDIR)/wasm-image.mk
wasi_host_sources := $(wildcard $(wasi_contrib)/wasi-host/*.mjs)
wasi_runner_exe := $(shell command -v "$(firstword $(WASI_RUNNER))" 2>/dev/null)
wasi_stage_dir = $(wasi_work)/stage$1
wasi_stage_module = $(call wasi_stage_dir,$1)/julia.wasm
wasi_image_members := text\#0.o metadata.o sysimg.o heap.o

# Arguments: stage number, output directory, input module, optional input heap.
# Stages provide a program, its prerequisites, and options before and after the program.
define wasi_image_stage
$2:
	mkdir -p $$@

$2/guest-config: wasm-link-config-force | $2
	@printf '%s\n' $(call shell_escape,$(WASI_RUNNER) $(WASI_IMAGE_FEATURES) $(WASI_IMAGE_GUEST_FLAGS)) \
		$(call shell_escape,$3 $4 $(wasi_stage_$1_flags) $(wasi_stage_$1_program) $(wasi_stage_$1_args)) > $$@.tmp
	@cmp -s $$@.tmp $$@ && rm -f $$@.tmp || mv $$@.tmp $$@

$2/stage.a $2/stage.ji &: $3 $4 $(wasi_stage_$1_program) $(wasi_stage_$1_deps) \
		$(wasi_image_rules) $(wasi_host_sources) $(wasi_runner_exe) $2/guest-config | $2
	rm -f "$2/stage.a.tmp" "$2/stage.ji.tmp"
	cd "$(JULIAHOME)/base" && $(WASI_RUNNER) "$3" $(if $4,-J "$4") \
		--compile=min -C "native,$(WASI_IMAGE_FEATURES)" --startup-file=no \
		--compress-sysimage=no --warn-overwrite=yes --depwarn=error -g1 -O1 \
		$(WASI_IMAGE_GUEST_FLAGS) $(wasi_stage_$1_flags) \
		--output-unopt-bc "$2/stage.a.tmp" --output-ji "$2/stage.ji.tmp" \
		"$(wasi_stage_$1_program)" $(wasi_stage_$1_args)
	test -s "$2/stage.a.tmp" && test -s "$2/stage.ji.tmp"
	mv "$2/stage.a.tmp" "$2/stage.a"
	mv "$2/stage.ji.tmp" "$2/stage.ji"

$2/emitter-config: wasm-link-config-force | $2
	@printf '%s\n' $(call shell_escape,$(ARCH) $(wasi_image_tool) $(WASI_IMAGE_FEATURES) $(WASI_IMAGE_OPTLEVEL)) > $$@.tmp
	@cmp -s $$@.tmp $$@ && rm -f $$@.tmp || mv $$@.tmp $$@

$2/emitted/manifest.json $$(addprefix $2/emitted/,$$(wasi_image_members)) &: \
		$2/stage.a $2/stage.ji $(wasi_layout) $(wasi_image_tool) $2/emitter-config $(wasi_image_rules)
	rm -rf "$2/emitted.tmp"
	"$(wasi_image_tool)" emit --runtime-layout "$(wasi_layout)" --heap "$2/stage.ji" \
		$(ARCH)-unknown-wasip1 generic "$(WASI_IMAGE_FEATURES)" $(WASI_IMAGE_OPTLEVEL) 0 \
		"$2/stage.a" "$2/emitted.tmp" object
	"$(wasi_image_tool)" verify "$2/emitted.tmp/manifest.json" $(ARCH) "$(wasi_layout)" > /dev/null
	rm -rf "$2/emitted"
	mv "$2/emitted.tmp" "$2/emitted"

$2/julia.wasm: $2/emitted/manifest.json $$(addprefix $2/emitted/,$$(wasi_image_members)) \
		$$(wildcard $2/emitted $2/emitted/*.o) $(wasi_output) $(wasi_image_rules) $(wasi_contrib)/link-wasm-image.sh
	+$$(MAKE) $$(QUIET_MAKE) wasm-command WASI_MODE=$(WASI_MODE) \
		WASI_IMAGE_STAGE_DIR="$2" WASI_IMAGE_MANIFEST="$2/emitted/manifest.json" WASI_IMAGE_OBJECTS=
endef

wasi_stage_0_program := $(JULIAHOME)/base/Base_compiler.jl
wasi_stage_0_deps := $(filter $(JULIAHOME)/base/% $(JULIAHOME)/Compiler/%,$(wasi_julia_sources)) $(JULIAHOME)/VERSION
wasi_stage_0_flags := --output-wasm-seed
wasi_stage_0_args := --dataroot "$(build_datarootdir)/" --compiler-preinfer no

$(eval $(call wasi_image_stage,0,$(call wasi_stage_dir,0),$(wasi_output)))

wasi_seed_manifest := $(call wasi_stage_dir,0)/emitted/manifest.json
wasi_seed_check_module := $(call wasi_stage_dir,0)/check/julia.wasm

$(wasi_seed_check_module): $(call wasi_stage_module,0)
	+$(MAKE) $(QUIET_MAKE) wasm-command JULIACODEGEN=none WASI_MODE=$(WASI_MODE) \
		WASI_IMAGE_STAGE_DIR="$(@D)" WASI_IMAGE_MANIFEST="$(wasi_seed_manifest)" WASI_IMAGE_OBJECTS=

.PHONY: wasm-seed check-wasm-seed
wasm-seed: $(call wasi_stage_module,0)
check-wasm-seed: $(wasi_seed_check_module)
	cd "$(JULIAHOME)/base" && $(WASI_RUNNER) "$(wasi_seed_check_module)" \
		--compile=min "$(wasi_contrib)/wasi-host/test/seed.jl"
	"$(WASI_NODE)" "$(wasi_contrib)/wasi-host/test/seed-manifest.mjs" \
		"$(wasi_image_tool)" $(ARCH) "$(wasi_layout)" "$(wasi_seed_manifest)"
else
.PHONY: julia-wasm-seed check-wasm-seed
ifeq ($(JULIACODEGEN),LLVM)
julia-wasm-seed: julia-wasm-build $(build_datarootdir)/julia/Compiler
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-seed \
		WASI_MODE=$(JULIA_BUILD_MODE) WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS=
check-wasm-seed: julia-wasm-seed
	+$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli $@ \
		WASI_MODE=$(JULIA_BUILD_MODE) WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS=
else
julia-wasm-seed check-wasm-seed:
	@echo "$@ requires a build directory with JULIACODEGEN=LLVM" >&2; exit 1
endif
endif

ifdef wasi_output
$(addprefix $(call wasi_stage_dir,0)/,stage.a stage.ji): private export JULIA_WASI_REPRODUCIBLE_SEED := 1
else
.PHONY: check-wasm-seed-reproducible
ifeq ($(JULIACODEGEN),LLVM)
check-wasm-seed-reproducible: julia-wasm-build $(build_datarootdir)/julia/Compiler
	+@set -eu; \
	dir=$$(mktemp -d "$(BUILDROOT)/seed-repro.XXXXXX"); \
	trap 'rm -rf -- "$$dir"' EXIT; \
	for run in 1 2 3; do \
		printf 'Building WASI seed %s of 3\n' "$$run"; \
		$(MAKE) $(QUIET_MAKE) -C $(BUILDROOT)/cli wasm-seed WASI_MODE=$(JULIA_BUILD_MODE) \
			WASI_IMAGE_STAGE_DIR= WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= "wasi_stage_dir=$$dir/stage"; \
		if [ "$$run" = 1 ]; then \
			mv "$$dir/stage" "$$dir/first"; \
		else \
			for file in stage.ji stage.a emitted/manifest.json julia.wasm; do \
				cmp "$$dir/first/$$file" "$$dir/stage/$$file"; \
			done; \
			rm -rf -- "$$dir/stage"; \
		fi; \
	done; \
	printf '%s\n' 'WASI seed artifacts match byte for byte'
else
check-wasm-seed-reproducible:
	@echo "$@ requires a build directory with JULIACODEGEN=LLVM" >&2; exit 1
endif
endif
