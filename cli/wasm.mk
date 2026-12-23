# This file is a part of Julia. License is MIT: https://julialang.org/license

WASI_MODE ?= $(JULIA_BUILD_MODE)
wasi_debug_suffix := $(if $(filter debug,$(WASI_MODE)),-debug)
wasi_codegen := $(filter LLVM,$(JULIACODEGEN))
wasi_build_suffix := $(if $(filter 1,$(WASM_RUNTIME_CODEGEN)),,$(if $(wasi_codegen),-build))
wasi_work := $(abspath $(or $(WASI_IMAGE_STAGE_DIR),$(BUILDDIR)/wasm-$(WASI_MODE)))
wasi_contrib := $(JULIAHOME)/contrib
wasi_ffi := $(wasi_contrib)/wasm-ffi-libraries.py
wasi_declare := $(wasi_contrib)/wasm-ffi-declarations.mjs
wasi_nm := $(WASI_TOOLCHAIN_PREFIX)llvm-nm
wasi_readobj := $(WASI_TOOLCHAIN_PREFIX)llvm-readobj

# Embedders may supply an entry object defining main and a static Julia runtime.
WASI_COMMAND_OBJECT ?= $(if $(wasi_debug_suffix),$(EXE_DOBJS),$(EXE_OBJS))
WASI_RUNTIME_ARCHIVE ?= $(build_libdir)/libjulia-internal$(wasi_debug_suffix).a
wasi_output := $(if $(WASI_IMAGE_STAGE_DIR),$(wasi_work)/julia.wasm,$(build_bindir)/julia$(wasi_build_suffix)$(wasi_debug_suffix).wasm)
wasi_runtime := $(if $(wasi_codegen),$(build_libdir)/libjulia-codegen$(wasi_debug_suffix).a) $(WASI_RUNTIME_ARCHIVE)
wasi_llvm_safe_prefix := $(wasi_llvm_make_path)
wasi_llvm := $(if $(wasi_codegen),$(addprefix $(WASI_LLVM_LIBDIR)/lib,$(addsuffix .a,$(LLVM_WASI_LIBS))))
ifeq ($(USE_SYSTEM_WASI_SDK),0)
wasi_sdk_dir := $(WASI_SYSROOT)/lib/$(XC_HOST)/
wasi_libc := $(wasi_sdk_dir)libc.a
wasi_driver_inputs := $(addprefix $(wasi_sdk_dir),crt1-command.o libc++.a libc++abi.a) \
	$(WASI_RESOURCE_DIR)/lib/$(ARCH)-unknown-wasip1/libclang_rt.builtins.a
wasi_pthread := $(filter wasm64,$(ARCH))
else
wasi_libc := $(shell $(CC) -print-file-name=libc.a)
wasi_sdk_dir := $(dir $(wasi_libc))
wasi_driver_inputs := $(wildcard $(addprefix $(wasi_sdk_dir),crt1-command.o libc++.a libc++abi.a)) \
	$(shell $(CC) -print-libgcc-file-name)
wasi_pthread := $(wildcard $(wasi_sdk_dir)libwasi-emulated-pthread.a)
endif
wasi_emulated := setjmp wasi-emulated-signal wasi-emulated-mman wasi-emulated-process-clocks wasi-emulated-getpid dl
# Some sysroots package the single-thread pthread implementation separately.
ifneq (,$(wasi_pthread))
wasi_emulated += wasi-emulated-pthread
endif
wasi_emulated_flags := $(addprefix -l,$(wasi_emulated))
wasi_sdk := $(addprefix $(wasi_sdk_dir)lib,$(addsuffix .a,$(wasi_emulated))) $(wasi_libc)
wasi_printscan := $(wasi_sdk_dir)libc-printscan-long-double.a

wasi_suitesparse := suitesparseconfig amd btf camd ccolamd colamd klu ldl \
	$(if $(filter 0,$(USE_GPL_LIBS)),,cholmod umfpack rbio spqr)
wasi_packages := uv utf8proc gmp mpfr pcre2-8 dSFMT curl ssl crypto z zstd picosat target_parsing git2 \
	blastrampoline openblas $(wasi_suitesparse)
wasi_c_packages := $(filter-out target_parsing,$(wasi_packages))
wasi_llvm_api := $(if $(wasi_codegen),LLVM)
wasi_libraries := julia libc $(wasi_c_packages) $(wasi_llvm_api)
wasi_archives = $(addprefix $(build_libdir)/lib,$(addsuffix .a,$1))
wasi_lib_aliases = $(or $(wasi_aliases_$1),lib$1)
wasi_aliases_julia := libjulia-internal,libjulia
wasi_aliases_libc := libc,liblibc
wasi_llvm_deps := $(wasi_llvm)
ifneq ($(WASI_LLVM_PREFIX_CHECK),)
# The prefix checker diagnoses missing archives. Track existing archives for relinks.
wasi_llvm_deps := $(wildcard $(wasi_llvm))
endif
wasi_link_deps := $(call wasi_archives,$(wasi_packages)) $(wasi_llvm_deps) $(wasi_sdk) $(wasi_printscan) $(wasi_driver_inputs)
ifneq ($(wasi_image_error),)
ifneq ($(filter wasm-command wasm-seed check-wasm-seed wasm-seed-graph check-wasm-seed-graph,$(MAKECMDGOALS)),)
$(error $(wasi_image_error))
endif
endif
# Direct input is one object the caller already relocated. A manifest verifies every member before relocation.
wasi_image := $(abspath $(WASI_IMAGE_OBJECTS))
wasi_image_tool := $(shell command -v "$(WASI_JULIA_IMAGE)" 2>/dev/null)
wasi_image_tools := $(foreach tool,$(AR) $(LD) $(WASI_NODE),$(shell command -v "$(tool)" 2>/dev/null))
wasi_layout := $(wasi_work)/runtime-layout.txt
.PHONY: wasm-runtime-layout
wasm-runtime-layout: $(wasi_layout)
$(wasi_layout): $(WASI_RUNTIME_ARCHIVE) $(wasi_contrib)/wasm-runtime-layout.sh \
		$(wasi_work)/image-config $(wasi_image_tools)
	$(wasi_contrib)/wasm-runtime-layout.sh "$(AR)" "$(LD)" "$(WASI_NODE)" $(ARCH) $< $(WASI_MODE) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@
ifneq ($(strip $(WASI_IMAGE_MANIFEST)),)
wasi_image := $(wasi_work)/image.o
wasi_manifest := $(abspath $(WASI_IMAGE_MANIFEST))
wasi_image_dir := $(dir $(wasi_manifest))
$(wasi_image): $(wasi_manifest) $(wasi_image_dir) $(wildcard $(wasi_image_dir)*.o) \
		$(wasi_layout) $(wasi_contrib)/link-wasm-image.sh $(wasi_image_tool) $(wasi_work)/image-config
	$(wasi_contrib)/link-wasm-image.sh "$(WASI_JULIA_IMAGE)" "$(LD)" $(ARCH) $(wasi_layout) $< $@
else ifneq ($(and $(wasi_codegen),$(if $(wasi_image),,1)),)
wasi_missing_image := $(wasi_work)/imageless.syms
$(wasi_missing_image): $(SRCDIR)/wasm.mk | $(wasi_work)
	printf '%s\n' jl_image_pointers jl_image_unpack jl_system_image_checksum jl_system_image_data jl_system_image_size > $@
endif

wasi_command_flags := $(JLDFLAGS) $(LDFLAGS) $(JL_LDFLAGS) -Wl,--fatal-warnings,--error-limit=0 \
	-Wl,--max-memory=$(WASI_MAX_MEMORY) $(addprefix -Wl$(COMMA)--export=,$(WASI_EXPORTS)) \
	$(if $(WASI_INITIAL_MEMORY),-Wl$(COMMA)--initial-memory=$(WASI_INITIAL_MEMORY))
wasi_flags := $(wasi_command_flags) $(addprefix -Wl$(COMMA)--wrap=,$(wasi_fixture_wrap)) \
	$(if $(wasi_missing_image),-Wl$(COMMA)--allow-undefined-file=$(wasi_missing_image))
ifeq ($(WASM_RUNTIME_CODEGEN),1)
wasi_flags += -Wl,--export-table,--growable-table,--export=__c_longjmp,--undefined=jl_wasm_compile_method
endif
wasi_inputs := $(WASI_COMMAND_OBJECT) $(wasi_fixture_objects) $(wasi_image) \
	-Wl,--whole-archive $(wasi_runtime) -Wl,--no-whole-archive \
	$(call wasi_archives,$(wasi_packages)) $(wasi_llvm) $(wasi_emulated_flags) $(wasi_printscan)
wasi_link_roots := -Wl,@$(wasi_work)/roots.rsp
wasi_link_adapters := $(wasi_work)/adapters.o
wasi_link = $(CXX) $(wasi_flags) $(wasi_link_roots) $(wasi_inputs) $(wasi_link_adapters)
wasi_generator_flags := $(JCPPFLAGS) $(JCFLAGS) $(CFLAGS) $(JL_CFLAGS) -O2

.PHONY: wasm-command wasm-link-config-force
.DELETE_ON_ERROR:
wasm-command: $(wasi_output)

$(wasi_work):
	mkdir -p $@

# Keep the link current when a command-line option or the ordered input list changes.
$(wasi_work)/config: wasi_config_vars := CXX wasi_flags wasi_inputs wasi_side_libs
$(wasi_work)/ffi-config: wasi_config_vars := CC CXX wasi_nm wasi_readobj WASI_NODE WASI_PYTHON wasi_runtime wasi_sdk wasi_generator_flags
$(wasi_work)/image-config: wasi_config_vars := AR LD WASI_NODE WASI_JULIA_IMAGE wasi_image_tool wasi_manifest
$(wasi_work)/config $(wasi_work)/ffi-config $(wasi_work)/image-config: wasm-link-config-force | $(wasi_work)
	@printf '%s\n' $(foreach v,$(wasi_config_vars),$(call shell_escape,$($v))) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

wasi_rules := $(SRCDIR)/wasm.mk $(SRCDIR)/Makefile $(JULIAHOME)/Make.inc \
	$(wasi_wrap_response) $(wasi_work)/ffi-config
wasi_functions := $(addprefix $(wasi_work)/,$(addsuffix .functions,$(wasi_libraries)))
wasi_wanted := $(addprefix $(wasi_work)/,$(addsuffix .decl,$(wasi_libraries)))
wasi_referenced_data := $(addprefix $(wasi_work)/,$(addsuffix .data,libc $(wasi_c_packages)))
# Keep the public data entries that have no literal Julia lookup.
wasi_public_data_gmp := __gmp_errno
wasi_public_data_dSFMT := dsfmt_global_data dsfmt_global_mexp
wasi_public_data_utf8proc := utf8proc_utf8class
$(wasi_work)/julia.functions $(wasi_work)/julia.data: $(wasi_runtime) $(wasi_ffi) $(wasi_rules) | $(wasi_work)
	$(WASI_PYTHON) $(wasi_ffi) symbols $(if $(filter %.data,$@),--data) $(wasi_nm) $(wasi_runtime) > $@
$(wasi_work)/libc.functions: $(wasi_sdk) $(wasi_ffi) $(wasi_rules) | $(wasi_work)
	$(WASI_PYTHON) $(wasi_ffi) symbols $(wasi_nm) $(wasi_sdk) > $@
ifneq ($(wasi_llvm_api),)
wasi_llvm_ir := $(addprefix $(WASI_LLVM_LIBDIR)/libLLVM,$(addsuffix .a,Core IRReader Analysis BitReader BitWriter))
$(wasi_work)/LLVM.functions: $(wasi_llvm_deps) $(wasi_ffi) $(wasi_rules) | $(wasi_work) $(WASI_LLVM_PREFIX_CHECK)
	$(WASI_PYTHON) $(wasi_ffi) symbols $(wasi_nm) $(wasi_llvm_ir) > $@.tmp
	grep '^LLVM' $@.tmp > $@
	rm -f $@.tmp
endif
$(filter-out $(wasi_work)/LLVM.functions $(wasi_work)/julia.functions $(wasi_work)/libc.functions $(wasi_work)/openblas.functions,$(wasi_functions)): \
		$(wasi_work)/%.functions: $(build_libdir)/lib%.a $(wasi_ffi) $(wasi_rules) | $(wasi_work)
	$(WASI_PYTHON) $(wasi_ffi) symbols $(wasi_nm) $< > $@
# An ILP64 OpenBLAS exports its BLAS, LAPACK and CBLAS interface under the suffixed names that
# libblastrampoline also exports. Those names are the trampoline's adapters, one function each.
$(wasi_work)/openblas.functions: $(build_libdir)/libopenblas.a $(wasi_work)/blastrampoline.functions \
		$(wasi_ffi) $(wasi_rules) | $(wasi_work)
	{ $(WASI_PYTHON) $(wasi_ffi) symbols $(wasi_nm) $<; \
	  $(if $(filter 1,$(USE_BLAS64)),grep '64_$$' $(wasi_work)/blastrampoline.functions;) } | LC_ALL=C sort -u > $@

# Base_compiler's literal includes and Compiler's bootstrap source tree are the seed's Julia inputs.
wasi_seed_base := $(JULIAHOME)/base/Base_compiler.jl
wasi_seed_compiler := $(or $(realpath $(build_datarootdir)/julia/Compiler),$(JULIAHOME)/Compiler)
wasi_seed_sources := $(sort $(wasi_seed_base) $(addprefix $(JULIAHOME)/base/, \
	$(shell sed -n 's/^[[:space:]]*include("\([^"]*\)").*/\1/p' $(wasi_seed_base))) \
	$(shell find $(wasi_seed_compiler)/src -type f -name '*.jl' ! -name show.jl ! -name verifytrim.jl))
include $(SRCDIR)/wasm-image-sources.mk
wasi_source_inventory := $(wildcard $(WASI_FFI_SOURCE_LIST))
wasi_numeric_sources := $(addprefix $(JULIAHOME)/base/,gmp.jl mpfr.jl)
ifneq ($(WASI_FFI_SOURCE_LIST),)
wasi_ffi_dry_run := $(findstring n,$(filter-out --%,$(firstword $(MAKEFLAGS))))
ifneq ($(or $(wasi_source_inventory),$(if $(wasi_ffi_dry_run),,1)),)
wasi_julia_sources := $(shell $(call wasi_resolve_link_sources,$(WASI_FFI_SOURCE_LIST)))
ifneq ($(.SHELLSTATUS),0)
$(error Could not resolve WASI_FFI_SOURCE_LIST)
endif
wasi_resolved_sources := 1
# The resolver supplies the two verified numeric sources first.
wasi_numeric_sources := $(wordlist 1,2,$(wasi_julia_sources))
endif
else
wasi_julia_sources := $(sort $(shell find $(JULIAHOME)/base $(JULIAHOME)/Compiler/src \
	$(JULIAHOME)/JuliaSyntax/src $(JULIAHOME)/JuliaLowering/src \
	$(wildcard $(JULIAHOME)/stdlib/*/src) -name '*.jl' -type f))
endif
# Escape Make prerequisite patterns separately from recipe arguments.
wasi_ffi_prerequisites = $(if $(wasi_resolved_sources),$(subst [,\[,$(subst ?,\?,$(subst *,\*,$1))),$1)
wasi_ffi_args = $(if $(wasi_resolved_sources),$(foreach p,$1,$(call shell_escape,$p)),$1)
$(wasi_work)/roots.sources: wasm-link-config-force $(wasi_source_inventory) | $(wasi_work)
	@printf '%s\n' $(call wasi_ffi_args,$(wasi_julia_sources)) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@
# Julia source edits only reach the link when they change its generated FFI inputs.
$(wasi_work)/libc.data: $(wasi_sdk) $(call wasi_ffi_prerequisites,$(wasi_julia_sources)) \
		$(wasi_source_inventory) $(wasi_work)/roots.sources $(wasi_ffi) $(wasi_rules)
	$(WASI_PYTHON) $(wasi_ffi) referenced-data $(wasi_readobj) $(wasi_sdk) --sources $(wasi_work)/roots.sources > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@
$(filter-out $(wasi_work)/libc.data,$(wasi_referenced_data)): \
		$(wasi_work)/%.data: $(build_libdir)/lib%.a $(wasi_work)/roots.sources $(call wasi_ffi_prerequisites,$(wasi_julia_sources)) \
		$(wasi_source_inventory) $(wasi_ffi) $(wasi_rules)
	$(WASI_PYTHON) $(wasi_ffi) referenced-data $(wasi_readobj) $< --sources $(wasi_work)/roots.sources \
		$(addprefix --public-data=,$(wasi_public_data_$*)) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@
# Generated BigInt and BigFloat wrappers construct names from the public C APIs.
wasi_libc_root_decl := $(addprefix $(wasi_work)/,stdio.decl inet.decl)
wasi_root_decl := $(wasi_libc_root_decl) $(addprefix $(wasi_work)/, \
	$(addsuffix .decl,$(filter-out mpfr,$(wasi_c_packages)) $(wasi_llvm_api)) mpfr-api.decl)
# The WASI C runtime has no floating-point environment for MPFR's long double API.
$(wasi_work)/mpfr-api.decl: $(wasi_work)/mpfr.decl $(wasi_rules)
	awk '$$1 !~ /^mpfr_.*_ld(_|$$)/' $< > $@
$(wasi_work)/roots.rsp: $(wasi_functions) $(wasi_referenced_data) $(wasi_root_decl) \
		$(call wasi_ffi_prerequisites,$(wasi_julia_sources) $(wasi_numeric_sources)) \
		$(wasi_source_inventory) $(wasi_work)/roots.sources $(wasi_ffi)
	$(WASI_PYTHON) $(wasi_ffi) link-flags $(wasi_functions) $(wasi_referenced_data) --sources $(wasi_work)/roots.sources \
		$(addprefix --root-declarations=,$(wasi_root_decl)) --numeric-sources $(call wasi_ffi_args,$(wasi_numeric_sources)) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@
wasi_libc_headers := assert.h ctype.h dirent.h dlfcn.h errno.h fcntl.h inttypes.h limits.h locale.h math.h poll.h pthread.h \
	sched.h setjmp.h signal.h stdarg.h stdio.h stdlib.h string.h strings.h time.h unistd.h wchar.h wctype.h \
	arpa/inet.h netdb.h netinet/in.h sys/file.h sys/ioctl.h sys/mman.h sys/resource.h sys/select.h sys/socket.h \
	sys/stat.h sys/statvfs.h sys/time.h sys/types.h sys/uio.h sys/wait.h
wasi_headers_LLVM := llvm-c/Core.h llvm-c/IRReader.h llvm-c/Analysis.h llvm-c/BitReader.h llvm-c/BitWriter.h
wasi_flags_LLVM = -I$(WASI_LLVM_INCDIR)
wasi_headers_uv := uv.h $(wasi_contrib)/wasm-image/uv-io.h
wasi_headers_utf8proc := utf8proc.h
wasi_headers_gmp := stdio.h gmp.h
wasi_headers_mpfr := stdint.h stdio.h mpfr.h
wasi_headers_pcre2-8 := pcre2.h
wasi_headers_dSFMT := dSFMT.h
wasi_headers_z := zlib.h
wasi_headers_zstd := zstd.h zdict.h zstd_errors.h
wasi_headers_curl := curl/curl.h
wasi_headers_picosat := stdio.h picosat.h
wasi_headers_git2 := git2.h git2/sys/errors.h git2/sys/repository.h
wasi_headers_openblas := cblas.h
wasi_headers_blastrampoline := libblastrampoline.h lbt_wasi_adapters.h
wasi_headers_suitesparseconfig := SuiteSparse_config.h
wasi_headers_amd := amd.h
wasi_headers_btf := btf.h
wasi_headers_camd := camd.h
wasi_headers_ccolamd := ccolamd.h
wasi_headers_colamd := colamd.h
wasi_headers_klu := klu.h
wasi_headers_ldl := ldl.h
wasi_headers_cholmod := cholmod.h
wasi_headers_umfpack := umfpack.h
wasi_headers_rbio := RBio.h
wasi_headers_spqr := SuiteSparseQR_C.h
# Every public OpenSSL header; each library's declarations are those of its own symbols.
wasi_headers_crypto = $(patsubst $(build_includedir)/%,%,$(wildcard $(build_includedir)/openssl/*.h))
wasi_headers_ssl = $(wasi_headers_crypto)
wasi_flags_utf8proc := -DUTF8PROC_STATIC
wasi_flags_pcre2-8 := -DPCRE2_CODE_UNIT_WIDTH=8 -DPCRE2_STATIC
wasi_flags_dSFMT := -DDSFMT_MEXP=19937 -DDSFMT_DO_NOT_USE_OLD_NAMES -DDSFMT_SHLIB
wasi_flags_zstd := -DZSTD_STATIC_LINKING_ONLY
$(foreach p,$(wasi_suitesparse),$(eval wasi_flags_$p := -I$(build_includedir)/suitesparse))
wasi_declarations = $(WASI_NODE) $(wasi_declare) --cc $(firstword $(CC)) --names $<
wasi_cc_args := $(wordlist 2,$(words $(CC)),$(CC))
wasi_cxx_args := $(wordlist 2,$(words $(CXX)),$(CXX))
wasi_header_decls := $(filter-out $(wasi_work)/julia.decl,$(wasi_wanted)) $(wasi_libc_root_decl)
# Libc.FILE exposes a FILE* to Julia callers of the SDK's stdio API.
$(wasi_work)/stdio.decl: $(wasi_work)/libc.functions $(wasi_declare) $(wasi_rules)
	$(wasi_declarations) --depfile $@.d --dep-target $@ --include '<stdio.h>' \
		-- $(wasi_cc_args) $(JCPPFLAGS) > $@
$(wasi_work)/inet.decl: $(wasi_work)/libc.functions $(wasi_declare) $(wasi_rules)
	$(wasi_declarations) --depfile $@.d --dep-target $@ --include '<arpa/inet.h>' \
		-- $(wasi_cc_args) $(JCPPFLAGS) > $@
$(wasi_work)/libc.decl: $(wasi_work)/libc.functions $(wasi_declare) $(wasi_rules)
	$(wasi_declarations) --depfile $@.d --dep-target $@ \
		$(foreach h,$(wasi_libc_headers),--probe-include '<$(h)>') -- $(wasi_cc_args) $(JCPPFLAGS) -D_GNU_SOURCE > $@
$(filter-out $(wasi_work)/libc.decl $(wasi_libc_root_decl),$(wasi_header_decls)): $(wasi_work)/%.decl: $(wasi_work)/%.functions $(wasi_declare) $(wasi_rules)
	$(wasi_declarations) --depfile $@.d --dep-target $@ \
		$(foreach h,$(wasi_headers_$*),--include '<$(h)>') -- $(wasi_cc_args) $(JCPPFLAGS) \
		-I$(build_includedir) $(wasi_flags_$*) > $@

wasi_src := $(JULIAHOME)/src
wasi_src_build := $(BUILDROOT)/src
wasi_rt_headers := $(filter-out $(addprefix $(wasi_src)/,julia.h julia_internal.h), \
	$(wildcard $(wasi_src)/*.h $(wasi_src)/support/*.h $(wasi_src)/flisp/*.h))
wasi_mode_flags := $(if $(wasi_debug_suffix),DEBUGFLAGS,SHIPFLAGS DISABLE_ASSERTIONS)
wasi_cxx_mode_flags := $(if $(wasi_debug_suffix),DEBUGFLAGS,SHIPFLAGS CXX_DISABLE_ASSERTION)
$(wasi_work)/julia.decl: $(wasi_work)/julia.functions $(wasi_declare) $(wasi_src)/Makefile \
		$(wasi_src)/flisp/Makefile $(wasi_src)/support/Makefile $(wasi_rt_headers) | $(WASI_LLVM_PREFIX_CHECK)
ifeq (,$(findstring n,$(filter-out --%,$(firstword $(MAKEFLAGS)))))
	@set -e; \
	cd $(wasi_src_build); \
	flags=$$($(MAKE) -s --no-print-directory $(addprefix print-,LLVM_CFLAGS JCPPFLAGS JCFLAGS $(wasi_mode_flags)) | sed 's/^[^=]*=//' | paste -sd ' '); \
	sources=$$($(MAKE) -s --no-print-directory print-SRCS | sed 's/^SRCS=//'); \
	set --; for name in $$sources; do \
		if [ -f $(wasi_src)/$$name.c ]; then set -- "$$@" --source $(wasi_src)/$$name.c; fi; \
	done; \
	eval "set -- \"\$$@\" -- $(wasi_cc_args) $$flags -DJL_LIBRARY_EXPORTS_INTERNAL -DJL_LIBRARY_STATIC"; \
	$(wasi_declarations) --include julia.h --include julia_internal.h \
		$(foreach h,$(wasi_rt_headers),--probe-include $(h)) "$$@" > $@.tmp; \
	flags=$$($(MAKE) -s --no-print-directory $(addprefix print-,LLVM_CXXFLAGS JCPPFLAGS JCXXFLAGS $(wasi_cxx_mode_flags)) | sed 's/^[^=]*=//' | paste -sd ' '); \
	for group in SRCS $(if $(wasi_codegen),CODEGEN_SRCS); do \
		sources=$$($(MAKE) -s --no-print-directory print-$$group | sed 's/^[^=]*=//'); \
		set --; for name in $$sources; do \
			if [ -f $(wasi_src)/$$name.cpp ]; then set -- "$$@" --source $(wasi_src)/$$name.cpp; fi; \
		done; \
		case $$group in \
			SRCS) defs=-DJL_LIBRARY_EXPORTS_INTERNAL ;; \
			CODEGEN_SRCS) defs='-DJL_LIBRARY_EXPORTS_CODEGEN -DJL_NO_JIT' ;; \
		esac; \
		eval "set -- \"\$$@\" -- $(wasi_cxx_args) $$flags $$defs -DJL_LIBRARY_STATIC"; \
		$(WASI_NODE) $(wasi_declare) --cc $(firstword $(CXX)) --names $< "$$@" >> $@.tmp; \
	done; \
	for dir in flisp support; do \
		flags=$$($(MAKE) -s --no-print-directory -C $(wasi_src_build)/$$dir $(addprefix print-,JCPPFLAGS JCFLAGS $(wasi_mode_flags)) | sed 's/^[^=]*=//' | paste -sd ' '); \
		sources=$$($(MAKE) -s --no-print-directory -C $(wasi_src_build)/$$dir print-SRCS | sed 's/^SRCS=//'); \
		set --; for name in $$sources; do \
			case $$name in *.c) ;; *) name=$$name.c ;; esac; \
			if [ -f $(wasi_src)/$$dir/$$name ]; then set -- "$$@" --source $(wasi_src)/$$dir/$$name; fi; \
		done; \
		eval "set -- \"\$$@\" -- $(wasi_cc_args) $$flags"; \
		(cd $(wasi_src_build)/$$dir && $(wasi_declarations) "$$@") >> $@.tmp; \
	done; \
	LC_ALL=C sort -u $@.tmp > $@; rm -f $@.tmp
else
	@printf '%s\n' 'Scan target runtime declarations in $(wasi_src_build) for $@'
endif

$(wasi_work)/adapters.c: $(WASI_COMMAND_OBJECT) $(wasi_fixture_objects) $(wasi_image) $(wasi_runtime) \
		$(call wasi_archives,$(wasi_packages)) $(wasi_llvm_ir) $(wasi_sdk) $(wasi_contrib)/wasm-ffi-adapters.mjs $(wasi_rules) $(wasi_work)/config
	$(WASI_NODE) $(wasi_contrib)/wasm-ffi-adapters.mjs $(filter %.a %.o %.obj,$^) > $@

# The retained symbol table maps aliases to the linker-selected function types.
ifneq ($(wasi_side_libs),)
wasi_side_interface := $(build_libdir)/wasi-library-exports.rsp
wasi_probe_exports := -Wl,@$(wasi_side_interface)
endif
$(wasi_work)/probe.wasm: $(wasi_side_interface) $(wasi_work)/adapters.o $(wasi_work)/roots.rsp \
		$(WASI_COMMAND_OBJECT) $(wasi_fixture_objects) $(wasi_image) $(wasi_missing_image) $(wasi_runtime) $(wasi_link_deps) $(wasi_rules) $(wasi_work)/config | $(WASI_LLVM_PREFIX_CHECK)
	@$(call PRINT_LINK,$(wasi_link) $(wasi_probe_exports) -Wl$(COMMA)--no-gc-sections$(COMMA)--emit-relocs$(COMMA)--strip-debug -o $@)

# A fixture's own libraries (wasi_fixture_libraries) are described from the functions, data
# and declarations it writes to the work directory as <name>.functions, .data and .decl.
wasi_fixture_described := $(foreach l,$(wasi_fixture_libraries),$(addprefix $(wasi_work)/$l.,functions data decl))
$(wasi_work)/libraries.c: $(wasi_work)/probe.wasm $(wasi_work)/julia.data $(wasi_referenced_data) $(wasi_functions) $(wasi_wanted) \
		$(wasi_fixture_described) $(wasi_ffi) $(wasi_work)/roots.rsp
	$(WASI_PYTHON) $(wasi_ffi) descriptor $< --roots $(wasi_work)/roots.rsp \
		--library-data $(call wasi_lib_aliases,julia) $(wasi_work)/julia.data \
		$(foreach l,libc $(wasi_c_packages) $(wasi_fixture_libraries),--library-data $(call wasi_lib_aliases,$l) $(wasi_work)/$l.data) \
		$(foreach l,$(wasi_libraries) $(wasi_fixture_libraries),--library $(call wasi_lib_aliases,$l) $(wasi_work)/$l.functions) \
		$(addprefix --side=,$(wasi_side_libs)) \
		--declarations $(wasi_wanted) $(addprefix $(wasi_work)/,$(addsuffix .decl,$(wasi_fixture_libraries))) > $@

$(wasi_work)/adapters.o $(wasi_work)/libraries.o: $(wasi_work)/%.o: $(wasi_work)/%.c $(wasi_rules)
	@$(call PRINT_CC,$(CC) $(wasi_generator_flags) -fno-builtin -c $< -o $@)

ifeq ($(WASI_MODE),release)
wasi_check_locals := $(wasi_contrib)/check-wasm-locals.py
endif
ifneq ($(wasi_side_libs),)
include $(JULIAHOME)/deps/wasi-libraries.mk
wasi_side_outputs := $(addprefix $(dir $(wasi_output)),$(wasi_side_files))
wasi_side_symbols := $(wasi_contrib)/wasi-library-symbols.txt
wasi_side_inputs := $(filter-out $(addprefix $(build_libdir)/,$(addsuffix .a,$(wasi_side_libs))),$(wasi_inputs))
wasi_final_link = $(CXX) $(wasi_flags) -Wl,@$(wasi_side_interface),--export-table,--growable-table,--export=__c_longjmp \
	$(wasi_side_inputs) $(wasi_link_adapters)

$(wasi_side_interface): $(wasi_contrib)/wasm-side-libraries.mjs $(wasi_side_symbols) $(wasi_wrap_response) $(wasi_sdk) $(wasi_sdk_dir)libm.a $(JULIAHOME)/Make.inc
	@set -e; tmp=$$(mktemp "$@.XXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	$(WASI_NODE) $< $(wasi_nm) $(wasi_side_symbols) $(wasi_wrap_response) "$(wasi_side_libs)" $(wasi_sdk) $(wasi_sdk_dir)libm.a > "$$tmp"; \
	chmod 644 "$$tmp"; mv -f "$$tmp" "$@"

wasi_stale_sides = $(foreach f,$(wasi_side_files),$(if $(filter $(realpath $(build_bindir)/$f),$(realpath $1/$f)),,$1/$f))
ifneq ($(WASI_IMAGE_STAGE_DIR),)
$(foreach side,$(call wasi_stale_sides,$(wasi_work)),$(eval $(side): wasm-link-config-force))
$(wasi_side_outputs): $(wasi_work)/%: $(build_bindir)/% | $(wasi_work)
	ln -sf "$(build_bindir)/$(notdir $@)" "$@"
endif
$(wasi_output): $(wasi_side_outputs) $(wasi_side_interface) | check-wasi-host
else
wasi_final_link = $(wasi_link)
endif
$(wasi_output): $(wasi_work)/libraries.o $(wasi_work)/probe.wasm $(wasi_check_locals) | $(build_bindir) $(WASI_LLVM_PREFIX_CHECK)
	@$(call PRINT_LINK,$(wasi_final_link) $(wasi_work)/libraries.o -o $@)
ifeq ($(WASI_MODE),release)
	$(WASI_PYTHON) $(wasi_check_locals) --nm=$(wasi_nm) $(addprefix --julia=,$(wasi_image)) \
		$(addprefix --audited=,$(wasi_runtime) $(call wasi_archives,$(wasi_c_packages))) $@
endif

-include $(addsuffix .d,$(wasi_header_decls))
