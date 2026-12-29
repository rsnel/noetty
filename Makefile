CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -D_GNU_SOURCE
LDLIBS = -lcurl -ljansson -lreadline
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

objs := noetty.o engine.o args.o calls.o mcp.o images.o ui.o md.o proxy.o sse.o sessions.o buf.o verbose.o steer_py.o

.PHONY: all clean install check check-resize

all: noetty

noetty: $(objs)

$(objs): $(wildcard *.h) Makefile

# the plugin for noeta, compiled in
steer_py.c: steer.py Makefile
	( echo '#include <stddef.h>'; echo 'const char steer_py[] ='; \
		sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $<; \
		echo ';'; echo 'const size_t steer_py_len = sizeof(steer_py) - 1;' ) > $@

sse_test: test/sse_test.o sse.o buf.o verbose.o
	$(CC) $(LDFLAGS) -o $@ $^ -ljansson

md_test: test/md_test.o md.o buf.o verbose.o
	$(CC) $(LDFLAGS) -o $@ $^

install: noetty
	install -D noetty $(DESTDIR)$(BINDIR)/noetty

clean:
	rm -f noetty md_test sse_test steer_py.c $(objs) test/*.o

# needs python3 and noeta, but no model
NOETA ?= noeta
check: noetty md_test sse_test
	python3 test/sse_test.py ./sse_test
	./md_test test/md.txt 1 | cmp - test/md.expected
	./md_test test/md.txt 100000 | cmp - test/md.expected
	python3 test/mcp_test.py $(CURDIR)/noetty
	python3 test/test.py $(CURDIR)/noetty $(NOETA)

check-resize: noetty
	python3 test/resize.py $(CURDIR)/noetty $(NOETA)
