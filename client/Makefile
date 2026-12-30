# Kodiak client for Window Maker
PREFIX  ?= /usr/local
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags WINGs wmlib openssl)
LIBS     = $(shell pkg-config --libs WINGs wmlib openssl) -lXext -lpthread -ldl -lm

# Voice chat needs Opus and ALSA. Without them everything else still builds
# and the Talk switch is greyed out.
ifeq ($(shell pkg-config --exists opus alsa && echo yes),yes)
CFLAGS  += -DHAVE_VOICE $(shell pkg-config --cflags opus alsa)
LIBS    += $(shell pkg-config --libs opus alsa)
RADIO    = kodiak-dj
# noise suppression and echo cancellation
ifeq ($(shell pkg-config --exists speexdsp && echo yes),yes)
CFLAGS  += -DHAVE_SPEEXDSP $(shell pkg-config --cflags speexdsp)
LIBS    += $(shell pkg-config --libs speexdsp)
else
$(info note: building without noise suppression and echo cancellation (install libspeexdsp-dev to get them))
endif
else
$(info note: building without voice chat (install libopus-dev and libasound2-dev to get it))
endif

all: kodiak kodiak-cli $(RADIO)

kodiak: main.o knet.o voice.o crypt.o uvoice.o games.o textwidth.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)

# the terminal client needs neither X nor sound
kodiak-cli: cli.c knet.c knet.h crypt.c crypt.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags openssl) -o $@ cli.c knet.c crypt.c $(shell pkg-config --libs openssl) -lpthread

# the room radio needs sound support (Opus) but no X and no sound card
kodiak-dj: dj.c knet.c voice.c knet.h voice.h
	$(CC) -O2 -Wall -Wextra -std=gnu11 -DHAVE_VOICE $(shell pkg-config --cflags openssl opus alsa) -o $@ dj.c knet.c voice.c $(shell pkg-config --libs openssl opus alsa) -lpthread -lm

main.o knet.o voice.o crypt.o uvoice.o: knet.h voice.h crypt.h uvoice.h
main.o games.o: games.h
main.o textwidth.o: textwidth.h
main.o: comfort.inc social.inc extra.inc play.inc later.inc

install: all
	install -Dm755 kodiak $(DESTDIR)$(PREFIX)/bin/kodiak
	install -Dm755 kodiak-cli $(DESTDIR)$(PREFIX)/bin/kodiak-cli
	[ ! -x kodiak-dj ] || install -Dm755 kodiak-dj $(DESTDIR)$(PREFIX)/bin/kodiak-dj

clean:
	rm -f kodiak kodiak-cli kodiak-dj *.o

.PHONY: all install clean
