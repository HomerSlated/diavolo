CFLAGS = -O3 -march=native -std=gnu11 -Wall -Wextra -Werror -pthread
L      = ../levelup
SRC    = dirstream.c $(L)/b3tree/b3tree.c \
         $(L)/b3tree/vendor/blake3_avx2_x86-64_unix.S $(L)/b3tree/vendor/blake3_sse41_x86-64_unix.S
DEPS   = $(SRC) $(L)/b3tree/b3tree.h $(L)/sort/radix.h

build/dirstream: $(DEPS)
	mkdir -p build
	gcc $(CFLAGS) -o $@ $(SRC) -lzstd

# gcc's ThreadSanitizer runtime is a separate package; clang brings its own
build/dirstream-tsan: $(DEPS)
	mkdir -p build
	clang $(CFLAGS:-O3=-O1) -g -fsanitize=thread -o $@ $(SRC) -lzstd

test: build/dirstream build/dirstream-tsan
	python3 -I test.py

clean:
	rm -rf build

.PHONY: test clean
