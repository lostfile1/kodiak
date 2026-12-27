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

# starts its own scratch server and tracker, runs the end-to-end test and
# the fuzz test against them, and cleans up afterwards
test: server
	./tests/run.sh

install: all
	install -Dm755 server/target/release/kodiakd $(DESTDIR)$(PREFIX)/bin/kodiakd
	$(MAKE) -C client install PREFIX=$(PREFIX) DESTDIR=$(DESTDIR)
	$(MAKE) -C dockapp install PREFIX=$(PREFIX) DESTDIR=$(DESTDIR)

clean:
	cd server && cargo clean
	$(MAKE) -C client clean
	$(MAKE) -C dockapp clean
	rm -f tests/ktest tests/kfuzz

.PHONY: all server client dockapp test install clean
