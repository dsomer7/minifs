CC      = gcc
CFLAGS  = -std=c17 -D_XOPEN_SOURCE=700 -Wall -Wextra -Werror -g $(shell pkg-config --cflags fuse3)
LDLIBS  = $(shell pkg-config --libs fuse3)

SRCS = $(wildcard src/*.c)
OBJS = $(SRCS:src/%.c=build/%.o)

build/minifs: $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDLIBS)

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -c $< -o $@

build:
	mkdir -p build

test: build/minifs
	./tests/run.sh

clean:
	rm -rf build

.PHONY: test clean