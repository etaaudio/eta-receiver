# Linux tools (design item 31). Run from linux/: make, make test.
# ponytail: the coverage, fuzz, analyze, shellcheck and loc targets get added
# as their files arrive.
CC      ?= cc
CFLAGS  ?= -O2 -g
WERROR  ?= -Werror   # distribution builds: make WERROR= (newer compilers add warnings)
# ETA's own flags stay apart from CFLAGS, so `make CFLAGS=...` (Gentoo, distro builds) only adds optimisation flags
ETA_FLAGS := -std=c11 -Wall -Wextra $(WERROR) -D_GNU_SOURCE -I../common
COMMON  := ../common

SEND_SRC := eta-send/main.c eta-send/net_tx.c eta-send/net_tx_udp.c $(COMMON)/eta_conf.c \
            $(COMMON)/eta_proto.c $(COMMON)/eta_timeline.c $(COMMON)/eta_clock.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_format.c
SEND_LINUX := eta-send/source_aloop.c eta-send/status.c eta-send/player.c $(COMMON)/eta_decode.c $(COMMON)/eta_flac.c

RX_SRC := $(wildcard eta-rx/*.c) \
          $(COMMON)/eta_proto.c $(COMMON)/eta_histo.c $(COMMON)/eta_conf.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_timeline.c $(COMMON)/eta_sync.c

# DNS-SD (SPEC 2.6): libdns_sd.so.1 (Avahi's compat layer) is loaded at run time, so it is no build dependency.
RX_LIBS := -ldl

all: eta-send/eta-send eta-rx/eta-rx eta-hwstamp ../tools/eta-mkfile

eta-hwstamp: eta-hwstamp.c
	$(CC) $(CFLAGS) $(ETA_FLAGS) $< -o $@

../tools/eta-mkfile: ../tools/eta-mkfile.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_proto.c $(wildcard $(COMMON)/*.h)
	$(CC) $(CFLAGS) $(ETA_FLAGS) ../tools/eta-mkfile.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_proto.c -o $@ -lm

eta-rx/eta-rx: $(RX_SRC) eta-rx/rx.h $(wildcard $(COMMON)/*.h)
	$(CC) $(CFLAGS) $(ETA_FLAGS) $(RX_CFLAGS) $(RX_SRC) -o $@ -lasound -lpthread $(RX_LIBS)

eta-send/eta-send: $(SEND_SRC) $(SEND_LINUX) $(wildcard eta-send/*.h) $(wildcard $(COMMON)/*.h)
	$(CC) $(CFLAGS) $(ETA_FLAGS) $(SEND_SRC) $(SEND_LINUX) -o $@ -lm -lasound -lpthread

# tests/ci_loopback.sh "rate": --driver with a pretend sound device
eta-send/eta-send-stub: eta-send/eta-send ../tests/stub_drv.c
	$(CC) $(CFLAGS) $(ETA_FLAGS) $(SEND_SRC) ../tests/stub_drv.c $(filter-out eta-send/source_aloop.c,$(SEND_LINUX)) -o $@ -lm -lpthread

# macOS: the same sender over BPF (M0 test a). make -C linux eta-send-mac; run with sudo.
eta-send-mac: $(subst net_tx.c,net_tx_bpf.c,$(SEND_SRC)) eta-send/net_tx.h
	$(CC) -O2 -std=c11 -Wall -Wextra -Werror -I../common $(subst net_tx.c,net_tx_bpf.c,$(SEND_SRC)) -o eta-send/eta-send-mac

# Shared-code tests. SAN=undefined on a Raspberry Pi 4 (see tests/run.sh).
test:
	sh ../tests/run.sh

# Install layout (design: Install layout, Linux). DESTDIR stages it elsewhere.
# An existing /etc/eta-rx.conf is kept.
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
	# sender device (off until enabled): systemctl enable --now eta-send
	install -D -m 0755 eta-send/eta-send $(DESTDIR)/usr/bin/eta-send
	install -D -m 0644 eta-send/eta-send.service $(DESTDIR)/usr/lib/systemd/system/eta-send.service
	install -D -m 0644 eta-send/eta-modprobe.conf $(DESTDIR)/usr/lib/modprobe.d/eta.conf
	install -D -m 0644 eta-send/50-eta.alsa.conf $(DESTDIR)/etc/alsa/conf.d/50-eta.conf
	install -D -m 0644 eta-send/50-eta.wireplumber.conf $(DESTDIR)/usr/share/wireplumber/wireplumber.conf.d/50-eta.conf
	install -D -m 0644 eta-send/eta-send.default $(DESTDIR)/usr/share/eta/eta-send.default
	[ -n "$(DESTDIR)" ] || ! command -v systemctl >/dev/null || systemctl daemon-reload
	[ -e $(DESTDIR)/etc/eta-rx.conf ] || install -D -m 0644 eta-rx/eta-rx.conf $(DESTDIR)/etc/eta-rx.conf
	[ ! -x ../tools/eta-tui/target/release/eta-tui ] || install -D -m 0755 ../tools/eta-tui/target/release/eta-tui $(DESTDIR)/usr/bin/eta-tui
	for m in eta-rx.8 eta-setup.8 eta-rx.conf.5 eta-send.1 eta-tui.1; do install -D -m 0644 ../man/$$m $(DESTDIR)/usr/share/man/man$${m##*.}/$$m; done
	[ ! -e /run/eta-rx.enable ] || { rm -f /run/eta-rx.enable; systemctl enable --now eta-rx; }

clean:
	rm -f eta-send/eta-send eta-send/eta-send-stub eta-send/eta-send-mac eta-rx/eta-rx eta-hwstamp ../tools/eta-mkfile

.PHONY: all test install clean eta-send-mac
