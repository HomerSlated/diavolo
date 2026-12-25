CFLAGS = -O3 -march=native -std=gnu11 -Wall -Wextra -Werror -pthread
L      = ../levelup
B3     = $(L)/b3tree/b3tree.c \
         $(L)/b3tree/vendor/blake3_avx2_x86-64_unix.S $(L)/b3tree/vendor/blake3_sse41_x86-64_unix.S
DEPS   = archive.h filehash.h $(B3) $(L)/b3tree/b3tree.h $(L)/sort/radix.h

all: build/dirstream build/unstream

build/%: %.c $(DEPS)
	mkdir -p build
	gcc $(CFLAGS) -o $@ $< $(B3) -lzstd

# gcc's ThreadSanitizer runtime is a separate package; clang brings its own
build/%-tsan: %.c $(DEPS)
	mkdir -p build
	clang $(CFLAGS:-O3=-O1) -g -fsanitize=thread -o $@ $< $(B3) -lzstd

# for damaged archives: any read or write out of bounds stops the program
build/%-asan: %.c $(DEPS)
	mkdir -p build
	clang $(CFLAGS:-O3=-O1) -g -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $< $(B3) -lzstd

test: all build/dirstream-tsan build/unstream-tsan build/unstream-asan
	python3 -I test.py

clean:
	rm -rf build

.PHONY: all test clean
