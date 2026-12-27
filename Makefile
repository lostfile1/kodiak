# Kodiak: server (Rust), client (C + WINGs), dockapp (C + Xlib)
PREFIX ?= /usr/local

# client and dockapp first, so a machine without Rust still gets them
all: client dockapp server

server:
	cd server && cargo build --release

client:
	$(MAKE) -C client

dockapp:
	$(MAKE) -C dockapp

# needs a kodiakd running on 127.0.0.1:10700 with an "admin" account;
# put its password in KTEST_PASSWORD
test:
	$(CC) -O2 -Wall tests/ktest.c client/knet.c -o tests/ktest -lssl -lcrypto -lpthread
	./tests/ktest 127.0.0.1 10700

install: all
	install -Dm755 server/target/release/kodiakd $(DESTDIR)$(PREFIX)/bin/kodiakd
	$(MAKE) -C client install PREFIX=$(PREFIX) DESTDIR=$(DESTDIR)
	$(MAKE) -C dockapp install PREFIX=$(PREFIX) DESTDIR=$(DESTDIR)

clean:
	cd server && cargo clean
	$(MAKE) -C client clean
	$(MAKE) -C dockapp clean
	rm -f tests/ktest

.PHONY: all server client dockapp test install clean
