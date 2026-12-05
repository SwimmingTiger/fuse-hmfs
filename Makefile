# SPDX-License-Identifier: GPL-2.0-or-later
#
# mount.hmfs - read-only FUSE driver for HarmonyOS hmfs (f2fs) volumes

CC      ?= cc
PREFIX  ?= /usr/local
SBINDIR ?= $(PREFIX)/sbin
MANDIR  ?= $(PREFIX)/share/man

VERSION := 0.1.0

FUSE_CFLAGS := $(shell pkg-config --cflags fuse3 2>/dev/null || echo -I/usr/include/fuse3)
FUSE_LIBS   := $(shell pkg-config --libs fuse3 2>/dev/null || echo -lfuse3)

CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
           -D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE $(FUSE_CFLAGS)
LDFLAGS += $(FUSE_LIBS) -lpthread

SRCS := src/main.c src/hmfs.c
OBJS := $(SRCS:.c=.o)
BIN  := mount.hmfs

all: $(BIN)

$(BIN): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

%.o: %.c src/hmfs.h
	$(CC) $(CFLAGS) -c -o $@ $<

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(SBINDIR)/$(BIN)
	install -Dm644 man/mount.hmfs.8 $(DESTDIR)$(MANDIR)/man8/mount.hmfs.8

uninstall:
	rm -f $(DESTDIR)$(SBINDIR)/$(BIN)
	rm -f $(DESTDIR)$(MANDIR)/man8/mount.hmfs.8

check: $(BIN)
	sh tests/run.sh

dist:
	git archive --format=tar.gz --prefix=hmfs-$(VERSION)/ \
		-o hmfs-$(VERSION).tar.gz HEAD

clean:
	rm -f $(BIN) $(OBJS)

.PHONY: all install uninstall check dist clean
