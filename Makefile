CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -D_GNU_SOURCE
LDLIBS = -lcurl -ljansson -lreadline
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

objs := cnoeta.o ui.o proxy.o buf.o verbose.o

.PHONY: all clean install check

all: cnoeta

cnoeta: $(objs)

$(objs): $(wildcard *.h) Makefile

install: cnoeta
	install -D cnoeta $(DESTDIR)$(BINDIR)/cnoeta

clean:
	rm -f cnoeta $(objs)

# needs python3 and noeta, but no model
NOETA ?= noeta
check: cnoeta
	python3 test/test.py $(CURDIR)/cnoeta $(NOETA)
