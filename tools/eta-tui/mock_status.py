#!/usr/bin/env python3
"""Fake status socket for developing eta-tui (docs/status-socket.md).

usage: python3 mock_status.py [--role receiver|sender] [socket_path]
       default role receiver, default socket /tmp/eta-rx.sock (receiver) or /tmp/etad.sock (sender)
Then:  eta-tui --socket <socket_path>
Stop it (Ctrl-C) to see the TUI's "not connected" screen.
Sender role: `interface <x>` switches the reported interface; choosing a Wi-Fi one
reports a fake NOT_PAIRED error so that path can be exercised. `unpair` clears it.
Sender role: `group a,b` (revision 1.9) sets the receivers to play to in sync; `group` alone, one receiver.
Both roles: `peers`, `pair <id>`, `unpair`; pairing the `refused` device fails, to
exercise that path.
"""
import json, math, os, random, socket, sys, time

args = sys.argv[1:]
role = "receiver"
if "--role" in args:
    i = args.index("--role")
    role = args[i + 1]
    del args[i:i + 2]
path = args[0] if args else ("/tmp/etad.sock" if role == "sender" else "/tmp/eta-rx.sock")
if os.path.exists(path):
    os.unlink(path)
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(path)
srv.listen(4)
t0 = time.monotonic()
print(f"mock {role} status on {path}")

IFACES = [
    {"name": "en14", "kind": "ethernet", "label": "USB 10/100/1000 LAN", "mtu": 1500, "link": True},
    {"name": "en0", "kind": "wifi", "label": "Wi-Fi", "mtu": 1500, "link": True},
    {"name": "en3", "kind": "ethernet", "label": "USB 10/100/1G/2.5G LAN", "mtu": 1500, "link": False},
]
sender = {"mode": "auto", "iface": "en14", "paired": True, "error": ""}

# Fake neighbours, as each side would hear them (ids are MACs today).
SEEN = {
    "receiver": [
        {"id": "02:00:00:00:00:d0", "mac": "02:00:00:00:00:d0", "name": "Studio-Mac.local", "detail": ""},
        {"id": "3c:06:30:aa:bb:cc", "mac": "3c:06:30:aa:bb:cc", "name": "Studio-Mac-mini", "detail": ""},
        {"id": "02:00:00:00:00:1c", "mac": "02:00:00:00:00:1c", "name": "Kitchen-MacBook", "detail": ""},
    ],
    "sender": [
        {"id": "02:00:00:00:00:3f", "mac": "02:00:00:00:00:3f", "name": "eta-rx", "detail": "Eitr 2"},
        {"id": "d8:3a:dd:11:22:33", "mac": "d8:3a:dd:11:22:33", "name": "", "detail": ""},
        {"id": "2c:cf:67:44:55:66", "mac": "2c:cf:67:44:55:66", "name": "den-rx", "detail": "Schiit Unison Modius E"},
    ],
}
group = []   # sender: the `group` selectors; empty = one receiver
pairing = {"paired": SEEN[role][0]["id"], "refused": SEEN[role][1]["id"]}


def peers():
    seen = []
    for k, d in enumerate(SEEN[role]):
        status = "paired" if d["id"] == pairing["paired"] else "refused" if d["id"] == pairing["refused"] else "available"
        seen.append(dict(d, status=status, last_seen_s=round(0.1 + 3.7 * k, 1)))
    paired = next((dict(d) for d in SEEN[role] if d["id"] == pairing["paired"]), None)
    if paired:
        paired = {k: paired[k] for k in ("id", "mac", "name")}
    r = {"ok": True, "paired": paired, "seen": seen}
    if role == "sender":   # revision 1.9: the paired members
        r["group"] = [{"id": d["id"], "name": d["name"]} for d in SEEN[role] if d["name"] in group or d["id"] in group] \
            if group else ([{"id": paired["id"], "name": paired["name"]}] if paired else [])
    return r


def pair_cmd(cmd):
    if cmd == "peers":
        return peers()
    if cmd.startswith("pair "):
        pid = cmd.split(" ", 1)[1]
        if pid not in [d["id"] for d in SEEN[role]]:
            return {"ok": False, "error": f"no device {pid} heard recently"}
        if pid == pairing["refused"]:
            return {"ok": False, "error": "that device is paired with someone else: unpair it there first"}
        pairing["paired"] = pid
        if role == "sender":
            sender.update(paired=True, error="")
        return {"ok": True}
    if cmd == "unpair":
        pairing["paired"] = None
        if role == "sender":
            sender.update(paired=False, error="")
        return {"ok": True}
    return None


def receiver_status():
    t = time.monotonic() - t0
    rate = 96000
    played = int(t * rate)
    packets = int(t * 2000)
    return {
        "ok": True, "version": 1, "role": "receiver", "uptime_s": round(t, 1), "state": "STREAMING",
        "name": "eta-rx", "interface": "eth0", "mtu": 1500,
        "peer": {"mac": "aa:bb:cc:dd:ee:ff", "name": "Studio-Mac-mini"},
        "dac": {"name": "USB Audio DAC", "output": "alsa"}, "binding": "raw", "buffer_ms": 50,
        "stream": {
            "generation": 52573, "format": "S24_3LE", "rate": rate, "max_packet": 1500,
            "packets_per_cycle": 1, "played_pos": played, "committed_pos": played + 882,
            "output_delay_frames": 882, "ring_level_frames": 1323,
            "buffered_ms": round(50 + 3 * math.sin(t / 3) + random.uniform(-0.5, 0.5), 2),
            "output_running": True,
        },
        "net": {"packets_per_s": 2000.0, "bytes_per_s": round(400000 + random.uniform(-2000, 2000), 1)},
        "counters": {
            "packets": packets, "bytes": packets * 200, "gaps": int(t // 60), "late": 0, "too_far": 0,
            "underruns": 0, "sw_timestamps": packets, "wrong_generation": 0, "missing_cycles": int(t // 20),
        },
        "arrival_us": {"p50": 500, "p99": 520, "p999": 560, "max": 830, "count": packets},
        "write_us": {"p50": 500, "p99": 500, "p999": 510, "max": 520, "count": packets},
        "verify": {"synced": True, "checked": played, "mismatches": 0, "missing": 0},
        "sync": {"role": "follower", "lag_ns": 51200000, "slips": int(t * 4), "target_ns": 51200000 + 9000,
                 "error_ns": int(random.uniform(-40000, 40000))},
        "future_field": "clients must ignore this",
    }


def sender_status():
    t = time.monotonic() - t0
    ok = not sender["error"]
    st = {
        "ok": True, "version": 1, "role": "sender",
        "state": "STREAMING" if ok else "FAULT", "interface": sender["iface"], "interface_mode": sender["mode"],
        "paired": sender["paired"], "peer": "02:00:00:00:00:3e" if sender["paired"] else "",
        "receiver": "eta-rx", "dac": "USB Audio DAC",
        "device_format": "S24_3", "rate": 96000, "io_running": True, "playing": True, "bit_perfect": True,
        "cycle_us": 500, "cycle_setting_us": 500, "buffer_ms": 50,
        "player": {"state": "playing", "track": "03 - Blue in Green.flac", "index": 3, "count": 9, "format": "S24_3",
                   "rate": 96000, "position_s": round(61.2 + t, 1), "duration_s": 337.0, "bit_perfect": True},
        "rx_outputs": [{"id": "hw:CARD=DAC,DEV=0", "name": "USB Audio DAC", "current": True, "leader": True},
                       {"id": "hw:CARD=Headphones,DEV=0", "name": "bcm2835 Headphones", "current": False}],
        "wire_format": "S24_3LE" if ok else "", "max_packet": 1500, "packets_per_cycle": 1, "generation": 37032,
        "ppm": round(12.6 + math.sin(t / 5), 2), "level_ms": round(50 + 2 * math.sin(t / 3), 2),
        "gaps": 0, "late_cycles": int(t // 90), "underruns": 0, "packets": int(t * 2000) if ok else 0,
        "overwrites": 0, "late_io": 0, "dropped": 0,
        "rx": {"state": 2 if ok else 1, "output_running": ok, "played_pos": int(t * 96000), "output_delay": 3840,
               "ring_level": 1323, "gaps": 0, "late": 0, "too_far": 0, "underruns": 0, "sw_timestamps": int(t * 2000),
               "wrong_generation": 0, "arrival_us": [490, 540, 620, 1390], "write_us": [490, 520, 560, 1726]},
        "future_field": "clients must ignore this",
    }
    if sender["error"]:
        st["last_error"] = sender["error"]
    st["group"] = None if not group else [
        {"select": g, "id": "a1b2c3d4e5f6071%d" % i, "name": g, "dac": "USB Audio DAC",
         "state": "STREAMING" if i < 2 else "DISCOVERING", "role": "leader" if i == 0 else "follower" if i < 2 else "waiting",
         "lag_ms": 51.2 if i < 2 else None, "sync_error_us": 0 if i == 0 else round(random.uniform(-60, 60), 1) if i < 2 else None,
         "slips": 0 if i == 0 else int(t * 4), "gaps": 0, "underruns": 0,
         "last_error": None if i < 2 else "busy: another sender has it"}
        for i, g in enumerate(group)]
    return st


def handle(cmd):
    r = pair_cmd(cmd)
    if r is not None:
        return r
    if role == "receiver":
        if cmd == "status":
            return receiver_status()
        if cmd == "outputs":   # the DAC picker (o)
            return {"ok": True, "current": "hw:CARD=DAC,DEV=0", "dac": "USB Audio DAC", "outputs": [
                {"id": "hw:CARD=DAC,DEV=0", "name": "USB Audio DAC", "card": 2, "current": True, "in_use": True, "leader": True},
                {"id": "hw:CARD=Headphones,DEV=0", "name": "bcm2835 Headphones", "card": 0, "current": False},
                {"id": "hw:CARD=vc4hdmi0,DEV=0", "name": "vc4-hdmi-0", "card": 1, "current": False}]}
        if cmd.startswith("buffer "):
            return {"ok": True}
        return {"ok": False, "error": "unknown command"}
    if cmd == "status":
        return sender_status()
    if cmd == "group" or cmd.startswith("group "):
        group[:] = [x.strip() for x in cmd[6:].split(",") if x.strip()]
        return {"ok": True}
    if cmd == "interfaces":
        return {"ok": True, "mode": sender["mode"],
                "interfaces": [dict(i, selected=(i["name"] == sender["iface"])) for i in IFACES]}
    if cmd.startswith("interface "):
        name = cmd.split(" ", 1)[1]
        if name == "auto":
            sender.update(mode="auto", iface="en14", error="")
            return {"ok": True}
        i = next((i for i in IFACES if i["name"] == name), None)
        if not i:
            return {"ok": False, "error": f"no interface {name}"}
        if not i["link"]:
            return {"ok": False, "error": f"{name} has no link"}
        sender.update(mode=name, iface=name,
                      error="receiver answered NOT_PAIRED (paired with another MAC): run eta-rx --unpair"
                      if i["kind"] == "wifi" else "")
        return {"ok": True}
    return {"ok": False, "error": "unknown command"}


while True:
    c, _ = srv.accept()
    with c:
        cmd = c.makefile().readline().strip()
        c.sendall((json.dumps(handle(cmd)) + "\n").encode())
