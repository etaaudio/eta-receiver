#!/bin/sh
# Run by `make install` as root: create the eta user and group, and move an install
# from before the rename (WaveField / wft-rx) to the ETA names, keeping its config,
# pairing and device ID. Safe to run again. SPDX-License-Identifier: MIT
set -eu
[ "$(id -u)" = 0 ] || { echo "migrate.sh: not root, skipping"; exit 0; }
enable=0
if [ -e /etc/systemd/system/wft-rx.service ]; then
    if systemctl is-enabled --quiet wft-rx 2>/dev/null; then enable=1; fi
    systemctl disable --now wft-rx 2>/dev/null || true
    rm -f /etc/systemd/system/wft-rx.service
    echo "ok: retired wft-rx.service"
fi
rm -f /usr/bin/wft-rx /usr/bin/wft-tui
rm -rf /usr/lib/wft
if getent group wft >/dev/null && ! getent group eta >/dev/null; then groupmod -n eta wft; echo "ok: group wft is now eta"; fi
if id wft >/dev/null 2>&1 && ! id eta >/dev/null 2>&1; then usermod -l eta wft; echo "ok: user wft is now eta"; fi
if [ -e /etc/wft-rx.conf ] && [ ! -e /etc/eta-rx.conf ]; then
    sed 's#/var/lib/wft-rx#/var/lib/eta-rx#g' /etc/wft-rx.conf > /etc/eta-rx.conf && rm /etc/wft-rx.conf
    echo "ok: /etc/wft-rx.conf is now /etc/eta-rx.conf"
fi
if [ -d /var/lib/wft-rx ] && [ ! -e /var/lib/eta-rx ]; then mv /var/lib/wft-rx /var/lib/eta-rx; echo "ok: pairing kept in /var/lib/eta-rx"; fi
# A fresh install: the service user (no login, in audio for the DAC; group eta for the status socket).
getent group eta >/dev/null || groupadd --system eta
id eta >/dev/null 2>&1 || useradd --system --gid audio --groups eta --no-create-home --shell /usr/sbin/nologin eta
[ "$enable" = 0 ] || touch /run/eta-rx.enable   # make install enables eta-rx in its place
