## high-level setup ##
default: install
SRCDIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
SRCCACHE := $(abspath $(SRCDIR)/srccache)
JULIAHOME := $(abspath $(SRCDIR)/..)
ifeq ($(abspath .),$(abspath $(SRCDIR)))
BUILDDIR := scratch
else
BUILDDIR := .
endif
include $(JULIAHOME)/Make.inc
include $(SRCDIR)/tools/common.mk
include $(SRCDIR)/tools/git-external.mk
include $(SRCDIR)/tools/bb-install.mk

BUILDDIR := $(BUILDDIR)$(MAYBE_HOST)

# Special comments:
#
# all targets in here should follow the same structure,
# and provide a get-a, extract-a, configure-a, compile-a, check-a, fastcheck-a, and install-a
# additionally all targets should be listed in the getall target for easier off-line compilation
# if you are adding a new target, it can help to copy an similar, existing target
#
# autoconf configure-driven scripts: pcre unwind gmp mpfr patchelf libuv curl openssl
# custom Makefile rules: openlibm dsfmt libsuitesparse lapack blastrampoline openblas utf8proc objconv libwhich
# CMake libs: llvm llvmunwind libgit2 libssh2 libtracyclient
#
# downloadable via git: llvm-svn, libuv, libopenlibm, utf8proc, libgit2, libssh2, libtracyclient
#
# to debug 'define' rules, replace eval at the usage site with info or error


## Overall configuration of which rules exist and should be run by default ##

# prevent installing libs into usr/lib64 on opensuse
unexport CONFIG_SITE

ifeq ($(USE_SYSTEM_LIBBLASTRAMPOLINE), 0)
DEP_LIBS += blastrampoline
endif

# We need to run this whether or not USE_SYSTEM_CSL is set.
# If it is, this target copies the system CSLs into the location our
# build system expects.
DEP_LIBS += csl

ifeq ($(SANITIZE), 1)
DEP_LIBS += sanitizers
endif

ifeq ($(USE_SYSTEM_LIBUV), 0)
DEP_LIBS += libuv
endif

ifeq ($(WITH_TRACY), 1)
DEP_LIBS += libtracyclient
endif

ifeq ($(DISABLE_LIBUNWIND), 0)
ifeq ($(USE_SYSTEM_LIBUNWIND), 0)
ifeq ($(OS), Linux)
DEP_LIBS += unwind
else ifeq ($(OS), FreeBSD)
DEP_LIBS += unwind
else ifeq ($(OS), OpenBSD)
DEP_LIBS += llvmunwind
else ifeq ($(OS), Darwin)
DEP_LIBS += llvmunwind
endif
endif
endif

PATCHELF_MANIFEST :=
ifneq (,$(findstring $(OS),Linux FreeBSD OpenBSD))
ifeq ($(USE_SYSTEM_PATCHELF), 0)
DEP_LIBS += patchelf
PATCHELF:=$(build_depsbindir)/patchelf
PATCHELF_MANIFEST:=$(build_prefix)/manifest/patchelf
else
PATCHELF:=patchelf
endif
endif
PATCHELF_BIN := $(CUSTOM_LD_LIBRARY_PATH) $(PATCHELF)

## USE_SYSTEM_LIBS options

ifeq ($(USE_SYSTEM_OPENLIBM), 0)
ifeq ($(USE_SYSTEM_LIBM), 0)
DEP_LIBS += openlibm
endif
endif

ifeq ($(USE_SYSTEM_DSFMT), 0)
DEP_LIBS += dsfmt
endif

DEP_LIBS += cpufeatures

ifeq ($(USE_FRAMEHOP), 1)
DEP_LIBS += framehopunwind
endif

ifeq ($(USE_SYSTEM_LLVM), 0)
DEP_LIBS += llvm
endif

ifeq ($(USE_SYSTEM_LLD), 0)
DEP_LIBS += lld
endif

ifeq ($(USE_SYSTEM_PCRE), 0)
DEP_LIBS += pcre
endif

ifeq ($(USE_SYSTEM_BLAS), 0)
DEP_LIBS += openblas
ifeq ($(USE_BLAS64), 1)
ifeq ($(OS), Darwin)
DEP_LIBS += objconv
endif
endif
endif

ifeq ($(USE_SYSTEM_GMP), 0)
DEP_LIBS += gmp
endif

ifeq ($(USE_SYSTEM_OPENSSL), 0)
DEP_LIBS += openssl
endif

ifeq ($(USE_SYSTEM_LIBSSH2), 0)
DEP_LIBS += libssh2
endif

ifeq ($(USE_SYSTEM_NGHTTP2), 0)
DEP_LIBS += nghttp2
endif

ifeq ($(USE_SYSTEM_CURL), 0)
DEP_LIBS += curl
endif

ifeq ($(USE_SYSTEM_LIBGIT2), 0)
DEP_LIBS += libgit2
endif

ifeq ($(USE_SYSTEM_LIBPICOSAT), 0)
DEP_LIBS += libpicosat
endif

ifeq ($(USE_SYSTEM_MPFR), 0)
DEP_LIBS += mpfr
endif

# Only some of the modules in SuiteSparse are GPL.
# xref: `remove-libsuitesparse-gpl-lib` in libsuitesparse.mk
ifeq ($(USE_SYSTEM_LIBSUITESPARSE), 0)
DEP_LIBS += libsuitesparse
endif

ifeq ($(USE_SYSTEM_UTF8PROC), 0)
DEP_LIBS += utf8proc
endif

ifeq ($(USE_SYSTEM_ZLIB), 0)
DEP_LIBS += zlib
endif

ifeq ($(USE_SYSTEM_ZSTD), 0)
DEP_LIBS += zstd
endif

ifeq ($(USE_SYSTEM_LMDB), 0)
DEP_LIBS += lmdb
endif

ifeq ($(USE_SYSTEM_P7ZIP), 0)
DEP_LIBS += p7zip
endif

ifeq ($(USE_INTEL_JITEVENTS), 1)
ifeq ($(USE_BINARYBUILDER_LLVM), 0)
DEP_LIBS += ittapi
endif
endif

ifeq ($(WITH_ITTAPI),1)
DEP_LIBS += ittapi
endif

ifeq ($(WITH_NVTX),1)
DEP_LIBS += nvtx
endif

ifneq ($(WITH_TERMINFO),0)
DEP_LIBS += terminfo
endif

# Only compile standalone LAPACK if we are not using OpenBLAS.
# OpenBLAS otherwise compiles LAPACK as part of its build.
# This is useful where one wants to use the vendor BLAS, but
# build LAPACK as the vendor LAPACK may be too old (eg. Apple vecLib)
ifeq ($(USE_SYSTEM_BLAS), 1)
ifeq ($(USE_SYSTEM_LAPACK), 0)
DEP_LIBS += lapack
endif
endif

ifeq ($(USE_SYSTEM_LIBWHICH), 0)
ifneq ($(OS), WINNT)
DEP_LIBS += libwhich
endif
endif

ifeq ($(OS),WASI)
include $(JULIAHOME)/deps/tools/wasi-host.mk
ifeq ($(strip $(WASI_HOST_DIR)),)
.PHONY: get-wasi-host extract-wasi-host
get-wasi-host: $(HOST_SRC_FILE)
extract-wasi-host: check-wasi-host
get getall: get-wasi-host
distcleanall: distclean-wasi-host
endif
include $(SRCDIR)/wasi-jll-recipes.version
ifneq ($(strip $(WASI_JLL_DIR)),)
WASI_RECIPES := $(abspath $(WASI_JLL_DIR))/recipes
else
$(eval $(call wasi-source,wasi-jll-recipes,JLL_RECIPES,$(SRCCACHE),recipes))
WASI_RECIPES := $(SRCCACHE)/$(JLL_RECIPES_SRC_DIR)/recipes
$(WASI_RECIPES)/%.patch: | $(SRCCACHE)/$(JLL_RECIPES_SRC_DIR)/source-extracted
	test -f "$@"
get-wasi-jll-recipes: $(JLL_RECIPES_SRC_FILE)
extract-wasi-jll-recipes: $(SRCCACHE)/$(JLL_RECIPES_SRC_DIR)/source-extracted
.PHONY: get-wasi-jll-recipes extract-wasi-jll-recipes
get getall: get-wasi-jll-recipes
distcleanall: distclean-wasi-jll-recipes
endif
# A static WebAssembly module: no shared libraries to patch or locate, no compiler
# support libraries but the sysroot's. WASI preview 1 gives C
# no sockets or child processes (libuv reaches them through its host interface), so
# the network and archive libraries are left out.
DEP_LIBS := $(filter-out objconv csl lld lmdb \
	libssh2 nghttp2 p7zip libwhich patchelf, \
	$(DEP_LIBS))
ifneq ($(USE_LLVM),1)
DEP_LIBS := $(filter-out llvm,$(DEP_LIBS))
else ifneq ($(strip $(WASI_LLVM_PREFIX)),)
DEP_LIBS := $(filter-out llvm,$(DEP_LIBS))
endif
ifeq ($(USE_SYSTEM_WASI_SDK),0)
DEP_LIBS += wasi-sdk
endif
endif

DEP_LIBS_STAGED := $(DEP_LIBS)

# list all targets
DEP_LIBS_STAGED_ALL := llvm llvm-tools clang llvmunwind unwind libuv pcre \
	openlibm dsfmt blastrampoline openblas lapack gmp mpfr patchelf utf8proc \
	objconv openssl libssh2 nghttp2 curl libgit2 libwhich zlib zstd lmdb p7zip libpicosat csl \
	sanitizers libsuitesparse lld libtracyclient ittapi nvtx \
	terminfo cpufeatures framehopunwind
ifeq ($(OS),WASI)
DEP_LIBS_STAGED_ALL := $(filter-out lapack,$(DEP_LIBS_STAGED_ALL))
endif
DEP_LIBS_ALL := $(DEP_LIBS_STAGED_ALL)
ifeq ($(OS)_$(USE_SYSTEM_WASI_SDK),WASI_0)
DEP_LIBS_STAGED := $(filter-out wasi-sdk,$(DEP_LIBS_STAGED))
DEP_LIBS_ALL += wasi-sdk
endif

ifneq ($(USE_BINARYBUILDER_OPENBLAS),0)
DEP_LIBS_ALL := $(filter-out lapack,$(DEP_LIBS_ALL))
endif

ifeq ($(USE_BINARYBUILDER_LLVM),0)
DEP_LIBS_ALL := $(filter-out clang llvm-tools,$(DEP_LIBS_ALL))
endif

ifeq ($(USE_BINARYBUILDER_LIBSUITESPARSE),0)
DEP_LIBS_STAGED := $(filter-out libsuitesparse,$(DEP_LIBS_STAGED))
endif

## Common build target prefixes

default: | $(build_prefix)
get: $(addprefix get-, $(DEP_LIBS))
extract: $(addprefix extract-, $(DEP_LIBS))
configure: $(addprefix configure-, $(DEP_LIBS))
compile: $(addprefix compile-, $(DEP_LIBS))
check: $(addprefix check-, $(DEP_LIBS))
fastcheck: $(addprefix fastcheck-, $(DEP_LIBS))
stage: $(addprefix stage-, $(DEP_LIBS_STAGED))
install: version-check $(addprefix install-, $(DEP_LIBS))
ifeq ($(OS),WASI)
.PHONY: install-host-flisp-deps
install: install-host-flisp-deps
ifneq ($(wasi_side_libs),)
include $(SRCDIR)/wasi-libraries.mk
install: $(wasi_side_products)
$(build_libdir)/libgmp.a: | $(build_prefix)/manifest/gmp
$(build_libdir)/libmpfr.a: | $(build_prefix)/manifest/mpfr
$(build_libdir)/libgit2.a: | $(build_prefix)/manifest/libgit2
$(addprefix $(build_libdir)/,libklu.a libbtf.a libldl.a): | $(build_prefix)/manifest/libsuitesparse
endif
install-host-flisp-deps:
	+$(host_make) BUILDING_HOST_TOOLS=1 XC_HOST= CC="$(HOSTCC)" CXX="$(HOSTCXX)" USE_BINARYBUILDER_LIBUV=0 \
		SRCCACHE="$(abspath $(BUILDDIR)/host/srccache)" install-libuv install-utf8proc
endif
version-check: $(addprefix version-check-, $(DEP_LIBS_STAGED))

uninstall: $(addprefix uninstall-, $(DEP_LIBS_STAGED_ALL))
cleanall: $(addprefix clean-, $(DEP_LIBS_ALL))
distcleanall: $(addprefix distclean-, $(DEP_LIBS_ALL))
	rm -rf $(build_prefix)
getall: $(addprefix get-, $(DEP_LIBS_ALL))

.PHONY: default
.PHONY: get
.PHONY: extract
.PHONY: configure
.PHONY: compile
.PHONY: check
.PHONY: fastcheck
.PHONY: stage
.PHONY: install
.PHONY: version-check

.PHONY: uninstall
.PHONY: cleanall
.PHONY: distcleanall
.PHONY: getall

include $(SRCDIR)/BOLT.mk
include $(SRCDIR)/csl.mk
include $(SRCDIR)/sanitizers.mk
include $(SRCDIR)/ittapi.mk
include $(SRCDIR)/nvtx.mk
include $(SRCDIR)/llvm.mk
include $(SRCDIR)/libuv.mk
include $(SRCDIR)/pcre.mk
include $(SRCDIR)/openlibm.mk
include $(SRCDIR)/dsfmt.mk
include $(SRCDIR)/objconv.mk
ifeq ($(OS),WASI)
include $(SRCDIR)/openblas-wasi.mk
include $(SRCDIR)/libsuitesparse-wasi.mk
.PHONY: install-wasi-library-sources
install-wasi-library-sources:
	mkdir -p "$(LIBRARY_SPEC)/sources" "$(LIBRARY_SPEC)/patches"
	set -e; for file in gmp-$(GMP_VER).tar.bz2 mpfr-$(MPFR_VER).tar.bz2 \
			$(LIBSUITESPARSE_SRC_DIR).tar.gz libgit2-$(LIBGIT2_SHA1).tar.gz; do \
		dir="$(LIBRARY_SPEC)/sources"; name=$${file%%-*}; \
		rm -f "$$dir/$$name"-*.tar.*; \
		$(INSTALL_F) "$(SRCCACHE)/$$file" "$$dir/"; \
		printf '%s\n' "$$file" > "$$dir/$$name.archive"; \
	done
	$(INSTALL_F) $(WASI_RECIPES)/GMP/patches/gmp-*.patch $(WASI_RECIPES)/LibGit2/patches/libgit2-wasi.patch \
		$(WASI_RECIPES)/SuiteSparse/patches/libsuitesparse-wasi-blas-lengths.patch "$(LIBRARY_SPEC)/patches/"
else
include $(SRCDIR)/blastrampoline.mk
include $(SRCDIR)/openblas.mk
include $(SRCDIR)/libsuitesparse.mk
endif
include $(SRCDIR)/utf8proc.mk
include $(SRCDIR)/zlib.mk
include $(SRCDIR)/zstd.mk
include $(SRCDIR)/lmdb.mk
include $(SRCDIR)/unwind.mk
include $(SRCDIR)/gmp.mk
include $(SRCDIR)/mpfr.mk
include $(SRCDIR)/patchelf.mk
include $(SRCDIR)/cpufeatures.mk
include $(SRCDIR)/framehopunwind.mk
include $(SRCDIR)/openssl.mk
include $(SRCDIR)/libssh2.mk
include $(SRCDIR)/nghttp2.mk
include $(SRCDIR)/curl.mk
include $(SRCDIR)/libgit2.mk
include $(SRCDIR)/libpicosat.mk
include $(SRCDIR)/libwhich.mk
include $(SRCDIR)/p7zip.mk
include $(SRCDIR)/libtracyclient.mk
include $(SRCDIR)/terminfo.mk

ifeq ($(OS)_$(USE_SYSTEM_WASI_SDK),WASI_0)
include $(SRCDIR)/wasi-sdk.mk
stage: stage-wasi-sdk
uninstall: uninstall-wasi-sdk
endif

include $(SRCDIR)/tools/uninstallers.mk
