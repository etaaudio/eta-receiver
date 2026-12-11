#!/bin/sh
# setup-receiver.sh: install eta-rx on this Linux box (design item 30). Run as root from linux/.
# Builds and installs per the Install layout, creates the eta user, runs eta-setup (port, DAC,
# config, start, check), and says what busy (real-time) mode would still need. Options go to
# eta-setup (--yes: take its choices). It changes no boot settings without asking.
set -eu
[ "$(id -u)" = 0 ] || { echo "run as root: sudo sh setup-receiver.sh"; exit 1; }
cd "$(dirname "$0")"

# 1. The service user: no login, in audio for the DAC; group eta for the status socket.
getent group eta >/dev/null || groupadd --system eta
id eta >/dev/null 2>&1 || useradd --system --gid audio --groups eta --no-create-home --shell /usr/sbin/nologin eta
echo "ok: user eta"

# 2. Build and install.
make
make install
echo "ok: installed /usr/bin/eta-rx, /usr/bin/eta-setup, /usr/lib/eta/, /etc/systemd/system/eta-rx.service"
systemctl daemon-reload

# 3. Port, DAC and config, then start it and check it came up (eta-setup asks; --yes takes its choices).
echo
./eta-setup receiver "$@" || true

# 4. What busy (real-time) mode would still need. sleep mode, which eta-setup sets, needs none of it.
conf() { sed -n "s/^[[:space:]]*$1[[:space:]]*=[[:space:]]*\(.*[^[:space:]]\)[[:space:]]*\$/\1/p" /etc/eta-rx.conf | tail -n 1; }
CPU=$(conf poll_cpu)
CPU=${CPU:-3}
echo
echo "For busy (real-time) mode later, not needed now:"
if ! uname -v | grep -q PREEMPT_RT; then
    echo "  - a PREEMPT_RT kernel (uname -v shows: $(uname -v))"
fi
if [ -e /boot/firmware/cmdline.txt ]; then CMDLINE=/boot/firmware/cmdline.txt; else CMDLINE="your boot loader's kernel command line (AudioLinux: see its docs)"; fi
if ! grep -qw "isolcpus=$CPU" /proc/cmdline; then
    echo "  - added to $CMDLINE (one line), then a reboot:"
    echo "        isolcpus=$CPU nohz_full=$CPU rcu_nocbs=$CPU"
fi
major=$(uname -r | cut -d. -f1)
minor=$(uname -r | cut -d. -f2)
if { [ "$major" -gt 6 ] || { [ "$major" -eq 6 ] && [ "$minor" -ge 12 ]; }; } && ! grep -q debugfs /proc/filesystems; then
    echo "  - debugfs, which this kernel lacks (for the fair-server setting)"
fi
echo "  then mode = busy in /etc/eta-rx.conf and: systemctl restart eta-rx"
