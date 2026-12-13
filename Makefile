# Host build: the library, a simulator of the phones' NOR flash, and the tests.
#   make test      build and run the tests
#   make lib/libsieffs.a
CC ?= cc
CFLAGS ?= -std=c17 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -Iinclude -Isrc
LAYOUT ?= -Os

SRC := $(wildcard src/*.c)

lib/libsieffs.a: $(SRC) include/sieffs.h src/sieffs_internal.h
	@mkdir -p lib build
	$(CC) $(CFLAGS) -Isrc -c src/sieffs_store.c -o build/sieffs_store.o
	$(CC) $(CFLAGS) -c src/sieffs_object.c -o build/sieffs_object.o
	$(CC) $(CFLAGS) -c src/sieffs_name.c -o build/sieffs_name.o
	$(CC) $(CFLAGS) -c src/sieffs_api.c -o build/sieffs_api.o
	$(CC) $(CFLAGS) -c src/name_tables.c -o build/name_tables.o
	$(CC) $(CFLAGS) -c src/sieffs_sgold.c -o build/sieffs_sgold.o
	ar rcs $@ build/*.o

test: test-journal test-sgold test-sgold-pack $(SRC) $(wildcard tests/*.c tests/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -DSIEFFS_COUNT_WORK -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc -Itests $(SRC) tests/nor_sim.c tests/fw_model.c tests/test_sieffs.c -o build/test_sieffs
	ASAN_OPTIONS=detect_leaks=0 build/test_sieffs

# The black-box tests (tests/bb): only the public API, the simulator and fw_model.
#   make bbtest    BB_SCALE=n for longer runs, BB_SEED=n to rerun a seed, BB_ONLY/BB_SKIP=t1,t2
#   make soak      T21's long run (BB_SCALE=20 unless given)
# Groups that fail on known library bugs can be left out with BB_SKIP (e.g. BB_SKIP=t1,t3f).
# BB_SHRINK_RUNS=400 shrinks a failing random run further (default 60). Others: BB_ALLOW_KNOWN=1 lets the known NOSPC/torn-cut states through in t1/t2; BB_EXPECT_WL=1
# asserts T21's erase spread (BB_WEAR_SPREAD=n sets wear_spread); BB_VERBOSE, BB_ALL_FAILS,
# BB_TRACE (2: the faults too), BB_NOSHRINK print more; BB_T3_ONE, BB_T20_OUT, BB_T12_BIG for single cases.
BB_SRC := $(wildcard tests/bb/*.c) tests/nor_sim.c tests/fw_model.c
build/test_bb: $(SRC) $(BB_SRC) $(wildcard tests/bb/*.h) tests/nor_sim.h tests/fw_model.h include/sieffs.h
	@mkdir -p build
	$(CC) $(CFLAGS) -DSIEFFS_COUNT_WORK -fsanitize=address,undefined -fno-omit-frame-pointer -Wno-format-truncation -Itests -Itests/bb $(SRC) $(BB_SRC) -o $@

bbtest: build/test_bb
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 build/test_bb

soak: build/test_bb
	ASAN_OPTIONS=detect_leaks=0 BB_ONLY=$${BB_ONLY:-t21} BB_SCALE=$${BB_SCALE:-20} build/test_bb

build/sieffsimg: $(SRC) include/sieffs.h src/sieffs_internal.h tools/sieffsimg.c
	@mkdir -p build
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE -Isrc tools/sieffsimg.c $(SRC) -o $@

img: build/sieffsimg

clean:
	rm -rf build lib
.PHONY: test img clean bbtest soak

build/bench: $(SRC) tests/bench.c include/sieffs.h src/sieffs_internal.h
	@mkdir -p build
	@$(CC) $(CFLAGS) $(SRC) tests/bench.c -o $@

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
	@sh tests/arm-size.sh

.PHONY: test-sgold
test-sgold:
	@mkdir -p build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -Itests $(SRC) tests/nor_sim.c tests/test_sgold.c -o build/test_sgold
	ASAN_OPTIONS=detect_leaks=0 build/test_sgold

build/sgold-pack: tools/sgold_pack.c $(SRC) include/sieffs.h src/sieffs_internal.h
	@mkdir -p build
	$(CC) $(CFLAGS) tools/sgold_pack.c $(SRC) -o $@

.PHONY: test-sgold-pack
test-sgold-pack: build/sgold-pack build/sieffsimg
	python3 tests/test_sgold_pack.py

.PHONY: test-journal
test-journal:
	@mkdir -p build
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -Itests $(SRC) tests/nor_sim.c tests/test_journal.c -o build/test_journal
	ASAN_OPTIONS=detect_leaks=0 build/test_journal
