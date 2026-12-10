## CURL ##
include $(SRCDIR)/curl.version

ifeq ($(OS),WASI)
# Sockets and name lookup come from libuv's WASI port (deps/patches/libuv-wasi-posix.patch).
CURL_WASI_TLS ?= openssl
$(BUILDDIR)/curl-$(CURL_VER)/build-configured: | $(build_prefix)/manifest/libuv $(build_prefix)/manifest/zlib
ifeq ($(CURL_WASI_TLS),openssl)
$(BUILDDIR)/curl-$(CURL_VER)/build-configured: | $(build_prefix)/manifest/openssl
endif
else
ifeq ($(USE_SYSTEM_OPENSSL), 0)
$(BUILDDIR)/curl-$(CURL_VER)/build-configured: | $(build_prefix)/manifest/openssl
endif

ifeq ($(USE_SYSTEM_LIBSSH2), 0)
$(BUILDDIR)/curl-$(CURL_VER)/build-configured: | $(build_prefix)/manifest/libssh2
endif

ifeq ($(USE_SYSTEM_ZLIB), 0)
$(BUILDDIR)/curl-$(CURL_VER)/build-configured: | $(build_prefix)/manifest/zlib
endif

ifeq ($(USE_SYSTEM_NGHTTP2), 0)
$(BUILDDIR)/curl-$(CURL_VER)/build-configured: | $(build_prefix)/manifest/nghttp2
endif
endif

ifneq ($(USE_BINARYBUILDER_CURL),1)
CURL_LDFLAGS := $(RPATH_ESCAPED_ORIGIN) -Wl,-rpath,$(build_shlibdir)

# On older Linuces (those that use OpenSSL < 1.1) we include `libpthread` explicitly.
# It doesn't hurt to include it explicitly elsewhere, so we do so.
ifeq ($(OS),Linux)
CURL_LDFLAGS += -lpthread
endif

$(SRCCACHE)/curl-$(CURL_VER).tar.bz2: | $(SRCCACHE)
	$(JLDOWNLOAD) $@ https://curl.se/download/curl-$(CURL_VER).tar.bz2

$(SRCCACHE)/curl-$(CURL_VER)/source-extracted: $(SRCCACHE)/curl-$(CURL_VER).tar.bz2
	$(JLCHECKSUM) $<
	cd $(dir $<) && $(TAR) -jxf $(notdir $<)
	echo 1 > $@

checksum-curl: $(SRCCACHE)/curl-$(CURL_VER).tar.bz2
	$(JLCHECKSUM) $<

$(SRCCACHE)/curl-$(CURL_VER)/source-patched: $(SRCCACHE)/curl-$(CURL_VER)/source-extracted
	echo 1 > $@

## xref: https://github.com/JuliaPackaging/Yggdrasil/blob/master/L/LibCURL/common.jl
# Disable....almost everything
CURL_CONFIGURE_FLAGS := $(CONFIGURE_COMMON)				\
        --without-gnutls						\
        --without-libidn2 --without-librtmp				\
        --without-nss --without-libpsl					\
        --disable-ares --disable-manual					\
        --disable-ldap --disable-ldaps --without-zsh-functions-dir	\
        --disable-static --without-libgsasl				\
        --without-brotli
# A few things we actually enable
CURL_CONFIGURE_FLAGS +=											\
        --with-libssh2=${build_prefix} --with-zlib=${build_prefix} --with-zstd=${build_prefix} --with-nghttp2=${build_prefix}	\
        --enable-versioned-symbols

# We use different TLS libraries on different platforms.
#   On Windows, we use schannel
#   On macOS, we use OpenSSL and validate using SecTrust by default
#   On other platforms, we use OpenSSL
ifeq ($(OS), WINNT)
CURL_TLS_CONFIGURE_FLAGS := --with-schannel
else ifeq ($(OS), Darwin)
CURL_TLS_CONFIGURE_FLAGS := --with-openssl
CURL_TLS_CONFIGURE_FLAGS += --with-apple-sectrust
else
CURL_TLS_CONFIGURE_FLAGS := --with-openssl
endif
CURL_CONFIGURE_FLAGS += $(CURL_TLS_CONFIGURE_FLAGS)

ifeq ($(OS),WASI)
CURL_LDFLAGS := -L$(build_libdir)
CURL_WASI_LIBS := -luv -lwasi-emulated-signal -lwasi-emulated-process-clocks
# One static archive for a module with one thread: no shared library, symbol
# versions, threads, threaded resolver (a lookup waits for the host) or multi
# wakeup socket pair; no SSH, HTTP/2 or Unix-domain sockets. The C library
# declares no sockets and has no <netdb.h>: libuv's WASI port installs both,
# and its signal() is emulated. TLS is OpenSSL; CURL_WASI_TLS=none leaves it out.
CURL_CONFIGURE_FLAGS := $(filter-out --disable-static --enable-versioned-symbols --with-libssh2=% \
	--with-zstd=% --with-nghttp2=% $(CURL_TLS_CONFIGURE_FLAGS),$(CURL_CONFIGURE_FLAGS)) \
	--enable-static --disable-shared --disable-threaded-resolver --disable-socketpair --disable-unix-sockets \
	--without-libssh2 --without-zstd --without-nghttp2 --without-libuv --disable-docs \
	ac_cv_header_pthread_h=no
ifeq ($(CURL_WASI_TLS),openssl)
CURL_CONFIGURE_FLAGS += --with-openssl=$(build_prefix) --with-ca-fallback
CURL_WASI_LIBS += -lwasi-emulated-getpid
else
CURL_CONFIGURE_FLAGS += --without-ssl
endif
CURL_CONFIGURE_FLAGS += CPPFLAGS="-I$(build_includedir)/uv/wasi-posix -D_WASI_EMULATED_SIGNAL" \
	LIBS="$(CURL_WASI_LIBS)"
# The default CA roots (NetworkOptions.bundled_ca_roots) come from libgit2's recipe.
install-curl: $(build_datarootdir)/julia/cert.pem
endif

$(BUILDDIR)/curl-$(CURL_VER)/build-configured: $(SRCCACHE)/curl-$(CURL_VER)/source-patched
	mkdir -p $(dir $@)
	cd $(dir $@) && \
	$(dir $<)/configure $(CURL_CONFIGURE_FLAGS) \
		CFLAGS="$(CFLAGS) $(CURL_CFLAGS)" LDFLAGS="$(LDFLAGS) $(CURL_LDFLAGS)"
	echo 1 > $@

$(BUILDDIR)/curl-$(CURL_VER)/build-compiled: $(BUILDDIR)/curl-$(CURL_VER)/build-configured
	$(MAKE) -C $(dir $<) $(MAKE_COMMON)
	echo 1 > $@

$(BUILDDIR)/curl-$(CURL_VER)/build-checked: $(BUILDDIR)/curl-$(CURL_VER)/build-compiled
ifeq ($(OS),$(BUILD_OS))
	$(MAKE) -C $(dir $@) check
endif
	echo 1 > $@

$(eval $(call staged-install, \
	curl,curl-$$(CURL_VER), \
	MAKE_INSTALL,,, \
	$$(INSTALL_NAME_CMD)libcurl.$$(SHLIB_EXT) $$(build_shlibdir)/libcurl.$$(SHLIB_EXT)))

clean-curl:
	-rm -f $(BUILDDIR)/curl-$(CURL_VER)/build-configured $(BUILDDIR)/curl-$(CURL_VER)/build-compiled
	-if [ -d $(BUILDDIR)/curl-$(CURL_VER) ]; then $(MAKE) -C $(BUILDDIR)/curl-$(CURL_VER) clean; fi

distclean-curl:
	rm -rf $(SRCCACHE)/curl-$(CURL_VER).tar.bz2 $(SRCCACHE)/curl-$(CURL_VER) $(BUILDDIR)/curl-$(CURL_VER)

get-curl: $(SRCCACHE)/curl-$(CURL_VER).tar.bz2
extract-curl: $(SRCCACHE)/curl-$(CURL_VER)/source-extracted
configure-curl: $(BUILDDIR)/curl-$(CURL_VER)/build-configured
compile-curl: $(BUILDDIR)/curl-$(CURL_VER)/build-compiled
fastcheck-curl: #none
check-curl: $(BUILDDIR)/curl-$(CURL_VER)/build-checked

else # USE_BINARYBUILDER_CURL
$(eval $(call bb-install,curl,CURL,false))
endif
