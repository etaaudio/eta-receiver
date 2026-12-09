#!/bin/sh
# setup-receiver.sh: install eta-rx on this Linux box (design item 30). Run as root from linux/.
# Builds and installs per the Install layout, creates the eta user, and says what is still
# needed for busy (real-time) mode. It changes no boot settings itself.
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
echo "ok: installed /usr/bin/eta-rx, /usr/lib/eta/, /etc/systemd/system/eta-rx.service"
systemctl daemon-reload

# 3. What busy mode still needs.
conf() { sed -n "s/^[[:space:]]*$1[[:space:]]*=[[:space:]]*\(.*[^[:space:]]\)[[:space:]]*\$/\1/p" /etc/eta-rx.conf | tail -n 1; }
IF=$(conf interface)
CPU=$(conf poll_cpu)
CPU=${CPU:-3}
todo=0
echo
[ -n "$IF" ] || { echo "TODO: set interface = <the port wired to the Mac> in /etc/eta-rx.conf"; todo=1; }
if ! uname -v | grep -q PREEMPT_RT; then
    echo "TODO: install a PREEMPT_RT kernel (uname -v shows: $(uname -v))"
    todo=1
fi
if [ -e /boot/firmware/cmdline.txt ]; then CMDLINE=/boot/firmware/cmdline.txt; else CMDLINE="your boot loader's kernel command line (AudioLinux: see its docs)"; fi
if ! grep -qw "isolcpus=$CPU" /proc/cmdline; then
    echo "TODO: add to $CMDLINE (one line), then reboot:"
    echo "        isolcpus=$CPU nohz_full=$CPU rcu_nocbs=$CPU"
    todo=1
fi
major=$(uname -r | cut -d. -f1)
minor=$(uname -r | cut -d. -f2)
if { [ "$major" -gt 6 ] || { [ "$major" -eq 6 ] && [ "$minor" -ge 12 ]; }; } && ! grep -q debugfs /proc/filesystems; then
    echo "TODO: this kernel lacks debugfs, which busy mode needs for the fair-server setting"
    todo=1
fi
echo
if [ "$todo" = 0 ]; then
    echo "Ready. Start it with: systemctl enable --now eta-rx"
else
    echo "Until the TODOs are done, set mode = sleep in /etc/eta-rx.conf to try it, then: systemctl enable --now eta-rx"
fi
echo "Status: eta-rx --status, or eta-tui (members of group eta: usermod -aG eta <you>)"
