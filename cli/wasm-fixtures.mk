# This file is a part of Julia. License is MIT: https://julialang.org/license

WASI_FIXTURE_DIR ?= $(abspath $(BUILDDIR)/wasm-fixtures-$(WASI_MODE))
fixture_dir := $(abspath $(WASI_FIXTURE_DIR))
fixture_host := $(wasi_host_dir)
fixture_src := $(fixture_host)/test
fixture_rules := $(SRCDIR)/wasm-fixtures.mk $(SRCDIR)/wasm.mk $(SRCDIR)/Makefile $(JULIAHOME)/Make.inc

ifneq ($(strip $(WASI_FIXTURE_ARCH)),)
ifneq ($(WASI_FIXTURE_ARCH),$(ARCH))
$(error WASI fixture requires $(WASI_FIXTURE_ARCH), but this build targets $(ARCH))
endif
endif

include $(JULIAHOME)/deps/libuv.version
fixture_uv := $(or $(SRCCACHE),$(JULIAHOME)/deps/srccache)/libuv-$(LIBUV_WASI_SHA1)
fixture_uv_host := $(fixture_uv)/src/unix/wasi-host.h
fixture_host_module := $(shell sed -n 's/^#define JL_WASM_HOST_MODULE "\([A-Za-z0-9_]*\)".*/\1/p' $(JULIAHOME)/src/wasm-host.h)
fixture_uv_flags := -I$(dir $(fixture_uv_host)) -DUV_WASI_HOST_MODULE=\"$(fixture_host_module)\"
fixture_cflags := -I$(JULIAHOME)/src $(LOADER_CFLAGS) $(CFLAGS) $(JL_CFLAGS) -O2
fixture_julia_flags := -Wno-nullability-completeness -DJL_LIBRARY_STATIC -DJL_DISABLE_LIBUNWIND
fixture_inputs := $(build_includedir)/uv.h
fixture_libuv := $(call wasi_archives,uv)

fixture_uv_mains := t1-loop t2-fs t3-tty t4-net t5-spawn t8-modes t9-dup t10-paths t11-teardown \
	t12-interrupt t13-exepath t14-suspend t15-sockets t17-signals t18-output fs-event-nowait web-signals
fixture_io := $(fixture_uv_mains) t6-abi t16-spawn-fds child-output pipe-relay
fixture_mapping := file-mapping web-file-mapping
fixture_libc := t7-module t7-two process-limits fatal-stack-task
fixture_core := sockets-core gc-ceiling signal-watch signal-exit task-memory
fixture_jit := jit-methods jit-worlds jit-tier jit-ffi
fixture_image := embed-image jit-lean $(fixture_jit)
fixture_embedding := embed-core $(fixture_image)
fixture_standalone := $(fixture_io) $(fixture_mapping) $(fixture_libc) libuv-tests
fixture_names := $(fixture_standalone) $(fixture_core) $(fixture_embedding)

fixture_source = $(or $(fixture_source_$1),$(fixture_src)/$1.c)
fixture_source_t7-two := $(fixture_src)/t7-module.c
fixture_source_signal-watch := $(fixture_src)/t19-signal-watch.c
fixture_source_signal-exit := $(fixture_src)/t20-signal-exit.c
fixture_source_gc-ceiling := $(fixture_src)/gc-ceiling/probe.c
fixture_source_task-memory := $(fixture_src)/task-memory/probe.c
fixture_source_web-signals := $(fixture_src)/web/signals.c
fixture_source_web-file-mapping := $(fixture_src)/web/file-mapping.c
fixture_source_fatal-stack-task := $(fixture_src)/web/fatal-stack-task.c
fixture_source_libuv-tests := $(fixture_src)/libuv-runner.c
fixture_source_embed-core = $(WASI_FIXTURE_SOURCE)
fixture_source_embed-image = $(WASI_FIXTURE_SOURCE)
fixture_source_jit-tier := $(fixture_src)/guest-jit-tier/main.c
fixture_source_jit-lean := $(fixture_src)/guest-jit-link/main.c
fixture_source_jit-methods := $(fixture_source_jit-lean)
fixture_source_jit-worlds := $(fixture_src)/guest-jit-worlds/main.c
fixture_source_jit-ffi := $(fixture_src)/guest-jit-ffi/main.c

fixture_goals := $(addprefix wasm-fixture-,$(fixture_names))
.PHONY: $(fixture_goals) check-wasm-sockets check-wasm-gc-ceiling wasm-fixture-libuv-test-objects wasm-fixture-libuv-source
wasm-fixture-libuv-source:
	@printf '%s\n' "$(fixture_uv)"
$(fixture_goals): wasm-fixture-%: $(fixture_dir)/%.wasm

fixture_config_vars := ARCH JULIACODEGEN CC CXX fixture_cflags fixture_jit_cxxflags WASI_FIXTURE_SOURCE \
	WASI_BASELINE_HEADERS WASI_LLVM_INCDIR wasi_command_flags wasi_emulated_flags
$(fixture_dir)/config: wasm-link-config-force
	@mkdir -p "$(@D)"
	@printf '%s\n' $(foreach v,$(fixture_config_vars),$(call shell_escape,$($v))) > "$@.tmp"
	@cmp -s "$@.tmp" "$@" && rm -f "$@.tmp" || mv "$@.tmp" "$@"

fixture_mains := $(addprefix $(fixture_dir)/obj/,$(addsuffix .o,$(fixture_names) core-image))
.SECONDEXPANSION:
$(fixture_mains): $(fixture_dir)/obj/%.o: $$(call fixture_source,$$*) $(fixture_rules) $(fixture_dir)/config
	@mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CC) $(fixture_cflags) $(fixture_flags) -MMD -MP -MF "$(@:.o=.d)" -c "$<" -o "$@")
-include $(wildcard $(fixture_dir)/obj/*.d)

$(addprefix $(fixture_dir)/obj/,$(addsuffix .o,$(fixture_io) $(fixture_mapping) $(fixture_core) $(fixture_embedding) libuv-tests core-image)): $(fixture_inputs)
$(addprefix $(fixture_dir)/obj/,$(addsuffix .o,$(fixture_uv_mains))): $(fixture_uv_host) $(JULIAHOME)/src/wasm-host.h
$(addprefix $(fixture_dir)/obj/,$(addsuffix .o,$(fixture_uv_mains))): fixture_flags = $(fixture_uv_flags)
$(fixture_dir)/obj/t7-two.o: fixture_flags := -DSECOND_MODULE='"third_host"'
$(addprefix $(fixture_dir)/obj/,$(addsuffix .o,$(fixture_core) embed-core core-image)): fixture_flags := $(fixture_julia_flags) -DJL_LIBRARY_EXPORTS_INTERNAL -DJL_NO_LLVM
$(addprefix $(fixture_dir)/obj/,$(addsuffix .o,$(fixture_image))): fixture_flags = $(fixture_julia_flags) -DJL_LIBRARY_EXPORTS_INTERNAL \
	$(if $(wasi_codegen),-isystem $(WASI_LLVM_INCDIR),-DJL_NO_LLVM)
$(fixture_dir)/obj/jit-methods.o: fixture_flags += -DCHECK_RUNTIME_CODEGEN
# The baseline headers rebuild the lean main against another tree for comparison.
$(fixture_dir)/obj/jit-lean.o: fixture_cflags := -I$(JULIAHOME)/src $(foreach dir,$(WASI_BASELINE_HEADERS),-I$(dir) -I$(dir)/support -I$(dir)/flisp) $(fixture_cflags)

fixture_jit_cxxflags := $(JCPPFLAGS) $(JCXXFLAGS) $(CXXFLAGS) $(JL_CXXFLAGS) \
	$(addprefix -I,$(BUILDROOT)/src $(wasi_src) $(wasi_src)/support $(wasi_src)/flisp $(build_includedir) $(WASI_LLVM_INCDIR)) \
	$(fixture_julia_flags) -Wno-return-type-c-linkage -DJL_LIBRARY_EXPORTS_CODEGEN -DJL_NO_JIT -std=c++17 -O2
$(fixture_dir)/obj/tier.o: $(fixture_src)/guest-jit-tier/tier.cpp $(fixture_dir)/config $(fixture_rules) $(fixture_inputs) | $(WASI_LLVM_PREFIX_CHECK)
	@mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CXX) $(fixture_jit_cxxflags) -MMD -MP -MF "$(@:.o=.d)" -c "$<" -o "$@")
$(fixture_dir)/obj/methods.o: $(fixture_src)/guest-jit-link/methods.cpp
$(fixture_dir)/obj/worlds.o: $(fixture_src)/guest-jit-worlds/worlds.cpp
$(fixture_dir)/obj/eh.o: $(fixture_src)/guest-jit-eh/eh.cpp
$(fixture_dir)/obj/ffi.o: $(fixture_src)/guest-jit-ffi/ffi.cpp
$(addprefix $(fixture_dir)/obj/,methods.o worlds.o eh.o ffi.o): $(fixture_dir)/config $(fixture_rules) $(fixture_inputs) | $(WASI_LLVM_PREFIX_CHECK)
	@mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CXX) $(fixture_jit_cxxflags) -MMD -MP -MF "$(@:.o=.d)" -c "$(firstword $(filter %.cpp,$^))" -o "$@")

fixture_control := $(fixture_src)/guest-jit-link
fixture_control_dir := $(fixture_dir)/control
fixture_control_outputs := $(addprefix $(fixture_control_dir)/,control.o other-width.o unknown-reloc.o truncated.o bad-subsection.o bad-reloc-index.o oversized-module.o)
fixture_control_other := $(if $(filter wasm32,$(ARCH)),wasm64,wasm32)
fixture_control_cxxflags := $(fixture_jit_cxxflags) -fno-exceptions -fno-rtti -DNDEBUG
fixture_control_wasm := $(addprefix $(fixture_dir)/,jit-control.wasm jit-control-fixed.wasm)
.PHONY: wasm-fixture-jit-control
wasm-fixture-jit-control: $(fixture_control_wasm)
$(fixture_control_dir)/control.o $(fixture_control_dir)/other-width.o: $(fixture_control)/control-object.c $(fixture_rules) $(fixture_dir)/config
	@mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CC) $(fixture_cflags) $(fixture_flags) -c "$<" -o "$@")
$(fixture_control_dir)/other-width.o: fixture_flags := --target=$(fixture_control_other)-wasip1
$(addprefix $(fixture_control_dir)/,unknown-reloc.o truncated.o bad-subsection.o bad-reloc-index.o) &: \
		$(fixture_control_dir)/control.o $(fixture_control)/malformed-objects.py
	$(WASI_PYTHON) "$(fixture_control)/malformed-objects.py" "$<" "$(@D)"
$(fixture_control_dir)/oversized-module.o: $(fixture_control)/oversized-module.py $(fixture_dir)/config
	@mkdir -p "$(@D)"
	$(WASI_PYTHON) "$<" "$(patsubst wasm%,%,$(ARCH))" "$@"
$(fixture_dir)/obj/control.o: $(fixture_control)/control.cpp $(fixture_control_outputs)
$(fixture_dir)/obj/wasm-jit-link.o: $(wasi_src)/wasm-jit-link.cpp
$(fixture_dir)/obj/control.o $(fixture_dir)/obj/wasm-jit-link.o: $(fixture_dir)/config $(fixture_rules) \
		$(fixture_inputs) | $(WASI_LLVM_PREFIX_CHECK)
	@mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CXX) $(fixture_control_cxxflags) --embed-dir="$(fixture_control_dir)" -MMD -MP -MF "$(@:.o=.d)" -c "$(firstword $(filter %.cpp,$^))" -o "$@")

# Standalone commands have no Julia foreign calls and use libc's own signal
# handling. Only the mapping checks exercise the runtime's wrapped file I/O.
fixture_wrap_flag := -Wl,@$(wasi_wrap_response)
fixture_standalone_wasm := $(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_standalone)))
$(fixture_standalone_wasm): $(fixture_dir)/%.wasm: $(fixture_dir)/obj/%.o
$(fixture_dir)/obj/wasm-code-install.o: $(wasi_src)/wasm-code-install.c $(fixture_dir)/config $(fixture_rules)
	@mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CC) $(fixture_cflags) -MMD -MP -MF "$(@:.o=.d)" -c "$<" -o "$@")
$(fixture_control_wasm): $(fixture_dir)/obj/wasm-code-install.o $(fixture_dir)/obj/control.o $(fixture_dir)/obj/wasm-jit-link.o $(wasi_llvm_deps) | $(WASI_LLVM_PREFIX_CHECK)
# Both controls expose the table. The fixed control exercises table exhaustion.
$(fixture_dir)/jit-control.wasm: fixture_link_extra := -Wl,--export-table,--growable-table
$(fixture_dir)/jit-control-fixed.wasm: fixture_link_extra := -Wl,--export-table
$(fixture_standalone_wasm) $(fixture_control_wasm): private wasi_flags = \
	$(filter-out $(fixture_wrap_flag),$(wasi_command_flags)) $(fixture_link_extra)
$(fixture_standalone_wasm) $(fixture_control_wasm): private wasi_link_roots :=
$(fixture_standalone_wasm) $(fixture_control_wasm): private wasi_link_adapters :=
$(fixture_standalone_wasm) $(fixture_control_wasm): private wasi_inputs = \
	$(filter %.o %.obj,$(filter-out $(wasi_driver_inputs),$^)) \
	$(filter %.a,$(filter-out $(wasi_sdk) $(wasi_driver_inputs),$^)) $(wasi_emulated_flags)
$(fixture_standalone_wasm) $(fixture_control_wasm): $(wasi_sdk) $(wasi_driver_inputs) $(wasi_wrap_response)
	@$(call PRINT_LINK,$(wasi_link) -o "$@")

$(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_io) $(fixture_mapping) libuv-tests)): $(fixture_libuv)
$(fixture_dir)/process-limits.wasm: $(BUILDROOT)/src/sys.static$(if $(wasi_debug_suffix),.dbg.obj,.o)
$(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_mapping))): $(BUILDROOT)/src/wasi-mmap.static$(if $(wasi_debug_suffix),.dbg.obj,.o)
# An anonymous mapping of 128 MiB must fail inside the mapping fixture.
$(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_mapping))): fixture_link_extra := $(fixture_wrap_flag) -Wl,--max-memory=67108864

# The upstream libuv suite discovers tests that cannot compile or link on WASI.
fixture_uv_test_flags := -I$(fixture_uv)/test -w -include $(fixture_src)/libuv-test-wasi.h
$(fixture_dir)/obj/libuv-tests.o: fixture_flags := $(fixture_uv_test_flags)
fixture_uv_test_names := $(notdir $(basename $(wildcard $(fixture_uv)/test/test-*.c)))
fixture_uv_results := $(addprefix $(fixture_dir)/obj/,$(addsuffix .result,$(fixture_uv_test_names)))
# An empty result records a compiled test whose object is next to it.
fixture_uv_lost := $(foreach r,$(wildcard $(fixture_uv_results)),$(if $(file <$r),,$(if $(wildcard $(r:.result=.o)),,$r)))
$(fixture_uv_lost): wasm-link-config-force
wasm-fixture-libuv-test-objects: $(fixture_inputs) $(fixture_uv)/source-extracted $(fixture_uv_results)
$(fixture_dir)/obj/test-%.result: $(fixture_uv)/test/test-%.c $(fixture_dir)/config $(fixture_rules) \
		$(fixture_inputs) $(fixture_src)/libuv-test-wasi.h $(wildcard $(fixture_uv)/test/*.h) $(fixture_uv)/source-extracted
	@mkdir -p "$(@D)"
	@if $(CC) $(fixture_cflags) $(fixture_uv_test_flags) -MMD -MP -MF "$(@:.result=.d)" -MT "$@" \
			-c "$<" -o "$(@:.result=.o)" 2>"$@.tmp"; then \
		: > "$@"; \
	else \
		rm -f "$(@:.result=.o)"; \
		sed -n 's/.*error: /test-$*: compile: /p' "$@.tmp" | head -n 1 > "$@"; \
	fi
	@rm -f "$@.tmp"
$(fixture_dir)/libuv-test-objects: wasm-link-config-force
	@mkdir -p "$(@D)"
	@printf '%s\n' $(call shell_escape,$(WASI_LIBUV_TEST_OBJECTS)) > "$@.tmp"
	@cmp -s "$@.tmp" "$@" && rm -f "$@.tmp" || mv "$@.tmp" "$@"
$(fixture_dir)/libuv-tests.wasm: $(WASI_LIBUV_TEST_OBJECTS) $(fixture_dir)/libuv-test-objects

ifneq (,$(filter wasm-fixture-embed-core wasm-fixture-embed-image,$(MAKECMDGOALS)))
ifeq ($(strip $(WASI_FIXTURE_SOURCE)),)
$(error Set WASI_FIXTURE_SOURCE to the C fixture main)
endif
endif

# Core fixtures start with no serialized image. Image fixtures use the
# command's manifest verification or its relocated-object input.
$(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_core) embed-core)): fixture_image_args := \
	WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= wasi_image_error=
# Without either, an image fixture links the manifest of a bootstrap stage of the IR-only build
# WASI_JULIA_PRODUCER: the seed, or for jit-repl the library image. That build's stage goal builds
# it. The producer defaults to this build if it is the IR-only one, else to its managed producer.
WASI_JULIA_PRODUCER ?= $(if $(filter LLVM_0,$(JULIACODEGEN)_$(WASM_RUNTIME_CODEGEN)),$(BUILDROOT), \
	$(BUILDROOT)/wasm-bootstrap/$(ARCH)/$(JULIA_BUILD_MODE)/producer)
fixture_stage_manifest = $(abspath $(WASI_JULIA_PRODUCER))/cli/wasm-$(WASI_MODE)/stage$1/emitted/manifest.json
fixture_stage_goal_0 := julia-wasm-seed
fixture_stage_goal_5 := julia-wasm-image
ifeq ($(strip $(WASI_IMAGE_MANIFEST) $(WASI_IMAGE_OBJECTS)),)
fixture_stage_image = WASI_IMAGE_MANIFEST="$(call fixture_stage_manifest,$1)" WASI_IMAGE_OBJECTS=
fixture_stage_check = @test -f "$(call fixture_stage_manifest,$2)" || { printf '%s\n' \
	"$1 links $(call fixture_stage_manifest,$2), which make $(fixture_stage_goal_$2) builds." \
	"Build it, or set WASI_JULIA_PRODUCER, WASI_IMAGE_MANIFEST or WASI_IMAGE_OBJECTS." >&2; exit 1; }
endif
$(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_image))): fixture_image_args = $(call fixture_stage_image,0)
$(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_core) embed-core)): $(fixture_dir)/obj/core-image.o
$(fixture_dir)/jit-tier.wasm: $(fixture_dir)/obj/tier.o
$(fixture_dir)/jit-methods.wasm: $(fixture_dir)/obj/methods.o
$(fixture_dir)/jit-worlds.wasm: $(fixture_dir)/obj/worlds.o $(fixture_dir)/obj/eh.o

# The foreign-call fixture links its C oracles as a library of the module, libjitffi, with
# the driver entry points its Julia code calls (driver.h).
fixture_ffi := $(fixture_src)/guest-jit-ffi
fixture_ffi_work := $(fixture_dir)/jit-ffi
fixture_ffi_described := $(addprefix $(fixture_ffi_work)/jitffi.,functions data decl)
$(fixture_dir)/obj/jitffi.o: $(fixture_ffi)/jitffi.c $(fixture_ffi)/jitffi.h $(fixture_rules) $(fixture_dir)/config
	@mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CC) $(fixture_cflags) -c "$<" -o "$@")
$(fixture_ffi_work)/jitffi.functions: $(fixture_dir)/obj/jitffi.o $(fixture_dir)/obj/ffi.o $(wasi_ffi)
	@mkdir -p "$(@D)"
	{ $(WASI_PYTHON) $(wasi_ffi) symbols $(wasi_nm) $<; \
	  $(wasi_nm) --defined-only --format=just-symbols $(word 2,$^) | grep '^jitffi_'; } | LC_ALL=C sort -u > $@
$(fixture_ffi_work)/jitffi.data: $(fixture_dir)/obj/jitffi.o $(fixture_ffi)/ffi.jl $(fixture_ffi)/image.jl $(wasi_ffi)
	@mkdir -p "$(@D)"
	printf '%s\n' $(fixture_ffi)/ffi.jl $(fixture_ffi)/image.jl > $@.sources
	$(WASI_PYTHON) $(wasi_ffi) referenced-data $(wasi_readobj) $< --sources $@.sources > $@
$(fixture_ffi_work)/jitffi.decl: $(fixture_ffi_work)/jitffi.functions $(fixture_ffi)/jitffi.h $(fixture_ffi)/driver.h $(wasi_declare)
	$(wasi_declarations) --include jitffi.h --include driver.h -- $(wasi_cc_args) -I$(fixture_ffi) > $@
$(fixture_dir)/jit-ffi.wasm: $(fixture_dir)/obj/ffi.o $(fixture_dir)/obj/jitffi.o $(fixture_ffi_described)
$(fixture_dir)/jit-ffi.wasm: fixture_libraries := jitffi
$(addprefix $(fixture_dir)/,$(addsuffix .wasm,$(fixture_core) $(fixture_embedding))): $(fixture_dir)/%.wasm: $(fixture_dir)/obj/%.o wasm-link-config-force
	$(if $(filter $(fixture_image),$*),$(call fixture_stage_check,$*,0))
	$(if $(filter-out $(fixture_image),$*),$(if $(filter none,$(JULIACODEGEN)),,$(error $* requires JULIACODEGEN=none)))
	$(if $(filter $(fixture_jit),$*),$(if $(filter 1,$(WASM_RUNTIME_CODEGEN)),,$(error $* requires WASM_RUNTIME_CODEGEN=1)))
	+$(MAKE) $(QUIET_MAKE) wasm-command WASI_MODE=$(WASI_MODE) WASI_IMAGE_STAGE_DIR="$(fixture_dir)/$*" \
		WASI_COMMAND_OBJECT="$(fixture_dir)/obj/$*.o" wasi_output="$@" $(fixture_image_args) \
		wasi_fixture_objects="$(filter-out $(fixture_dir)/obj/$*.o,$(filter %.o,$^)) $(WASI_FIXTURE_OBJECTS)" wasi_fixture_wrap="$(WASI_FIXTURE_WRAP)" \
		wasi_fixture_libraries="$(fixture_libraries)"

# The command itself with the seed, for the foreign calls of an image's code (image-ffi.jl,
# run-checks.sh --image-ffi).
.PHONY: wasm-fixture-image-ffi
wasm-fixture-image-ffi: wasm-link-config-force
	$(call fixture_stage_check,image-ffi,0)
	+$(MAKE) $(QUIET_MAKE) wasm-command WASI_MODE=$(WASI_MODE) WASI_IMAGE_STAGE_DIR="$(fixture_dir)/image-ffi" \
		$(call fixture_stage_image,0)

# The command itself, with the given image: the compiler profile in a runtime-codegen build
# and the lean command in a build without codegen (guest-jit-repl/check-jit-repl.sh).
.PHONY: wasm-fixture-jit-repl
wasm-fixture-jit-repl: wasm-link-config-force
	$(call fixture_stage_check,jit-repl,5)
	+$(MAKE) $(QUIET_MAKE) wasm-command WASI_MODE=$(WASI_MODE) WASI_IMAGE_STAGE_DIR="$(fixture_dir)/jit-repl" \
		$(call fixture_stage_image,5)

check-wasm-sockets: wasm-fixture-sockets-core
	ln -sfn "$(fixture_dir)/sockets-core.wasm" "$(fixture_dir)/julia.wasm"
	cp "$(fixture_host)/launcher.sh" "$(fixture_dir)/julia"
	cd "$(JULIAHOME)/base" && NODE="$(WASI_NODE)" WASM_HOST="$(fixture_host)/run.mjs" "$(fixture_dir)/julia"

# The pass that keeps values live across a setjmp in memory (src/wasm-setjmp.cpp), alone on IR
# cases at this build's width, built and run on the build host against the toolchain's LLVM,
# which must have the major version of this tree's.
.PHONY: check-wasm-setjmp-values
check-wasm-setjmp-values:
	WIDTH=$(BINARY) LLVM_CONFIG="$(wasi_toolchain_bindir)/llvm-config" FILECHECK="$(wasi_toolchain_bindir)/FileCheck" \
		JULIA_SOURCE="$(JULIAHOME)" CXX="$(HOSTCXX)" "$(fixture_src)/setjmp-values/check.sh" - "$(fixture_dir)/setjmp-values"

check-wasm-gc-ceiling: wasm-fixture-gc-ceiling
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(fixture_host)/run.mjs" "$(fixture_dir)/gc-ceiling.wasm"
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(fixture_host)/run.mjs" "$(fixture_dir)/gc-ceiling.wasm" queue
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(fixture_host)/run.mjs" "$(fixture_dir)/gc-ceiling.wasm" registration
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(fixture_host)/run.mjs" "$(fixture_dir)/gc-ceiling.wasm" emergency
	cd "$(JULIAHOME)/base" && { "$(WASI_NODE)" "$(fixture_host)/run.mjs" "$(fixture_dir)/gc-ceiling.wasm" emergency-fatal 2>&1 || true; } | \
		grep -q "fatal: exception stack reserve exhausted"

$(fixture_goals) check-wasm-setjmp-values check-wasm-gc-ceiling check-wasm-sockets: | check-wasi-host
