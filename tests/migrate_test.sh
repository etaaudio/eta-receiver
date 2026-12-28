#!/bin/sh
# migrate.sh on a machine of its own: every path goes into a folder, and the commands that know users, groups and
# services are stand-ins. An install from before the rename whose first run breaks off, as usermod refuses a user with
# running processes, is moved by the next one.
# SPDX-License-Identifier: MIT
set -u
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fails=0
is() { if [ "$2" = "$3" ]; then echo "ok: $1"; else echo "FAIL: $1: '$2', not '$3'"; fails=$((fails + 1)); fi; }
there() { if [ -e "$R/$1" ]; then echo yes; else echo no; fi; }

mkdir "$T/bin"
cat > "$T/bin/id" <<'X'
#!/bin/sh
last() { shift $(($# - 1)); echo "$1"; }
name=$(last "$@")
case "${0##*/} $1" in
    "id -u") echo 0 ;;
    "id "*) grep -qx "$name" "$R/users" ;;
    "getent "*) grep -qx "$name" "$R/groups" ;;
    "groupadd "*) echo "$name" >> "$R/groups" ;;
    "useradd "*) echo "$name" >> "$R/users" ;;
    "groupmod "*) sed -i.old "s/^$name\$/$2/" "$R/groups" ;;
    "usermod "*) [ ! -e "$R/busy" ] || { echo "usermod: user $name is currently used by process 123" >&2; exit 8; }
                 sed -i.old "s/^$name\$/$2/" "$R/users" ;;
    "systemctl is-enabled") [ -e "$R/enabled" ] && [ -e "$R/etc/systemd/system/$name.service" ] ;;
    "systemctl disable") rm -f "$R/enabled" ;;
    "systemctl stop") ;;
    *) echo "no stand-in for: ${0##*/} $*" >&2; exit 1 ;;
esac
X
chmod +x "$T/bin/id"
for c in getent groupadd useradd groupmod usermod systemctl; do ln -s id "$T/bin/$c"; done

machine() {   # machine <name>: one with the old install, its service turned on
    R=$T/$1
    export R
    mkdir -p "$R/etc/systemd/system" "$R/usr/bin" "$R/usr/lib/wft" "$R/var/lib/wft-rx" "$R/run"
    : > "$R/etc/systemd/system/wft-rx.service"; : > "$R/usr/bin/wft-rx"; : > "$R/enabled"
    echo "state_dir = /var/lib/wft-rx" > "$R/etc/wft-rx.conf"
    echo peer > "$R/var/lib/wft-rx/peer"
    echo wft > "$R/users"; echo wft > "$R/groups"
    # Its paths, but not those that sed writes into the config.
    sed "s%\([^#]\)/\(etc\|usr\|var\|run\)/%\1$R/\2/%g" linux/migrate.sh > "$R/migrate.sh"
}
migrate() { PATH=$T/bin:$PATH sh "$R/migrate.sh" > "$R/out" 2>&1; echo $?; }

machine old
is "the old install moves in one run" "$(migrate)" 0
is "eta-rx is to be turned on, as the old one was" "$(there run/eta-rx.enable)" yes
is "the old service is gone" "$(there etc/systemd/system/wft-rx.service)" no
is "its user and group have the new name" "$(cat "$R/users" "$R/groups")" "$(printf 'eta\neta')"
is "its config is kept" "$(cat "$R/etc/eta-rx.conf")" "state_dir = /var/lib/eta-rx"
is "its pairing is kept" "$(cat "$R/var/lib/eta-rx/peer")" peer
rm "$R/run/eta-rx.enable"   # make install turned it on
is "run again" "$(migrate)" 0
is "nothing to turn on any more" "$(there run/eta-rx.enable)" no

machine broken
: > "$R/busy"
is "breaks off when usermod refuses" "$(migrate)" 8
rm -f "$R/busy" "$R/run/eta-rx.enable"   # started again meanwhile, to be rid of the process: /run is empty then
is "the next run goes through" "$(migrate)" 0
is "it still knows that the old service was on" "$(there run/eta-rx.enable)" yes
is "and the old service is gone" "$(there etc/systemd/system/wft-rx.service)" no

machine off
rm "$R/enabled"; : > "$R/busy"
is "an old service that was off: breaks off too" "$(migrate)" 8
rm "$R/busy"
is "the next run goes through again" "$(migrate)" 0
is "eta-rx stays off as well" "$(there run/eta-rx.enable)" no

if [ "$fails" = 0 ]; then echo "migrate_test: all passed"; else echo "migrate_test: $fails failed"; exit 1; fi
