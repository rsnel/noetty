CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -D_GNU_SOURCE
LDLIBS = -lcurl -ljansson -lreadline
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

objs := noetty.o ui.o proxy.o buf.o verbose.o steer_py.o

.PHONY: all clean install check

all: noetty

noetty: $(objs)

$(objs): $(wildcard *.h) Makefile

# the plugin for noeta, compiled in
steer_py.c: steer.py Makefile
	( echo '#include <stddef.h>'; echo 'const char steer_py[] ='; \
		sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $<; \
		echo ';'; echo 'const size_t steer_py_len = sizeof(steer_py) - 1;' ) > $@

install: noetty
	install -D noetty $(DESTDIR)$(BINDIR)/noetty

clean:
	rm -f noetty steer_py.c $(objs)

# needs python3 and noeta, but no model
NOETA ?= noeta
check: noetty
	python3 test/test.py $(CURDIR)/noetty $(NOETA)
