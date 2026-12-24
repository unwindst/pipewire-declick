# For distributions other than Arch: make && sudo make install
# On Arch use makepkg -si instead: pacman will then know about the files.
CFLAGS ?= -O2
DESTDIR ?=
PW := $(shell pkg-config --cflags --libs libpipewire-0.3)
# These go last. PipeWire adds -fno-strict-overflow, which makes the loops slower. Without -ffp-contract=off
# the sound differs slightly between processors.
FAST := -O3 -fstrict-overflow -ffp-contract=off
WP := /usr/share/wireplumber
UNITS := /usr/lib/systemd/user

pw-declick: pw-declick.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(PW) $(FAST) -lm

install: pw-declick
	install -Dm755 pw-declick $(DESTDIR)/usr/bin/pw-declick
	install -Dm755 pw-declick-run $(DESTDIR)/usr/lib/pw-declick/pw-declick-run
	install -Dm644 pw-declick.service $(DESTDIR)$(UNITS)/pw-declick.service
	install -Dm644 declick.lua $(DESTDIR)$(WP)/scripts/linking/declick.lua
	install -Dm644 90-pw-declick.conf $(DESTDIR)$(WP)/wireplumber.conf.d/90-pw-declick.conf
	install -d $(DESTDIR)$(UNITS)/pipewire.service.wants
	ln -sf ../pw-declick.service $(DESTDIR)$(UNITS)/pipewire.service.wants/pw-declick.service

uninstall:
	rm -f $(DESTDIR)/usr/bin/pw-declick $(DESTDIR)/usr/lib/pw-declick/pw-declick-run
	-rmdir $(DESTDIR)/usr/lib/pw-declick
	rm -f $(DESTDIR)$(UNITS)/pw-declick.service $(DESTDIR)$(UNITS)/pipewire.service.wants/pw-declick.service
	rm -f $(DESTDIR)$(WP)/scripts/linking/declick.lua $(DESTDIR)$(WP)/wireplumber.conf.d/90-pw-declick.conf

clean:
	rm -f pw-declick

.PHONY: install uninstall clean
