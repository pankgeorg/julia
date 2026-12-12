# Define a set of targets for downloading, caching, and building the source of
# a stdlib library. The commit and git branch should be defined in a file
# $stdlib_name.version in the current directory. See the git-external macro for
# additional documentation.
#
# Parameters to the stdlib-external macro:
#
#   $1 = stdlib_name
#   $2 = var_prefix (by convention, use upper cased stdlib_name)
#   $3 = optional patches, applied in order; each has a sibling .tree file
#        recording the input tree it applies to

include $(JULIAHOME)/deps/tools/git-external.mk

define stdlib-external

$$(eval $$(call git-external,$1,$2,,,$$(BUILDDIR)))
ifneq ($3,)
$2_INSTALL_DIR := $$($2_SRC_DIR)-patched
$2_PATCH_LIST := $$(BUILDDIR)/$$($2_INSTALL_DIR).patches
ifeq ($(OS),WASI)
ifneq ($$(shell readlink "$$(build_datarootdir)/julia/stdlib/$$(VERSDIR)/$1"),$$(abspath $$(BUILDDIR)/$$($2_INSTALL_DIR)))
$$(build_prefix)/manifest/$$(VERSDIR)/$1: stdlib-external-link-force
endif
.PHONY: stdlib-external-link-force
endif
# The list file changes exactly when the list of patches does, so that adding,
# removing or reordering a patch rebuilds the patched tree.
$$($2_PATCH_LIST): stdlib-external-patch-list
	@printf '%s\n' $3 > $$@.tmp
	@if cmp -s $$@.tmp $$@; then rm -f $$@.tmp; else mv $$@.tmp $$@; fi
.PHONY: stdlib-external-patch-list
stdlib-external-patch-list:
$$(BUILDDIR)/$$($2_INSTALL_DIR)/build-compiled: $$(BUILDDIR)/$$($2_SRC_DIR)/source-extracted $3 $(addsuffix .tree,$3) $$($2_PATCH_LIST) $$(JULIAHOME)/deps/tools/verify-git-tree.py $$(JULIAHOME)/deps/tools/stdlib-external.mk $$(SRCDIR)/$1.version
	rm -rf $$(@D).tmp
	mkdir -p $$(@D).tmp
	cp -R $$(dir $$<). $$(@D).tmp
	rm -rf $$(@D).tmp/.git
	rm -f $$(@D).tmp/source-extracted $$(@D).tmp/build-compiled
	for t in $(addsuffix .tree,$3); do $$(PYTHON) "$$(JULIAHOME)/deps/tools/verify-git-tree.py" "$$(@D).tmp" "$$$$(cat "$$$$t")" $1 || exit 1; done
	cd $$(@D).tmp && for p in $3; do patch --batch --forward --fuzz=0 --no-backup-if-mismatch -p1 < $$$$p || exit 1; done
	echo 1 > $$(@D).tmp/build-compiled
	rm -rf $$(@D)
	mv $$(@D).tmp $$(@D)
clean-$1:
	rm -rf $$(BUILDDIR)/$$($2_INSTALL_DIR) $$(BUILDDIR)/$$($2_INSTALL_DIR).tmp $$($2_PATCH_LIST) $$($2_PATCH_LIST).tmp
distclean-$1: clean-$1
else
$$(BUILDDIR)/$$($2_SRC_DIR)/build-compiled: $$(BUILDDIR)/$$($2_SRC_DIR)/source-extracted
	@# no build steps
	echo 1 > $$@
clean-$1:
	-rm -f $$(BUILDDIR)/$$($2_SRC_DIR)/build-compiled
endif
$$(eval $$(call symlink_install,$$$$(VERSDIR)/$1,$$$$($(if $3,$2_INSTALL_DIR,$2_SRC_DIR)),$$$$(build_datarootdir)/julia/stdlib))
get-$1: $$($2_SRC_FILE)
extract-$1: $$(BUILDDIR)/$$($2_SRC_DIR)/source-extracted
configure-$1: extract-$1
compile-$1: $$(BUILDDIR)/$$($(if $3,$2_INSTALL_DIR,$2_SRC_DIR))/build-compiled
install-$1: install-$$(VERSDIR)/$1
uninstall-$1: uninstall-$$(VERSDIR)/$1
reinstall-$1: reinstall-$$(VERSDIR)/$1
version-check-$1: version-check-$$(VERSDIR)/$1
clean-$1: clean-$$(VERSDIR)/$1
.PHONY: $(addsuffix -$1,get extract configure compile install uninstall reinstall clean)
endef
