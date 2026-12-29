CC?=gcc
CFLAGS?=-Wall -Wextra -O2 -g -Iinclude

ifdef ERMFS_LOCKLESS
CFLAGS+=-DERMFS_LOCKLESS
endif
LDFLAGS?=-lz -lpthread

SRCS=src/erm_alloc.c src/ermfs.c src/erm_compress.c src/ermfd.c src/ermfs_lockless.c
OBJS=$(SRCS:.c=.o)
LIB=libermfs.a

all: $(LIB)

$(LIB): $(OBJS)
	$(AR) rcs $@ $^

clean:
	rm -f $(OBJS) $(LIB)
	rm -rf .test-bin

.PHONY: all clean

TEST_SOURCES=$(wildcard test_*.c)
TEST_BINS=$(patsubst %.c,.test-bin/%,$(TEST_SOURCES))

.test-bin:
	mkdir -p $@

.test-bin/%: %.c $(LIB) | .test-bin
	$(CC) $(CFLAGS) $< $(LIB) $(LDFLAGS) -o $@

.test-bin/test_allocation_failure: test_allocation_failure.c $(LIB) | .test-bin
	$(CC) $(CFLAGS) $< $(LIB) $(LDFLAGS) -Wl,--wrap=erm_alloc -o $@

test: $(TEST_BINS)
	@set -e; for test in $(TEST_BINS); do echo "== $$test =="; timeout 60s "$$test"; done

.PHONY: test
