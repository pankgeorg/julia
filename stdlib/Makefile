default: install

SRCDIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
JULIAHOME := $(abspath $(SRCDIR)/..)
SRCCACHE := $(abspath $(SRCDIR)/srccache)
BUILDDIR := .

include $(JULIAHOME)/Make.inc
include $(JULIAHOME)/deps/tools/common.mk
include $(JULIAHOME)/deps/tools/stdlib-external.mk
# include all `*.version` files, import `LIBNAME_JLL_NAME` and `LIBNAME_JLL_VER`
# Note: Some deps do not have a `_jll` pkg: [libwhich, patchelf, utf8proc]
include $(JULIAHOME)/deps/*.version


VERSDIR := v$(shell cut -d. -f1-2 < $(JULIAHOME)/VERSION)
DIRS := $(build_datarootdir)/julia/stdlib/$(VERSDIR) $(build_prefix)/manifest/$(VERSDIR)

$(foreach dir,$(DIRS),$(eval $(call dir_target,$(dir))))

JLLS = DSFMT GMP CURL LIBGIT2 LLVM LIBSSH2 LIBUV OPENSSL MPFR NGHTTP2 \
       BLASTRAMPOLINE OPENBLAS OPENLIBM P7ZIP PCRE LIBSUITESPARSE ZLIB \
       ZSTD LLVMUNWIND CSL UNWIND LLD LIBPICOSAT

ifeq ($(OS),WASI)
JLLS := $(filter-out BLASTRAMPOLINE OPENBLAS LIBSUITESPARSE,$(JLLS))
endif

# Initialize this with JLLs that aren't in "deps/$(LibName).version"
JLL_NAMES := MozillaCACerts_jll
get-MozillaCACerts_jll:
install-MozillaCACerts_jll:

# Define rule to download `StdlibArtifacts.toml` files for each JLL we bundle.
define download-artifacts-toml
JLL_NAMES += $$($(1)_JLL_NAME)_jll
$(1)_STDLIB_PATH := $$(JULIAHOME)/stdlib/$$($(1)_JLL_NAME)_jll
$(1)_JLL_VER ?= $$(shell [ -f $$($(1)_STDLIB_PATH)/Project.toml ] && grep "^version" $$($(1)_STDLIB_PATH)/Project.toml | sed -E 's/version[[:space:]]*=[[:space:]]*"?([^"]+)"?/\1/')

$(1)_STDLIB_ARTIFACTS := $$(BUILDROOT)/stdlib/$$($(1)_JLL_NAME)_jll/StdlibArtifacts.toml
$$($(1)_STDLIB_ARTIFACTS):
ifneq ($$(BUILDROOT),$$(JULIAHOME))
	@mkdir -p $$(@D)
endif
	$(JLDOWNLOAD) $$@ https://github.com/JuliaBinaryWrappers/$$($(1)_JLL_NAME)_jll.jl/raw/$$($(1)_JLL_NAME)-v$$($(1)_JLL_VER)/Artifacts.toml
get-$$($(1)_JLL_NAME)_jll: $$($(1)_STDLIB_ARTIFACTS)
install-$$($(1)_JLL_NAME)_jll: get-$$($(1)_JLL_NAME)_jll

ifneq ($$(BUILDROOT),$$(JULIAHOME))
$(1)_JLL_STAGE := $$(build_datarootdir)/julia/stdlib/$$(VERSDIR)/$$($(1)_JLL_NAME)_jll
$$($(1)_JLL_STAGE): $$($(1)_STDLIB_ARTIFACTS) $$(SRCDIR)/Makefile \
		$$(shell find $$($(1)_STDLIB_PATH) -name StdlibArtifacts.toml -prune -o -print) | $$(build_datarootdir)/julia/stdlib/$$(VERSDIR)
	rm -rf $$@.tmp
	mkdir -p $$@.tmp
	cp -R $$($(1)_STDLIB_PATH)/. $$@.tmp/
	rm -f $$@.tmp/StdlibArtifacts.toml
	cp $$< $$@.tmp/StdlibArtifacts.toml
	rm -rf $$@
	mv $$@.tmp $$@
CLEAN_TARGETS += clean-$$($(1)_JLL_NAME)_jll
.PHONY: clean-$$($(1)_JLL_NAME)_jll
clean-$$($(1)_JLL_NAME)_jll:
	rm -rf $$($(1)_JLL_STAGE) $$($(1)_JLL_STAGE).tmp
JLL_STAGED += $$($(1)_JLL_NAME)_jll
endif
endef
$(foreach jll,$(JLLS),$(eval $(call download-artifacts-toml,$(jll))))

STDLIBS = Artifacts Base64 CRC32c Dates FileWatching \
          Future InteractiveUtils Libdl LibGit2 Logging \
          Markdown Mmap Printf Profile Random REPL Serialization \
          SharedArrays Sockets Test TOML Unicode UUIDs \
          $(JLL_NAMES)

STDLIBS_EXT = Pkg Statistics LazyArtifacts LibCURL DelimitedFiles Downloads ArgTools \
              Tar NetworkOptions SuiteSparse SparseArrays StyledStrings SHA Distributed \
              JuliaSyntaxHighlighting LinearAlgebra

ifeq ($(OS),WASI)
STDLIBS_EXT := $(filter-out SuiteSparse SparseArrays,$(STDLIBS_EXT))
endif

$(foreach module, $(STDLIBS_EXT), $(eval $(call stdlib-external,$(module),$(shell echo $(module) | tr a-z A-Z),$(if $(and $(filter WASI,$(OS)),$(filter LinearAlgebra,$(module))),$(SRCDIR)/patches/linearalgebra-fixed-blas.patch))))

ifneq ($(filter $(STDLIBS),$(STDLIBS_EXT)),)
$(error ERROR duplicated STDLIBS in list)
endif

# Link the stdlibs that do not have a staged copy.
$(foreach module, $(filter-out $(JLL_STAGED),$(STDLIBS)), $(eval $(call symlink_target,$$(JULIAHOME)/stdlib/$(module),$$(build_datarootdir)/julia/stdlib/$$(VERSDIR),$(module))))

STDLIBS_LINK_TARGETS := $(addprefix $(build_datarootdir)/julia/stdlib/$(VERSDIR)/,$(STDLIBS))

remove-gpl-libs:
ifneq ($(OS),WASI)
ifeq ($(USE_GPL_LIBS),0)
	@echo Removing GPL libs...
	-rm -f $(build_private_libdir)/libcholmod*
	-rm -f $(build_private_libdir)/libklu_cholmod*
	-rm -f $(build_private_libdir)/librbio*
	-rm -f $(build_private_libdir)/libspqr*
	-rm -f $(build_private_libdir)/libumfpack*
endif
endif

getall get: $(addprefix get-, $(STDLIBS_EXT) $(JLL_NAMES))

ifeq ($(OS),WASI)
install: remove-excluded-stdlibs
.PHONY: remove-excluded-stdlibs
remove-excluded-stdlibs:
	@for module in OpenBLAS_jll libblastrampoline_jll SuiteSparse_jll SuiteSparse SparseArrays; do \
		rm -rf "$(build_datarootdir)/julia/stdlib/$(VERSDIR)/$$module" \
			"$(build_prefix)/manifest/$(VERSDIR)/$$module" || exit; \
	done
endif

install: version-check $(addprefix install-, $(STDLIBS_EXT) $(JLL_NAMES)) $(STDLIBS_LINK_TARGETS) remove-gpl-libs
.PHONY: version-check
version-check: $(addprefix version-check-, $(STDLIBS_EXT))
uninstall: $(addprefix uninstall-, $(STDLIBS_EXT))
extstdlibclean:
	for module in $(STDLIBS_EXT) ; do \
		rm -rf $(BUILDROOT)/stdlib/$${module}-*; \
	done
clean: $(addprefix clean-, $(STDLIBS_EXT)) $(CLEAN_TARGETS) extstdlibclean
distclean: $(addprefix distclean-, $(STDLIBS_EXT)) clean
checksumall: $(addprefix checksum-, $(STDLIBS_EXT))

DEP_LIBS_STAGED_ALL := $(addprefix $(VERSDIR)/,$(STDLIBS_EXT))
include $(JULIAHOME)/deps/tools/uninstallers.mk
