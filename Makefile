CC      = gcc
CFLAGS  = -std=c17 -D_XOPEN_SOURCE=700 -Wall -Wextra -Werror -O2 -g -MMD -MP $(shell pkg-config --cflags fuse3)
LDLIBS  = $(shell pkg-config --libs fuse3)

all: build/minifs build/mkfs.minifs build/fsck.minifs

build/minifs: build/main.o build/fs.o build/disk.o
	$(CC) $^ -o $@ $(LDLIBS)

build/mkfs.minifs: build/mkfs.o build/fs.o build/disk.o
	$(CC) $^ -o $@

build/fsck.minifs: build/fsck.o build/fs.o build/disk.o
	$(CC) $^ -o $@

build/crashtest: build/crash.o build/fs.o build/disk.o
	$(CC) $^ -o $@

build/bench: build/bench.o build/fs.o build/disk.o
	$(CC) $^ -o $@

build/random: build/random.o
	$(CC) $^ -o $@

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -c $< -o $@

build/crash.o: tests/crash.c | build
	$(CC) $(CFLAGS) -Isrc -c $< -o $@

build/bench.o: tests/bench.c | build
	$(CC) $(CFLAGS) -Isrc -c $< -o $@

build/random.o: tests/random.c | build
	$(CC) $(CFLAGS) -c $< -o $@

build:
	mkdir -p build

test: all build/crashtest build/random
	./tests/run.sh
	./tests/users.sh
	./tests/fsck.sh
	./tests/random.sh
	./build/crashtest
	./build/crashtest -o

crash: all build/crashtest
	./build/crashtest -r
	./build/crashtest -r -o

bench: all build/bench
	./tests/bench.sh

clean:
	rm -rf build

-include build/*.d

.PHONY: all test crash bench clean
