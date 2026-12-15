## OpenBLAS and libblastrampoline for a static WebAssembly module ##
# OpenBLAS is built for its WebAssembly target as one single-threaded static
# archive. There is no Fortran compiler for the target, so LAPACK is OpenBLAS's
# C translation of it. Nothing can be loaded at run time and a call cannot jump
# through a pointer of unknown type, so libblastrampoline is its public
# interface over the linked OpenBLAS, and its exported functions are adapters
# with the type of each reference Fortran interface (blastrampoline-wasi/).

OPENBLAS_GIT_URL := https://github.com/xianyi/OpenBLAS.git
OPENBLAS_TAR_URL = https://api.github.com/repos/xianyi/OpenBLAS/tarball/$1
$(eval $(call git-external,openblas,OPENBLAS,,,$(BUILDDIR)))

BLASTRAMPOLINE_GIT_URL := https://github.com/JuliaLinearAlgebra/libblastrampoline.git
BLASTRAMPOLINE_TAR_URL = https://api.github.com/repos/JuliaLinearAlgebra/libblastrampoline/tarball/$1
$(eval $(call git-external,blastrampoline,BLASTRAMPOLINE,,,$(BUILDDIR)))

BLASTRAMPOLINE_WASI := $(SRCDIR)/blastrampoline-wasi
BLASTRAMPOLINE_WASI_EXPORTS := $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/src/exported_funcs.inc
BLASTRAMPOLINE_WASI_SUFFIX := $(if $(filter 1,$(USE_BLAS64)),64_)

$(BLASTRAMPOLINE_WASI_EXPORTS): | $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/source-extracted
	test -f $@

OPENBLAS_WASI_CFLAGS := -O2 -D_WASI_EMULATED_MMAN -DNO_SYSV_IPC
OPENBLAS_BUILD_OPTS := CC="$(CC)" AR="$(AR)" RANLIB="$(RANLIB)" HOSTCC="$(HOSTCC)" CROSS=1 \
	TARGET=WASM128_GENERIC BINARY=$(BINARY) USE_THREAD=0 USE_OPENMP=0 NO_AFFINITY=1 \
	NO_SHARED=1 NOFORTRAN=1 NO_LAPACKE=1 $(if $(filter 1,$(USE_BLAS64)),INTERFACE64=1) MAKE_NB_JOBS=0

# LP64's unsuffixed public names belong to the trampoline. Rename the backend
# definitions and their internal callers together when compiling the archive.
OPENBLAS_WASI_BACKEND_PREFIX := $(if $(BLASTRAMPOLINE_WASI_SUFFIX),,openblas_wasi_)
OPENBLAS_WASI_CONFIG := $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/wasi-config

.PHONY: openblas-wasi-config-force
$(OPENBLAS_WASI_CONFIG): openblas-wasi-config-force | $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/source-extracted
	@printf '%s\n' $(call shell_escape,$(XC_HOST) $(ARCH) $(BINARY) $(BLASTRAMPOLINE_WASI_SUFFIX) $(OPENBLAS_WASI_BACKEND_PREFIX)) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

ifneq ($(OPENBLAS_WASI_BACKEND_PREFIX),)
OPENBLAS_WASI_RENAMES := $(abspath $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/wasi-symbols.h)
OPENBLAS_WASI_CFLAGS += -include $(OPENBLAS_WASI_RENAMES)

$(OPENBLAS_WASI_RENAMES): $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/source-extracted $(BLASTRAMPOLINE_WASI_EXPORTS) \
		$(BLASTRAMPOLINE_WASI)/adapters.py $(OPENBLAS_WASI_CONFIG) \
		| $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-configured
	find $(dir $@) \( -name '*.o' -o -name '*.a' \) -delete
	$(PYTHON) -I $(BLASTRAMPOLINE_WASI)/adapters.py --backend-header $(BLASTRAMPOLINE_WASI_EXPORTS) $(OPENBLAS_WASI_BACKEND_PREFIX) > $@.tmp
	mv $@.tmp $@
endif

OPENBLAS_WASI_PATCHES := openblas-winexit openblas-cancellation openblas-default-allocator openblas-wasi openblas-sgelsd-prints
$(BUILDDIR)/$(OPENBLAS_SRC_DIR)/patches-applied: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/source-extracted | \
		$(addprefix $(WASI_RECIPES)/OpenBLAS/patches/,$(addsuffix .patch,$(OPENBLAS_WASI_PATCHES)))
	cd $(dir $@) && $(foreach p,$(OPENBLAS_WASI_PATCHES),patch -p1 -f < $(WASI_RECIPES)/OpenBLAS/patches/$p.patch &&) true
	echo 1 > $@

$(BUILDDIR)/$(OPENBLAS_SRC_DIR)/lapack-empty-workspace-patched: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/patches-applied | \
		$(WASI_RECIPES)/OpenBLAS/patches/openblas-wasi-lapack-empty-workspace.patch
	cd $(dir $@) && patch -p1 -f < $(WASI_RECIPES)/OpenBLAS/patches/openblas-wasi-lapack-empty-workspace.patch
	echo 1 > $@

$(BUILDDIR)/$(OPENBLAS_SRC_DIR)/lapack-empty-siblings-patched: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/lapack-empty-workspace-patched | \
		$(WASI_RECIPES)/OpenBLAS/patches/openblas-wasi-lapack-empty-siblings.patch
	cd $(dir $@) && patch -p1 -f < $(WASI_RECIPES)/OpenBLAS/patches/openblas-wasi-lapack-empty-siblings.patch
	echo 1 > $@

$(BUILDDIR)/$(OPENBLAS_SRC_DIR)/lapack-workspace-roundup-patched: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/lapack-empty-siblings-patched | \
		$(WASI_RECIPES)/OpenBLAS/patches/openblas-wasi-lapack-workspace-roundup.patch
	cd $(dir $@) && patch -p1 -f < $(WASI_RECIPES)/OpenBLAS/patches/openblas-wasi-lapack-workspace-roundup.patch
	echo 1 > $@

$(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-configured: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/lapack-workspace-roundup-patched \
		$(SRCDIR)/tools/openblas-c-lapack-prototypes.py $(OPENBLAS_WASI_CONFIG)
	find $(dir $@) \( -name '*.o' -o -name '*.a' \) -delete
	rm -f $(addprefix $(dir $@),Makefile.conf config.h)
	$(PYTHON) -I $(SRCDIR)/tools/openblas-c-lapack-prototypes.py $(dir $@)
	echo 1 > $@

# Every call by name between the archive's objects has its callee's type;
# calls through pointers are checked by the engine when made.
$(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-compiled: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-configured $(OPENBLAS_WASI_RENAMES)
	$(MAKE) -C $(dir $<) $(OPENBLAS_BUILD_OPTS) CFLAGS="$(OPENBLAS_WASI_CFLAGS)" libs netlib
	$(WASI_NODE) $(JULIAHOME)/contrib/wasm-archive-functions.mjs --check $(dir $<)libopenblas.a > /dev/null
	echo 1 > $@

define OPENBLAS_INSTALL
	$(MAKE) -C $1 $(OPENBLAS_BUILD_OPTS) PREFIX="$2$$(build_prefix)" install
	mv -f $2$$(build_libdir)/libopenblas_*.a $2$$(build_libdir)/libopenblas.a
	rm -rf $2$$(build_libdir)/cmake $2$$(build_libdir)/pkgconfig $2$$(build_prefix)/bin
endef
$(eval $(call staged-install, \
	openblas,$(OPENBLAS_SRC_DIR), \
	OPENBLAS_INSTALL,,,))

clean-openblas:
	-rm -f $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-compiled
	-if [ -d $(BUILDDIR)/$(OPENBLAS_SRC_DIR) ]; then $(MAKE) -C $(BUILDDIR)/$(OPENBLAS_SRC_DIR) $(OPENBLAS_BUILD_OPTS) clean; fi

get-openblas: $(OPENBLAS_SRC_FILE)
extract-openblas: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/source-extracted
configure-openblas: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-configured
compile-openblas: $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-compiled
fastcheck-openblas: check-openblas
check-openblas: compile-openblas


BLASTRAMPOLINE_BUILD_ROOT := $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/wasi
BLASTRAMPOLINE_CFLAGS := -O2 -I$(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/src -I$(build_includedir) -I$(BLASTRAMPOLINE_WASI) \
	-DLBT_WASI_BACKEND='"libopenblas"'

$(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-configured: $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/source-extracted \
		$(build_prefix)/manifest/openblas $(BLASTRAMPOLINE_WASI)/adapters.py $(JULIAHOME)/contrib/wasm-archive-functions.mjs \
		$(OPENBLAS_WASI_CONFIG) $(BLASTRAMPOLINE_WASI_EXPORTS)
	mkdir -p $(BLASTRAMPOLINE_BUILD_ROOT)
	$(WASI_NODE) $(JULIAHOME)/contrib/wasm-archive-functions.mjs $(build_libdir)/libopenblas.a > $(BLASTRAMPOLINE_BUILD_ROOT)/openblas.functions
	$(PYTHON) -I $(BLASTRAMPOLINE_WASI)/adapters.py $(BLASTRAMPOLINE_BUILD_ROOT)/openblas.functions \
		$(BLASTRAMPOLINE_WASI_EXPORTS) $(BUILDDIR)/$(OPENBLAS_SRC_DIR)/lapack-netlib \
		$(build_includedir)/cblas.h '$(BLASTRAMPOLINE_WASI_SUFFIX)' '$(OPENBLAS_WASI_BACKEND_PREFIX)' $(if $(filter wasm64,$(ARCH)),j,i) \
		$(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi_adapters.c $(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi_adapters.h \
		$(BLASTRAMPOLINE_BUILD_ROOT)/adapters.txt
	echo 1 > $@

$(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-compiled: $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-configured \
		$(BLASTRAMPOLINE_WASI)/lbt_wasi.c $(BLASTRAMPOLINE_WASI)/lbt_wasi_forwards.h
	$(CC) $(BLASTRAMPOLINE_CFLAGS) -c $(BLASTRAMPOLINE_WASI)/lbt_wasi.c -o $(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi.o
	$(CC) $(BLASTRAMPOLINE_CFLAGS) -c $(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi_adapters.c -o $(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi_adapters.o
	rm -f $(BLASTRAMPOLINE_BUILD_ROOT)/libblastrampoline.a
	$(AR) rcs $(BLASTRAMPOLINE_BUILD_ROOT)/libblastrampoline.a $(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi.o $(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi_adapters.o
	echo 1 > $@

define BLASTRAMPOLINE_INSTALL
	mkdir -p $2$$(build_libdir) $2$$(build_includedir)
	cp $(BLASTRAMPOLINE_BUILD_ROOT)/libblastrampoline.a $2$$(build_libdir)/
	cp $1/src/libblastrampoline.h $(BLASTRAMPOLINE_BUILD_ROOT)/lbt_wasi_adapters.h $2$$(build_includedir)/
endef
$(eval $(call staged-install, \
	blastrampoline,$(BLASTRAMPOLINE_SRC_DIR), \
	BLASTRAMPOLINE_INSTALL,,,))

clean-blastrampoline:
	-rm -rf $(BLASTRAMPOLINE_BUILD_ROOT) $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-compiled \
		$(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-configured

get-blastrampoline: $(BLASTRAMPOLINE_SRC_FILE)
extract-blastrampoline: $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/source-extracted
configure-blastrampoline: $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-configured
compile-blastrampoline: $(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-compiled
fastcheck-blastrampoline: check-blastrampoline
check-blastrampoline: compile-blastrampoline
