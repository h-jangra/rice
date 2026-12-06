CC := clang
VERSION ?= dev
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -DRICE_VERSION=\"$(VERSION)\" -Iinclude
DEBUG_CFLAGS := -std=c11 -g -O0 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -D_POSIX_C_SOURCE=200809L -DRICE_VERSION=\"$(VERSION)\" -Iinclude
PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin

SRCS := src/main.c src/util.c src/ui.c src/repo.c src/install.c src/bin.c
OBJS := $(SRCS:src/%.c=build/%.o)
LIB_SRCS := src/util.c src/ui.c src/repo.c src/install.c src/bin.c
TEST_BINS := build/test_util build/test_repo build/test_sync build/test_restore build/test_install build/test_bin build/test_e2e build/test_ux
TARGET := rice

.PHONY: all test debug install uninstall clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^

build/%.o: src/%.c include/rice.h include/ui.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

debug:
	$(CC) $(DEBUG_CFLAGS) -o $(TARGET) $(SRCS)

test: $(TARGET) $(TEST_BINS)
	./build/test_util
	./build/test_repo
	./build/test_sync
	./build/test_restore
	./build/test_install
	./build/test_bin
	./build/test_e2e
	./build/test_ux

build/test_%: tests/test_%.c $(LIB_SRCS) include/rice.h include/ui.h | build
	$(CC) $(DEBUG_CFLAGS) -o $@ $< $(LIB_SRCS)

install: $(TARGET)
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)

clean:
	rm -rf build $(TARGET)
