## GMP ##
include $(SRCDIR)/gmp.version

ifneq ($(USE_BINARYBUILDER_GMP),1)

GMP_CONFIGURE_OPTS := $(CONFIGURE_COMMON)
GMP_CONFIGURE_OPTS += --enable-cxx --enable-shared --disable-static
GMP_CONFIGURE_OPTS += CC_FOR_BUILD="$(HOSTCC)"
# gmp 6.3.0's configure probes are not C23-clean and reject GCC >= 15 as "not working"
GMP_CONFIGURE_OPTS += CC="$(CC) $(SANITIZE_OPTS) -std=gnu11"

ifeq ($(BUILD_ARCH),x86_64)
GMP_CONFIGURE_OPTS += --enable-fat
endif

ifeq ($(SANITIZE),1)
GMP_CONFIGURE_OPTS += --disable-assembly
endif

ifeq ($(BUILD_OS),WINNT)
GMP_CONFIGURE_OPTS += --srcdir="$(subst \,/,$(call mingw_to_dos,$(SRCCACHE)/gmp-$(GMP_VER)))"
endif

ifeq ($(OS),emscripten)
GMP_CONFIGURE_OPTS += CFLAGS="-fPIC"
endif

ifeq ($(OS),WASI)
# Portable C limbs of the target's `long` (32 or 64 bits), no assembly, and so no
# fat binary whatever the build machine. errno.c
# raises SIGFPE, which the WASI C library only emulates.
GMP_CONFIGURE_OPTS += --disable-cxx --disable-shared --enable-static --disable-assembly --disable-fat
GMP_CONFIGURE_OPTS += CFLAGS="-O2 -fPIC -D_WASI_EMULATED_SIGNAL" LIBS="-lwasi-emulated-signal"
endif

$(SRCCACHE)/gmp-$(GMP_VER).tar.bz2: | $(SRCCACHE)
	$(JLDOWNLOAD) $@ https://gmplib.org/download/gmp/$(notdir $@)

$(SRCCACHE)/gmp-$(GMP_VER)/source-extracted: $(SRCCACHE)/gmp-$(GMP_VER).tar.bz2
	$(JLCHECKSUM) $<
	cd $(dir $<) && $(TAR) -jxf $<
	touch -c $(SRCCACHE)/gmp-$(GMP_VER)/configure # old target
	echo 1 > $@

checksum-gmp: $(SRCCACHE)/gmp-$(GMP_VER).tar.bz2
	$(JLCHECKSUM) $<

$(SRCCACHE)/gmp-$(GMP_VER)/gmp-exception.patch-applied: $(SRCCACHE)/gmp-$(GMP_VER)/source-extracted
	cd $(dir $@) && \
		patch -p1 -f < $(SRCDIR)/patches/gmp-exception.patch
	echo 1 > $@

$(SRCCACHE)/gmp-$(GMP_VER)/gmp-alloc_overflow.patch-applied: $(SRCCACHE)/gmp-$(GMP_VER)/gmp-exception.patch-applied
	cd $(dir $@) && \
		patch -p1 -f < $(SRCDIR)/patches/gmp-alloc_overflow.patch
	echo 1 > $@

$(SRCCACHE)/gmp-$(GMP_VER)/gmp-mpz_realloc.patch-applied: $(SRCCACHE)/gmp-$(GMP_VER)/gmp-alloc_overflow.patch-applied
	cd $(dir $@) && \
		patch -p1 -f < $(SRCDIR)/patches/gmp-mpz_realloc.patch
	echo 1 > $@

$(SRCCACHE)/gmp-$(GMP_VER)/source-patched: $(SRCCACHE)/gmp-$(GMP_VER)/gmp-mpz_realloc.patch-applied
	echo 1 > $@

GMP_SOURCE_PATCHED := $(SRCCACHE)/gmp-$(GMP_VER)/source-patched
ifeq ($(OS),WASI)
GMP_WASI_SRCDIR := $(abspath $(BUILDDIR)/gmp-$(GMP_VER)-wasi-src)

$(GMP_WASI_SRCDIR)/wasi-patched: $(GMP_SOURCE_PATCHED) $(WASI_RECIPES)/GMP/patches/gmp-wasi-powm.patch $(WASI_RECIPES)/GMP/patches/gmp-wasi-iset-d.patch $(SRCDIR)/gmp.mk
	rm -rf $(dir $@)
	mkdir -p $(dir $@)
	cp -pR $(dir $<). $(dir $@)
	cd $(dir $@) && patch -p1 --fuzz=0 -f < $(WASI_RECIPES)/GMP/patches/gmp-wasi-powm.patch
	cd $(dir $@) && patch -p1 --fuzz=0 -f < $(WASI_RECIPES)/GMP/patches/gmp-wasi-iset-d.patch
	echo 1 > $@

GMP_SOURCE_PATCHED := $(GMP_WASI_SRCDIR)/wasi-patched
endif

$(BUILDDIR)/gmp-$(GMP_VER)/build-configured: $(GMP_SOURCE_PATCHED)
	mkdir -p $(dir $@)
	cd $(dir $@) && \
	$(dir $<)/configure $(GMP_CONFIGURE_OPTS)
	echo 1 > $@

$(BUILDDIR)/gmp-$(GMP_VER)/build-compiled: $(BUILDDIR)/gmp-$(GMP_VER)/build-configured
	$(MAKE) -C $(dir $<)
	echo 1 > $@

$(BUILDDIR)/gmp-$(GMP_VER)/build-checked: $(BUILDDIR)/gmp-$(GMP_VER)/build-compiled
ifeq ($(OS),$(BUILD_OS))
	$(MAKE) -C $(dir $@) check
endif
	echo 1 > $@

$(eval $(call staged-install, \
	gmp,gmp-$(GMP_VER), \
	MAKE_INSTALL,,, \
	$$(WIN_MAKE_HARD_LINK) $(build_bindir)/libgmp-*.dll $(build_bindir)/libgmp.dll && \
		$$(INSTALL_NAME_CMD)libgmp.$$(SHLIB_EXT) $$(build_shlibdir)/libgmp.$$(SHLIB_EXT)))

clean-gmp:
	-rm -f $(BUILDDIR)/gmp-$(GMP_VER)/build-configured $(BUILDDIR)/gmp-$(GMP_VER)/build-compiled
	-if [ -d $(BUILDDIR)/gmp-$(GMP_VER) ]; then $(MAKE) -C $(BUILDDIR)/gmp-$(GMP_VER) clean; fi

distclean-gmp:
	rm -rf $(SRCCACHE)/gmp-$(GMP_VER).tar.bz2 \
		$(SRCCACHE)/gmp-$(GMP_VER) \
		$(BUILDDIR)/gmp-$(GMP_VER) $(GMP_WASI_SRCDIR)

get-gmp: $(SRCCACHE)/gmp-$(GMP_VER).tar.bz2
extract-gmp: $(SRCCACHE)/gmp-$(GMP_VER)/source-extracted
configure-gmp: $(BUILDDIR)/gmp-$(GMP_VER)/build-configured
compile-gmp: $(BUILDDIR)/gmp-$(GMP_VER)/build-compiled
fastcheck-gmp: check-gmp
check-gmp: $(BUILDDIR)/gmp-$(GMP_VER)/build-checked

else # USE_BINARYBUILDER_GMP

$(eval $(call bb-install,gmp,GMP,false,true))

endif
