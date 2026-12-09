SRCDIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
JULIAHOME := $(abspath $(SRCDIR)/..)
BUILDDIR ?= .
include $(JULIAHOME)/Make.inc
include $(JULIAHOME)/deps/llvm-ver.make


HEADERS := $(addprefix $(SRCDIR)/,jl_exports.h loader.h dl-cache.h) $(addprefix $(JULIAHOME)/src/,julia_fasttls.h jloptions.h support/platform.h support/dirpath.h jl_exported_data.inc jl_exported_data_defs.inc jl_exported_funcs.inc)

# Clang omits unwind tables with -ffreestanding, leaving only .debug_frame, which
# `make install` may compress (see COMPRESS_DEBUG_SECTIONS).
LOADER_CFLAGS = $(JCFLAGS) -I$(BUILDROOT)/src -I$(JULIAHOME)/src -I$(JULIAHOME)/src/support -I$(build_includedir) -ffreestanding -fasynchronous-unwind-tables
LOADER_LIBPATHS = -L$(build_shlibdir) -L$(build_libdir)
LOADER_LDFLAGS = $(JLDFLAGS) -ffreestanding $(LOADER_LIBPATHS)

ifeq ($(OS),WINNT)
LOADER_CFLAGS += -municode -mconsole -nostdlib -fno-stack-check -fno-stack-protector -mno-stack-arg-probe
LOADER_LIBPATHS := -L$(build_private_libdir) $(LOADER_LIBPATHS)
else ifeq ($(OS),Linux)
LOADER_CFLAGS += -DGLIBCXX_LEAST_VERSION_SYMBOL=\"$(shell echo "$(CSL_NEXT_GLIBCXX_VERSION)" | cut -d'|' -f1 | sed 's/\\//g')\"
else ifeq ($(OS),WASI)
# The loader is part of a hosted program, the WASI command, whose start file calls
# main by the C library's convention; the runtime's preprocessor flags select the
# C library's emulated signals, memory mapping, clocks and process ids.
LOADER_CFLAGS := $(filter-out -ffreestanding,$(LOADER_CFLAGS)) $(JCPPFLAGS)
endif

ifeq ($(OS),WINNT)
LOADER_LDFLAGS = $(LOADER_LIBPATHS) -lntdll -lkernel32 -lpsapi
else ifeq ($(OS),Linux)
# textoff and notext are aliases to the same option which suppress the TEXTREL warning for i686
LOADER_LDFLAGS += -Wl,--no-as-needed -ldl -lpthread -rdynamic -lc -Wl,--as-needed -Wl,-z,notext
else ifeq ($(OS),FreeBSD)
LOADER_LDFLAGS += -Wl,--no-as-needed -ldl -lpthread -rdynamic -lc -Wl,--as-needed
else ifeq ($(OS),OpenBSD)
LOADER_LDFLAGS += -Wl,--no-as-needed -lpthread -rdynamic -lc -Wl,--as-needed
endif

LOADER_EXE_LDFLAGS := $(LOADER_LDFLAGS)

ifneq (,$(filter $(OS),Linux FreeBSD))
LOADER_EXE_LDFLAGS += -pie
endif

ifeq ($(OS),Darwin)
LOADER_EXE_LDFLAGS += -Wl,-export_dynamic
# The macOS app bundle (contrib/mac/app) uses a plain copy of this loader at
# Contents/MacOS/julia-terminal as its main executable (Apple's notary requires
# a real Mach-O there, not a symlink into the sealed Resources tree). From that
# location @executable_path/../lib misses the bundled julia tree, so also carry
# an rpath to the bundle's lib dir. In any other layout the path simply doesn't
# exist and dyld ignores it. Baking it in at link time keeps the .app assembly
# a pure repackage of the binary dist, needing no Mach-O tools (it runs on
# Linux CI hosts).
LOADER_EXE_LDFLAGS += -Wl,-rpath,'@executable_path/../Resources/julia/lib'
endif

# Build list of dependent libraries that must be opened
SHIPFLAGS  += -DDEP_LIBS=$(call shell_escape,$(call c_escape,$(LOADER_BUILD_DEP_LIBS)))
DEBUGFLAGS += -DDEP_LIBS=$(call shell_escape,$(call c_escape,$(LOADER_DEBUG_BUILD_DEP_LIBS)))
ifneq (,$(findstring MINGW,$(shell uname)))
# In MSYS2, do not perform path conversion for `DEP_LIBS`.
# https://www.msys2.org/wiki/Porting/#filesystem-namespaces
# We define this environment variable for only these two object files,
# as they're the only ones that require it at the time of writing.
$(BUILDDIR)/loader_lib.o: export MSYS2_ARG_CONV_EXCL = -DDEP_LIBS=
$(BUILDDIR)/loader_lib.dbg.obj: export MSYS2_ARG_CONV_EXCL = -DDEP_LIBS=
endif # MSYS2

ifeq ($(USE_RT_STATIC_LIBSTDCXX),1)
SHIPFLAGS += -DRT_STATIC_LIBSTDCXX
DEBUGFLAGS += -DRT_STATIC_LIBSTDCXX
endif # USE_RT_STATIC_LIBSTDCXX

EXE_OBJS := $(BUILDDIR)/loader_exe.o
EXE_DOBJS := $(BUILDDIR)/loader_exe.dbg.obj
LIB_OBJS := $(BUILDDIR)/loader_lib.o $(BUILDDIR)/loader_symbol_probe.o $(BUILDDIR)/loader_library_probe.o
LIB_DOBJS := $(BUILDDIR)/loader_lib.dbg.obj $(BUILDDIR)/loader_symbol_probe.dbg.obj $(BUILDDIR)/loader_library_probe.dbg.obj

# If this is an architecture that supports dynamic linking, link in a trampoline definition
ifneq (,$(wildcard $(SRCDIR)/trampolines/trampolines_$(ARCH).S))
LIB_OBJS += $(BUILDDIR)/loader_trampolines.o
LIB_DOBJS += $(BUILDDIR)/loader_trampolines.dbg.obj
endif

default: release
all: release debug
ifeq ($(OS),WASI)
release julia-release: $(EXE_OBJS)
debug julia-debug: $(EXE_DOBJS)
wasi_image_goals := wasm-seed% check-wasm-seed% wasm-lowered% wasm-kernel% wasm-compiler% wasm-image-fixture% \
	check-wasm-lowered% check-wasm-kernel% check-wasm-compiler% check-wasm-image-fixture% wasm-image-stages
ifneq (,$(filter wasm-command wasm-runtime-layout $(wasi_image_goals),$(MAKECMDGOALS)))
include $(SRCDIR)/wasm.mk
endif
ifneq (,$(filter $(wasi_image_goals),$(MAKECMDGOALS)))
include $(SRCDIR)/wasm-image.mk
endif
ifneq (,$(filter check-wasm-sockets,$(MAKECMDGOALS)))
wasi_sockets_host := $(JULIAHOME)/contrib/wasi-host
wasi_sockets_stage := $(abspath $(BUILDDIR)/wasm-sockets-$(JULIA_BUILD_MODE))
.PHONY: check-wasm-sockets
ifeq ($(JULIACODEGEN),none)
check-wasm-sockets: $(wasi_sockets_stage)/sockets-core.o
	+$(MAKE) $(QUIET_MAKE) wasm-command WASI_MODE=$(JULIA_BUILD_MODE) WASI_IMAGE_STAGE_DIR="$(wasi_sockets_stage)" \
		WASI_COMMAND_OBJECT="$<" WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= wasi_image_error=
	cp "$(wasi_sockets_host)/launcher.sh" "$(wasi_sockets_stage)/julia"
	cd "$(JULIAHOME)/base" && NODE="$(WASI_NODE)" WASM_HOST="$(wasi_sockets_host)/run.mjs" \
		"$(wasi_sockets_stage)/julia"

$(wasi_sockets_stage)/sockets-core.o: $(wasi_sockets_host)/test/sockets-core.c \
		$(wasi_sockets_host)/test/check.h $(JULIAHOME)/src/julia.h $(HEADERS) $(SRCDIR)/Makefile
	mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CC) $(LOADER_CFLAGS) -O2 -Wno-nullability-completeness -DJL_LIBRARY_EXPORTS_INTERNAL -c $< -o $@)
else
check-wasm-sockets:
	@echo "$@ requires a built WASI runtime with JULIACODEGEN=none" >&2; exit 1
endif
endif
ifneq (,$(filter check-wasm-gc-ceiling,$(MAKECMDGOALS)))
wasi_gc_ceiling_host := $(JULIAHOME)/contrib/wasi-host
wasi_gc_ceiling_stage := $(abspath $(BUILDDIR)/wasm-gc-ceiling-$(JULIA_BUILD_MODE))
.PHONY: check-wasm-gc-ceiling
ifeq ($(JULIACODEGEN),none)
check-wasm-gc-ceiling: $(wasi_gc_ceiling_stage)/probe.o
	+$(MAKE) $(QUIET_MAKE) wasm-command WASI_MODE=$(JULIA_BUILD_MODE) WASI_IMAGE_STAGE_DIR="$(wasi_gc_ceiling_stage)" \
		WASI_COMMAND_OBJECT="$<" WASI_IMAGE_MANIFEST= WASI_IMAGE_OBJECTS= wasi_image_error=
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(wasi_gc_ceiling_host)/run.mjs" "$(wasi_gc_ceiling_stage)/julia.wasm"
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(wasi_gc_ceiling_host)/run.mjs" "$(wasi_gc_ceiling_stage)/julia.wasm" queue
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(wasi_gc_ceiling_host)/run.mjs" "$(wasi_gc_ceiling_stage)/julia.wasm" registration
	cd "$(JULIAHOME)/base" && "$(WASI_NODE)" "$(wasi_gc_ceiling_host)/run.mjs" "$(wasi_gc_ceiling_stage)/julia.wasm" emergency
	cd "$(JULIAHOME)/base" && { "$(WASI_NODE)" "$(wasi_gc_ceiling_host)/run.mjs" "$(wasi_gc_ceiling_stage)/julia.wasm" emergency-fatal 2>&1 || true; } | \
		grep -q "fatal: exception stack reserve exhausted"

$(wasi_gc_ceiling_stage)/probe.o: $(wasi_gc_ceiling_host)/test/gc-ceiling/probe.c \
		$(JULIAHOME)/src/julia.h $(JULIAHOME)/src/julia_internal.h $(HEADERS) $(SRCDIR)/Makefile
	mkdir -p "$(@D)"
	@$(call PRINT_CC,$(CC) $(LOADER_CFLAGS) -O2 -Wno-nullability-completeness -DJL_LIBRARY_EXPORTS_INTERNAL -DJL_NO_LLVM -DJL_DISABLE_LIBUNWIND -c $< -o $@)
else
check-wasm-gc-ceiling:
	@echo "$@ requires a built WASI runtime with JULIACODEGEN=none" >&2; exit 1
endif
endif
.PHONY: check-wasm-locals
check-wasm-locals:
	CC="$(CC)" NM="$(WASI_TOOLCHAIN_PREFIX)llvm-nm" AR="$(WASI_TOOLCHAIN_PREFIX)llvm-ar" PYTHON="$(WASI_PYTHON)" \
		$(JULIAHOME)/contrib/wasi-host/test/check-locals.sh "$(abspath $(BUILDDIR)/wasm-locals)"
else
release debug :  % : julia-% libjulia-%
endif

$(BUILDDIR)/loader_lib.o : $(SRCDIR)/loader_lib.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) -DJL_LIBRARY_EXPORTS $(SHIPFLAGS) $(LOADER_CFLAGS) -c $< -o $@)
$(BUILDDIR)/loader_lib.dbg.obj : $(SRCDIR)/loader_lib.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) -DJL_LIBRARY_EXPORTS $(DEBUGFLAGS) $(LOADER_CFLAGS) -c $< -o $@)
$(BUILDDIR)/loader_exe.o : $(SRCDIR)/loader_exe.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) $(SHIPFLAGS) $(LOADER_CFLAGS) -c $< -o $@)
$(BUILDDIR)/loader_exe.dbg.obj : $(SRCDIR)/loader_exe.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) $(DEBUGFLAGS) $(LOADER_CFLAGS) -c $< -o $@)
$(BUILDDIR)/loader_trampolines.o : $(SRCDIR)/trampolines/trampolines_$(ARCH).S $(HEADERS) $(SRCDIR)/trampolines/common.h
	@$(call PRINT_CC, $(CC) $(SHIPFLAGS) $(LOADER_CFLAGS) $< -c -o $@)
$(BUILDDIR)/loader_trampolines.dbg.obj : $(SRCDIR)/trampolines/trampolines_$(ARCH).S $(HEADERS) $(SRCDIR)/trampolines/common.h
	@$(call PRINT_CC, $(CC) $(DEBUGFLAGS) $(LOADER_CFLAGS) $< -c -o $@)
$(BUILDDIR)/loader_library_probe.o : $(SRCDIR)/loader_library_probe.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) -DJL_LIBRARY_EXPORTS $(SHIPFLAGS) $(LOADER_CFLAGS) -c $< -o $@)
$(BUILDDIR)/loader_library_probe.dbg.obj : $(SRCDIR)/loader_library_probe.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) -DJL_LIBRARY_EXPORTS $(DEBUGFLAGS) $(LOADER_CFLAGS) -c $< -o $@)
$(BUILDDIR)/loader_symbol_probe.o : $(SRCDIR)/loader_symbol_probe.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) -DJL_LIBRARY_EXPORTS $(SHIPFLAGS) $(LOADER_CFLAGS) -c $< -o $@)
$(BUILDDIR)/loader_symbol_probe.dbg.obj : $(SRCDIR)/loader_symbol_probe.c $(HEADERS) $(JULIAHOME)/VERSION
	@$(call PRINT_CC, $(CC) -DJL_LIBRARY_EXPORTS $(DEBUGFLAGS) $(LOADER_CFLAGS) -c $< -o $@)

# Debugging target to help us see what kind of code is being generated for our trampolines
dump-trampolines: $(SRCDIR)/trampolines/trampolines_$(ARCH).S
	$(CC) $(SHIPFLAGS) $(LOADER_CFLAGS) $< -S | sed -E 's/ ((%%)|;) /\n/g' | sed -E 's/.global/\n.global/g'

DIRS = $(build_bindir) $(build_libdir)
$(foreach dir,$(DIRS),$(eval $(call dir_target,$(dir))))

ifeq ($(OS),WINNT)
$(BUILDDIR)/julia_res.o $(BUILDDIR)/julia_res_debug.o: $(JULIAHOME)/contrib/windows/julia.rc $(JULIAHOME)/VERSION
	JLVER=`cat $(JULIAHOME)/VERSION` && \
	JLVERi=`echo $$JLVER | perl -nle \
		'/^(\d+)\.?(\d*)\.?(\d*)/ && \
		print int $$1,",",int $$2,",",int $$3,",0"'` && \
	$(CROSS_COMPILE)windres $< -O coff -o $@ -DJLVER=$$JLVERi -DJLVER_STR=\\\"$$JLVER\\\"
EXE_OBJS += $(BUILDDIR)/julia_res.o
EXE_DOBJS += $(BUILDDIR)/julia_res_debug.o
endif

# Embed an Info.plist in the julia executable
# Create an intermediate target Info.plist for Darwin code signing.
ifeq ($(DARWIN_FRAMEWORK),1)
.PHONY: Info.plist.phony
Info.plist.phony:
	@TMPFILE=$$(mktemp -u $(abspath $(BUILDDIR)/Info.plist.XXXXXX)); \
	/usr/libexec/PlistBuddy -x -c "Add :CFBundleName string julia" $$TMPFILE; \
	/usr/libexec/PlistBuddy -x -c "Add :CFBundleIdentifier string $(darwin_codesign_id_julia_ui)" $$TMPFILE; \
	/usr/libexec/PlistBuddy -x -c "Add :CFBundleInfoDictionaryVersion string 6.0" $$TMPFILE; \
	/usr/libexec/PlistBuddy -x -c "Add :CFBundleVersion string $(JULIA_COMMIT)" $$TMPFILE; \
	/usr/libexec/PlistBuddy -x -c "Add :CFBundleShortVersionString string $(JULIA_MAJOR_VERSION).$(JULIA_MINOR_VERSION).$(JULIA_PATCH_VERSION)" $$TMPFILE; \
	if ! cmp -s $(BUILDDIR)/Info.plist $$TMPFILE; then \
		mv $$TMPFILE $(BUILDDIR)/Info.plist; \
	else \
		rm -f $$TMPFILE; \
	fi
JLDFLAGS += -Wl,-sectcreate,__TEXT,__info_plist,Info.plist
$(build_bindir)/julia$(EXE): Info.plist.phony
$(build_bindir)/julia-debug$(EXE): Info.plist.phony
endif

ifneq ($(OS),WASI)
julia-release: $(build_bindir)/julia$(EXE)
julia-debug: $(build_bindir)/julia-debug$(EXE)
libjulia-release: $(build_shlibdir)/libjulia.$(SHLIB_EXT)
libjulia-debug: $(build_shlibdir)/libjulia-debug.$(SHLIB_EXT)

ifneq (,$(filter $(OS), Linux FreeBSD OpenBSD))
VERSIONSCRIPT := -Wl,--version-script=$(BUILDDIR)/julia.expmap
endif

ifeq ($(OS),WINNT)
# The import library of the loader must not offer thunks for the runtime entry
# points that the loader forwards, or libjulia-internal would resolve its own
# calls through them. Embedders still need their `__imp_` pointers, so mark them
# DATA in the linker's export definition, rather than editing the import library
# afterwards: not every linker writes one that objcopy can rewrite.
# 1: the shared library being linked
define implib_from_def
	$(CPP_STDOUT) -P -I$(JULIAHOME)/src $(SRCDIR)/list_strip_symbols.h > $(BUILDDIR)/$(notdir $1).strip && \
	awk 'NR == FNR { for (i = 1; i <= NF; i++) omit[$$i] = 1; next } $$1 in omit { $$0 = $$0 " DATA" } 1' $(BUILDDIR)/$(notdir $1).strip $(BUILDDIR)/$(notdir $1).def > $(BUILDDIR)/$(notdir $1).stripped.def && \
	$(DLLTOOL) -m $(DLLTOOL_MACHINE) -D $(notdir $1) -d $(BUILDDIR)/$(notdir $1).stripped.def -l $(build_libdir)/$(notdir $1).a
endef
DEF_FLAGS = --output-def $(BUILDDIR)/$(notdir $1).def
endif

$(build_shlibdir)/libjulia.$(JL_MAJOR_MINOR_SHLIB_EXT): $(LIB_OBJS) $(SRCDIR)/list_strip_symbols.h $(BUILDDIR)/julia.expmap | $(build_shlibdir) $(build_libdir)
	@$(call PRINT_LINK, $(call link-dll,$@, \
		$(call DEF_FLAGS,$@) $(JLDFLAGS), \
		$(LIB_OBJS) $(LOADER_LDFLAGS), \
		$(CC) $(LOADER_CFLAGS) -shared $(SHIPFLAGS) $(RPATH_LIB), \
		$(LIB_OBJS) $(JLIBLDFLAGS) $(LOADER_LDFLAGS) $(VERSIONSCRIPT) $(call SONAME_FLAGS,libjulia.$(JL_MAJOR_SHLIB_EXT)) $(call LTO_OBJECT_PATH,$(BUILDDIR)/$(notdir $@))))
	@$(INSTALL_NAME_CMD)libjulia.$(JL_MAJOR_SHLIB_EXT) $@
	@$(call dsymutil,$@)
ifeq ($(OS), WINNT)
	@$(call PRINT_ANALYZE, $(call implib_from_def,$@))
endif

$(build_shlibdir)/libjulia-debug.$(JL_MAJOR_MINOR_SHLIB_EXT): $(LIB_DOBJS) $(SRCDIR)/list_strip_symbols.h $(BUILDDIR)/julia.expmap | $(build_shlibdir) $(build_libdir)
	@$(call PRINT_LINK, $(call link-dll,$@, \
		$(call DEF_FLAGS,$@) $(JLDFLAGS), \
		$(LIB_DOBJS) $(LOADER_LDFLAGS), \
		$(CC) $(LOADER_CFLAGS) -shared $(DEBUGFLAGS) $(RPATH_LIB), \
		$(LIB_DOBJS) $(JLIBLDFLAGS) $(LOADER_LDFLAGS) $(VERSIONSCRIPT) $(call SONAME_FLAGS,libjulia-debug.$(JL_MAJOR_SHLIB_EXT)) $(call LTO_OBJECT_PATH,$(BUILDDIR)/$(notdir $@))))
	@$(INSTALL_NAME_CMD)libjulia-debug.$(JL_MAJOR_SHLIB_EXT) $@
	@$(call dsymutil,$@)
ifeq ($(OS), WINNT)
	@$(call PRINT_ANALYZE, $(call implib_from_def,$@))
endif

ifneq ($(OS), WINNT)
$(build_shlibdir)/libjulia.$(JL_MAJOR_SHLIB_EXT) $(build_shlibdir)/libjulia-debug.$(JL_MAJOR_SHLIB_EXT): $(build_shlibdir)/libjulia%.$(JL_MAJOR_SHLIB_EXT): \
		$(build_shlibdir)/libjulia%.$(JL_MAJOR_MINOR_SHLIB_EXT)
	@$(call PRINT_LINK, ln -sf $(notdir $<) $@)
$(build_shlibdir)/libjulia.$(SHLIB_EXT) $(build_shlibdir)/libjulia-debug.$(SHLIB_EXT): $(build_shlibdir)/libjulia%.$(SHLIB_EXT): \
		$(build_shlibdir)/libjulia%.$(JL_MAJOR_MINOR_SHLIB_EXT) $(build_shlibdir)/libjulia%.$(JL_MAJOR_SHLIB_EXT)
	@$(call PRINT_LINK, ln -sf $(notdir $<) $@)
endif

$(build_bindir)/julia$(EXE): $(EXE_OBJS) $(build_shlibdir)/libjulia.$(SHLIB_EXT) | $(build_bindir)
	@$(call PRINT_LINK, $(call link-exe,$@, \
		$(JLDFLAGS), \
		$(EXE_OBJS) $(LOADER_EXE_LDFLAGS) -ljulia, \
		$(CC) $(LOADER_CFLAGS) $(SHIPFLAGS), \
		$(EXE_OBJS) $(LOADER_EXE_LDFLAGS) $(RPATH) -ljulia))

$(build_bindir)/julia-debug$(EXE): $(EXE_DOBJS) $(build_shlibdir)/libjulia-debug.$(SHLIB_EXT) | $(build_bindir)
	@$(call PRINT_LINK, $(call link-exe,$@, \
		$(JLDFLAGS), \
		$(EXE_DOBJS) $(LOADER_EXE_LDFLAGS) -ljulia-debug, \
		$(CC) $(LOADER_CFLAGS) $(DEBUGFLAGS), \
		$(EXE_DOBJS) $(LOADER_EXE_LDFLAGS) $(RPATH) -ljulia-debug))

$(BUILDDIR)/julia.expmap: $(SRCDIR)/julia.expmap.in $(JULIAHOME)/VERSION
	@TMPFILE=$$(mktemp $(abspath $@.XXXXXX)); \
	sed <'$<' >$$TMPFILE -e 's/@JULIA_SHLIB_SYMBOL_VERSION@/JL_LIBJULIA_$(SOMAJOR)/'; \
	mv $$TMPFILE $@
endif

clean: | $(CLEAN_TARGETS)
	rm -rf $(BUILDDIR)/*.lto
ifeq ($(OS),WASI)
	rm -rf $(BUILDDIR)/wasm-release $(BUILDDIR)/wasm-debug
endif
	rm -f $(BUILDDIR)/*.o $(BUILDDIR)/*.dbg.obj
	rm -f $(build_bindir)/julia*
	rm -f $(BUILDDIR)/julia.expmap
	rm -f $(BUILDDIR)/*.def $(BUILDDIR)/*.strip
	rm -f $(BUILDDIR)/Info.plist*

.PHONY: clean release debug julia-release julia-debug
