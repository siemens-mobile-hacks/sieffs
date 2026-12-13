# SPDX-License-Identifier: MIT
# Private stock images and emulator fixtures are separate from the public host tests.
STOCK_SUITE ?= all
STOCK_PHONE ?= all
.PHONY: test-images test-stock test-all
test-images: build/sieffsimg
	python3 tests/stock/images.py $(foreach p,$(PHONES),--phone $(p))

build/sieffsimg-cuts: tools/sieffsimg.c $(SRC) include/sieffs.h src/sieffs_internal.h build/compile.flags
	$(COMPILE) -D_DEFAULT_SOURCE -DSIEFFS_TEST_SGOLD_CUTS tools/sieffsimg.c $(SRC) -o $@

test-stock: build/sieffsimg build/sieffsimg-cuts
	python3 tests/stock/matrix.py --suite "$(STOCK_SUITE)" --phone "$(STOCK_PHONE)" $(if $(STOCK_RESUME),--resume "$(STOCK_RESUME)")

# Continue independent suites even if a prerequisite fails.
test-all:
	$(MAKE) -k test-host test-images test-stock
