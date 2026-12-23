## SuiteSparse for a static WebAssembly module ##
# The libraries are static archives built without Fortran, OpenMP, CUDA or
# threads. BLAS and LAPACK are libblastrampoline's exports, whose function types
# are those of the reference Fortran interface: every call passing characters
# also passes their hidden lengths (libsuitesparse-wasi-blas-lengths.patch).
include $(SRCDIR)/libsuitesparse.version

LIBSUITESPARSE_PROJECTS := suitesparse_config amd btf camd ccolamd colamd klu ldl
LIBSUITESPARSE_PACKAGES := suitesparseconfig amd btf camd ccolamd colamd klu ldl
ifneq ($(USE_GPL_LIBS),0)
LIBSUITESPARSE_PROJECTS += cholmod umfpack rbio spqr
LIBSUITESPARSE_PACKAGES += cholmod umfpack rbio spqr
endif

LIBSUITESPARSE_SRC_DIR := SuiteSparse-$(LIBSUITESPARSE_VER)
LIBSUITESPARSE_BUILD_DIR := $(abspath $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-wasi)

LIBSUITESPARSE_CMAKE_FLAGS := $(CMAKE_COMMON) \
	-DCMAKE_BUILD_TYPE=Release \
	-DBUILD_SHARED_LIBS=OFF \
	-DBUILD_STATIC_LIBS=ON \
	-DBUILD_TESTING=OFF \
	-DSUITESPARSE_ENABLE_PROJECTS="$(subst $(SPACE),;,$(LIBSUITESPARSE_PROJECTS))" \
	-DSUITESPARSE_DEMOS=OFF \
	-DSUITESPARSE_USE_STRICT=ON \
	-DSUITESPARSE_USE_CUDA=OFF \
	-DSUITESPARSE_USE_FORTRAN=OFF \
	-DSUITESPARSE_USE_OPENMP=OFF \
	-DSUITESPARSE_USE_SYSTEM_SUITESPARSE_CONFIG=OFF \
	-DCHOLMOD_PARTITION=ON \
	-DKLU_USE_CHOLMOD=OFF \
	-DBLAS_FOUND=1 \
	-DBLAS_LIBRARIES="$(build_libdir)/libblastrampoline.a" \
	-DBLA_VENDOR=blastrampoline \
	-DLAPACK_FOUND=1 \
	-DLAPACK_LIBRARIES="$(build_libdir)/libblastrampoline.a" \
	-DCMAKE_C_FLAGS="-fPIC -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_PROCESS_CLOCKS" \
	-DCMAKE_CXX_FLAGS="-D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_PROCESS_CLOCKS"

ifeq ($(USE_BLAS64),1)
LIBSUITESPARSE_CMAKE_FLAGS += -DBLAS64_SUFFIX="_64" -DSUITESPARSE_USE_64BIT_BLAS=YES
else
LIBSUITESPARSE_CMAKE_FLAGS += -DSUITESPARSE_USE_64BIT_BLAS=NO
endif

$(SRCCACHE)/$(LIBSUITESPARSE_SRC_DIR).tar.gz: | $(SRCCACHE)
	$(JLDOWNLOAD) $@ https://github.com/DrTimothyAldenDavis/SuiteSparse/archive/v$(LIBSUITESPARSE_VER).tar.gz

$(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/source-extracted: $(SRCCACHE)/$(LIBSUITESPARSE_SRC_DIR).tar.gz
	$(JLCHECKSUM) $<
	mkdir -p $(dir $@)
	$(TAR) -C $(dir $@) --strip-components 1 -zxf $<
	echo 1 > $@

checksum-libsuitesparse: $(SRCCACHE)/$(LIBSUITESPARSE_SRC_DIR).tar.gz
	$(JLCHECKSUM) $<

$(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/source-patched: $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/source-extracted | \
		$(WASI_RECIPES)/SuiteSparse/patches/libsuitesparse-wasi-blas-lengths.patch
	cd $(dir $@) && patch -p1 -f < $(WASI_RECIPES)/SuiteSparse/patches/libsuitesparse-wasi-blas-lengths.patch
	echo 1 > $@

$(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-configured: $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/source-patched \
		| $(build_prefix)/manifest/blastrampoline
	mkdir -p $(LIBSUITESPARSE_BUILD_DIR)
	cd $(LIBSUITESPARSE_BUILD_DIR) && $(CMAKE) -G"Unix Makefiles" $(abspath $(dir $<)) $(LIBSUITESPARSE_CMAKE_FLAGS)
	echo 1 > $@

# Every call by name from these archives into each other and into the BLAS has
# its callee's type.
$(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-compiled: $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-configured
	$(MAKE) -C $(LIBSUITESPARSE_BUILD_DIR)
	$(WASI_NODE) $(JULIAHOME)/contrib/wasm-archive-functions.mjs --check \
		$(foreach p,$(LIBSUITESPARSE_PACKAGES),$$(find $(LIBSUITESPARSE_BUILD_DIR) -name lib$p.a)) \
		$(build_libdir)/libblastrampoline.a $(build_libdir)/libopenblas.a > /dev/null
	echo 1 > $@

define LIBSUITESPARSE_INSTALL
	$(MAKE) -C $(LIBSUITESPARSE_BUILD_DIR) install DESTDIR="$2"
	rm -rf $2$$(build_libdir)/cmake $2$$(build_libdir)/pkgconfig
endef
$(eval $(call staged-install, \
	libsuitesparse,$(LIBSUITESPARSE_SRC_DIR), \
	LIBSUITESPARSE_INSTALL,,,))

clean-libsuitesparse:
	-rm -rf $(LIBSUITESPARSE_BUILD_DIR) $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-configured \
		$(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-compiled

distclean-libsuitesparse:
	rm -rf $(SRCCACHE)/$(LIBSUITESPARSE_SRC_DIR).tar.gz $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)

get-libsuitesparse: $(SRCCACHE)/$(LIBSUITESPARSE_SRC_DIR).tar.gz
extract-libsuitesparse: $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/source-extracted
configure-libsuitesparse: $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-configured
compile-libsuitesparse: $(BUILDDIR)/$(LIBSUITESPARSE_SRC_DIR)/build-compiled
fastcheck-libsuitesparse: check-libsuitesparse
check-libsuitesparse: compile-libsuitesparse
