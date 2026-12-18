#!/bin/sh
# eta-tune's interrupt placement against a fake /proc and /sys (ETA_SYS). Other steps fail
# harmlessly as a normal user; only the irq lines are checked.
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
# Raspberry Pi's RT kernel: no nohz_full, so core 3's kernel threads go above the polling thread.
mkdir -p "$S/run/eta-rx" "$S/sys/devices/system/cpu" "$S/proc/44" "$S/proc/45" "$S/proc/9"
echo rcuc/3 > "$S/proc/44/comm"; echo ktimers/3 > "$S/proc/45/comm"; echo rcuc/2 > "$S/proc/9/comm"
printf '#!/bin/sh\necho "$*" >> %s/chrt\n' "$T" > "$T/chrt.sh"; chmod +x "$T/chrt.sh"
ETA_CHRT=$T/chrt.sh ETA_SYS=$S sh linux/eta-tune "$T/pi4.conf" > "$T/out" 2>&1
ok "rcuc/3 raised" "ok: rcuc/3 -> SCHED_FIFO 81"
ok "ktimers/3 raised" "ok: ktimers/3 -> SCHED_FIFO 81"
is "only core 3's threads" "$T/chrt" "$(printf -- '-f -p 81 44\n-f -p 81 45')"
is "recorded for eta-rx" "$S/run/eta-rx/kthreads" cpu3
echo 3 > "$S/sys/devices/system/cpu/nohz_full"; rm "$T/chrt"
ETA_CHRT=$T/chrt.sh ETA_SYS=$S sh linux/eta-tune "$T/pi4.conf" > "$T/out" 2>&1
ok "nohz_full: threads left alone" "ok: cpu 3 is nohz_full"
if [ -e "$T/chrt" ] || [ -e "$S/run/eta-rx/kthreads" ]; then echo "FAILED: nohz_full still raised threads"; fail=1; else echo "ok: nothing raised"; fi
ok "Pi 4 eth0 by name" "ok: irq 36 (eth0) -> cpu 2"
ok "Pi 4 eth0 second line" "ok: irq 37 (eth0) -> cpu 2"
is "irq 36 moved" "$S/proc/irq/36/smp_affinity_list" 2
ok "Pi 4 USB DAC found, can't move, off poll cpu" "irq 38 (DAC E2, 0000:01:00.0) can't be moved; it stays off cpu 3"
sed -i.bak 's/^\( 38: *1532788 *0 *0\) *0 /\1 7 /' "$S/proc/interrupts"
ETA_SYS=$S sh linux/eta-tune "$T/pi4.conf" > "$T/out" 2>&1
ok "fixed DAC interrupt seen on the poll cpu" "WARNING: irq 38 (DAC E2, 0000:01:00.0) can't be moved and has run on cpu 3"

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
exit $fail
