# The receiver. make -C linux; sudo sh linux/setup-receiver.sh builds, installs and sets it up.
CC      ?= cc
CFLAGS  ?= -O2 -g
WERROR  ?= -Werror   # distribution builds: make WERROR= (newer compilers add warnings)
COMMON  := ../eta-protocol/common
THIRD   := ../eta-protocol/third_party
USB     := ../eta-usb
# ETA's own flags stay apart from CFLAGS, so `make CFLAGS=...` (Gentoo, distro builds) only adds optimisation flags
ETA_FLAGS := -std=c11 -Wall -Wextra $(WERROR) -D_GNU_SOURCE -I$(COMMON) -I$(USB) -I$(THIRD)/monocypher -I$(THIRD)/sha-2

RX_SRC := $(wildcard eta-rx/*.c) \
          $(COMMON)/eta_proto.c $(COMMON)/eta_histo.c $(COMMON)/eta_conf.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_timeline.c $(COMMON)/eta_sync.c $(USB)/usb_dac.c \
          $(COMMON)/eta_update.c $(THIRD)/monocypher/monocypher.c $(THIRD)/monocypher/monocypher-ed25519.c $(THIRD)/sha-2/sha-256.c

# DNS-SD (SPEC 2.6): libdns_sd.so.1 (Avahi's compat layer) is loaded at run time, so it is no build dependency.
RX_LIBS := -ldl

all: eta-rx/eta-rx eta-hwstamp

eta-hwstamp: eta-hwstamp.c
	$(CC) $(CFLAGS) $(ETA_FLAGS) $< -o $@

eta-rx/eta-rx: $(RX_SRC) eta-rx/rx.h $(wildcard $(COMMON)/*.h) $(USB)/usb_dac.h
	$(CC) $(CFLAGS) $(ETA_FLAGS) $(RX_CFLAGS) $(RX_SRC) -o $@ -lasound -lpthread $(RX_LIBS)

test:
	sh ../tests/run.sh

# Install layout. DESTDIR stages it elsewhere. An existing /etc/eta-rx.conf is kept.
install: all
	[ -n "$(DESTDIR)" ] || sh migrate.sh
	install -D -m 0755 eta-rx/eta-rx $(DESTDIR)/usr/bin/eta-rx
	install -D -m 0755 eta-setup $(DESTDIR)/usr/bin/eta-setup
	install -D -m 0755 eta-tune $(DESTDIR)/usr/lib/eta/eta-tune
	install -D -m 0755 eta-hwstamp $(DESTDIR)/usr/lib/eta/eta-hwstamp
	install -D -m 0755 migrate.sh $(DESTDIR)/usr/lib/eta/migrate.sh
	install -D -m 0755 first-config.sh $(DESTDIR)/usr/lib/eta/first-config.sh
	install -D -m 0644 eta-rx/eta-rx.conf $(DESTDIR)/usr/share/eta/eta-rx.conf
	install -D -m 0644 measured-boards $(DESTDIR)/usr/share/eta/measured-boards
	install -D -m 0644 eta-firstboot.service $(DESTDIR)/usr/lib/systemd/system/eta-firstboot.service
	install -D -m 0755 eta-rx/eta-rx.openrc $(DESTDIR)/usr/share/eta/eta-rx.openrc
	install -D -m 0644 eta-rx/eta-rx.service $(DESTDIR)/etc/systemd/system/eta-rx.service
	[ -n "$(DESTDIR)" ] || ! command -v systemctl >/dev/null || systemctl daemon-reload
	[ -e $(DESTDIR)/etc/eta-rx.conf ] || install -D -m 0644 eta-rx/eta-rx.conf $(DESTDIR)/etc/eta-rx.conf
	[ ! -x ../tools/eta-tui/target/release/eta-tui ] || install -D -m 0755 ../tools/eta-tui/target/release/eta-tui $(DESTDIR)/usr/bin/eta-tui
	for m in eta-rx.8 eta-setup.8 eta-rx.conf.5 eta-tui.1; do install -D -m 0644 ../man/$$m $(DESTDIR)/usr/share/man/man$${m##*.}/$$m; done
	[ ! -e /run/eta-rx.enable ] || { rm -f /run/eta-rx.enable; systemctl enable --now eta-rx; }

clean:
	rm -f eta-rx/eta-rx eta-hwstamp

.PHONY: all test install clean
