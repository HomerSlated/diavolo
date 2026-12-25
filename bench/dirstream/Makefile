CFLAGS = -O3 -march=native -std=gnu11 -Wall -Wextra -Werror -pthread

build/dirstream: dirstream.c ../levelup/sort/radix.h
	mkdir -p build
	gcc $(CFLAGS) -o $@ $< -lzstd

# gcc's ThreadSanitizer runtime is a separate package; clang brings its own
build/dirstream-tsan: dirstream.c ../levelup/sort/radix.h
	mkdir -p build
	clang $(CFLAGS:-O3=-O1) -g -fsanitize=thread -o $@ $< -lzstd

test: build/dirstream build/dirstream-tsan
	python3 -I test.py

clean:
	rm -rf build

.PHONY: test clean
