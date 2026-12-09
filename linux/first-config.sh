#!/bin/sh
# Write /etc/eta-rx.conf on a first install, if there is none: the wired port (up first),
# the first USB DAC, sleep mode (works on any kernel; busy mode needs PREEMPT_RT tuning).
# Run as root by the packages (Debian, Arch, Gentoo) and install-receiver.sh. SPDX-License-Identifier: MIT
set -eu
[ ! -e /etc/eta-rx.conf ] || exit 0
TEMPLATE=${1:-/usr/share/eta/eta-rx.conf}
IF=""
for d in /sys/class/net/*; do
    n=${d##*/}
    case "$n" in lo|wl*|docker*|veth*|br*|virbr*|tun*|tap*) continue ;; esac
    [ -e "$d/device" ] || continue                     # real hardware only
    [ -z "$IF" ] && IF=$n
    if [ "$(cat "$d/operstate" 2>/dev/null)" = up ]; then IF=$n; break; fi
done
DAC=hw:0
for c in /proc/asound/card*; do
    [ -e "$c/usbid" ] || continue                      # the first USB audio device
    DAC="hw:CARD=$(cat "$c/id"),DEV=0"
    break
done
sed -e "s/^interface *=.*/interface = $IF/" -e "s/^alsa_device *=.*/alsa_device = $DAC/" -e "s/^mode *=.*/mode = sleep/" \
    "$TEMPLATE" > /etc/eta-rx.conf
echo "eta-receiver: wrote /etc/eta-rx.conf (interface $IF, DAC $DAC, mode sleep); change it there or with eta-tui (o)"
