CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -D_GNU_SOURCE
LDLIBS = -lcurl -ljansson -lreadline
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

# in both programs
shared := engine.o images.o calls.o mcp.o ui.o proxy.o sse.o sessions.o buf.o verbose.o steer_py.o
objs := noetty.o args.o md.o $(shared)
# XMPP is optional, it needs libstrophe-dev
ifneq ($(shell pkg-config --atleast-version=0.12 libstrophe && echo yes),)
xmpp.o: CPPFLAGS += -DHAVE_STROPHE $(shell pkg-config --cflags libstrophe)
XMPP_LIBS := $(shell pkg-config --libs libstrophe)
endif
webobjs := noeweb.o talk.o worker.o http.o chat.o xmpp.o web_files.o $(shared)
web := $(wildcard web/*)

.PHONY: all clean install check check-resize check-browser check-xmpp

all: noetty noeweb

noetty: $(objs)

noeweb: LDLIBS += $(XMPP_LIBS)
noeweb: $(webobjs)

$(objs) $(webobjs): $(wildcard *.h) Makefile

# the plugin for noeta, compiled in
steer_py.c: steer.py Makefile
	( echo '#include <stddef.h>'; echo 'const char steer_py[] ='; \
		sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $<; \
		echo ';'; echo 'const size_t steer_py_len = sizeof(steer_py) - 1;' ) > $@

# the web pages too: web/app.js is web_app_js
web_files.c: $(web) Makefile
	( echo '#include <stddef.h>'; for f in $(web); do \
		n=web_$$(basename $$f | tr . _); echo "const char $$n[] ="; \
		sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/?/\\?/g' \
			-e 's/^/"/' -e 's/$$/\\n"/' $$f; \
		echo ';'; echo "const size_t $${n}_len = sizeof($$n) - 1;"; done ) > $@

sse_test: test/sse_test.o sse.o buf.o verbose.o
	$(CC) $(LDFLAGS) -o $@ $^ -ljansson

md_test: test/md_test.o md.o buf.o verbose.o
	$(CC) $(LDFLAGS) -o $@ $^

install: noetty noeweb
	install -D noetty $(DESTDIR)$(BINDIR)/noetty

clean:
	rm -f noetty noeweb md_test sse_test steer_py.c web_files.c $(objs) $(webobjs) test/*.o

# needs python3 and noeta, but no model
NOETA ?= noeta
check: noetty noeweb md_test sse_test
	python3 test/sse_test.py ./sse_test
	./md_test test/md.txt 1 | cmp - test/md.expected
	./md_test test/md.txt 100000 | cmp - test/md.expected
	python3 test/mcp_test.py $(CURDIR)/noetty
	python3 test/test.py $(CURDIR)/noetty $(NOETA)
	python3 test/web_test.py $(CURDIR)/noetty $(CURDIR)/noeweb $(NOETA)

check-resize: noetty
	python3 test/resize.py $(CURDIR)/noetty $(NOETA)

# needs node, playwright and chrome
check-browser: noetty noeweb
	node test/web.js $(CURDIR)/noeweb $(NOETA)

# needs prosody, openssl and python3-slixmpp
check-xmpp: noetty noeweb
	python3 test/xmpp_test.py $(CURDIR)/noetty $(CURDIR)/noeweb $(NOETA)
