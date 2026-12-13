# $1 name, $2 variable prefix, $3 extraction root, $4 optional Git pathspecs.
# The shared cache holds one commit per repository. Only the extracted files
# enter the build tree and the installed standard libraries.
define wasi-source
$2_SRC_DIR := $1-$$($2_WASI_SHA1)
$2_SRC_FILE := $$(SRCCACHE)/$$($2_SRC_DIR).git/source-fetched

$$($2_SRC_FILE): | $$(SRCCACHE)
	git init -q --bare "$$(@D)"
	git -C "$$(@D)" fetch --no-tags --depth=1 "$$($2_WASI_GIT_URL)" "$$($2_WASI_SHA1):refs/heads/source"
	echo "$$($2_WASI_SHA1)" > $$@

$3/$$($2_SRC_DIR)/source-extracted: $$($2_SRC_FILE)
	rm -rf "$$(@D)"
	mkdir -p "$$(@D)"
	git -C "$$(dir $$<)" --work-tree="$$(abspath $$(@D))" restore --source="$$($2_WASI_SHA1)" --worktree -- $(or $4,.)
	echo 1 > $$@

checksum-$1: $$($2_SRC_FILE)
	git -C "$$(dir $$<)" cat-file -e "$$($2_WASI_SHA1)^{commit}"
distclean-$1:
	rm -rf "$3/$$($2_SRC_DIR)" "$$(dir $$($2_SRC_FILE))"
.PHONY: checksum-$1 distclean-$1
endef
