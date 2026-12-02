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
	install -Dm755 contrib/scan-to-pdf $(DESTDIR)$(PREFIX)/bin/scan-to-pdf
	install -d $(DESTDIR)$(DATADIR)
	install -m644 data/hp_*.txt data/hp_*.bin $(DESTDIR)$(DATADIR)/
	install -d -m755 $(DESTDIR)/var/lib/scanjet200

# Release archive: the files of `make install` below usr/local, to unpack with
# `tar -xzf scanjet200-linux-<arch>.tar.gz -C /`. Files only, no directory
# entries, so unpacking never changes the owner or mode of existing directories.
VERSION := $(shell sed -n 's/^\#define SJ_VERSION "\(.*\)"/\1/p' src/main.c)
ARCH    ?= $(shell dpkg --print-architecture 2>/dev/null || uname -m)
DIST    := dist/scanjet200-linux-$(ARCH).tar.gz
STAGE   := dist/root

version:
	@echo $(VERSION)

dist: scanjet200
	rm -rf dist
	$(MAKE) --no-print-directory install DESTDIR=$(CURDIR)/$(STAGE) PREFIX=/usr/local
	rm -r $(STAGE)/var
	strip $(STAGE)/usr/local/bin/scanjet200
	install -Dm644 -t $(STAGE)/usr/local/share/scanjet200/udev contrib/70-scanjet200.rules contrib/proxmox-lxc.rules
	install -Dm644 -t $(STAGE)/usr/local/share/doc/scanjet200 README.md LICENSE UPSTREAM_COMMIT docs/*.md
	cd $(STAGE) && find . -type f | sed 's|^\./||' | LC_ALL=C sort > ../files
	tar -czf $(DIST) -C $(STAGE) --no-recursion --owner=0 --group=0 --numeric-owner \
		--mtime=@$${SOURCE_DATE_EPOCH:-$$(git log -1 --format=%ct 2>/dev/null || date +%s)} -T dist/files
	cd dist && sha256sum $(notdir $(DIST)) > SHA256SUMS
	@echo "$(DIST) ($(VERSION))"

install-udev:
	install -Dm644 contrib/70-scanjet200.rules $(DESTDIR)/etc/udev/rules.d/70-scanjet200.rules

clean:
	rm -f scanjet200 scanjet200-fake
	rm -rf tests/out dist

.PHONY: all test install install-udev version dist clean
