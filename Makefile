PREFIX   ?= /usr/local
DATADIR  ?= $(PREFIX)/share/scanjet200
CC       ?= cc
CFLAGS   ?= -O2 -g
CFLAGS   += -std=gnu11 -Wall -Wextra -Wno-unused-parameter
USB_CFLAGS := $(shell pkg-config --cflags libusb-1.0)
USB_LIBS   := $(shell pkg-config --libs libusb-1.0)
DEFS     := -DSJ_DATADIR='"$(DATADIR)"'

CORE := src/device.c src/program.c src/decode.c src/engine.c src/main.c src/scanjet_png.c
HDRS := src/scanjet.h src/scanjet_usb.h src/scanjet_png.h

all: scanjet200

scanjet200: $(CORE) src/scanjet_usb.c $(HDRS)
	$(CC) $(CFLAGS) $(DEFS) $(USB_CFLAGS) -o $@ $(CORE) src/scanjet_usb.c $(USB_LIBS) -lz -lm

# Same program against a simulated scanner (tests/fake_usb.c) — no hardware needed.
scanjet200-fake: $(CORE) tests/fake_usb.c $(HDRS)
	$(CC) $(CFLAGS) $(DEFS) -Isrc -o $@ $(CORE) tests/fake_usb.c -lz -lm

test: scanjet200 scanjet200-fake
	./tests/run.sh

install: scanjet200
	install -Dm755 scanjet200 $(DESTDIR)$(PREFIX)/bin/scanjet200
	install -Dm755 contrib/scan-to-paperless $(DESTDIR)$(PREFIX)/bin/scan-to-paperless
	install -d $(DESTDIR)$(DATADIR)
	install -m644 data/hp_*.txt data/hp_*.bin $(DESTDIR)$(DATADIR)/
	install -d -m755 $(DESTDIR)/var/lib/scanjet200

install-udev:
	install -Dm644 contrib/70-scanjet200.rules $(DESTDIR)/etc/udev/rules.d/70-scanjet200.rules

clean:
	rm -f scanjet200 scanjet200-fake
	rm -rf tests/out

.PHONY: all test install install-udev clean
