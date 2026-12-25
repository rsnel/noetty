CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -D_GNU_SOURCE
LDLIBS = -lcurl -ljansson -lreadline
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

objs := noetty.o ui.o proxy.o buf.o verbose.o

.PHONY: all clean install check

all: noetty

noetty: $(objs)

$(objs): $(wildcard *.h) Makefile

install: noetty
	install -D noetty $(DESTDIR)$(BINDIR)/noetty

clean:
	rm -f noetty $(objs)

# needs python3 and noeta, but no model
NOETA ?= noeta
check: noetty
	python3 test/test.py $(CURDIR)/noetty $(NOETA)
