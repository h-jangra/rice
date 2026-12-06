CC := clang
VERSION ?= dev
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -DRICE_VERSION=\"$(VERSION)\" -Iinclude
DEBUG_CFLAGS := -std=c11 -g -O0 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -D_POSIX_C_SOURCE=200809L -DRICE_VERSION=\"$(VERSION)\" -Iinclude
PREFIX ?= $(HOME)/.local
BINDIR := $(PREFIX)/bin
DATADIR := $(PREFIX)/share
MANDIR := $(DATADIR)/man/man1
BASHCOMPDIR := $(DATADIR)/bash-completion/completions
ZSHCOMPDIR := $(DATADIR)/zsh/site-functions
FISHCOMPDIR := $(DATADIR)/fish/vendor_completions.d

SRCS := src/main.c src/util.c src/ui.c src/repo.c src/install.c src/bin.c
OBJS := $(SRCS:src/%.c=build/%.o)
LIB_SRCS := src/util.c src/ui.c src/repo.c src/install.c src/bin.c
TEST_BINS := build/test_util build/test_repo build/test_sync build/test_restore build/test_install build/test_bin build/test_e2e build/test_ux
TARGET := rice

.PHONY: all docs test debug install uninstall clean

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

build/gen_docs: tools/gen_docs.c $(LIB_SRCS) include/rice.h include/ui.h | build
	$(CC) $(CFLAGS) -o $@ $< $(LIB_SRCS)

docs: build/gen_docs
	./build/gen_docs

install: $(TARGET)
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(MANDIR) $(DESTDIR)$(BASHCOMPDIR) $(DESTDIR)$(ZSHCOMPDIR) $(DESTDIR)$(FISHCOMPDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)
	install -m 644 man/rice.1 $(DESTDIR)$(MANDIR)/rice.1
	install -m 644 completions/rice.bash $(DESTDIR)$(BASHCOMPDIR)/rice
	install -m 644 completions/_rice $(DESTDIR)$(ZSHCOMPDIR)/_rice
	install -m 644 completions/rice.fish $(DESTDIR)$(FISHCOMPDIR)/rice.fish

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)
	rm -f $(DESTDIR)$(MANDIR)/rice.1
	rm -f $(DESTDIR)$(BASHCOMPDIR)/rice
	rm -f $(DESTDIR)$(ZSHCOMPDIR)/_rice
	rm -f $(DESTDIR)$(FISHCOMPDIR)/rice.fish

clean:
	rm -rf build $(TARGET)
