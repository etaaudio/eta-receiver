# Linux tools (design item 31). Run from linux/: make, make test.
# ponytail: the coverage, fuzz, analyze, shellcheck and loc targets get added
# as their files arrive.
CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -I../common
COMMON  := ../common

SEND_SRC := eta-send/main.c eta-send/net_tx.c eta-send/net_tx_udp.c $(COMMON)/eta_conf.c \
            $(COMMON)/eta_proto.c $(COMMON)/eta_timeline.c $(COMMON)/eta_clock.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_format.c

RX_SRC := $(wildcard eta-rx/*.c) \
          $(COMMON)/eta_proto.c $(COMMON)/eta_histo.c $(COMMON)/eta_conf.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_timeline.c

# DNS-SD announcement (SPEC 2.6) through Avahi's dns_sd.h layer, when installed:
# sudo apt install libavahi-compat-libdnssd-dev. DNSSD=0 builds without it.
DNSSD ?= $(shell pkg-config --exists avahi-compat-libdns_sd 2>/dev/null && echo 1 || echo 0)
ifeq ($(DNSSD),1)
RX_CFLAGS := -DETA_DNSSD $(shell pkg-config --cflags avahi-compat-libdns_sd)
RX_LIBS   := $(shell pkg-config --libs avahi-compat-libdns_sd)
endif

all: eta-send/eta-send eta-rx/eta-rx eta-hwstamp ../tools/eta-mkfile

eta-hwstamp: eta-hwstamp.c
	$(CC) $(CFLAGS) $< -o $@

../tools/eta-mkfile: ../tools/eta-mkfile.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_proto.c $(wildcard $(COMMON)/*.h)
	$(CC) $(CFLAGS) ../tools/eta-mkfile.c $(COMMON)/eta_testsignal.c $(COMMON)/eta_proto.c -o $@

eta-rx/eta-rx: $(RX_SRC) eta-rx/rx.h $(wildcard $(COMMON)/*.h)
	@[ "$(DNSSD)" = 1 ] || echo "note: eta-rx without DNS-SD (install libavahi-compat-libdnssd-dev to announce)"
	$(CC) $(CFLAGS) $(RX_CFLAGS) $(RX_SRC) -o $@ -lasound -lpthread $(RX_LIBS)

eta-send/eta-send: $(SEND_SRC) eta-send/net_tx.h $(wildcard $(COMMON)/*.h)
	$(CC) $(CFLAGS) $(SEND_SRC) -o $@ -lm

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
	install -D -m 0755 eta-tune $(DESTDIR)/usr/lib/eta/eta-tune
	install -D -m 0755 eta-hwstamp $(DESTDIR)/usr/lib/eta/eta-hwstamp
	install -D -m 0755 migrate.sh $(DESTDIR)/usr/lib/eta/migrate.sh
	install -D -m 0644 eta-rx/eta-rx.service $(DESTDIR)/etc/systemd/system/eta-rx.service
	[ -n "$(DESTDIR)" ] || ! command -v systemctl >/dev/null || systemctl daemon-reload
	[ -e $(DESTDIR)/etc/eta-rx.conf ] || install -D -m 0644 eta-rx/eta-rx.conf $(DESTDIR)/etc/eta-rx.conf
	[ ! -x ../tools/eta-tui/target/release/eta-tui ] || install -D -m 0755 ../tools/eta-tui/target/release/eta-tui $(DESTDIR)/usr/bin/eta-tui
	[ ! -e /run/eta-rx.enable ] || { rm -f /run/eta-rx.enable; systemctl enable --now eta-rx; }

clean:
	rm -f eta-send/eta-send eta-send/eta-send-mac eta-rx/eta-rx eta-hwstamp ../tools/eta-mkfile

.PHONY: all test install clean eta-send-mac
