#!/bin/sh
# eta-tune's interrupt placement against a fake /proc and /sys (ETA_SYS). Other steps fail
# harmlessly as a normal user; only the irq lines are checked.
# As root they would change this machine (network, real-time limit), so not as root.
[ "$(id -u)" != 0 ] || exec setpriv --reuid=65534 --regid=65534 --clear-groups sh "$0"
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail=0
ok() { if grep -qF -- "$2" "$T/out"; then echo "ok: $1"; else echo "FAILED: $1: no '$2' in:"; cat "$T/out"; fail=1; fi; }
is() { if [ "$(cat "$2")" = "$3" ]; then echo "ok: $1"; else echo "FAILED: $1: $2 is '$(cat "$2")', not '$3'"; fail=1; fi; }

# Pi 4: built-in Ethernet (named interrupts, no MSI), USB DAC behind the PCIe bridge (MSI, fixed).
S=$T/pi4
mkdir -p "$S/proc/irq/36" "$S/proc/irq/37" "$S/proc/irq/38/smp_affinity_list" \
    "$S/sys/devices/platform/scb/fd580000.ethernet" "$S/sys/class/net/eth0" "$S/sys/class/sound/card2" \
    "$S/sys/devices/platform/scb/fd500000.pcie/0000:01:00.0/msi_irqs/38" \
    "$S/sys/devices/platform/scb/fd500000.pcie/0000:01:00.0/usb1/1-1/1-1:1.0"
echo 0-3 > "$S/proc/irq/36/smp_affinity_list"
echo 0-3 > "$S/proc/irq/37/smp_affinity_list"
ln -s ../../../devices/platform/scb/fd580000.ethernet "$S/sys/class/net/eth0/device"
ln -s ../../../devices/platform/scb/fd500000.pcie/0000:01:00.0/usb1/1-1/1-1:1.0 "$S/sys/class/sound/card2/device"
echo E2 > "$S/sys/class/sound/card2/id"
cat > "$S/proc/interrupts" <<'X'
           CPU0       CPU1       CPU2       CPU3
 36:       1596          0          0          0     GICv2 189 Level     eth0
 37:    1168912          0          0          0     GICv2 190 Level     eth0
 38:    1532788          0          0          0  BRCM STB PCIe MSI 524288 Edge      xhci_hcd
X
printf 'interface = eth0\nalsa_device = hw:CARD=E2,DEV=0\npoll_cpu = 3\nirq_cpu = 2\n' > "$T/pi4.conf"
# Core 3's kernel threads go above the polling thread: without nohz_full (Raspberry Pi's RT kernel) and with it.
mkdir -p "$S/run/eta-rx" "$S/sys/devices/system/cpu" "$S/proc/44" "$S/proc/45" "$S/proc/9"
echo rcuc/3 > "$S/proc/44/comm"; echo ktimers/3 > "$S/proc/45/comm"; echo rcuc/2 > "$S/proc/9/comm"
printf '#!/bin/sh\necho "$*" >> %s/chrt\n' "$T" > "$T/chrt.sh"; chmod +x "$T/chrt.sh"
ETA_CHRT=$T/chrt.sh ETA_SYS=$S sh linux/eta-tune "$T/pi4.conf" > "$T/out" 2>&1
ok "rcuc/3 raised" "ok: rcuc/3 -> SCHED_FIFO 81"
ok "ktimers/3 raised" "ok: ktimers/3 -> SCHED_FIFO 81"
is "only core 3's threads" "$T/chrt" "$(printf -- '-f -p 81 44\n-f -p 81 45')"
is "recorded for eta-rx" "$S/run/eta-rx/kthreads" cpu3
echo 3 > "$S/sys/devices/system/cpu/nohz_full"; rm "$T/chrt" "$S/run/eta-rx/kthreads"
ETA_CHRT=$T/chrt.sh ETA_SYS=$S sh linux/eta-tune "$T/pi4.conf" > "$T/out" 2>&1
is "nohz_full: raised too" "$T/chrt" "$(printf -- '-f -p 81 44\n-f -p 81 45')"
is "nohz_full: recorded for eta-rx" "$S/run/eta-rx/kthreads" cpu3
ok "Pi 4 eth0 by name" "ok: irq 36 (eth0) -> cpu 2"
ok "Pi 4 eth0 second line" "ok: irq 37 (eth0) -> cpu 2"
is "irq 36 moved" "$S/proc/irq/36/smp_affinity_list" 2
ok "Pi 4 USB DAC found, can't move, off poll cpu" "irq 38 (DAC E2, 0000:01:00.0) can't be moved; it stays off cpu 3"
sed -i.bak 's/^\( 38: *1532788 *0 *0\) *0 /\1 7 /' "$S/proc/interrupts"
ETA_SYS=$S sh linux/eta-tune "$T/pi4.conf" > "$T/out" 2>&1
ok "fixed DAC interrupt seen on the poll cpu" "WARNING: irq 38 (DAC E2, 0000:01:00.0) can't be moved and has run on cpu 3"

mkdir -p "$S/sys/class/net/eth0"
printf '#!/bin/sh\necho "$*" >> %s/own\n' "$T" > "$T/own.sh"; chmod +x "$T/own.sh"
{ cat "$T/pi4.conf"; echo 'net_collect = on'; } > "$T/collect.conf"
ETA_CHOWN=$T/own.sh ETA_SYS=$S sh linux/eta-tune "$T/collect.conf" > "$T/out" 2>&1
is "net_collect: user eta may set the waiting" "$T/own" "eta $S/sys/class/net/eth0/napi_defer_hard_irqs $S/sys/class/net/eth0/gro_flush_timeout"
echo 1 > "$S/sys/class/net/eth0/napi_defer_hard_irqs"; rm "$T/own"
ETA_CHOWN=$T/own.sh ETA_SYS=$S sh linux/eta-tune "$T/pi4.conf" > "$T/out" 2>&1
is "net_collect off: no waiting" "$S/sys/class/net/eth0/napi_defer_hard_irqs" 0
is "net_collect off: root's again" "$T/own" "root $S/sys/class/net/eth0/napi_defer_hard_irqs $S/sys/class/net/eth0/gro_flush_timeout"
sed 's/net_collect = on/net_collect = later/' "$T/collect.conf" > "$T/later.conf"; rm "$T/own"
ETA_CHOWN=$T/own.sh ETA_SYS=$S sh linux/eta-tune "$T/later.conf" > "$T/out" 2>&1
if [ ! -e "$T/own" ] && [ -e "$S/run/eta-rx/net_wait" ]; then echo "ok: net_collect later: not yet, and put back at the next start"
else echo "FAILED: net_collect later"; fail=1; fi

# A PC: MSI network card, a USB DAC named by card number on a controller with one legacy interrupt.
S=$T/pc
mkdir -p "$S/sys/devices/pci0000:00/0000:02:00.0/msi_irqs/50" "$S/sys/devices/pci0000:00/0000:02:00.0/msi_irqs/51" \
    "$S/sys/devices/pci0000:00/0000:00:14.0/usb3/3-2/3-2:1.0" "$S/sys/class/net/enp2s0" "$S/sys/class/sound/card1" \
    "$S/proc/irq/50" "$S/proc/irq/51" "$S/proc/irq/60"
echo 60 > "$S/sys/devices/pci0000:00/0000:00:14.0/irq"
ln -s ../../../devices/pci0000:00/0000:02:00.0 "$S/sys/class/net/enp2s0/device"
ln -s ../../../devices/pci0000:00/0000:00:14.0/usb3/3-2/3-2:1.0 "$S/sys/class/sound/card1/device"
echo Dragon > "$S/sys/class/sound/card1/id"
echo '           CPU0       CPU1' > "$S/proc/interrupts"
printf 'interface = enp2s0\nalsa_device = hw:1,0\npoll_cpu = 1\nirq_cpu = 0\n' > "$T/pc.conf"
ETA_SYS=$S sh linux/eta-tune "$T/pc.conf" > "$T/out" 2>&1
ok "MSI NIC" "ok: irq 51 (enp2s0) -> cpu 0"
ok "DAC by card number, legacy irq" "ok: irq 60 (DAC 1, 0000:00:14.0) -> cpu 0"
is "irq 60 moved" "$S/proc/irq/60/smp_affinity_list" 0
# Another DAC was chosen in eta-tui, with that one following: the one that leads counts, as in eta-rx.
mkdir -p "$S/sys/devices/pci0000:00/0000:00:1a.0/usb1/1-1/1-1:1.0" "$S/sys/class/sound/card2" "$S/proc/irq/61" "$S/var/lib/eta-rx"
echo 61 > "$S/sys/devices/pci0000:00/0000:00:1a.0/irq"
ln -s ../../../devices/pci0000:00/0000:00:1a.0/usb1/1-1/1-1:1.0 "$S/sys/class/sound/card2/device"
echo Max > "$S/sys/class/sound/card2/id"
printf 'hw:CARD=Max,DEV=0 hw:CARD=Dragon,DEV=0' > "$S/var/lib/eta-rx/output"
echo 0-1 > "$S/proc/irq/60/smp_affinity_list"
ETA_SYS=$S sh linux/eta-tune "$T/pc.conf" > "$T/out" 2>&1
ok "the DAC chosen in eta-tui: its irq" "ok: irq 61 (DAC Max, 0000:00:1a.0) -> cpu 0"
is "the config's DAC: left alone" "$S/proc/irq/60/smp_affinity_list" 0-1

# usb_direct: a DAC left without a driver goes back to it, even with the setting off again; with it
# on, user eta gets the DAC in use and no other.
S=$T/usb
for i in 1-1.2:1.0 1-1.2:1.1 1-1.3:1.0 1-1.4:1.0; do mkdir -p "$S/sys/bus/usb/devices/$i"; echo 01 > "$S/sys/bus/usb/devices/$i/bInterfaceClass"; done
echo 03 > "$S/sys/bus/usb/devices/1-1.4:1.0/bInterfaceClass"   # not sound
mkdir -p "$S/sys/bus/usb/devices/1-1.3:1.0/driver"             # has its driver
mkfifo "$S/sys/bus/usb/drivers_probe"                          # a fifo keeps every write
card() { mkdir -p "$S/proc/asound/card$1"; echo "$2" > "$S/proc/asound/card$1/id"; echo "$3" > "$S/proc/asound/card$1/usbbus"; }
card 1 E2 001/003; card 2 Max 001/004
printf '#!/bin/sh\necho "$*" >> %s/chown\n' "$T" > "$T/chown.sh"; chmod +x "$T/chown.sh"
usb() {   # usb <config lines>
    printf 'interface = eth0\n%b' "$1" > "$T/usb.conf"
    : > "$T/chown"; : > "$T/probed"
    cat <> "$S/sys/bus/usb/drivers_probe" > "$T/probed" & r=$!
    ETA_CHOWN=$T/chown.sh ETA_UDEVADM=true ETA_SYS=$S sh linux/eta-tune "$T/usb.conf" > "$T/out" 2>&1
    sleep 0.3; kill $r; wait $r 2>/dev/null
}
usb 'usb_direct = off\n'
is "setting off: DAC without a driver given back" "$T/probed" "$(printf '1-1.2:1.0\n1-1.2:1.1')"
if grep -q "back to its driver" "$T/out"; then echo "FAILED: says a driver came back when none did"; fail=1; else echo "ok: no driver came: doesn't say so"; fi
is "setting off: no device handed out" "$T/chown" ""
usb 'usb_direct = on\nhog = on\nalsa_device = hw:CARD=E2,DEV=0\n'
is "only the DAC in use for user eta" "$T/chown" "eta $S/dev/bus/usb/001/003"
usb 'usb_direct = on\nhog = on\nalsa_device = hw:2\n'
is "by card number" "$T/chown" "eta $S/dev/bus/usb/001/004"
mkdir -p "$S/var/lib/eta-rx"; printf 'hw:CARD=Max,DEV=0' > "$S/var/lib/eta-rx/output"
usb 'usb_direct = on\nhog = on\nalsa_device = hw:CARD=E2,DEV=0\n'
is "the DAC chosen in eta-tui" "$T/chown" "eta $S/dev/bus/usb/001/004"
R=$S/run/udev/rules.d/70-eta-usb-dac.rules
if [ -e "$R" ]; then echo "FAILED: a udev rule without udev"; fail=1; fi
mkdir -p "$S/run/udev"
usb 'usb_direct = on\nhog = on\n'
if grep -q 'OWNER="eta"' "$R"; then echo "ok: a DAC plugged in later too"; else echo "FAILED: no udev rule"; fail=1; fi
usb 'usb_direct = off\nhog = on\n'
if [ -e "$R" ]; then echo "FAILED: the rule stays with the setting off"; fail=1; else echo "ok: setting off: the rule goes"; fi
exit $fail
