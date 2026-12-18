#!/bin/sh
# Write /etc/eta-rx.conf on a first install, if there is none: eta-setup's choice of port
# (wired with a link, else Wi-Fi) and DAC (USB, then a HAT, then HDMI), and the mode from the
# measured-board list (sleep on an unmeasured board).
# Run as root by the packages (Debian, Arch, Gentoo) and install-receiver.sh. SPDX-License-Identifier: MIT
set -eu
[ ! -e /etc/eta-rx.conf ] || exit 0
for s in /usr/bin/eta-setup "$(dirname "$0")/eta-setup"; do
    [ -x "$s" ] && exec "$s" --config-only
done
echo "eta-receiver: eta-setup is missing; write /etc/eta-rx.conf from /usr/share/eta/eta-rx.conf" >&2
exit 1
