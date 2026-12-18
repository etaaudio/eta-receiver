#!/usr/bin/env python3
"""Soak measurement for a receiver (design: "Measured before it ships as the default").

On the receiver, as a user in group eta:
  rx_soak.py log <file> [interval_s]   append eta-rx's status (+ CPU temperature) every interval (60)
  rx_soak.py report <file> [...]       one line per stream (each OPEN), then the run's totals

Counters and arrival_us are since the stream's OPEN, so the report takes each stream's last
sample and adds them up. A board passes with 0 underruns and a busy-mode arrival p99.9 below
sleep mode's, each over 12 hours on the same board, sender and cable.
"""
import json, subprocess, sys, time


def log(path, interval):
    while True:
        try:
            s = json.loads(subprocess.run(["eta-rx", "--status"], capture_output=True, text=True, timeout=10).stdout)
        except Exception as e:  # keep logging through a restart of eta-rx
            s = {"ok": False, "error": str(e)}
        try:
            s["temp_c"] = int(open("/sys/class/thermal/thermal_zone0/temp").read()) / 1000
        except OSError:
            pass
        s["t"] = time.time()
        with open(path, "a") as f:
            f.write(json.dumps(s) + "\n")
        time.sleep(interval)


def report(paths):
    streams, temps, mode = {}, [], set()
    for p in paths:
        for line in open(p):
            s = json.loads(line)
            if "temp_c" in s:
                temps.append(s["temp_c"])
            st = s.get("stream")
            if not s.get("ok") or s.get("state") != "STREAMING" or not st:
                continue
            mode.add(f'{s["mode"]}{"" if s["realtime"] else " (not realtime: " + (s["realtime_reason"] or "sleep") + ")"}')
            g = streams.setdefault(st["generation"], {"first": s["t"]})
            g["last"] = s
    if not streams:
        sys.exit("no streaming samples")
    tot = {"hours": 0.0, "underruns": 0, "gaps": 0, "late": 0, "packets": 0}
    worst = {"p99": 0, "p999": 0, "max": 0}
    print(f'{"stream":>8} {"rate":>6} {"hours":>6} {"underruns":>9} {"gaps":>5} {"late":>5} {"p50":>5} {"p99":>6} {"p99.9":>6} {"max":>6}  (arrival, us)')
    for gen, g in sorted(streams.items(), key=lambda kv: kv[1]["first"]):
        s, c, a = g["last"], g["last"]["counters"], g["last"]["arrival_us"]
        h = (s["t"] - g["first"]) / 3600
        print(f'{gen:>8} {s["stream"]["rate"]:>6} {h:6.2f} {c["underruns"]:>9} {c["gaps"]:>5} {c["late"]:>5} {a["p50"]:>5} {a["p99"]:>6} {a["p999"]:>6} {a["max"]:>6}')
        tot["hours"] += h
        for k in ("underruns", "gaps", "late", "packets"):
            tot[k] += c[k]
        for k in worst:
            worst[k] = max(worst[k], a[k])
    print(f'\nmode: {", ".join(sorted(mode))}   streams: {len(streams)}   hours: {tot["hours"]:.2f}   packets: {tot["packets"]}')
    print(f'underruns: {tot["underruns"]}   gaps: {tot["gaps"]}   late: {tot["late"]}')
    print(f'arrival worst stream: p99 {worst["p99"]} us, p99.9 {worst["p999"]} us, max {worst["max"]} us')
    if temps:
        print(f'cpu temperature: {min(temps):.1f}-{max(temps):.1f} C')


if __name__ == "__main__":
    if len(sys.argv) >= 3 and sys.argv[1] == "log":
        log(sys.argv[2], float(sys.argv[3]) if len(sys.argv) > 3 else 60)
    elif len(sys.argv) >= 3 and sys.argv[1] == "report":
        report(sys.argv[2:])
    else:
        sys.exit(__doc__)
