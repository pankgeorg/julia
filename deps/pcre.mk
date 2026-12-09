## PCRE ##
include $(SRCDIR)/pcre.version

ifneq ($(USE_BINARYBUILDER_PCRE),1)
# Force optimization for PCRE flags (Issue #11668)
PCRE_CFLAGS := -O3
PCRE_LDFLAGS := $(RPATH_ESCAPED_ORIGIN)

ifeq ($(OS),emscripten)
PCRE_CFLAGS += -fPIC
PCRE_JIT = --disable-jit
else ifeq ($(OS),OpenBSD)
# jit will need RWX memory
PCRE_JIT = --disable-jit
else ifeq ($(OS),WASI)
# no executable memory, and no JIT backend for WebAssembly
PCRE_JIT = --disable-jit
else
PCRE_JIT = --enable-jit
endif

PCRE_CONFIGURE_OPTS :=
PCRE_MAKE_TARGETS :=
PCRE_INSTALL_TARGETS := install
PCRE_DEBUG_CFLAGS := -g -O0
ifeq ($(OS),WASI)
# Without the JIT every match runs in the interpreter, so it keeps the optimization above.
PCRE_DEBUG_CFLAGS := -g
# configure does not recompile objects built with other flags: a new configuration starts empty.
PCRE_FRESH_BUILDDIR = rm -rf $(dir $@)
# The 8-bit library and its metadata only: pcre2grep and pcre2test need processes and
# clocks WASI does not have, and Julia uses neither the POSIX wrapper nor pcre2-config.
PCRE_CONFIGURE_OPTS += --disable-shared --enable-static --disable-pcre2grep-callout
PCRE_MAKE_TARGETS := libpcre2-8.la
PCRE_INSTALL_TARGETS := install-libLTLIBRARIES install-nodist_includeHEADERS install-pkgconfigDATA \
	lib_LTLIBRARIES=libpcre2-8.la pkgconfig_DATA=libpcre2-8.pc
endif
PCRE_INSTALL = MSYS2_ARG_CONV_EXCL="prefix=" $$(MAKE) -C $1 $(PCRE_INSTALL_TARGETS) $$(MAKE_COMMON) $3 DESTDIR="$2"

$(SRCCACHE)/pcre2-$(PCRE_VER).tar.bz2: | $(SRCCACHE)
	$(JLDOWNLOAD) $@ https://github.com/PCRE2Project/pcre2/releases/download/pcre2-$(PCRE_VER)/pcre2-$(PCRE_VER).tar.bz2

$(SRCCACHE)/pcre2-$(PCRE_VER)/source-extracted: $(SRCCACHE)/pcre2-$(PCRE_VER).tar.bz2
	$(JLCHECKSUM) $<
	cd $(dir $<) && $(TAR) -jxf $(notdir $<)
	echo 1 > $@

checksum-pcre: $(SRCCACHE)/pcre2-$(PCRE_VER).tar.bz2
	$(JLCHECKSUM) $<

$(BUILDDIR)/pcre2-$(PCRE_VER)/build-configured: $(SRCCACHE)/pcre2-$(PCRE_VER)/source-extracted
	$(PCRE_FRESH_BUILDDIR)
	mkdir -p $(dir $@)
	cd $(dir $@) && \
	$(dir $<)/configure $(CONFIGURE_COMMON) $(PCRE_JIT) $(PCRE_CONFIGURE_OPTS) --includedir=$(build_includedir) CFLAGS="$(CFLAGS) $(PCRE_CFLAGS) $(PCRE_DEBUG_CFLAGS)" LDFLAGS="$(LDFLAGS) $(PCRE_LDFLAGS)"
	echo 1 > $@

ifeq ($(OS),WASI)
$(BUILDDIR)/pcre2-$(PCRE_VER)/build-configured: $(SRCDIR)/pcre.mk
endif

$(BUILDDIR)/pcre2-$(PCRE_VER)/build-compiled: $(BUILDDIR)/pcre2-$(PCRE_VER)/build-configured
	$(MAKE) -C $(dir $<) $(LIBTOOL_CCLD) $(PCRE_MAKE_TARGETS)
	echo 1 > $@

$(BUILDDIR)/pcre2-$(PCRE_VER)/build-checked: $(BUILDDIR)/pcre2-$(PCRE_VER)/build-compiled
ifeq ($(OS),$(BUILD_OS))
ifneq ($(OS),WINNT)
	$(MAKE) -C $(dir $@) check -j1
endif
endif
	echo 1 > $@

$(eval $(call staged-install, \
	pcre,pcre2-$$(PCRE_VER), \
	PCRE_INSTALL,$$(LIBTOOL_CCLD),, \
	rm -f $$(build_shlibdir)/libpcre2-posix.* && \
	$$(INSTALL_NAME_CMD)libpcre2-8.$$(SHLIB_EXT) $$(build_shlibdir)/libpcre2-8.$$(SHLIB_EXT)))

clean-pcre:
	-rm -f $(BUILDDIR)/pcre2-$(PCRE_VER)/build-configured $(BUILDDIR)/pcre2-$(PCRE_VER)/build-compiled
	-if [ -d $(BUILDDIR)/pcre2-$(PCRE_VER) ]; then $(MAKE) -C $(BUILDDIR)/pcre2-$(PCRE_VER) clean; fi

distclean-pcre:
	rm -rf $(SRCCACHE)/pcre2-$(PCRE_VER).tar.bz2 $(SRCCACHE)/pcre2-$(PCRE_VER) $(BUILDDIR)/pcre2-$(PCRE_VER)


get-pcre: $(SRCCACHE)/pcre2-$(PCRE_VER).tar.bz2
extract-pcre: $(SRCCACHE)/pcre2-$(PCRE_VER)/source-extracted
configure-pcre: $(BUILDDIR)/pcre2-$(PCRE_VER)/build-configured
compile-pcre: $(BUILDDIR)/pcre2-$(PCRE_VER)/build-compiled
fastcheck-pcre: check-pcre
check-pcre: $(BUILDDIR)/pcre2-$(PCRE_VER)/build-checked

else # USE_BINARYBUILDER_PCRE

$(eval $(call bb-install,pcre,PCRE,false))

endif
