# Kodiak client for Window Maker
PREFIX  ?= /usr/local
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags WINGs wmlib openssl)
LIBS     = $(shell pkg-config --libs WINGs wmlib openssl) -lXext -lpthread -lm

kodiak: main.o knet.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

main.o knet.o: knet.h

install: kodiak
	install -Dm755 kodiak $(DESTDIR)$(PREFIX)/bin/kodiak

clean:
	rm -f kodiak *.o

.PHONY: install clean
