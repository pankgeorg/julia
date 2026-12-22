## DSFMT ##
include $(SRCDIR)/dsfmt.version

ifneq ($(USE_BINARYBUILDER_DSFMT),1)

ifeq ($(OS), WASI)
# A static archive: the module is linked statically.
DSFMT_CFLAGS := $(CFLAGS) -DNDEBUG -DDSFMT_MEXP=19937 -DDSFMT_DO_NOT_USE_OLD_NAMES -DDSFMT_SHLIB $(SANITIZE_OPTS)
DSFMT_CFLAGS += -O3 -finline-functions -fomit-frame-pointer -fno-strict-aliasing \
		-Wall  -std=c99
DSFMT_LIB := libdSFMT.a
DSFMT_LIBDIR := $(build_libdir)
else
DSFMT_CFLAGS := $(CFLAGS) -DNDEBUG -DDSFMT_MEXP=19937 $(fPIC) -DDSFMT_DO_NOT_USE_OLD_NAMES -DDSFMT_SHLIB $(SANITIZE_OPTS)
DSFMT_CFLAGS += -O3 -finline-functions -fomit-frame-pointer -fno-strict-aliasing \
		-Wall  -std=c99 -shared
DSFMT_LIB := libdSFMT.$(SHLIB_EXT)
DSFMT_LIBDIR := $(build_shlibdir)
endif
ifeq ($(ARCH), x86_64)
DSFMT_CFLAGS += -msse2 -DHAVE_SSE2
endif
ifeq (,$(filter $(OS),emscripten WASI))
DSFMT_CFLAGS += --param max-inline-insns-single=1800
endif

ifeq ($(OS), WASI)
DSFMT_COMPILE = $(CC) $(CPPFLAGS) $(DSFMT_CFLAGS) -c dSFMT.c -o dSFMT.o && \
	rm -f $(DSFMT_LIB) && $(AR) rcs $(DSFMT_LIB) dSFMT.o
else
DSFMT_COMPILE = $(CC) $(CPPFLAGS) $(DSFMT_CFLAGS) $(LDFLAGS) dSFMT.c -o $(DSFMT_LIB)
endif

$(SRCCACHE)/dsfmt-$(DSFMT_VER).tar.gz: | $(SRCCACHE)
	$(JLDOWNLOAD) $@ https://github.com/MersenneTwister-Lab/dSFMT/archive/v$(DSFMT_VER).tar.gz
	touch -c $@

$(BUILDDIR)/dsfmt-$(DSFMT_VER)/source-extracted: $(SRCCACHE)/dsfmt-$(DSFMT_VER).tar.gz
	$(JLCHECKSUM) $<
	rm -rf $(dir $@)
	mkdir -p $(dir $@)
	$(TAR) -C $(dir $@) --strip-components 1 -xf $<
	echo 1 > $@

checksum-dsfmt: $(SRCCACHE)/dsfmt-$(DSFMT_VER).tar.gz
	$(JLCHECKSUM) $<

$(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-compiled: $(BUILDDIR)/dsfmt-$(DSFMT_VER)/source-extracted
	cd $(dir $<) && \
	$(DSFMT_COMPILE)
	echo 1 > $@

ifeq ($(OS), WASI)
$(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-compiled: $(SRCDIR)/dsfmt.mk
endif

$(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-checked: $(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-compiled
ifeq ($(OS),$(BUILD_OS))
	$(MAKE) -C $(dir $@) std-check sse2-check
endif
	echo 1 > $@

define DSFMT_INSTALL
	mkdir -p $2/$$(build_includedir)
	mkdir -p $2/$$(DSFMT_LIBDIR)
	cp $1/dSFMT.h $2/$$(build_includedir)
	cp $1/$$(DSFMT_LIB) $2/$$(DSFMT_LIBDIR)
endef
$(eval $(call staged-install, \
	dsfmt,dsfmt-$(DSFMT_VER), \
	DSFMT_INSTALL,, \
	$$(DSFMT_OBJ_TARGET), \
	$$(INSTALL_NAME_CMD)libdSFMT.$$(SHLIB_EXT) $$(build_shlibdir)/libdSFMT.$$(SHLIB_EXT)))

clean-dsfmt:
	-rm -f $(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-compiled
	-rm -f $(BUILDDIR)/dsfmt-$(DSFMT_VER)/$(DSFMT_LIB)

distclean-dsfmt:
	rm -rf $(SRCCACHE)/dsfmt*.tar.gz $(SRCCACHE)/dsfmt-$(DSFMT_VER) $(BUILDDIR)/dsfmt-$(DSFMT_VER)

get-dsfmt: $(SRCCACHE)/dsfmt-$(DSFMT_VER).tar.gz
extract-dsfmt: $(BUILDDIR)/dsfmt-$(DSFMT_VER)/source-extracted
configure-dsfmt: extract-dsfmt
compile-dsfmt: $(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-compiled
fastcheck-dsfmt: check-dsfmt
check-dsfmt: $(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-checked

else

$(eval $(call bb-install,dsfmt,DSFMT,false))

endif # USE_BINARYBUILDER_DSFMT
