include $(SRCDIR)/wasi-sdk.version

WASI_SDK_SRCCACHE ?= $(BUILDROOT)/deps/wasi-sdk/srccache
WASI_LIBC32_ARCHIVE := $(WASI_SDK_SRCCACHE)/wasi-libc32-$(WASI_LIBC32_REV).tar.gz
WASI_LIBC64_ARCHIVE := $(WASI_SDK_SRCCACHE)/wasi-libc64-$(WASI_LIBC64_REV).tar.gz
$(eval $(call dir_target,$(WASI_SDK_SRCCACHE)))

$(WASI_LIBC32_ARCHIVE): | $(WASI_SDK_SRCCACHE)
	$(JLDOWNLOAD) $@ https://codeload.github.com/WebAssembly/wasi-libc/tar.gz/$(WASI_LIBC32_REV)

$(WASI_LIBC64_ARCHIVE): | $(WASI_SDK_SRCCACHE)
	$(JLDOWNLOAD) $@ https://codeload.github.com/trcrsired/wasi-libc/tar.gz/$(WASI_LIBC64_REV)

WASI_LIBC_ARCHIVE := $(WASI_LIBC$(patsubst wasm%-wasip1,%,$(XC_HOST))_ARCHIVE)
WASI_LIBC_SOURCE := $(WASI_SDK_BUILDDIR)/libc-source
WASI_SDK_LLVM := $(WASI_SDK_SRCCACHE)/llvm-runtimes-$(LLVM_WASI_VC_REVISION)
WASI_SDK_RUNTIMES := $(WASI_SDK_BUILDDIR)/llvm-runtimes
WASI_SDK_LOCALE_PATCH := $(SRCDIR)/patches/wasi-libcxx-locale.patch
WASI_SDK_STAGE := $(WASI_SDK_BUILDDIR)/stage
WASI_SDK_STAGE_RESOURCE := $(WASI_SDK_STAGE)/lib/clang-resource
WASI_SDK_STAGE_BUILTINS := $(WASI_SDK_STAGE_RESOURCE)/lib/$(ARCH)-unknown-wasip1/libclang_rt.builtins.a
WASI_SDK_NOTICE_TOOL := $(JULIAHOME)/contrib/wasi-notices/receipt.py
WASI_SDK_JOBS ?= 4
WASI_SDK_PATCH := patch -p1 -f --fuzz=0 --no-backup-if-mismatch

ifeq ($(ARCH),wasm64)
WASI_LIBC_PATCHES := $(addprefix $(SRCDIR)/patches/wasi-libc64-,setjmp-rt.patch int64-constants.patch)
endif

$(WASI_SDK_LLVM)/source-fetched: $(SRCDIR)/llvm.version | $(WASI_SDK_SRCCACHE)
	rm -rf "$(WASI_SDK_LLVM).tmp"
	git init -q "$(WASI_SDK_LLVM).tmp"
	git -C "$(WASI_SDK_LLVM).tmp" remote add origin "$(LLVM_GIT_URL)"
	git -C "$(WASI_SDK_LLVM).tmp" config remote.origin.promisor true
	git -C "$(WASI_SDK_LLVM).tmp" config remote.origin.partialclonefilter blob:none
	git -C "$(WASI_SDK_LLVM).tmp" sparse-checkout set --no-cone \
		/compiler-rt/lib/builtins/ /libcxx/ /libcxxabi/ /libunwind/ /libc/ /runtimes/ /cmake/ \
		/llvm/cmake/ /llvm/utils/llvm-lit/ /third-party/ \
		'!/libcxx/test/' '!/libcxxabi/test/' '!/libunwind/test/' '!/libc/test/' '!/third-party/benchmark/'
	GIT_NO_LAZY_FETCH=1 git -C "$(WASI_SDK_LLVM).tmp" cat-file -e "$(LLVM_WASI_VC_REVISION)^{commit}" || \
		git -C "$(WASI_SDK_LLVM).tmp" fetch --depth 1 --filter=blob:none origin "$(LLVM_WASI_VC_REVISION)"
	git -C "$(WASI_SDK_LLVM).tmp" checkout -q --detach "$(LLVM_WASI_VC_REVISION)"
	rm -rf "$(WASI_SDK_LLVM)"
	mv "$(WASI_SDK_LLVM).tmp" "$(WASI_SDK_LLVM)"
	echo 1 > "$@"

$(WASI_LIBC_SOURCE)/source-patched: $(WASI_LIBC_ARCHIVE) $(WASI_LIBC_PATCHES) $(SRCDIR)/wasi-sdk.version $(SRCDIR)/wasi-sdk.mk
	$(JLCHECKSUM) "$<"
	rm -rf "$(WASI_LIBC_SOURCE)"
	mkdir -p "$(WASI_LIBC_SOURCE)"
	$(TAR) -xf "$<" --strip-components=1 -C "$(WASI_LIBC_SOURCE)"
	set -e; for patch in $(WASI_LIBC_PATCHES); do $(WASI_SDK_PATCH) -d "$(WASI_LIBC_SOURCE)" < "$$patch"; done
	echo 1 > "$@"

$(WASI_SDK_RUNTIMES)/source-patched: $(WASI_SDK_LLVM)/source-fetched $(WASI_SDK_LOCALE_PATCH) $(SRCDIR)/wasi-sdk.mk
	rm -rf "$(WASI_SDK_RUNTIMES)"
	mkdir -p "$(WASI_SDK_RUNTIMES)/llvm/utils"
	cp -R $(addprefix "$(WASI_SDK_LLVM)/",libcxx libcxxabi libunwind libc runtimes cmake third-party) "$(WASI_SDK_RUNTIMES)"
	cp -R "$(WASI_SDK_LLVM)/llvm/cmake" "$(WASI_SDK_RUNTIMES)/llvm"
	cp -R "$(WASI_SDK_LLVM)/llvm/utils/llvm-lit" "$(WASI_SDK_RUNTIMES)/llvm/utils"
	$(WASI_SDK_PATCH) -d "$(WASI_SDK_RUNTIMES)" < "$(WASI_SDK_LOCALE_PATCH)"
	echo 1 > "$@"

WASI_SDK_NM := $(WASI_TOOLCHAIN_PREFIX)llvm-nm
WASI_SDK_TOOLCHAIN := $(SRCDIR)/tools/wasi-toolchain.cmake
WASI_SDK_BUILTINS_MK := $(SRCDIR)/tools/wasi-builtins.mk
WASI_SDK_RUNTIMES_CACHE := $(SRCDIR)/tools/wasi-runtimes.cmake
WASI_SDK_LIBC_BUILD := $(WASI_SDK_BUILDDIR)/libc-build
WASI_SDK_CXX_BUILD := $(WASI_SDK_BUILDDIR)/cxx-build
WASI_SDK_CXX_INSTALL := $(WASI_SDK_BUILDDIR)/cxx-install
WASI_SDK_CLANG_RESOURCE_DIR := $(shell $(WASI_CC) -print-resource-dir 2>/dev/null)
WASI_SDK_PREFIX_MAP := $(WASI_PREFIX_MAP) \
	$(call wasi_file_prefix_map,$(WASI_SDK_CLANG_RESOURCE_DIR),$(WASI_VIRTUAL_RESOURCE_DIR)) \
	-ffile-prefix-map=$(WASI_SDK_BUILDDIR)=$(WASI_IMAGE_ROOT)/sdk/build \
	-ffile-prefix-map=$(WASI_SDK_STAGE)=$(WASI_VIRTUAL_SYSROOT) \
	-ffile-prefix-map=$(WASI_SDK_STAGE_RESOURCE)=$(WASI_VIRTUAL_RESOURCE_DIR)
WASI_SDK_LIBC_FLAGS := $(WASI_SDK_PREFIX_MAP) \
	-ffile-prefix-map=$(WASI_LIBC_SOURCE)=$(WASI_IMAGE_ROOT)/sdk/wasi-libc
WASI_SDK_RUNTIME_FLAGS := $(WASI_SDK_PREFIX_MAP) -resource-dir=$(WASI_SDK_STAGE_RESOURCE) \
	-ffile-prefix-map=$(WASI_SDK_RUNTIMES)=.
WASI_SDK_CXX_FLAGS := $(WASI_SDK_RUNTIME_FLAGS) $(WASI_EH_FLAGS) -fwasm-exceptions

$(WASI_SDK_BUILDDIR)/build-compiled: $(WASI_LIBC_SOURCE)/source-patched $(WASI_SDK_RUNTIMES)/source-patched \
		$(SRCDIR)/wasi-sdk.mk $(WASI_SDK_TOOLCHAIN) $(WASI_SDK_BUILTINS_MK) $(WASI_SDK_RUNTIMES_CACHE) \
		$(SRCDIR)/tools/Platform/WASI.cmake $(JULIAHOME)/Make.inc \
		$(WASI_SDK_NOTICE_TOOL) \
		$(wildcard $(JULIAHOME)/$(MAKE_USER_FNAME) $(BUILDROOT)/$(MAKE_USER_FNAME))
	rm -rf "$(WASI_SDK_STAGE)" "$(WASI_SDK_LIBC_BUILD)" "$(WASI_SDK_CXX_BUILD)" "$(WASI_SDK_CXX_INSTALL)"
	mkdir -p "$(WASI_SDK_LIBC_BUILD)"
ifeq ($(ARCH),wasm32)
	$(AR) rcs "$(WASI_SDK_LIBC_BUILD)/empty-builtins.a"
	$(CMAKE) -S "$(WASI_LIBC_SOURCE)" -B "$(WASI_SDK_LIBC_BUILD)" -G Ninja \
		-DCMAKE_C_COMPILER="$$(command -v "$(WASI_CC)")" -DCMAKE_AR="$$(command -v "$(AR)")" \
		-DCMAKE_NM="$$(command -v "$(WASI_SDK_NM)")" -DCMAKE_INSTALL_PREFIX="$(WASI_SDK_STAGE)" \
		-DTARGET_TRIPLE="$(XC_HOST)" -DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_C_FLAGS="$(WASI_SDK_LIBC_FLAGS)" -DCMAKE_ASM_FLAGS="$(WASI_SDK_LIBC_FLAGS)" \
		-DBUILD_SHARED=OFF -DBUILD_TESTS=OFF -DSETJMP=ON -DMALLOC=dlmalloc \
		-DBUILTINS_LIB="$(WASI_SDK_LIBC_BUILD)/empty-builtins.a"
	$(CMAKE) --build "$(WASI_SDK_LIBC_BUILD)" --parallel $(WASI_SDK_JOBS)
	$(CMAKE) --install "$(WASI_SDK_LIBC_BUILD)"
else
	$(MAKE) -C "$(WASI_LIBC_SOURCE)" WASM64=yes TARGET_TRIPLE="$(XC_HOST)" \
		CC="$(WASI_CC) $(WASI_SDK_LIBC_FLAGS)" AR="$(AR)" NM="$(WASI_SDK_NM)" SYSROOT="$(WASI_SDK_STAGE)" \
		OBJDIR="$(WASI_SDK_LIBC_BUILD)" no-check-symbols
endif
	mkdir -p "$(dir $(WASI_SDK_STAGE_BUILTINS))"
	$(WASI_PYTHON) "$(WASI_SDK_NOTICE_TOOL)" "$(WASI_SDK_STAGE)/.wasi-libc-notices.json" \
		"$(WASI_LIBC$(patsubst wasm%-wasip1,%,$(XC_HOST))_REV)" "$(WASI_SDK_STAGE)" \
		"$(WASI_SDK_STAGE)/lib/$(XC_HOST)/"*.a "$(WASI_SDK_STAGE)/lib/$(XC_HOST)/"crt*.o
	ln -s "$(WASI_SDK_CLANG_RESOURCE_DIR)/include" "$(WASI_SDK_STAGE_RESOURCE)/include"
	builtins="$$($(WASI_CC) --target=$(XC_HOST) --sysroot="$(WASI_SDK_STAGE)" -print-libgcc-file-name)"; \
		if test -r "$$builtins"; then \
			cp "$$builtins" "$(WASI_SDK_STAGE_BUILTINS)"; \
		else \
			$(MAKE) -f "$(WASI_SDK_BUILTINS_MK)" CC="$(WASI_CC)" AR="$(AR)" \
				target="$(XC_HOST)" sysroot="$(WASI_SDK_STAGE)" resource="$(WASI_SDK_STAGE_RESOURCE)" \
				prefix_map="$(WASI_SDK_PREFIX_MAP)" \
				source="$(WASI_SDK_LLVM)/compiler-rt/lib/builtins" \
				build="$(WASI_SDK_LIBC_BUILD)/builtins" archive="$(WASI_SDK_STAGE_BUILTINS)" && \
			$(WASI_PYTHON) "$(WASI_SDK_NOTICE_TOOL)" "$(WASI_SDK_STAGE)/.compiler-rt-notices.json" \
				"$(LLVM_WASI_VC_REVISION)" "$(WASI_SDK_STAGE)" "$(WASI_SDK_STAGE_BUILTINS)"; \
		fi
	$(CMAKE) -S "$(WASI_SDK_RUNTIMES)/runtimes" -B "$(WASI_SDK_CXX_BUILD)" -G Ninja \
		-C "$(WASI_SDK_RUNTIMES_CACHE)" -DCMAKE_TOOLCHAIN_FILE="$(WASI_SDK_TOOLCHAIN)" \
		-DCMAKE_SYSTEM_NAME=WASI -DCMAKE_SYSTEM_PROCESSOR="$(ARCH)" \
		-DCMAKE_C_COMPILER="$$(command -v "$(WASI_CC)")" -DCMAKE_CXX_COMPILER="$$(command -v "$(WASI_CXX)")" \
		-DCMAKE_ASM_COMPILER="$$(command -v "$(WASI_CC)")" -DCMAKE_AR="$$(command -v "$(AR)")" \
		-DCMAKE_RANLIB="$$(command -v "$(RANLIB)")" -DCMAKE_NM="$$(command -v "$(WASI_SDK_NM)")" \
		-DCMAKE_C_COMPILER_TARGET="$(XC_HOST)" -DCMAKE_CXX_COMPILER_TARGET="$(XC_HOST)" \
		-DCMAKE_ASM_COMPILER_TARGET="$(XC_HOST)" -DCMAKE_SYSROOT="$(WASI_SDK_STAGE)" \
		-DWASI_SYSROOT="$(WASI_SDK_STAGE)" -DCMAKE_INSTALL_PREFIX="$(WASI_SDK_CXX_INSTALL)" \
		-DCMAKE_C_FLAGS="$(WASI_SDK_CXX_FLAGS)" -DCMAKE_CXX_FLAGS="$(WASI_SDK_CXX_FLAGS)" \
		-DCMAKE_ASM_FLAGS="$(WASI_SDK_RUNTIME_FLAGS)" \
		-DCMAKE_INSTALL_INCLUDEDIR="include/$(XC_HOST)" \
		-DLIBCXX_INSTALL_INCLUDE_DIR=include/c++/v1 -DLIBCXX_INSTALL_INCLUDE_TARGET_DIR="include/$(XC_HOST)/c++/v1" \
		-DLIBCXX_INSTALL_LIBRARY_DIR="lib/$(XC_HOST)" -DLIBCXXABI_INSTALL_LIBRARY_DIR="lib/$(XC_HOST)" \
		-DLIBUNWIND_INSTALL_INCLUDE_DIR="include/$(XC_HOST)" -DLIBUNWIND_INSTALL_LIBRARY_DIR="lib/$(XC_HOST)"
	$(CMAKE) --build "$(WASI_SDK_CXX_BUILD)" --parallel $(WASI_SDK_JOBS) --target install-unwind install-cxxabi install-cxx
	cp -R "$(WASI_SDK_CXX_INSTALL)/include/c++" "$(WASI_SDK_STAGE)/include/"
	cp -R "$(WASI_SDK_CXX_INSTALL)/include/$(XC_HOST)/c++" "$(WASI_SDK_STAGE)/include/$(XC_HOST)/"
	cp "$(WASI_SDK_CXX_INSTALL)/lib/$(XC_HOST)/"*.a "$(WASI_SDK_STAGE)/lib/$(XC_HOST)/"
	$(AR) qcsL "$(WASI_SDK_STAGE)/lib/$(XC_HOST)/libc++abi.a" "$(WASI_SDK_STAGE)/lib/$(XC_HOST)/libunwind.a"
	$(WASI_PYTHON) "$(WASI_SDK_NOTICE_TOOL)" "$(WASI_SDK_STAGE)/.cxx-notices.json" \
		"$(LLVM_WASI_VC_REVISION)" "$(WASI_SDK_STAGE)" "$(WASI_SDK_STAGE)/lib/$(XC_HOST)/libc++.a" \
		"$(WASI_SDK_STAGE)/lib/$(XC_HOST)/libc++abi.a" "$(WASI_SDK_STAGE)/lib/$(XC_HOST)/libunwind.a"
	echo 1 > "$@"

$(WASI_SDK_STAMP): $(WASI_SDK_BUILDDIR)/build-compiled
	rm -rf "$(WASI_SYSROOT).tmp"
	cp -R "$(WASI_SDK_STAGE)" "$(WASI_SYSROOT).tmp"
	rm -rf "$(WASI_SYSROOT)"
	mv "$(WASI_SYSROOT).tmp" "$(WASI_SYSROOT)"
	echo 1 > "$@"

get-wasi-sdk: $(WASI_LIBC_ARCHIVE) $(WASI_SDK_LLVM)/source-fetched
extract-wasi-sdk configure-wasi-sdk: $(WASI_LIBC_SOURCE)/source-patched $(WASI_SDK_RUNTIMES)/source-patched
compile-wasi-sdk: $(WASI_SDK_BUILDDIR)/build-compiled
install-wasi-sdk stage-wasi-sdk: $(WASI_SDK_STAMP)
version-check-wasi-sdk:
check-wasi-sdk fastcheck-wasi-sdk: $(WASI_SDK_STAMP)
	test "$$($(CC) -print-file-name=libc.a)" = "$(WASI_SYSROOT)/lib/$(XC_HOST)/libc.a"
	test -r "$$($(CC) -print-libgcc-file-name)"
	test -r "$$($(CXX) -print-file-name=libc++.a)"

.PHONY: get-wasi-sdk extract-wasi-sdk configure-wasi-sdk compile-wasi-sdk check-wasi-sdk fastcheck-wasi-sdk \
	install-wasi-sdk stage-wasi-sdk version-check-wasi-sdk uninstall-wasi-sdk clean-wasi-sdk distclean-wasi-sdk

uninstall-wasi-sdk:
	rm -rf "$(WASI_SYSROOT)"

clean-wasi-sdk: uninstall-wasi-sdk
	rm -rf "$(WASI_SDK_BUILDDIR)"

distclean-wasi-sdk: clean-wasi-sdk
	rm -rf "$(WASI_LIBC_ARCHIVE)" "$(WASI_SDK_LLVM)"

# Start target compiler probes only after the SDK is installed.
$(LIBUV_BUILDDIR)/build-configured \
$(BUILDDIR)/pcre2-$(PCRE_VER)/build-configured \
$(BUILDDIR)/dsfmt-$(DSFMT_VER)/build-compiled \
$(BUILDDIR)/gmp-$(GMP_VER)/build-configured \
$(BUILDDIR)/mpfr-$(MPFR_VER)/build-configured \
$(UTF8PROC_BUILDDIR)/build-compiled \
$(BUILDDIR)/$(ZLIB_SRC_DIR)/build-configured \
$(BUILDDIR)/$(ZSTD_SRC_DIR)/build-configured \
$(CPUFEATURES_BUILDDIR)/build-compiled \
$(BUILDDIR)/$(OPENBLAS_SRC_DIR)/build-compiled \
$(BUILDDIR)/$(BLASTRAMPOLINE_SRC_DIR)/build-compiled \
$(BUILDDIR)/$(LLVM_WASI_BUILD)/build-configured: $(WASI_SDK_STAMP)
