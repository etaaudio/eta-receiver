#!/bin/sh
# Songs sent ahead (SPEC 10.4) to the real eta-rx with a simulated DAC, over a virtual cable: every sample is checked where the DAC gets it.
# And a network port that goes away and comes back.
# sh tests/ahead_test.sh, after make -C linux; all runs at once, about 20 s. FILL=40: also fills this computer's memory for 40 s, at 19 MB/s, and wants it back.
set -u
fill=${FILL:-}; unset FILL
if [ "$(id -u)" != 0 ] && [ -z "${ETA_IN_NS:-}" ]; then exec env FILL="$fill" ETA_IN_NS=1 unshare -rn sh "$0" "$@"; fi
cd "$(dirname "$0")/.." || exit 1
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
export D RX="$PWD/linux/eta-rx/eta-rx" C=eta-protocol/common
${CC:-cc} -std=gnu11 -O2 -Wall -Wextra -Werror -I$C tests/send_ahead.c $C/eta_proto.c $C/eta_timeline.c $C/eta_testsignal.c -o "$D/send" || exit 1

# run <name> <seconds> <seconds of sound> [more for send_ahead]: the receiver in a network of its own
run() {
    d=$D/$1 n=$1 t=$2; mkdir "$d"; shift 2
    printf 'interface = r%s\nmode = sleep\ndnssd = off\nstate_dir = %s\n' "$n" "$d" >"$d/conf"
    ip link add "s$n" type veth peer name "r$n" || return 1
    # shellcheck disable=SC2016
    unshare -n sh -c 'echo $$ >$1/pid; while ! ip link show r$2 >/dev/null 2>&1; do sleep .05; done
        ip link set lo up; ip link set r$2 up; sleep 2
        exec $RX --config $1/conf --no-alsa $V --seconds $3 --status-socket $1/sock' sh "$d" "$n" "$t" >"$d/rx" 2>"$d/err" &
    while [ ! -s "$d/pid" ]; do sleep .05; done
    ip link set "r$n" netns "$(cat "$d/pid")" && ip link set "s$n" up
    sleep 2.5
    [ "$n" = cable ] && { sleep 4; ip link set scable down; sleep 2; ip link set scable up; } &
    "$D/send" "s$n" "$@" >"$d/tx"; a=$?
    wait $!
    while kill -0 "$(cat "$d/pid")" 2>/dev/null; do sleep .2; done
    { [ -z "$V" ] || grep -q 'verify: PASS.* 0 mismatched samples, 0 frames missing' "$d/rx"; } && [ $a = 0 ] && { echo "ok $n"; return; }
    echo "FAILED $n"; cat "$d/tx" "$d/rx"; tail -20 "$d/err"
}
# A USB network adapter out and in again: meanwhile eta-rx waits without using the processor, and then it ends, for its service to start it anew.
port() {
    mkdir "$D/port"; printf 'interface = rport\nmode = sleep\ndnssd = off\nstate_dir = %s\n' "$D/port" >"$D/port/conf"
    ip link add sport type veth peer name rport && ip link set rport up && ip link set sport up
    "$RX" --config "$D/port/conf" --no-alsa --seconds 15 --status-socket "$D/port/sock" 2>"$D/port/err" & p=$!
    sleep 1; ip link del sport; sleep 1
    a=$(awk '{ print $14 + $15 }' "/proc/$p/stat"); sleep 2; a=$(($(awk '{ print $14 + $15 }' "/proc/$p/stat") - a))   # in 1/100 s
    ip link add sport type veth peer name rport && ip link set rport up; sleep 3; kill -0 $p 2>/dev/null; gone=$?; ip link del sport
    if [ $gone = 0 ]; then echo "FAILED port: still on the one that is gone"; elif [ "$a" -gt 60 ]; then echo "FAILED port: $((a / 2)) % of the processor"; else echo "ok port"; return; fi
    cat "$D/port/err"
}
export V=--verify
run whole 15 8 >"$D/1" & run lost 15 8 0 0 50 >"$D/2" & run gone 18 9 1.5 3.5 >"$D/3" & run cable 18 10 >"$D/4" & port >"$D/6" &
wait
[ -z "$fill" ] || { export V="" FILL="$fill"; run fill $((fill + 20)) 9000 >"$D/5"; cat "$D/fill/tx"; }
cat "$D"/[1-6]
bad=0   # each must have said ok: a run that stopped before it said anything is no pass
for t in whole lost gone cable port ${fill:+fill}; do grep -qx "ok $t" "$D"/[1-6] || { echo "FAILED: no ok from $t"; bad=1; }; done
exit $bad
