CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE
LDLIBS = -lcurl -ljansson -lreadline
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

objs := cnoeta.o ui.o proxy.o buf.o verbose.o

.PHONY: all clean install

all: cnoeta

cnoeta: $(objs)

$(objs): $(wildcard *.h) Makefile

install: cnoeta
	install -D cnoeta $(DESTDIR)$(BINDIR)/cnoeta

clean:
	rm -f cnoeta $(objs)
