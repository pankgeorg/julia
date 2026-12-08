PUREBLAS_FILES := $(SRCDIR)/pureblas
PUREBLAS_PINS := $(PUREBLAS_FILES)/sources.tsv
PUREBLAS_STAGE := $(build_datarootdir)/julia/pureblas
PUREBLAS_SERVER ?= https://pkg.julialang.org

define pureblas-source
PUREBLAS_ARCHIVES += $(SRCCACHE)/pureblas/$1/$2.tar.gz
$(SRCCACHE)/pureblas/$1/$2.tar.gz:
	mkdir -p "$$(@D)"
	@tmp=$$$$(mktemp "$$@.XXXXXX") && trap 'rm -f "$$$$tmp"' EXIT && \
	$(JLDOWNLOAD) "$$$$tmp" "$(if $3,$3,$(PUREBLAS_SERVER)/package/$1/$2)" && mv "$$$$tmp" "$$@"
endef
$(foreach pin,$(shell awk 'NF >= 5 && $$1 != "\043" { print $$2 "|" $$4 "|" $$6 }' $(PUREBLAS_PINS)),\
	$(eval $(call pureblas-source,$(word 1,$(subst |, ,$(pin))),$(word 2,$(subst |, ,$(pin))),$(word 3,$(subst |, ,$(pin))))))

$(PUREBLAS_STAGE)/Manifest.toml: $(SRCDIR)/pureblas.mk $(SRCDIR)/tools/verify-git-tree.py $(wildcard $(PUREBLAS_FILES)/*) $(PUREBLAS_ARCHIVES)
	$(PYTHON) "$(PUREBLAS_FILES)/stage.py" "$(SRCCACHE)/pureblas" "$(PUREBLAS_STAGE)"

UNINSTALL_pureblas := pureblas pureblas-uninstaller $(PUREBLAS_STAGE)

$(build_prefix)/manifest/pureblas: $(PUREBLAS_STAGE)/Manifest.toml | $(build_prefix)/manifest
	printf '%s\n' '$(UNINSTALL_pureblas)' > $@

define pureblas-uninstaller
uninstall-$1: clean-$1
endef

get-pureblas: $(PUREBLAS_ARCHIVES)
extract-pureblas configure-pureblas compile-pureblas check-pureblas fastcheck-pureblas stage-pureblas: $(PUREBLAS_STAGE)/Manifest.toml
install-pureblas: $(build_prefix)/manifest/pureblas
clean-pureblas:
	$(PYTHON) "$(PUREBLAS_FILES)/stage.py" --clean "$(PUREBLAS_STAGE)"
	rm -f "$(build_prefix)/manifest/pureblas"
distclean-pureblas: clean-pureblas
	rm -rf "$(SRCCACHE)/pureblas"
.PHONY: $(addsuffix -pureblas,get extract configure compile check fastcheck stage install clean distclean)
