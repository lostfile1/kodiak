# wmkodiak: Kodiak status dockapp for Window Maker
PREFIX ?= /usr/local
CFLAGS ?= -O2
CFLAGS += -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags x11)
LIBS    = $(shell pkg-config --libs x11)

wmkodiak: wmkodiak.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LIBS)

install: wmkodiak
	install -Dm755 wmkodiak $(DESTDIR)$(PREFIX)/bin/wmkodiak

clean:
	rm -f wmkodiak

.PHONY: install clean
