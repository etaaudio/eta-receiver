#!/bin/sh
# eta-setup's detection on fake machines (no root, no hardware): the port, the DAC, the S/PDIF
# label, a HAT without its overlay, Chromebook Linux, and config updates. SPDX-License-Identifier: MIT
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
    cp linux/eta-send/eta-send.default "$T/$1/root/usr/share/eta/"
}
run() {   # run <machine> <args...>: output in $OUT
    m=$1
    shift
    OUT=$(ETA_ROOT=$T/$m/root ETA_SYSFS=$T/$m/sys ETA_PROCFS=$T/$m/proc ETA_DT=$T/$m/dt sh "$SETUP" "$@" < /dev/null 2>&1)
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

echo
[ "$fails" = 0 ] && echo "setup_test: all passed" || { echo "setup_test: $fails failed"; exit 1; }
