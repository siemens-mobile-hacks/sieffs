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
	ar rcs $@ build/*.o

test: $(SRC) $(wildcard tests/*.c tests/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -DSIEFFS_COUNT_WORK -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc -Itests $(SRC) tests/nor_sim.c tests/fw_model.c tests/test_sieffs.c -o build/test_sieffs
	ASAN_OPTIONS=detect_leaks=0 build/test_sieffs

build/sieffsimg: $(SRC) include/sieffs.h src/sieffs_internal.h tools/sieffsimg.c
	@mkdir -p build
	$(CC) $(CFLAGS) -D_DEFAULT_SOURCE -Isrc tools/sieffsimg.c $(SRC) -o $@

img: build/sieffsimg

clean:
	rm -rf build lib
.PHONY: test img clean
