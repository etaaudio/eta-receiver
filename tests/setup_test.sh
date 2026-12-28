#!/bin/sh
# eta-setup's detection on fake machines (no root, no hardware): the port, the DAC, the S/PDIF
# label, a HAT without its overlay, Chromebook Linux, config updates, the mode from the
# measured-board list, the ETA image's first boot (--firstboot) and check's real-time lines.
# SPDX-License-Identifier: MIT
set -u
cd "$(dirname "$0")/.." || exit 1
SETUP=$PWD/linux/eta-setup
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fails=0

port() {   # port <machine> <name> <wired|wifi> <carrier> <operstate>
    d=$T/$1/sys/class/net/$2
    mkdir -p "$d/device"
    [ "$3" = wifi ] && mkdir -p "$d/wireless"
    echo "$4" > "$d/carrier"
    echo "$5" > "$d/operstate"
}
card() {   # card <machine> <n> <id> <"driver - name"> [usb]
    c=$T/$1/proc/asound/card$2
    mkdir -p "$c/pcm0p"
    echo "$3" > "$c/id"
    [ "${5:-}" = usb ] && echo "20b1:3008" > "$c/usbid"
    printf '%2d [%-15s]: %s\n                      %s\n' "$2" "$3" "$4" "${4#* - }" >> "$T/$1/proc/asound/cards"
}
machine() {   # machine <name>: an empty one, with the config templates installed
    mkdir -p "$T/$1/root/usr/share/eta" "$T/$1/proc/asound" "$T/$1/sys/class/net/lo" "$T/$1/dt"
    : > "$T/$1/proc/asound/cards"
    cp linux/eta-rx/eta-rx.conf "$T/$1/root/usr/share/eta/"
    printf 'ETA_IFACE=eth0\nETA_ARGS=\n' > "$T/$1/root/usr/share/eta/eta-send.default"   # the sender package's
}
run() {   # run <machine> <args...>: output in $OUT
    m=$1
    shift
    OUT=$(SUDO_USER= ETA_ROOT=$T/$m/root ETA_SYSFS=$T/$m/sys ETA_PROCFS=$T/$m/proc ETA_DT=$T/$m/dt sh "$SETUP" "$@" < /dev/null 2>&1)
}
expect() {   # expect <description> <grep -E pattern> [file]: in $OUT, or in the file
    if if [ -n "${3:-}" ]; then grep -Eq "$2" "$3"; else echo "$OUT" | grep -Eq "$2"; fi; then echo "ok: $1"
    else echo "FAIL: $1 (wanted /$2/)"; echo "$OUT" | sed 's/^/    /'; [ -z "${3:-}" ] || sed 's/^/    file: /' "$3"; fails=$((fails + 1)); fi
}

# The Pi 3B from the field report: HiFiBerry Digi2 Pro into a Modi, onboard audio on, Wi-Fi and Ethernet.
machine pi
port pi eth0 wired 0 down
port pi wlan0 wifi 1 up
card pi 0 Headphones "bcm2835_headpho - bcm2835 Headphones"
card pi 1 sndrpihifiberry "RPi-simple - snd_rpi_hifiberry_digi"
card pi 2 vc4hdmi "vc4-hdmi - vc4-hdmi"
card pi 3 ETA "Loopback - Loopback"
run pi receiver --yes
C=$T/pi/root/etc/eta-rx.conf
expect "picks Wi-Fi when Ethernet has no link" '^interface = wlan0$' "$C"
expect "picks the Digi, not the headphone jack (hw:0)" '^alsa_device = hw:CARD=sndrpihifiberry,DEV=0$' "$C"
expect "Wi-Fi gets a 200 ms buffer" '^buffer_ms = 200$' "$C"
expect "sleep mode" '^mode = sleep$' "$C"
expect "explains the S/PDIF DAC can't be seen" "S/PDIF only goes one"
if echo "$OUT" | grep -q "Loopback"; then echo "FAIL: the ETA loopback card was offered"; fails=$((fails + 1)); else echo "ok: never offers the ETA loopback card"; fi

# A DAC picked earlier in eta-tui would override the config: reconfiguring clears it.
mkdir -p "$T/pi/root/var/lib/eta-rx" && echo "hw:CARD=vc4hdmi,DEV=0" > "$T/pi/root/var/lib/eta-rx/output"
run pi check
expect "check shows the eta-tui choice in use" "eta-tui's DAC choice, hw:CARD=vc4hdmi,DEV=0, is in use"

# Same Pi, the label given: set into the existing config, keeping a backup and other settings.
echo "name = Den" >> "$C"
OUT=$(printf '\n\nModi Multibit\n' | ETA_ROOT=$T/pi/root ETA_SYSFS=$T/pi/sys ETA_PROCFS=$T/pi/proc ETA_DT=$T/pi/dt \
      script -qec "sh $SETUP receiver --reconfigure" /dev/null 2>&1)
expect "dac_label written from the answer" '^dac_label = Modi Multibit$' "$C"
expect "other settings kept" '^name = Den$' "$C"
expect "one interface line" '^interface' "$C"
[ "$(grep -c '^interface' "$C")" = 1 ] || { echo "FAIL: interface written twice"; fails=$((fails + 1)); }
[ -e "$C.bak" ] && echo "ok: backup kept" || { echo "FAIL: no .bak"; fails=$((fails + 1)); }
[ ! -e "$T/pi/root/var/lib/eta-rx/output" ] && echo "ok: old eta-tui DAC choice cleared" || { echo "FAIL: output choice kept"; fails=$((fails + 1)); }

# Ethernet with a link wins over Wi-Fi; a USB DAC wins over a HAT.
machine desk
port desk wlan0 wifi 1 up
port desk eth0 wired 1 up
card desk 0 sndrpihifiberry "RPi-simple - snd_rpi_hifiberry_dacplus"
card desk 1 Modi "USB-Audio - Schiit Modi Multibit" usb
run desk receiver --yes
C=$T/desk/root/etc/eta-rx.conf
expect "wired with a link first" '^interface = eth0$' "$C"
expect "USB DAC first" '^alsa_device = hw:CARD=Modi,DEV=0$' "$C"
expect "cable keeps 50 ms" '^buffer_ms = 50$' "$C"

# A Digi2 Pro HAT (ID chip present) with no sound card: says which overlay to add.
machine nohat
port nohat eth0 wired 1 up
card nohat 0 Headphones "bcm2835_headpho - bcm2835 Headphones"
mkdir -p "$T/nohat/dt/hat"
printf 'Digi2 Pro\000' > "$T/nohat/dt/hat/product"
printf 'HiFiBerry\000' > "$T/nohat/dt/hat/vendor"
mkdir -p "$T/nohat/root/boot/firmware"; : > "$T/nohat/root/boot/firmware/config.txt"
run nohat receiver --yes
expect "HAT without a card is reported" "HiFiBerry Digi2 Pro is fitted, but Linux shows no sound card"
expect "names the overlay" "dtoverlay=hifiberry-digi-pro"

# Chromebook Linux: refused as a sender (and receiver), with the reason.
machine crostini
mkdir -p "$T/crostini/root/opt/google/cros-containers"
port crostini eth0 wired 1 up
run crostini sender --yes
expect "Crostini sender refused" "Linux on a Chromebook \(Crostini\)\. It can't be an ETA sender"
expect "explains the private network" "private network behind ChromeOS"
[ ! -e "$T/crostini/root/etc/default/eta-send" ] && echo "ok: nothing written on Crostini" || { echo "FAIL: wrote a sender config"; fails=$((fails + 1)); }

# A Linux sender: writes ETA_IFACE.
machine pc
port pc enp3s0 wired 1 up
card pc 0 PCH "HDA-Intel - HDA Intel PCH"
run pc sender --yes
expect "sender port written" '^ETA_IFACE=enp3s0$' "$T/pc/root/etc/default/eta-send"

# Packages (--config-only): write once, then leave the file alone.
machine pkg
port pkg eth0 wired 1 up
card pkg 0 Headphones "bcm2835_headpho - bcm2835 Headphones"
card pkg 1 DAC "USB-Audio - Some USB DAC" usb
run pkg --config-only
expect "package config written" '^alsa_device = hw:CARD=DAC,DEV=0$' "$T/pkg/root/etc/eta-rx.conf"
echo "interface = custom" >> "$T/pkg/root/etc/eta-rx.conf"
run pkg --config-only
expect "package config left alone" '^interface = custom$' "$T/pkg/root/etc/eta-rx.conf"

# check: a receiver config naming a port that isn't there.
run pkg check
expect "check flags a missing port" "interface custom \(in /etc/eta-rx.conf\) doesn't exist"

# ---- Mode from the measured-board list (Pi receiver design, item 20).
model() { printf '%s\000' "$2" > "$T/$1/dt/model"; }   # model <machine> <model string>
boards() { shift_m=$1; shift; printf '%s\n' "$@" > "$T/$shift_m/root/usr/share/eta/measured-boards"; }
wired_usb() {   # wired_usb <machine>: eth0 with a link and a USB DAC
    machine "$1"
    port "$1" eth0 wired 1 up
    card "$1" 0 DAC "USB-Audio - Some USB DAC" usb
}
nomode() {   # nomode <description> <file> <pattern>: the pattern is NOT in the file
    if grep -Eq "$3" "$2" 2>/dev/null; then echo "FAIL: $1 (did not want /$3/)"; fails=$((fails + 1)); else echo "ok: $1"; fi
}

wired_usb m1; model m1 "Raspberry Pi 3 Model B Rev 1.2"; boards m1 "Raspberry Pi 4 Model B"
run m1 receiver --yes
expect "unmeasured board: sleep" '^mode = sleep$' "$T/m1/root/etc/eta-rx.conf"

wired_usb m2; model m2 "Raspberry Pi 4 Model B Rev 1.5"; boards m2 "# measured" "" "  Raspberry Pi 4 Model B  "
run m2 receiver --yes
expect "measured board (comment and blank line in the list): auto" '^mode = auto$' "$T/m2/root/etc/eta-rx.conf"
expect "the message names the mode" "mode auto"

wired_usb m3; model m3 "Raspberry Pi 3 Model B Plus Rev 1.3"; boards m3 "Raspberry Pi 3 Model B"
run m3 receiver --yes
expect "3 Model B does not match 3 Model B Plus" '^mode = sleep$' "$T/m3/root/etc/eta-rx.conf"

wired_usb m4; boards m4 "" "Raspberry Pi 4 Model B"
run m4 receiver --yes
expect "no board model: sleep" '^mode = sleep$' "$T/m4/root/etc/eta-rx.conf"

machine m5; port m5 wlan0 wifi 1 up; card m5 0 DAC "USB-Audio - Some USB DAC" usb
model m5 "Raspberry Pi 4 Model B Rev 1.5"; boards m5 "Raspberry Pi 4 Model B"
run m5 receiver --yes
run m5 receiver --reconfigure --yes
expect "measured board on Wi-Fi only: sleep" '^mode = sleep$' "$T/m5/root/etc/eta-rx.conf"

wired_usb m14; model m14 "Raspberry Pi 4 Model B Rev 1.5"; boards m14 "Raspberry Pi 4 Model B | fair_server_ns=0"
run m14 receiver --yes
expect "fair_server_ns from the list" '^fair_server_ns = 0$' "$T/m14/root/etc/eta-rx.conf"
nomode "no fair_server_ns without the field" "$T/m2/root/etc/eta-rx.conf" '^fair_server_ns'

# ---- --firstboot: the ETA image's first boot.
machine f6; port f6 eth0 wired 0 down; port f6 wlan0 wifi 1 up; card f6 0 DAC "USB-Audio - Some USB DAC" usb
run f6 receiver --firstboot
expect "firstboot takes eth0 even with no link" '^interface = eth0$' "$T/f6/root/etc/eta-rx.conf"

machine f7; port f7 eth0 wired 1 up
card f7 0 Headphones "bcm2835_headpho - bcm2835 Headphones"
card f7 1 vc4hdmi "vc4-hdmi - vc4-hdmi"
run f7 receiver --firstboot
expect "firstboot with only HDMI and the jack: asks for a DAC" "no USB DAC or HAT found; plug one in and reboot"
[ ! -e "$T/f7/root/etc/eta-rx.conf" ] && echo "ok: no config without a DAC" || { echo "FAIL: wrote a config without a DAC"; fails=$((fails + 1)); }

machine f8; port f8 eth0 wired 1 up
mkdir -p "$T/f8/dt/hat"; printf 'Digi2 Pro\000' > "$T/f8/dt/hat/product"; printf 'HiFiBerry\000' > "$T/f8/dt/hat/vendor"
mkdir -p "$T/f8/root/boot/firmware"; : > "$T/f8/root/boot/firmware/config.txt"
run f8 receiver --firstboot
expect "firstboot adds the HAT overlay" '^dtoverlay=hifiberry-digi-pro$' "$T/f8/root/boot/firmware/config.txt"
expect "firstboot reboots once" "would run: systemctl --no-block reboot"
[ ! -e "$T/f8/root/etc/eta-rx.conf" ] && echo "ok: no config before the reboot" || { echo "FAIL: wrote a config before the reboot"; fails=$((fails + 1)); }

# Still no card with the overlay in place: it doesn't reboot again and again, and a USB DAC plays.
run f8 receiver --firstboot
if echo "$OUT" | grep -q "would run: systemctl"; then echo "FAIL: firstboot reboots again"; fails=$((fails + 1)); else echo "ok: firstboot doesn't reboot twice"; fi
[ "$(grep -c '^dtoverlay=' "$T/f8/root/boot/firmware/config.txt")" = 1 ] && echo "ok: the overlay is there once" || { echo "FAIL: overlay added again"; fails=$((fails + 1)); }
card f8 0 DAC "USB-Audio - Some USB DAC" usb
run f8 receiver --firstboot
expect "firstboot picks a USB DAC beside a HAT that doesn't work" '^alsa_device = hw:CARD=DAC,DEV=0$' "$T/f8/root/etc/eta-rx.conf"

machine f8b; port f8b eth0 wired 1 up   # the line can't be added: no reboot for nothing
cp -r "$T/f7/proc" "$T/f8b/"; mkdir -p "$T/f8b/dt/hat"; printf 'Digi2 Pro\000' > "$T/f8b/dt/hat/product"
mkdir -p "$T/f8b/root/boot/firmware/config.txt.bak/config.txt"; : > "$T/f8b/root/boot/firmware/config.txt"
run f8b receiver --firstboot
if echo "$OUT" | grep -q "would run: systemctl"; then echo "FAIL: reboots without the overlay"; fails=$((fails + 1)); else echo "ok: no reboot when the overlay can't be added"; fi

# The power goes while the config is written: the next boot finds none, and writes it whole.
machine f8c; port f8c eth0 wired 1 up; card f8c 0 DAC "USB-Audio - Some USB DAC" usb
mkdir "$T/cut"
# shellcheck disable=SC2016
printf '#!/bin/sh\ncase "$*" in *"k=mode"*) kill -9 $PPID ;; esac\nexec %s "$@"\n' "$(command -v awk)" > "$T/cut/awk"; chmod +x "$T/cut/awk"
PATH=$T/cut:$PATH run f8c receiver --firstboot
[ ! -e "$T/f8c/root/etc/eta-rx.conf" ] && echo "ok: no half-written config" || { echo "FAIL: half a config, and first boot never runs again"; fails=$((fails + 1)); }
run f8c receiver --firstboot
expect "the next boot writes it whole" '^alsa_device = hw:CARD=DAC,DEV=0$' "$T/f8c/root/etc/eta-rx.conf"
[ "$(ls "$T/f8c/root/etc")" = eta-rx.conf ] && echo "ok: nothing else left there" || { echo "FAIL: leftovers: $(ls "$T/f8c/root/etc")"; fails=$((fails + 1)); }

machine f9; port f9 eth0 wired 1 up; card f9 0 sndrpihifiberry "RPi-simple - snd_rpi_hifiberry_digi"
run f9 receiver --firstboot
expect "firstboot picks an S/PDIF HAT" '^alsa_device = hw:CARD=sndrpihifiberry,DEV=0$' "$T/f9/root/etc/eta-rx.conf"
nomode "firstboot leaves dac_label unset" "$T/f9/root/etc/eta-rx.conf" '^dac_label'

machine f10; port f10 eth0 wired 1 up; card f10 0 Acme "acme-codec - Acme Board"
mkdir -p "$T/f10/dt/hat"; printf 'Acme Board\000' > "$T/f10/dt/hat/product"
run f10 receiver --firstboot
expect "firstboot picks an unknown card on a HAT" '^alsa_device = hw:CARD=Acme,DEV=0$' "$T/f10/root/etc/eta-rx.conf"

echo "interface = kept" >> "$T/f10/root/etc/eta-rx.conf"
run f10 receiver --firstboot
expect "firstboot leaves an existing config alone" '^interface = kept$' "$T/f10/root/etc/eta-rx.conf"

machine f12; port f12 eth0 wired 1 up; card f12 0 DAC "USB-Audio - Some USB DAC" usb
mkdir -p "$T/f12/root/etc"
printf 'root:x:0:0::/root:/bin/bash\nnobody:x:65534:65534::/:/usr/sbin/nologin\nsvc:x:1001:1001::/:/usr/sbin/nologin\npi:x:1000:1000::/home/pi:/bin/bash\n' > "$T/f12/root/etc/passwd"
run f12 receiver --firstboot
expect "firstboot adds the Imager user to group eta" "would run: usermod -aG eta pi"
machine f12b; port f12b eth0 wired 1 up; card f12b 0 DAC "USB-Audio - Some USB DAC" usb
mkdir -p "$T/f12b/root/etc"; printf 'svc:x:1001:1001::/:/usr/sbin/nologin\n' > "$T/f12b/root/etc/passwd"
run f12b receiver --firstboot
expect "firstboot with no login user says so" "no login user to add to group eta"
cp "$T/f12/root/etc/passwd" "$T/m1/root/etc/passwd"
run m1 receiver --reconfigure --yes
if echo "$OUT" | grep -q usermod; then echo "FAIL: usermod without --firstboot or SUDO_USER"; fails=$((fails + 1)); else echo "ok: no usermod without --firstboot or SUDO_USER"; fi

# ---- a DAC that eta-rx drives itself (usb_direct) has no sound card: only the headphone jack shows.
machine u1; port u1 eth0 wired 1 up; card u1 0 DAC "USB-Audio - Some USB DAC" usb
run u1 receiver --yes
rm -r "$T/u1/proc/asound/card0"; : > "$T/u1/proc/asound/cards"
card u1 0 Headphones "bcm2835_headpho - bcm2835 Headphones"
run u1 check
expect "check: a missing DAC is missing" "DAC hw:CARD=DAC,DEV=0 isn't present"
mkdir -p "$T/u1/sys/bus/usb/devices/1-1:1.0" "$T/u1/sys/bus/usb/drivers/usbfs"
echo 01 > "$T/u1/sys/bus/usb/devices/1-1:1.0/bInterfaceClass"
ln -s ../../drivers/usbfs "$T/u1/sys/bus/usb/devices/1-1:1.0/driver"
run u1 check
expect "check: another program's DAC isn't ours" "DAC hw:CARD=DAC,DEV=0 isn't present"
printf 'usb_direct = on\nhog = on\n' >> "$T/u1/root/etc/eta-rx.conf"
run u1 check
expect "check: a DAC eta-rx drives itself is there" "DAC hw:CARD=DAC,DEV=0, driven by eta-rx directly over USB"
run u1 receiver --reconfigure --yes
expect "reconfigure keeps that DAC" '^alsa_device = hw:CARD=DAC,DEV=0$' "$T/u1/root/etc/eta-rx.conf"

machine u2; port u2 eth0 wired 1 up; card u2 0 Headphones "bcm2835_headpho - bcm2835 Headphones"
cp -R "$T/u1/sys/bus" "$T/u2/sys/"
run u2 receiver --yes
expect "a new config while another program holds a DAC: the card there is" '^alsa_device = hw:CARD=Headphones,DEV=0$' "$T/u2/root/etc/eta-rx.conf"
cp "$T/u1/root/etc/eta-rx.conf" "$T/u2/root/etc/eta-rx.conf"; sed -i.bak 's/^alsa_device.*/alsa_device =/' "$T/u2/root/etc/eta-rx.conf"
run u2 receiver --reconfigure --yes
expect "never an empty DAC" '^alsa_device = hw:CARD=Headphones,DEV=0$' "$T/u2/root/etc/eta-rx.conf"

# ---- check: the real-time lines.
mkdir -p "$T/m2/proc/sys/kernel" "$T/m2/sys/devices/system/cpu"
echo "#1 SMP PREEMPT_RT Debian 1:6.18.65-1+rpt1" > "$T/m2/proc/sys/kernel/version"
echo "2-3" > "$T/m2/sys/devices/system/cpu/isolated"
run m2 check
expect "check: RT kernel and isolated core" "kernel PREEMPT_RT: yes; poll_cpu 3 isolated: yes"
echo "#1 SMP PREEMPT Debian" > "$T/m2/proc/sys/kernel/version"
: > "$T/m2/sys/devices/system/cpu/isolated"
run m2 check
expect "check: plain kernel, nothing isolated" "kernel PREEMPT_RT: no; poll_cpu 3 isolated: no"

# eta-rx ends by itself, without an error, when its network adapter comes back as a new port: only its service brings it back.
OUT=
expect "systemd starts eta-rx again whenever it ends" '^Restart=always$' linux/eta-rx/eta-rx.service
expect "and so does OpenRC" '^supervisor=supervise-daemon$' linux/eta-rx/eta-rx.openrc

echo
[ "$fails" = 0 ] && echo "setup_test: all passed" || { echo "setup_test: $fails failed"; exit 1; }
