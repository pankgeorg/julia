# Define a set of targets for downloading, caching, and building the source of
# a stdlib library. The commit and git branch should be defined in a file
# $stdlib_name.version in the current directory. See the git-external macro for
# additional documentation.
#
# Parameters to the stdlib-external macro:
#
#   $1 = stdlib_name
#   $2 = var_prefix (by convention, use upper cased stdlib_name)
#   $3 = optional patch with a sibling .tree file recording the expected input tree

include $(JULIAHOME)/deps/tools/git-external.mk

define stdlib-external

$$(eval $$(call git-external,$1,$2,,,$$(BUILDDIR)))
ifneq ($3,)
$2_INSTALL_DIR := $$($2_SRC_DIR)-patched
$$(BUILDDIR)/$$($2_INSTALL_DIR)/build-compiled: $$(BUILDDIR)/$$($2_SRC_DIR)/source-extracted $3 $3.tree $$(JULIAHOME)/deps/tools/verify-git-tree.py $$(JULIAHOME)/deps/tools/stdlib-external.mk $$(SRCDIR)/$1.version
	rm -rf $$(@D).tmp
	mkdir -p $$(@D).tmp
	cp -R $$(dir $$<). $$(@D).tmp
	rm -rf $$(@D).tmp/.git
	rm -f $$(@D).tmp/source-extracted $$(@D).tmp/build-compiled
	$$(PYTHON) "$$(JULIAHOME)/deps/tools/verify-git-tree.py" "$$(@D).tmp" "$$$$(cat '$3.tree')" $1
	cd $$(@D).tmp && patch --batch --forward --fuzz=0 --no-backup-if-mismatch -p1 < $3
	echo 1 > $$(@D).tmp/build-compiled
	rm -rf $$(@D)
	mv $$(@D).tmp $$(@D)
clean-$1:
	rm -rf $$(BUILDDIR)/$$($2_INSTALL_DIR) $$(BUILDDIR)/$$($2_INSTALL_DIR).tmp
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
