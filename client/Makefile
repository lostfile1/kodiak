# Kodiak client for Window Maker
PREFIX  ?= /usr/local
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags WINGs wmlib openssl)
LIBS     = $(shell pkg-config --libs WINGs wmlib openssl) -lXext -lpthread -lm

# Voice chat needs Opus and ALSA. Without them everything else still builds
# and the Talk switch is greyed out.
ifeq ($(shell pkg-config --exists opus alsa && echo yes),yes)
CFLAGS  += -DHAVE_VOICE $(shell pkg-config --cflags opus alsa)
LIBS    += $(shell pkg-config --libs opus alsa)
else
$(info note: building without voice chat (install libopus-dev and libasound2-dev to get it))
endif

all: kodiak kodiak-cli

kodiak: main.o knet.o voice.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

# the terminal client needs neither X nor sound
kodiak-cli: cli.c knet.c knet.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags openssl) -o $@ cli.c knet.c $(shell pkg-config --libs openssl) -lpthread

main.o knet.o voice.o: knet.h voice.h
main.o: comfort.inc social.inc

install: all
	install -Dm755 kodiak $(DESTDIR)$(PREFIX)/bin/kodiak
	install -Dm755 kodiak-cli $(DESTDIR)$(PREFIX)/bin/kodiak-cli

clean:
	rm -f kodiak kodiak-cli *.o

.PHONY: all install clean
