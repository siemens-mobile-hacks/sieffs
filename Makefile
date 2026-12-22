# Host build: the library, a simulator of the phones' NOR flash, and the tests.
#   make test      build and run the tests
#   make test-phones  host and BB checks on each volume (tests/phones.md)
#   make test-host    complete host suite without private backups
#   make -j test-power  power cuts and nearly full volumes on the three layouts, in shards
#   make lib/libsieffs.a
CC ?= cc
CFLAGS ?= -std=c17 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Iinclude -Isrc
LAYOUT ?= -Os
# Keep command-line CPPFLAGS intact. Named overrides are optional and independent.
LIMITS := $(foreach v,SIEFFS_NAME_MAX SIEFFS_PATH_MAX,$(if $($v),-D$v=$($v)))
COMPILE := $(CC) $(CPPFLAGS) $(LIMITS) $(CFLAGS)

SRC := $(wildcard src/*.c)

OBJ := $(patsubst src/%.c,build/%.o,$(SRC))

lib/libsieffs.a: $(OBJ)
	@mkdir -p lib
	$(RM) $@
	$(AR) rcs $@ $(OBJ)

# The name limit affects the ABI. Refresh the stamp only when the
# compiler or flags change, including a return to the stock defaults.
.PHONY: FORCE
FORCE:
build/compile.flags: FORCE
	@mkdir -p build
	@printf '%s\n' '$(COMPILE)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@

build/%.o: src/%.c include/sieffs.h src/sieffs_internal.h build/compile.flags
	$(COMPILE) -c $< -o $@

build/test_bb build/sieffsimg build/bench build/sgold-pack: build/compile.flags

.PHONY: test test-host test-phones bbtest
test-host: test test-limits test-power bbtest

build/phone_profiles.h: tests/stock/profiles.json tests/phone_profiles.py
	@mkdir -p build
	python3 tests/phone_profiles.py $< $@

test: test-journal test-found test-sgold test-sgold-pack test-phones build/test_sieffs
	ASAN_OPTIONS=detect_leaks=0 build/test_sieffs

test-phones: build/test_sieffs build/test_bb build/test_sgold_write
	ASAN_OPTIONS=detect_leaks=0 build/test_sgold_write phones
	ASAN_OPTIONS=detect_leaks=0 build/test_sieffs phones
	ASAN_OPTIONS=detect_leaks=0 BB_SKIP= build/test_bb phones

build/test_sieffs: $(SRC) $(wildcard tests/*.c tests/*.h) build/phone_profiles.h build/compile.flags include/sieffs.h src/sieffs_internal.h
	@mkdir -p build
	$(COMPILE) -DSIEFFS_COUNT_WORK -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc -Itests -Ibuild $(SRC) tests/nor_sim.c tests/fw_model.c tests/test_sieffs.c -o $@

# The black-box tests (tests/bb): only the public API, the simulator and fw_model.
#   make bbtest    BB_SCALE=n for longer runs, BB_SEED=n to rerun a seed, BB_ONLY/BB_SKIP=t1,t2
#   make soak      T21's long run (BB_SCALE=20 unless given)
# Groups that fail on known library bugs can be left out with BB_SKIP (e.g. BB_SKIP=t1,t3f).
# BB_SHRINK_RUNS=400 shrinks a failing random run further (default 60). Others: BB_ALLOW_KNOWN=1 lets the known NOSPC/torn-cut states through in t1/t2; BB_EXPECT_WL=1
# asserts T21's erase spread (BB_WEAR_SPREAD=n sets wear_spread); BB_VERBOSE, BB_ALL_FAILS,
# BB_TRACE (2: the faults too), BB_NOSHRINK print more; BB_T3_ONE, BB_T20_OUT, BB_T12_BIG for single cases.
BB_SRC := $(wildcard tests/bb/*.c) tests/nor_sim.c tests/fw_model.c
build/test_bb: build/phone_profiles.h tests/phones.h src/sieffs_internal.h $(SRC) $(BB_SRC) $(wildcard tests/bb/*.h) tests/nor_sim.h tests/fw_model.h include/sieffs.h
	@mkdir -p build
	$(COMPILE) -DSIEFFS_COUNT_WORK -fsanitize=address,undefined -fno-omit-frame-pointer -Wno-format-truncation -Itests -Itests/bb -Ibuild $(SRC) $(BB_SRC) -o $@

bbtest: build/test_bb
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 build/test_bb

soak: build/test_bb
	ASAN_OPTIONS=detect_leaks=0 BB_ONLY=$${BB_ONLY:-t21} BB_SCALE=$${BB_SCALE:-20} build/test_bb

build/sieffsimg: $(SRC) include/sieffs.h src/sieffs_internal.h tools/sieffsimg.c
	@mkdir -p build
	$(COMPILE) -D_DEFAULT_SOURCE -Isrc tools/sieffsimg.c $(SRC) -o $@

img: build/sieffsimg

clean:
	rm -rf build lib
.PHONY: test img clean bbtest soak

build/bench: $(SRC) tests/bench.c include/sieffs.h src/sieffs_internal.h
	@mkdir -p build
	@$(COMPILE) $(SRC) tests/bench.c -o $@

.PHONY: bench bench-csv bench-phone bench-phone-csv
bench: build/bench
	@build/bench --human

bench-csv: build/bench
	@build/bench

bench-phone: build/bench
	@build/bench --human --phone

bench-phone-csv: build/bench
	@build/bench --phone

.PHONY: bench-arm
bench-arm:
	@sh tests/arm-size.sh $(CPPFLAGS) $(LIMITS)

.PHONY: test-sgold
test-sgold: build/test_sgold_write
	@mkdir -p build
	$(COMPILE) -fsanitize=address,undefined -fno-omit-frame-pointer -Itests $(SRC) tests/nor_sim.c tests/test_sgold.c -o build/test_sgold
	ASAN_OPTIONS=detect_leaks=0 build/test_sgold
	ASAN_OPTIONS=detect_leaks=0 build/test_sgold_write

build/test_sgold_write: $(SRC) include/sieffs.h src/sieffs_internal.h tests/nor_sim.c tests/nor_sim.h tests/test_sgold_write.c tests/phones.h build/phone_profiles.h build/compile.flags
	@mkdir -p build
	$(COMPILE) -fsanitize=address,undefined -fno-omit-frame-pointer -Itests -Ibuild $(SRC) tests/nor_sim.c tests/test_sgold_write.c -o $@

build/sgold-pack: tools/sgold_pack.c $(SRC) include/sieffs.h src/sieffs_internal.h
	@mkdir -p build
	$(COMPILE) tools/sgold_pack.c $(SRC) -o $@

.PHONY: test-sgold-pack
test-sgold-pack: build/sgold-pack build/sieffsimg
	python3 tests/test_sgold_pack.py
	python3 tests/sgold_edit.py

.PHONY: test-journal
test-journal:
	@mkdir -p build
	$(COMPILE) -fsanitize=address,undefined -fno-omit-frame-pointer -Itests $(SRC) tests/nor_sim.c tests/test_journal.c -o build/test_journal
	ASAN_OPTIONS=detect_leaks=0 build/test_journal

.PHONY: test-found
test-found:
	@mkdir -p build
	$(COMPILE) -fsanitize=address,undefined -fno-omit-frame-pointer -Itests $(SRC) tests/nor_sim.c tests/test_found.c -o build/test_found
	ASAN_OPTIONS=detect_leaks=0 build/test_found

# Each shard is a target of its own, so that make -j runs them side by side.
# POWER_SEEDS=n: random volumes per shard. One alone: build/test_power full LAYOUT SEED 1.
POWER_SEEDS ?= 5
POWER_CUTS := $(foreach p,0-2048 1-2048 2-1024 2-2048,$(foreach s,0 1 2 3,power-cuts-$p-$s))
POWER_FULL := $(foreach l,0 1 2,$(foreach s,0 1 2,power-full-$l-$s))
.PHONY: test-power power-damage $(POWER_CUTS) $(POWER_FULL)
test-power: power-damage $(POWER_CUTS) $(POWER_FULL)

build/test_power: $(SRC) include/sieffs.h src/sieffs_internal.h tests/nor_sim.c tests/nor_sim.h tests/test_power.c build/compile.flags
	@mkdir -p build
	$(COMPILE) -fsanitize=address,undefined -fno-omit-frame-pointer -Itests $(SRC) tests/nor_sim.c tests/test_power.c -o $@

power-damage: build/test_power
	ASAN_OPTIONS=detect_leaks=0 build/test_power damage

$(POWER_CUTS): build/test_power
	@ASAN_OPTIONS=detect_leaks=0 build/test_power cuts $(subst -, ,$(patsubst power-cuts-%,%,$@)) 4

$(POWER_FULL): build/test_power
	@set -- $(subst -, ,$(patsubst power-full-%,%,$@)); \
	ASAN_OPTIONS=detect_leaks=0 build/test_power full $$1 $$(($$2 * $(POWER_SEEDS) + 1)) $(POWER_SEEDS)

.PHONY: test-limits
test-limits:
	@mkdir -p build
	@set -e; for p in 64:256 126:512 256:1024; do \
		$(COMPILE) -USIEFFS_NAME_MAX -USIEFFS_PATH_MAX -DSIEFFS_NAME_MAX=$${p%:*} -DSIEFFS_PATH_MAX=$${p#*:} \
		  -fsanitize=address,undefined -fno-omit-frame-pointer -Itests $(SRC) tests/nor_sim.c tests/test_limits.c -o build/limits-$${p%:*}; \
	done
	@set -e; for layout in 0 1; do \
		for n in 64 126 127 242 243 255 256; do \
			writer=256; if [ $$n -le 126 ]; then writer=$$n; fi; \
			build/limits-$$writer $$layout $$n create build/limits.bin; \
			for reader in 64 126 256; do build/limits-$$reader $$layout $$n check build/limits.bin; done; \
		done; \
	done
	@echo 'Name limits, UTF-16, path boundaries and cross-build mounts passed'

include tests/stock/Makefile
