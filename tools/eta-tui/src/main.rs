//! eta-tui: live view of eta-rx (receiver), etad (Mac sender) or eta-send (Linux and Windows sender), from their
//! status sockets (docs/status-socket.md), and a file player for the senders (`eta-tui play`, key f).
//! SPDX-License-Identifier: MIT
//!
//! Replies are read as serde_json::Value rather than typed structs, so null and
//! unknown fields need no special handling: a missing value shows as "—".

mod files;
mod group;

use std::collections::VecDeque;
use std::path::PathBuf;
use std::io::{BufRead, BufReader, Write};
#[cfg(unix)]
use std::os::unix::net::UnixStream;
#[cfg(windows)]
use uds_windows::UnixStream; // AF_UNIX on Windows 10+; std has no UnixStream there
use std::time::{Duration, Instant};

use ratatui::backend::TestBackend;
use ratatui::crossterm::event::{self, Event, KeyCode, KeyEventKind};
use ratatui::layout::{Alignment, Constraint, Layout, Rect};
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, Borders, Clear, Gauge, Paragraph, Sparkline};
use ratatui::{Frame, Terminal};
use serde_json::Value;

fn default_socket() -> String {
    if cfg!(windows) {
        // eta-send.exe serves it in the user's own folder (linux/eta-send/status.c)
        format!("{}\\ETA\\eta-send.sock", std::env::var("LOCALAPPDATA").unwrap_or_else(|_| ".".into()))
    } else if cfg!(target_os = "macos") {
        "/var/run/eta/etad.sock".into()
    } else {
        // Linux: the sender's socket where eta-send runs (the service's, or a user's own), else the receiver's
        let user = std::env::var("XDG_RUNTIME_DIR").map(|d| format!("{d}/eta-send.sock")).unwrap_or_default();
        for p in ["/run/eta-send/eta-send.sock".to_string(), user] {
            if !p.is_empty() && std::path::Path::new(&p).exists() {
                return p;
            }
        }
        "/run/eta-rx/eta-rx.sock".into()
    }
}
const POLL: Duration = Duration::from_millis(200);
const HISTORY: usize = 150; // 30 s at 5 polls/s
const CYCLE_US: f64 = 500.0;   // the default; the stream's own cycle_us wins (SPEC 1.6)
const WIFI_WARNING: &str = "Wi-Fi is experimental on ETA v1: higher latency, possible dropouts. The receiver may need \
`eta-rx --unpair` and `interface = wlan0`. Switch? (y/n)";

/// Send one command line and read the one-line JSON reply. Every command,
/// including controls, goes through here.
pub(crate) fn command(socket: &str, cmd: &str) -> Result<Value, String> {
    let mut s = UnixStream::connect(socket).map_err(|e| format!("{socket}: {e}"))?;
    let t = Some(Duration::from_secs(1));
    s.set_read_timeout(t).ok();
    s.set_write_timeout(t).ok();
    s.write_all(format!("{cmd}\n").as_bytes()).map_err(|e| format!("write: {e}"))?;
    let mut line = String::new();
    BufReader::new(s).read_line(&mut line).map_err(|e| format!("read: {e}"))?;
    let v: Value = serde_json::from_str(line.trim()).map_err(|e| format!("bad reply: {e}"))?;
    match v.get("ok").and_then(Value::as_bool) {
        Some(true) => Ok(v),
        _ => Err(v.get("error").and_then(Value::as_str).unwrap_or("reply without \"ok\": true").to_string()),
    }
}

/// The output-path picker: row 0 is "automatic", then the interfaces.
struct Picker {
    mode: String,
    items: Vec<Value>,
    sel: usize,
    confirm: Option<String>, // interface awaiting a y/n (Wi-Fi)
}

/// The receiver's buffer level picker (`buffer <ms>`, SPEC 1.4, 1.12): a row per preset, in us.
/// From 10 ms up a level is whole ms; 12, 24, 48 and 96 are a whole number of sends at every cycle in CYCLES.
/// All are listed; one the receiver (`buffer_min_ms`) or the cycle can't do says why, and Enter doesn't take it.
const BUFFERS: [(u32, &str); 23] = [
    (350, "may click: fastest, with 0.125 ms sends"),
    (400, "may click: with 0.125 ms sends"),
    (500, "may click"),
    (750, "may click"),
    (1_000, "may click"),
    (1_500, "may click"),
    (2_000, "may click"),
    (3_000, "may click"),
    (5_000, "may click"),
    (6_000, "may click"),
    (10_000, "low latency: needs busy mode on a PREEMPT_RT kernel"),
    (12_000, ""),
    (20_000, "very low: real-time kernel recommended"),
    (24_000, ""),
    (30_000, "low: wired, a quiet receiver"),
    (48_000, ""),
    (50_000, "default: a direct cable"),
    (96_000, ""),
    (100_000, "a busy wired network"),
    (150_000, ""),
    (200_000, "Wi-Fi"),
    (300_000, "weak Wi-Fi"),
    (500_000, "most robust, half a second behind"),
];

/// The sender's cycle picker (`cycle <us>`, SPEC 1.6).
const CYCLES: [(u32, &str); 7] = [
    (125, "8,000 cycles/s: only for buffers under 1 ms, twice the load"),
    (250, "4,000 cycles/s: steadiest on a quiet wired link, most load"),
    (500, "2,000 cycles/s: default"),
    (1000, "1,000 cycles/s"),
    (2000, "500 cycles/s: lighter load, bigger packets"),
    (3000, "333 cycles/s"),
    (4000, "250 cycles/s: Wi-Fi, fewest packets"),
];

/// Ready-made pairs (`d`): buffer and send cycle in us (the same in EtaPanel.swift and windows/player.c). Any other pair is the
/// user's own, set with `b` and `c`. Smooth, as in ODE: the fewest packets and interrupts.
const DEFAULTS: [(&str, u32, u32, &str); 2] = [
    ("ETA", 20_000, 500, "live: what ETA is tested with"),
    ("Smooth", 300_000, 4_000, "fewest packets, 0.3 s behind"),
];

/// Frames in that time, to the nearest one: "882 samples", or nothing without a rate.
fn samples(us: u32, rate: Option<u32>) -> String {
    rate.map_or(String::new(), |r| format!("{} samples", (u64::from(us) * u64::from(r) + 500_000) / 1_000_000))
}

/// The next buffer up or down that is a whole number of send cycles, from the smallest the receiver can do to 500 ms.
fn buffer_step(us: u32, cycle_us: u32, min_us: u32, up: bool) -> u32 {
    let ok = |b: &u32| fits(*b, cycle_us) && offered(*b, cycle_us, min_us) && (*b < 10_000 || *b % 1000 == 0);
    if up { (us / 125 + 1..=4000).map(|n| n * 125).find(ok) } else { (1..us.div_ceil(125)).rev().map(|n| n * 125).find(ok) }.unwrap_or(us)
}
fn fits(us: u32, cycle_us: u32) -> bool {
    us % cycle_us.max(1) == 0
}
fn offered(us: u32, cycle_us: u32, min_us: u32) -> bool {
    us >= min_us && us >= 2 * cycle_us
}
/// How many sends one block of the picture stands for: as few as make 40 blocks or less, and a whole number of blocks when
/// the sends fit evenly.
fn block_sends(us: u32, cycle_us: u32) -> u32 {
    let even = fits(us, cycle_us);
    (1..=us / cycle_us.max(1)).find(|k| us.div_ceil(cycle_us * k) <= 40 && (!even || us / cycle_us % k == 0)).unwrap_or(1)
}

/// What is wrong with this pair, if anything: the warning in words, and whether it can't work at all.
fn fit_warning(us: u32, cycle_us: u32, min_us: u32) -> Option<(String, bool)> {
    if us < min_us {
        return Some((format!("This receiver can't: its smallest buffer is {} ms. Smaller ones need a receiver in fast mode.", ms(min_us)), true));
    }
    if us < 2 * cycle_us {
        return Some((format!("Too small: it must hold two sends, {} ms or more. Or pick a shorter send cycle.", ms(2 * cycle_us)), true));
    }
    if fits(us, cycle_us) { return None; }
    let (down, up) = (buffer_step(us, cycle_us, min_us, false), buffer_step(us, cycle_us, min_us, true));
    let near = match (down < us, up > us) { (true, true) => format!("{} or {} ms fits", ms(down), ms(up)), (true, false) => format!("{} ms fits", ms(down)), _ => format!("{} ms fits", ms(up)) };
    Some((format!("Uneven: {:.1} sends, so the last one is cut. It still plays; {near} evenly.", f64::from(us) / f64::from(cycle_us)), false))
}

/// How a buffer and a send cycle play: 0 clear, 1 rare gaps, 2 gaps, 3 broken (the same in ETA Player: EtaPanel.swift and
/// windows/buffer_fit.h). Before there is anything to count it is a forecast: gaps plus times run dry in 20 s, measured on one
/// Raspberry Pi 4 in fast mode with one USB DAC over a cable, the worst run. After 20 s of music the receiver's own count decides.
const MEASURED: [(u32, [u8; 6]); 9] = [
    (500, [3, 3, 3, 3, 3, 3]),
    (1_000, [2, 2, 2, 3, 3, 3]),
    (2_000, [1, 2, 3, 3, 3, 3]),
    (3_000, [1, 1, 0, 1, 3, 3]),
    (5_000, [2, 0, 0, 1, 3, 3]),
    (10_000, [1, 0, 0, 1, 1, 0]),
    (14_000, [0, 0, 1, 1, 1, 0]),
    (20_000, [0, 0, 0, 1, 1, 0]),
    (50_000, [0, 0, 0, 0, 0, 0]),
];
fn play_forecast(us: u32, cycle_us: u32) -> u8 {   // sizes between two measured ones play like the smaller
    let row = MEASURED.iter().rev().find(|r| r.0 <= us);
    let col = [125, 250, 500, 1000, 2000, 4000].iter().rposition(|c| *c <= cycle_us);
    match (row, col) { (Some(r), Some(c)) if us >= 2 * cycle_us => r.1[c], _ => 3 }
}

#[derive(Default)]
struct PlayTrack { key: (u32, u32), since: f64, base: Option<f64>, last: Option<u8>, cur: u8 }

impl PlayTrack {
    /// Every status: `count` is the stream's gaps and dry moments so far, `now` in s. The first 3 s, the start, don't count.
    fn update(&mut self, key: (u32, u32), playing: bool, count: f64, now: f64) {
        if key != self.key { *self = PlayTrack { key, since: now, ..Default::default() }; }
        if !playing || self.base.is_some_and(|b| count < b) {
            (self.base, self.cur, self.since) = (None, 0, now);
            return;
        }
        let Some(b) = self.base else {
            if now - self.since >= 3.0 { (self.base, self.since) = (Some(count), now); }
            return;
        };
        self.cur = match count - b { n if n < 1.0 => 0, n if n < 10.0 => 1, n if n < 100.0 => 2, _ => 3 };
        if now - self.since >= 20.0 { *self = PlayTrack { key, since: now, base: Some(count), last: Some(self.cur), cur: 0 }; }
    }
    /// What was counted holds only for the pair in use; another one gets its forecast.
    fn level(&self, us: u32, cycle_us: u32) -> u8 {
        if us < 2 * cycle_us { return 3; }
        if (us, cycle_us) == self.key { self.last.unwrap_or(play_forecast(us, cycle_us)).max(self.cur) } else { play_forecast(us, cycle_us) }
    }
}

/// The buffer as a row of sends, with its samples below, in the colour of how it plays.
fn buffer_view(us: u32, cycle_us: u32, min_us: u32, rate: Option<u32>, level: u8) -> Vec<Line<'static>> {
    const W: u32 = 64;   // with its label, inside an 80-column terminal
    let (cycle, grey) = (cycle_us.max(1), Style::default().fg(Color::DarkGray));
    let block = cycle * block_sends(us, cycle);
    let warn = fit_warning(us, cycle, min_us);
    let color = if matches!(warn, Some((_, true))) { Color::Red } else { [Color::Green, Color::Yellow, Color::Indexed(208), Color::Red][usize::from(level.min(3))] };
    let at = |c: u32| ((u64::from(c) * 2 + 1) * u64::from(us) / (2 * u64::from(W)) / u64::from(block)) as u32;
    let mut bar = vec![Span::raw("       ")];
    for c in 0..W {
        let gap = c + 1 < W && at(c) != at(c + 1);
        bar.push(Span::styled(if gap { " " } else { "█" }, Style::default().fg(color)));
    }
    let scale = |rate: u32| {
        let mut s = format!("{:<6} 0", format!("{}k", f64::from(rate) / 1000.0));
        for q in 1..=4u64 {
            let n = ((u64::from(us) * u64::from(rate) * q + 2_000_000) / 4_000_000).to_string();
            let end = 7 + (W as usize) * q as usize / 4;
            s += &format!("{n:>w$}", w = end - s.len());
        }
        Line::from(Span::styled(s, grey))
    };
    let n = block / cycle;
    let what = if n == 1 { "one send".to_string() } else { format!("{n} sends") };
    let holds = if rate.is_some() { samples(block, rate) } else { format!("{} ms", ms(block)) };
    let mut lines = vec![Line::from(Span::styled(format!("{} ms buffer, {} ms send cycle. Each block is {what}: {holds}.", ms(us), ms(cycle)), grey)), Line::from(bar)];
    lines.extend(rate.map(scale));
    lines.push(match warn {
        None => Line::from(Span::styled(format!("✓ Even: {} sends fit.", us / cycle), Style::default().fg(Color::Green))),
        Some((w, no)) => Line::from(Span::styled(format!("⚠ {w}"), Style::default().fg(if no { Color::Red } else { Color::Yellow }))),
    });
    lines
}

/// "1.5", "20"
fn ms(us: u32) -> String {
    (f64::from(us) / 1000.0).to_string()
}

/// The receiver's DAC picker: `outputs`, one row per playback device.
struct Outputs {
    items: Vec<Value>,
    sel: usize,
    ticked: Vec<String>, // the DACs to play, in order: the first leads (revision 1.10)
}

/// The DACs in use now, leader first: `in_use`/`current` rows, the `leader` row moved to the front.
fn in_use(items: &[Value]) -> Vec<String> {
    let flag = |i: &Value, k: &str| i.get(k).and_then(Value::as_bool) == Some(true);
    let mut v: Vec<&Value> = items.iter().filter(|i| flag(i, "in_use") || flag(i, "current")).collect();
    v.sort_by_key(|i| !flag(i, "leader"));
    v.iter().map(|i| sget(i, "id")).collect()
}

/// The pairing popup (both roles): `peers` refreshed about once a second.
struct Pairing {
    peers: Result<Value, String>,
    sel: String, // the marked device's id, as the list changes its order all the time; "": none yet
    confirm: Option<String>, // id of a `refused` device awaiting y/n
    unpair_one: Option<String>, // receiver: id of a paired sender awaiting y/n to unpair just it
    last: Instant,
}

const PAIR_NOTE: &str = "ids are device IDs (an address for older devices); with key-based pairing they become key fingerprints";

struct App {
    socket: String,
    status: Result<Value, String>,
    was_sender: bool,             // the role in the last reply: it holds while none comes, as when the service starts again
    track: PlayTrack,
    started: Instant,
    level: VecDeque<u64>, // buffered / level ms x 10
    picker: Option<Picker>,
    outputs: Option<Outputs>,
    buffer_pick: Option<u32>,   // receiver: the buffer level picker's selection, in us
    cycle_pick: Option<usize>,    // sender: the send cycle picker's selected row
    default_pick: Option<usize>,  // sender: the selected row of DEFAULTS
    want_cycle: Option<(u32, u32, Instant)>, // the cycle to set once the receiver holds this buffer: before, a long one is refused
    pairing: Option<Pairing>,
    group_pick: Option<group::Pick>,   // sender: the group picker (g)
    unpair_confirm: bool,
    msg: Option<(String, bool)>, // text, is_error
    browser: Option<files::Browser>,
    last_dir: Option<PathBuf>,    // where the browser was last
    queue: Vec<String>,           // the track names this eta-tui sent, for the playlist panel
}

impl App {
    /// The sender's cycle; a receiver knows its stream's, else the default.
    fn cycle_us(&self) -> u32 {
        self.status.as_ref().ok().and_then(|v| num(v, &["cycle_us"]).or_else(|| num(v, &["stream", "cycle_us"]))).filter(|c| *c >= 125.0).unwrap_or(500.0) as u32
    }

    /// The receiver's buffer level and the smallest it can do, in us.
    fn buffer_us(&self) -> (u32, u32) {
        let get = |k: &str, d: f64| (self.status.as_ref().ok().and_then(|v| num(v, &[k])).unwrap_or(d) * 1000.0).round() as u32;
        (get("buffer_ms", 50.0), get("buffer_min_ms", 10.0))
    }

    /// The rate sizes are counted at: what plays, or what the sender is set to while nothing does. None for a DSD file (its
    /// bits aren't samples of that kind) and when it isn't known.
    fn rate(&self) -> Option<u32> {
        let v = self.status.as_ref().ok()?;
        if num(v, &["player", "dsd_rate"]).unwrap_or(0.0) > 0.0 || txt(v, &["stream", "format"]).starts_with("DSD") { return None; }
        num(v, &["rate"]).or(num(v, &["stream", "rate"])).map(|r| r as u32).filter(|r| *r > 0)
    }

    /// The levels on offer, and the one picked.
    fn buffer_rows(&self, sel: u32) -> Vec<(u32, &'static str)> {
        let min = self.buffer_us().1;
        let mut rows: Vec<_> = BUFFERS.iter().map(|&(us, note)| (us, if us < min { "not with this receiver" } else { note })).collect();
        if !rows.iter().any(|r| r.0 == sel) {   // stepped to, or set elsewhere
            rows.push((sel, ""));
            rows.sort();
        }
        rows
    }

    fn sender(&self) -> bool {
        self.status.as_ref().map_or(self.was_sender, |v| v.get("role").and_then(Value::as_str) == Some("sender"))
    }

    fn poll(&mut self) {
        self.was_sender = self.sender();
        self.status = command(&self.socket, "status");
        if let Ok(v) = &self.status {
            let (c, key) = (if self.sender() { "rx" } else { "counters" }, (self.buffer_us().0, self.cycle_us()));
            let playing = txt(v, &["state"]) == "STREAMING" && (!self.sender() || v.pointer("/rx/output_running").and_then(Value::as_bool) == Some(true));
            let count = ["gaps", "underruns"].iter().filter_map(|k| num(v, &[c, k])).sum();
            self.track.update(key, playing, count, self.started.elapsed().as_secs_f64());
        }
        self.finish_default();
        let l = match &self.status {
            Ok(v) if self.sender() => num(v, &["level_ms"]).unwrap_or(0.0),
            Ok(v) => num(v, &["stream", "buffered_ms"]).unwrap_or(0.0),
            Err(_) => 0.0,
        };
        push(&mut self.level, (l * 10.0).max(0.0) as u64);
        if self.pairing.as_ref().is_some_and(|p| p.last.elapsed() >= Duration::from_secs(1)) {
            self.refresh_peers();
        }
    }

    /// The cycle setting; `cycle_us` is the stream's, which an older receiver may have refused.
    /// SPEC 11.5: does the sender move to another receiver by itself? None: a sender without the setting, or a receiver.
    fn auto_switch(&self) -> Option<bool> {
        self.status.as_ref().ok()?.get("auto_switch")?.as_bool()
    }

    fn cycle_setting(&self) -> u32 {
        self.status.as_ref().ok().and_then(|v| num(v, &["cycle_setting_us"])).unwrap_or(500.0) as u32
    }

    fn current_default(&self) -> Option<usize> {
        DEFAULTS.iter().position(|d| (d.1, d.2) == (self.buffer_us().0, self.cycle_setting()))
    }

    fn set_default(&mut self, i: usize) {
        let (name, buffer, cycle, _) = DEFAULTS[i];
        self.want_cycle = Some((buffer, cycle, Instant::now()));
        self.msg = Some((format!("{name}: {} ms buffer, {} ms sends (a playing stream restarts)", ms(buffer), ms(cycle)), false));
        if self.buffer_us().0 != buffer {
            if let Err(e) = command(&self.socket, &format!("rx buffer {}", ms(buffer))) {
                (self.want_cycle, self.msg) = (None, Some((format!("{name}: {e}"), true)));
            }
        }
        self.poll();
    }

    fn finish_default(&mut self) {
        let Some((buffer, cycle, since)) = self.want_cycle else { return };
        if self.buffer_us().0 == buffer {
            self.want_cycle = None;
            if self.cycle_setting() != cycle {
                if let Err(e) = command(&self.socket, &format!("cycle {cycle}")) { self.msg = Some((format!("cycle {cycle}: {e}"), true)); }
            }
        } else if since.elapsed() > Duration::from_secs(5) {
            self.want_cycle = None;
            self.msg = Some((format!("The receiver didn't take the {} ms buffer; nothing else was changed.", ms(buffer)), true));
        }
    }

    /// On quitting: a default just chosen gets its cycle too, or the new buffer would stay with the old one. 5 s at most.
    fn settle(&mut self) {
        if self.want_cycle.is_none() { return; }
        while self.want_cycle.is_some() {
            std::thread::sleep(POLL);
            self.poll();
        }
        if let Some((m, true)) = &self.msg { eprintln!("eta-tui: {m}"); }
    }

    /// eta play is running (the sender's status has a player object).
    fn playing(&self) -> bool {
        self.status.as_ref().ok().and_then(|v| v.get("player")).is_some_and(|p| !p.is_null())
    }

    /// The row that plays in the list this eta-tui sent. None: another program's list, as the count or the track's name says.
    fn queue_row(&self, p: &Value) -> Option<usize> {
        let row = (num(p, &["index"])? as usize).checked_sub(cfg!(target_os = "macos") as usize)?;   // etad counts from 1
        let track = sget(p, "track");   // etad cuts a long one, maybe within a letter: "?"
        let ours = num(p, &["count"])? as usize == self.queue.len() && self.queue.get(row)?.starts_with(track.trim_end_matches('?'));
        ours.then_some(row)
    }

    fn open_pairing(&mut self) {
        self.pairing = Some(Pairing { peers: Err("loading".into()), sel: String::new(), confirm: None, unpair_one: None, last: Instant::now() });
        self.refresh_peers();
    }

    fn refresh_peers(&mut self) {
        let peers = command(&self.socket, "peers");
        if let Some(p) = &mut self.pairing {
            if p.sel.is_empty() { p.sel = peers.as_ref().ok().and_then(|v| seen(v).first().map(|it| sget(it, "id"))).unwrap_or_default(); }
            p.peers = peers;
            p.last = Instant::now();
        }
    }

    /// What the other side is called, for prompts.
    fn other(&self) -> &'static str {
        if self.sender() { "receiver" } else { "sender" }
    }

    fn open_picker(&mut self) {
        match command(&self.socket, "interfaces") {
            Ok(v) => {
                let items = v.get("interfaces").and_then(Value::as_array).cloned().unwrap_or_default();
                let mode = v.get("mode").and_then(Value::as_str).unwrap_or("auto").to_string();
                let sel = if mode == "auto" { 0 } else { items.iter().position(|i| sget(i, "name") == mode).map_or(0, |p| p + 1) };
                self.picker = Some(Picker { mode, items, sel, confirm: None });
            }
            Err(e) => self.msg = Some((format!("interfaces: {e}"), true)),
        }
    }

    fn open_outputs(&mut self) {
        if self.sender() {   // the receiver's devices, from its CAPS (SPEC 1.5): switched with SET
            let items = self.status.as_ref().ok().and_then(|v| v.get("rx_outputs")).and_then(Value::as_array).cloned().unwrap_or_default();
            if items.is_empty() {
                self.msg = Some(("the receiver lists no devices (an older receiver, or not connected)".into(), true));
                return;
            }
            let sel = items.iter().position(|i| i.get("current").and_then(Value::as_bool) == Some(true)).unwrap_or(0);
            let ticked = in_use(&items);
            self.outputs = Some(Outputs { items, sel, ticked });
            return;
        }
        match command(&self.socket, "outputs") {
            Ok(v) => {
                let items = v.get("outputs").and_then(Value::as_array).cloned().unwrap_or_default();
                let sel = items.iter().position(|i| i.get("current").and_then(Value::as_bool) == Some(true)).unwrap_or(0);
                let ticked = in_use(&items);
                self.outputs = Some(Outputs { items, sel, ticked });
            }
            Err(e) => self.msg = Some((format!("outputs: {e}"), true)),
        }
    }

    /// The group picker (revision 1.9 senders): members, then receivers heard lately.
    fn open_group(&mut self) {
        match self.status.as_ref() {
            Ok(v) if group::supported(v) => {
                let peers = command(&self.socket, "peers").ok();
                self.group_pick = Some(group::Pick::open(v, peers.as_ref()));
            }
            _ => self.msg = Some(("this sender has no groups (older than revision 1.9)".into(), true)),
        }
    }

    fn run(&mut self, cmd: &str, done: &str) {
        self.msg = Some(match command(&self.socket, cmd) {
            Ok(_) => (done.to_string(), false),
            Err(e) => (format!("{cmd}: {e}"), true),
        });
        self.poll();
        if self.pairing.is_some() {
            self.refresh_peers();
        }
    }

    /// Start playing files (eta-tui play, or the browser); the playlist panel shows them.
    fn play(&mut self, files: Vec<PathBuf>, start: usize) {
        self.msg = Some(match files::play(&self.socket, &files, start) {
            Ok(m) => {
                self.queue = files.iter().map(|f| f.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default()).collect();
                (m, false)
            }
            Err(e) => (e, true),
        });
        self.poll();
    }

    fn seek(&mut self, by: f64) {
        let pos = self.status.as_ref().ok().and_then(|v| num(v, &["player", "position_s"])).unwrap_or(0.0);
        let to = (pos + by).max(0.0);
        self.run(&format!("play seek {to:.1}"), &format!("{}:{:02}", to as u64 / 60, to as u64 % 60));
    }

    fn pair_with(&mut self, id: &str) {
        self.run(&format!("pair {id}"), &format!("paired with {id}"));
    }

    /// Returns true to quit.
    fn key(&mut self, code: KeyCode) -> bool {
        let yes = matches!(code, KeyCode::Char('y') | KeyCode::Char('Y'));
        if self.unpair_confirm {
            self.unpair_confirm = false;
            if yes {
                let done = if self.sender() { "unpaired: the next receiver to answer HELLO pairs" } else { "unpaired: the next sender to say HELLO pairs" };
                self.run("unpair", done);
            }
            return false;
        }
        if let Some(b) = &mut self.browser {
            match code {
                KeyCode::Esc | KeyCode::Char('q') => { self.last_dir = Some(b.dir.clone()); self.browser = None; }
                KeyCode::Up | KeyCode::Char('k') => b.sel = b.sel.saturating_sub(1),
                KeyCode::Down | KeyCode::Char('j') => b.sel = (b.sel + 1).min(b.items.len().saturating_sub(1)),
                KeyCode::PageUp => b.sel = b.sel.saturating_sub(10),
                KeyCode::PageDown => b.sel = (b.sel + 10).min(b.items.len().saturating_sub(1)),
                KeyCode::Home => b.sel = 0,
                KeyCode::End => b.sel = b.items.len().saturating_sub(1),
                KeyCode::Backspace | KeyCode::Left | KeyCode::Char('h') => b.up(),
                KeyCode::Right | KeyCode::Char('l') => { if b.items.get(b.sel).is_some_and(|p| p.is_dir()) { b.enter(); } }
                KeyCode::Enter => {
                    if let Some((files, start)) = b.enter() {
                        self.last_dir = Some(b.dir.clone());
                        self.browser = None;
                        self.play(files, start);
                    }
                }
                KeyCode::Char('a') => {
                    let files = b.all();
                    self.last_dir = Some(b.dir.clone());
                    self.browser = None;
                    self.play(files, 0);
                }
                _ => {}
            }
            return false;
        }
        let (is_sender, auto) = (self.sender(), self.auto_switch());
        if let Some(p) = &mut self.pairing {
            if let Some(id) = p.confirm.take() {
                if yes {
                    self.pair_with(&id);
                }
                return false;
            }
            if let Some(id) = p.unpair_one.take() {
                if yes {
                    self.run(&format!("unpair {id}"), &format!("unpaired {id}"));
                }
                return false;
            }
            let items: Vec<Value> = p.peers.as_ref().ok().map(seen).unwrap_or_default();
            let at = items.iter().position(|it| sget(it, "id") == p.sel);   // None: it left the list, and nothing is marked
            match code {
                KeyCode::Esc | KeyCode::Char('q') => self.pairing = None,
                KeyCode::Up | KeyCode::Char('k') => if let Some(it) = items.get(at.map_or(0, |i| i.saturating_sub(1))) { p.sel = sget(it, "id"); },
                KeyCode::Down | KeyCode::Char('j') => if let Some(it) = items.get(at.map_or(0, |i| (i + 1).min(items.len() - 1))) { p.sel = sget(it, "id"); },
                KeyCode::Char('u') => self.unpair_confirm = true,
                KeyCode::Char('m') if auto.is_some() => {
                    let to = if auto == Some(true) { "off" } else { "on" };
                    self.run(&format!("autoswitch {to}"), &format!("moving to another receiver by itself: {to}"));
                }
                KeyCode::Enter => {
                    if let Some(it) = at.map(|i| &items[i]) {
                        let id = sget(it, "id");
                        if sget(it, "status") == "refused" {
                            p.confirm = Some(id);
                        } else if sget(it, "status") != "paired" {
                            self.pair_with(&id);
                        } else if !is_sender {
                            p.unpair_one = Some(id); // a receiver keeps several senders: unpair just this one
                        }
                    }
                }
                _ => {}
            }
            return false;
        }
        if let Some(g) = &mut self.group_pick {
            match code {
                KeyCode::Esc | KeyCode::Char('q') => self.group_pick = None,
                KeyCode::Up | KeyCode::Char('k') => g.sel = g.sel.saturating_sub(1),
                KeyCode::Down | KeyCode::Char('j') => g.sel = (g.sel + 1).min(g.rows.len().saturating_sub(1)),
                KeyCode::Char(' ') => g.toggle(),
                KeyCode::Enter => {
                    let cmd = g.command();
                    self.group_pick = None;
                    let done = if cmd == "group" { "one receiver, as before groups".to_string() } else { format!("{cmd} (the first leads)") };
                    self.run(&cmd, &done);
                }
                _ => {}
            }
            return false;
        }
        if let Some(sel) = self.default_pick {
            match code {
                KeyCode::Esc | KeyCode::Char('q') => self.default_pick = None,
                KeyCode::Up | KeyCode::Char('k') => self.default_pick = Some(sel.saturating_sub(1)),
                KeyCode::Down | KeyCode::Char('j') => self.default_pick = Some((sel + 1).min(DEFAULTS.len() - 1)),
                KeyCode::Enter => {
                    self.default_pick = None;
                    self.set_default(sel);
                }
                _ => {}
            }
            return false;
        }
        if let Some(sel) = self.cycle_pick {
            match code {
                KeyCode::Esc | KeyCode::Char('q') => self.cycle_pick = None,
                KeyCode::Up | KeyCode::Char('k') => self.cycle_pick = Some(sel.saturating_sub(1)),
                KeyCode::Down | KeyCode::Char('j') => self.cycle_pick = Some((sel + 1).min(CYCLES.len() - 1)),
                KeyCode::Enter => {
                    let us = CYCLES[sel].0;
                    (self.cycle_pick, self.want_cycle) = (None, None);
                    self.run(&format!("cycle {us}"), &format!("send cycle {us} us (a playing stream restarts)"));
                }
                _ => {}
            }
            return false;
        }
        if let Some(sel) = self.buffer_pick {
            match code {
                KeyCode::Esc | KeyCode::Char('q') => self.buffer_pick = None,
                KeyCode::Up | KeyCode::Char('k') => self.buffer_pick = Some(self.buffer_rows(sel).iter().rev().map(|b| b.0).find(|us| *us < sel).unwrap_or(sel)),
                KeyCode::Down | KeyCode::Char('j') => self.buffer_pick = Some(self.buffer_rows(sel).iter().map(|b| b.0).find(|us| *us > sel).unwrap_or(sel)),
                KeyCode::Left => self.buffer_pick = Some(buffer_step(sel, self.cycle_us(), self.buffer_us().1, false)),
                KeyCode::Right => self.buffer_pick = Some(buffer_step(sel, self.cycle_us(), self.buffer_us().1, true)),
                KeyCode::Enter if matches!(fit_warning(sel, self.cycle_us(), self.buffer_us().1), Some((_, true))) => {}   // the picture says why
                KeyCode::Enter => {
                    let ms = ms(sel);
                    (self.buffer_pick, self.want_cycle) = (None, None);
                    let cmd = if self.sender() { format!("rx buffer {ms}") } else { format!("buffer {ms}") };   // the Mac asks the receiver
                    self.run(&cmd, &format!("buffer {ms} ms (the stream restarts at the new level)"));
                }
                _ => {}
            }
            return false;
        }
        if let Some(o) = &mut self.outputs {
            match code {
                KeyCode::Esc | KeyCode::Char('q') => self.outputs = None,
                KeyCode::Up | KeyCode::Char('k') => o.sel = o.sel.saturating_sub(1),
                KeyCode::Down | KeyCode::Char('j') => o.sel = (o.sel + 1).min(o.items.len().saturating_sub(1)),
                KeyCode::Char(' ') => {   // tick or untick; the first ticked leads
                    if let Some(id) = o.items.get(o.sel).map(|it| sget(it, "id")) {
                        if let Some(k) = o.ticked.iter().position(|t| *t == id) {
                            o.ticked.remove(k);
                        } else if o.ticked.len() < 4 {
                            o.ticked.push(id);
                        }
                    }
                }
                KeyCode::Enter => {
                    let mut ids = o.ticked.clone();
                    if ids.is_empty() {   // nothing ticked: the selected row alone
                        ids.extend(o.items.get(o.sel).map(|it| sget(it, "id")));
                    }
                    if !ids.is_empty() {
                        self.outputs = None;
                        let ids = ids.join(" ");
                        let cmd = if self.sender() { format!("rx output {ids}") } else { format!("output {ids}") };   // the Mac asks the receiver
                        self.run(&cmd, &format!("output: {ids}"));
                    }
                }
                _ => {}
            }
            return false;
        }
        if let Some(p) = &mut self.picker {
            if let Some(name) = p.confirm.take() {
                if matches!(code, KeyCode::Char('y') | KeyCode::Char('Y')) {
                    self.picker = None;
                    self.run(&format!("interface {name}"), &format!("switched to {name} (experimental)"));
                }
                return false;
            }
            match code {
                KeyCode::Esc | KeyCode::Char('q') => self.picker = None,
                KeyCode::Up | KeyCode::Char('k') => p.sel = p.sel.saturating_sub(1),
                KeyCode::Down | KeyCode::Char('j') => p.sel = (p.sel + 1).min(p.items.len()),
                KeyCode::Enter => {
                    if p.sel == 0 {
                        self.picker = None;
                        self.run("interface auto", "automatic: wired first, then Wi-Fi");
                    } else {
                        let it = &p.items[p.sel - 1];
                        let name = sget(it, "name");
                        if sget(it, "kind") == "wifi" {
                            p.confirm = Some(name);
                        } else {
                            self.picker = None;
                            self.run(&format!("interface {name}"), &format!("switched to {name}"));
                        }
                    }
                }
                _ => {}
            }
            return false;
        }
        match code {
            KeyCode::Char('q') | KeyCode::Esc => return true,
            _ if self.status.is_err() => {}   // not connected, as the screen says
            KeyCode::Char('i') if self.sender() => self.open_picker(),
            // eta play's controls (bit-perfect player), when it is playing
            KeyCode::Char(' ') if self.sender() && self.playing() => self.run("play toggle", "pause/resume"),
            KeyCode::Char('>') | KeyCode::Char('.') if self.sender() && self.playing() => self.run("play next", "next track"),
            KeyCode::Char('<') | KeyCode::Char(',') if self.sender() && self.playing() => self.run("play prev", "previous track"),
            KeyCode::Char('x') if self.sender() && self.playing() => self.run("play stop", "stopped"),
            KeyCode::Left if self.sender() && self.playing() => self.seek(-10.0),
            KeyCode::Right if self.sender() && self.playing() => self.seek(10.0),
            KeyCode::Char('f') if self.sender() => {
                let dir = self.last_dir.clone().filter(|d| d.is_dir()).unwrap_or_else(files::Browser::start_dir);
                self.browser = Some(files::Browser::open(dir));
            }
            KeyCode::Char('c') if self.sender() => {
                let cur = self.cycle_setting();
                self.cycle_pick = Some(CYCLES.iter().position(|c| c.0 >= cur).unwrap_or(1));
            }
            KeyCode::Char('d') if self.sender() => self.default_pick = Some(self.current_default().unwrap_or(0)),
            KeyCode::Char('o') => self.open_outputs(),   // the receiver's DAC: here, or from the Mac over SET
            KeyCode::Char('b') => {
                self.buffer_pick = Some(self.buffer_us().0);
            }
            KeyCode::Char('p') => self.open_pairing(),
            KeyCode::Char('g') if self.sender() => self.open_group(),
            KeyCode::Char('s') if self.sender() => {   // the sender's mode: normal -> priority -> standby -> normal
                let next = match self.status.as_ref().ok().and_then(|v| v.get("sender_mode")).and_then(Value::as_str) {
                    Some("priority") => "standby",
                    Some("standby") => "normal",
                    _ => "priority",
                };
                let note = match next {
                    "priority" => "sender: priority (always ready, more CPU)",
                    "standby" => "sender: standby (nothing is sent)",
                    _ => "sender: normal (idles when silent)",
                };
                self.run(&format!("sender {next}"), note)
            }
            KeyCode::Char('u') => self.unpair_confirm = true,
            _ => {}
        }
        false
    }
}

/// The `seen` list of a `peers` reply.
/// The pairing popup's rows: devices heard lately, then paired senders not heard
/// lately (a receiver pairs up to `max_paired` senders), so each can be unpaired.
fn seen(v: &Value) -> Vec<Value> {
    let mut rows: Vec<Value> = v.get("seen").and_then(Value::as_array).cloned().unwrap_or_default();
    for p in v.get("paired_all").and_then(Value::as_array).into_iter().flatten() {
        let id = sget(p, "id");
        if !rows.iter().any(|r| sget(r, "id") == id) {
            let mut row = p.clone();
            row["status"] = "paired".into();
            row["detail"] = "not heard lately".into();
            rows.push(row);
        }
    }
    rows
}

fn push(q: &mut VecDeque<u64>, v: u64) {
    if q.len() == HISTORY {
        q.pop_front();
    }
    q.push_back(v);
}

fn get<'a>(v: &'a Value, path: &[&str]) -> Option<&'a Value> {
    path.iter().try_fold(v, |v, k| v.get(*k)).filter(|v| !v.is_null())
}

fn num(v: &Value, path: &[&str]) -> Option<f64> {
    get(v, path).and_then(Value::as_f64)
}

fn sget(v: &Value, k: &str) -> String {
    v.get(k).and_then(Value::as_str).unwrap_or("").to_string()
}

/// A field as display text: "—" when missing or null.
/// The sender's format line. A DSD file from eta play shows its own rate ("DSD256 @ 11289600 Hz, DoP"), not the
/// 24-bit PCM rate DoP travels at; anything else shows the device format and rate. Then the wire format.
fn format_line(v: &Value, wire: &str) -> String {
    let to_wire = if wire != "—" { format!(" → {wire}") } else { String::new() };
    let pl = get(v, &["player"]).filter(|p| !p.is_null());
    let dsd = pl.and_then(|p| num(p, &["dsd_rate"])).unwrap_or(0.0) as u64;
    if dsd > 0 {
        let name = if dsd % 2822400 == 0 { format!("DSD{}", dsd / 44100) } else { format!("DSD {:.3} MHz", dsd as f64 / 1e6) };
        let dop = pl.and_then(|p| get(p, &["dop"])).and_then(Value::as_bool) == Some(true);
        return format!("{name} @ {dsd} Hz, {}{to_wire}", if dop { "DoP" } else { "native" });
    }
    format!("{} @ {} Hz{to_wire}", txt(v, &["device_format"]), txt(v, &["rate"]))
}

fn txt(v: &Value, path: &[&str]) -> String {
    match get(v, path) {
        None => "—".into(),
        Some(Value::String(s)) if s.is_empty() => "—".into(),
        Some(Value::String(s)) => s.clone(),
        Some(Value::Bool(b)) => (if *b { "yes" } else { "no" }).into(),
        Some(Value::Number(n)) if n.is_f64() => format!("{:.1}", n.as_f64().unwrap_or(0.0)),
        Some(x) => x.to_string(),
    }
}

fn kv(k: &str, v: String) -> Line<'static> {
    Line::from(vec![Span::styled(format!("{k:<12}"), Style::default().fg(Color::DarkGray)), Span::raw(v)])
}

fn boxed(title: &str) -> Block<'static> {
    Block::default().borders(Borders::ALL).title(format!(" {title} "))
}

fn state_color(s: &str) -> Color {
    match s {
        "STREAMING" => Color::Green,
        "IDLE" | "READY" => Color::Cyan,
        "NO_DAC" | "UNPAIRED" | "DISCOVERING" | "PROBING" | "OPENING" | "CLOSING" => Color::Yellow,
        "FAULT" => Color::Red,
        _ => Color::Gray,
    }
}

/// One timing value against the 500 µs cycle: green within ±50, yellow ±200, red beyond.
fn timing_span(x: Option<f64>, w: usize, cycle_us: f64) -> Span<'static> {
    match x {
        Some(x) => {
            let d = x - cycle_us;
            let c = if d.abs() <= 50.0 { Color::Green } else if d.abs() <= 200.0 { Color::Yellow } else { Color::Red };
            Span::styled(format!("{:>w$}", format!("{x:.0} ({d:+.0})")), Style::default().fg(c))
        }
        None => Span::raw(format!("{:>w$}", "—")),
    }
}

/// The buffer gauge: green near the target level, on a 0 to 2x target scale.
fn level_gauge(f: &mut Frame, area: Rect, title: &str, ms: Option<f64>, target: f64) {
    let band = (target * 0.2).max(10.0);
    let color = match ms {
        Some(m) if (target - band..=target + band).contains(&m) => Color::Green,
        Some(m) if m > 10.0 => Color::Yellow,
        Some(_) => Color::Red,
        None => Color::DarkGray,
    };
    f.render_widget(
        Gauge::default()
            .block(boxed(title))
            .gauge_style(Style::default().fg(color))
            .ratio(ms.map(|m| (m / (2.0 * target)).clamp(0.0, 1.0)).unwrap_or(0.0))
            .label(ms.map(|m| format!("{m:.1} ms")).unwrap_or_else(|| "—".into())),
        area,
    );
}


fn header(f: &mut Frame, area: Rect, who: &str, state: &str, extra: String) {
    f.render_widget(
        Paragraph::new(Line::from(vec![
            Span::styled(format!(" {who} "), Style::default().add_modifier(Modifier::BOLD)),
            Span::styled(format!(" {state} "), Style::default().fg(Color::Black).bg(state_color(state))),
            Span::raw(extra),
        ])),
        area,
    );
}

fn footer(f: &mut Frame, area: Rect, app: &App, keys: &str) {
    let line = match &app.msg {
        Some((m, err)) => Line::from(vec![
            Span::styled(format!(" {keys}   "), Style::default().fg(Color::DarkGray)),
            Span::styled(m.clone(), Style::default().fg(if *err { Color::Red } else { Color::Green })),
        ]),
        None => Line::from(Span::styled(format!(" {keys}   {}", app.socket), Style::default().fg(Color::DarkGray))),
    };
    f.render_widget(Paragraph::new(line), area);
}

fn draw(f: &mut Frame, app: &App) {
    match &app.status {
        Err(e) => draw_disconnected(f, &app.socket, e),
        Ok(v) if app.sender() => draw_sender(f, app, v),
        Ok(v) => draw_receiver(f, app, v),
    }
    if let Some(p) = &app.picker {
        draw_picker(f, p);
    }
    if let Some(b) = &app.browser {
        draw_browser(f, b);
    }
    if let Some(o) = &app.outputs {
        draw_outputs(f, o);
    }
    if let Some(sel) = app.buffer_pick {
        draw_buffer_pick(f, app, sel);
    }
    if let Some(sel) = app.default_pick {
        draw_default_pick(f, app, sel);
    }
    if let Some(sel) = app.cycle_pick {
        draw_cycle_pick(f, app, sel);
    }
    if let Some(g) = &app.group_pick {
        group::draw_pick(f, g, app.msg.as_ref());
    }
    if let Some(p) = &app.pairing {
        draw_pairing(f, app, p);
    }
    if app.unpair_confirm {
        let o = app.other();
        let next = if app.sender() { "The next receiver to answer HELLO pairs." } else { "The next sender to say HELLO pairs." };
        let what = if app.sender() { format!("the paired {o}") } else { format!("every paired {o}") };
        popup(f, 64, 6, "Unpair", vec![Line::from(format!("Forget {what}? {next}")), Line::from(""), Line::from("y = unpair, any other key = cancel")]);
    }
}

/// Plain-language verdict for the receiver view.
fn receiver_verdict(v: &Value) -> (String, Color) {
    let state = txt(v, &["state"]);
    let problems = ["gaps", "underruns", "late"].iter().filter_map(|k| num(v, &["counters", k])).sum::<f64>();
    let running = get(v, &["stream", "output_running"]).and_then(Value::as_bool) == Some(true);
    match state.as_str() {
        "STREAMING" if running && problems == 0.0 => ("playing, no dropouts".into(), Color::Green),
        "STREAMING" if running => (format!("playing, {problems:.0} glitch(es) since this stream started"), Color::Yellow),
        "STREAMING" => ("starting: filling the buffer".into(), Color::Yellow),
        "IDLE" => ("ready, nothing playing".into(), Color::Green),
        "UNPAIRED" => ("no sender paired: press p, or start a sender".into(), Color::Yellow),
        "NO_DAC" => ("no DAC: plug one in, or press o".into(), Color::Red),
        _ => (state, Color::DarkGray),
    }
}

fn draw_receiver(f: &mut Frame, app: &App, v: &Value) {
    let [head, mid, gauge, spark, foot] = Layout::vertical([
        Constraint::Length(1),
        Constraint::Length(9),
        Constraint::Length(3),
        Constraint::Min(4),
        Constraint::Length(1),
    ])
    .areas(f.area());
    let spark = Rect { height: spark.height.min(8), ..spark };

    let up = num(v, &["uptime_s"]).unwrap_or(0.0) as u64;
    header(f, head, "eta-rx", &txt(v, &["state"]), format!("  {}  up {}:{:02}:{:02}", txt(v, &["name"]), up / 3600, up / 60 % 60, up % 60));

    let [left, right] = Layout::horizontal([Constraint::Percentage(55), Constraint::Percentage(45)]).areas(mid);
    let more = get(v, &["senders"]).and_then(Value::as_array).map_or(0, |a| a.len().saturating_sub(1));
    let sender = match get(v, &["peer"]) {
        Some(p) if !p.is_null() => {
            let name = txt(v, &["peer", "name"]);
            format!("{}{}", if name == "—" { txt(v, &["peer", "address"]) } else { name }, if more > 0 { format!("  (+{more} more paired)") } else { String::new() })
        }
        _ => "none paired".into(),
    };
    let bps = num(v, &["net", "bytes_per_s"]);
    let mut link = vec![
        kv("sender", sender),
        kv("path", format!("{} ({})", txt(v, &["interface"]), txt(v, &["binding"]))),
        kv("DAC", format!("{}{}", txt(v, &["dac", "name"]), if txt(v, &["dac", "output"]) == "simulated" { "  (simulated)" } else { "" })),
    ];
    if get(v, &["stream"]).is_some_and(|s| !s.is_null()) {
        link.push(kv("format", format!("{} @ {} Hz", txt(v, &["stream", "format"]), txt(v, &["stream", "rate"]))));
        link.push(kv("network", bps.map(|b| format!("{:.2} Mbit/s", b * 8.0 / 1e6)).unwrap_or_else(|| "—".into())));
    }
    f.render_widget(Paragraph::new(link).block(boxed("Link")), left);

    let (verdict, colour) = receiver_verdict(v);
    let mut health = vec![
        Line::from(Span::styled(verdict, Style::default().fg(colour).add_modifier(Modifier::BOLD))),
        Line::from(""),
        kv("glitches", format!("gaps {}  underruns {}  late {}", txt(v, &["counters", "gaps"]), txt(v, &["counters", "underruns"]), txt(v, &["counters", "late"]))),
    ];
    if num(v, &["arrival_us", "count"]).unwrap_or(0.0) > 0.0 {
        health.push(Line::from(vec![Span::styled(format!("{:<12}", "timing"), Style::default().fg(Color::DarkGray)), Span::raw("worst 1 in 1000: "), timing_span(num(v, &["arrival_us", "p999"]), 0, num(v, &["stream", "cycle_us"]).unwrap_or(CYCLE_US)), Span::raw(" µs")]));
    }
    if let Some(l) = group::receiver_line(v) {   // revision 1.9: in a group
        health.push(l);
    }
    if let (Some(p), Some(r)) = (num(v, &["stream", "played_pos"]), num(v, &["stream", "rate"])) {
        if r > 0.0 { let t = (p / r) as u64; health.push(kv("played", format!("{}:{:02}", t / 60, t % 60))); }
    }
    if let Some(vf) = get(v, &["verify"]).filter(|x| !x.is_null()) {   // --verify: the bit-perfect check
        let bad = ["mismatches", "missing"].iter().any(|k| vf.get(*k).and_then(Value::as_f64).unwrap_or(0.0) > 0.0);
        let synced = vf.get("synced").and_then(Value::as_bool) == Some(true);
        health.push(Line::from(vec![
            Span::styled(format!("{:<12}", "bit-perfect"), Style::default().fg(Color::DarkGray)),
            Span::styled(
                if bad { format!("NO: {} mismatched, {} missing", txt(v, &["verify", "mismatches"]), txt(v, &["verify", "missing"])) }
                else if synced { format!("yes, {} frames checked", txt(v, &["verify", "checked"])) } else { "waiting for the test signal".into() },
                Style::default().fg(if bad { Color::Red } else if synced { Color::Green } else { Color::Yellow }),
            ),
        ]));
    }
    f.render_widget(Paragraph::new(health).wrap(ratatui::widgets::Wrap { trim: true }).block(boxed("Health")), right);

    let target = num(v, &["buffer_ms"]).unwrap_or(50.0);
    level_gauge(f, gauge, &format!("Buffer (target {target} ms, b to change)"), num(v, &["stream", "buffered_ms"]), target);

    let b: Vec<u64> = app.level.iter().copied().collect();
    f.render_widget(Sparkline::default().block(boxed("buffer, last 30 s")).data(&b[..]).style(Style::default().fg(Color::Cyan)), spark);

    footer(f, foot, app, "q quit  o output  b buffer  p pairing  u unpair");
}


/// Plain-language verdict for the sender view: what's happening, and whether it's clean.
fn sender_verdict(v: &Value) -> (String, Color) {
    let state = txt(v, &["state"]);
    let problems = ["gaps", "underruns"].iter().filter_map(|k| num(v, &["rx", k])).sum::<f64>() + num(v, &["late_cycles"]).unwrap_or(0.0);
    let running = get(v, &["rx", "output_running"]).and_then(Value::as_bool) == Some(true);
    if txt(v, &["sender_mode"]) == "standby" {
        return ("standby: nothing is sent (s changes the sender mode)".into(), Color::DarkGray);
    }
    match state.as_str() {
        "STREAMING" if running && problems == 0.0 => ("playing, no dropouts".into(), Color::Green),
        "STREAMING" if running => (format!("playing, {problems:.0} glitch(es) since this stream started"), Color::Yellow),
        "STREAMING" => ("starting: the receiver is filling its buffer".into(), Color::Yellow),
        "READY" => ("connected, nothing playing".into(), Color::Green),
        "PROBING" | "OPENING" => ("opening a stream".into(), Color::Yellow),
        "CLOSING" => ("stopping".into(), Color::Yellow),
        "DISCOVERING" if get(v, &["paths"]).and_then(Value::as_array).is_some_and(|p| p.is_empty()) =>
            ("no network link: plug in a cable or join Wi-Fi".into(), Color::Red),
        "DISCOVERING" => ("looking for the receiver".into(), Color::Yellow),
        "FAULT" => ("lost the receiver; retrying".into(), Color::Red),
        _ => (state, Color::DarkGray),
    }
}

/// The line under the header, if any: the last problem, else a switch to another receiver (SPEC 11.5).
fn notice(v: &Value) -> Option<(String, Color, Color)> {
    let s = |k| get(v, &[k]).and_then(Value::as_str).filter(|s| !s.is_empty());
    s("last_error").map(|e| (e.into(), Color::White, Color::Red))
        .or_else(|| s("switched_from").map(|old| (format!("switched to {}: {old} is gone", txt(v, &["receiver"])), Color::Black, Color::Yellow)))
        .or_else(|| s("notice").map(|t| (t.into(), Color::Black, Color::Yellow)))
}

fn draw_sender(f: &mut Frame, app: &App, v: &Value) {
    let err = notice(v);
    let members = group::members(v);
    let [head, errl, mid, gauge, grp, spark, foot] = Layout::vertical([
        Constraint::Length(1),
        Constraint::Length(if err.is_some() { 1 } else { 0 }),
        Constraint::Length(8),
        Constraint::Length(3),
        Constraint::Length(if members.is_empty() { 0 } else { members.len() as u16 + 2 }),
        Constraint::Min(4),
        Constraint::Length(1),
    ])
    .areas(f.area());
    let spark = Rect { height: spark.height.min(8), ..spark };

    let mode = txt(v, &["interface_mode"]);
    header(f, head, if cfg!(target_os = "macos") { "etad" } else { "eta-send" }, &txt(v, &["state"]), format!("  on {} ({})", txt(v, &["interface"]), if mode == "auto" { "automatic".into() } else { mode }));
    if let Some((e, fg, bg)) = err {
        f.render_widget(
            Paragraph::new(Span::styled(format!(" ⚠ {e}"), Style::default().fg(fg).bg(bg).add_modifier(Modifier::BOLD))),
            errl,
        );
    }

    let [left, right] = Layout::horizontal([Constraint::Percentage(55), Constraint::Percentage(45)]).areas(mid);
    let paired = get(v, &["paired"]).and_then(Value::as_bool) == Some(true);
    let bp = get(v, &["bit_perfect"]).and_then(Value::as_bool) == Some(true);
    let source = if let Some(src) = get(v, &["source"]).and_then(Value::as_str) { src.to_string() } // eta-send.exe names its source
        else if get(v, &["playing"]).and_then(Value::as_bool) == Some(true) { "eta play".into() }
        else if get(v, &["io_running"]).and_then(Value::as_bool) == Some(true) { "apps".into() } else { "idle".into() };
    let wire = txt(v, &["wire_format"]);
    let mut link = vec![
        kv("receiver", if paired { format!("{}  ({})", txt(v, &["receiver"]), txt(v, &["dac"])) } else { "unpaired: press p".into() }),
        kv("path", format!("{}{}", txt(v, &["interface"]), if get(v, &["failover"]).and_then(Value::as_bool) == Some(true) { ", failover on" } else { "" })),
        kv("source", source),
        Line::from(vec![
            Span::styled(format!("{:<12}", "format"), Style::default().fg(Color::DarkGray)),
            Span::raw(format_line(v, &wire)),
            Span::styled(if bp { "  bit-perfect" } else { "" }, Style::default().fg(Color::Green)),
        ]),
    ];
    if let Some(pl) = get(v, &["player"]).filter(|p| !p.is_null()) {   // eta play, the bit-perfect player: what and where
        let t = |k: &str| num(pl, &[k]).unwrap_or(0.0) as u64;
        let paused = sget(pl, "state") == "paused";
        link[2] = Line::from(vec![
            Span::styled(format!("{:<12}", if paused { "paused" } else { "playing" }), Style::default().fg(Color::DarkGray)),
            Span::styled(format!("{}  ", sget(pl, "track")), Style::default().add_modifier(Modifier::BOLD)),
            Span::raw(format!("{}/{}   {}:{:02} / {}:{:02}", t("index") + !cfg!(target_os = "macos") as u64, t("count"), t("position_s") / 60, t("position_s") % 60,
                              t("duration_s") / 60, t("duration_s") % 60)),
        ]);
    }
    if get(v, &["driver"]).is_some() { // Windows: the ETA speaker driver's ring
        link.push(kv("driver", format!("level {} ms, silent {}, resyncs {}", txt(v, &["driver", "level_ms"]), txt(v, &["driver", "silent"]), txt(v, &["driver", "resyncs"]))));
    }
    f.render_widget(Paragraph::new(link).block(boxed("Link")), left);

    let (verdict, colour) = sender_verdict(v);
    let a: Vec<f64> = get(v, &["rx", "arrival_us"]).and_then(Value::as_array).map(|a| a.iter().filter_map(Value::as_f64).collect()).unwrap_or_default();
    let mut health = vec![
        Line::from(Span::styled(verdict, Style::default().fg(colour).add_modifier(Modifier::BOLD))),
        Line::from(""),
        kv("glitches", format!("gaps {}  underruns {}  late {}", txt(v, &["rx", "gaps"]), txt(v, &["rx", "underruns"]), txt(v, &["late_cycles"]))),
        kv("clock", match num(v, &["ppm"]) { Some(p) => format!("{p:+.1} ppm vs the DAC"), None => "—".into() }),
    ];
    if a.iter().any(|x| *x != 0.0) {
        health.push(Line::from(vec![Span::styled(format!("{:<12}", "timing"), Style::default().fg(Color::DarkGray)), Span::raw("worst 1 in 1000: "), timing_span(a.get(2).copied(), 0, num(v, &["cycle_us"]).unwrap_or(CYCLE_US)), Span::raw(" µs")]));
    }
    f.render_widget(Paragraph::new(health).wrap(ratatui::widgets::Wrap { trim: true }).block(boxed("Health")), right);

    let target = num(v, &["buffer_ms"]).unwrap_or(50.0);
    level_gauge(f, gauge, &format!("Buffer at receiver (target {target} ms{}, b to change)", if fits(app.buffer_us().0, app.cycle_us()) { "" } else { ", ⚠ uneven sends" }), num(v, &["level_ms"]), target);
    if !members.is_empty() {
        group::draw_box(f, grp, &members);
    }

    let pl = get(v, &["player"]).filter(|p| !p.is_null());
    if let Some((p, row)) = pl.and_then(|p| Some((p, app.queue_row(p)?))) {
        draw_playlist(f, spark, &app.queue, row, sget(p, "error"));
    } else {
        let b: Vec<u64> = app.level.iter().copied().collect();
        f.render_widget(Sparkline::default().block(boxed("buffer, last 30 s")).data(&b[..]).style(Style::default().fg(Color::Cyan)), spark);
    }

    let keys = match (pl.is_some(), group::supported(v)) {
        (true, _) => "q quit  space pause  < > tracks  ← → seek  x stop  f files  d defaults  b buffer  o DAC  c cycle  s sender",
        (false, true) => "q quit  f play files  d defaults  b buffer  o DAC  c cycle  i path  p pairing  g group  u unpair  s sender",
        (false, false) => "q quit  f play files  d defaults  b buffer  o DAC  c cycle  i path  p pairing  u unpair  s sender",
    };
    footer(f, foot, app, keys);
}

/// The queue, the playing track highlighted and kept in view.
fn draw_playlist(f: &mut Frame, area: Rect, names: &[String], cur: usize, err: String) {
    let rows = area.height.saturating_sub(2) as usize;
    let first = cur.saturating_sub(rows / 3).min(names.len().saturating_sub(rows));
    let mut lines: Vec<Line> = names.iter().enumerate().skip(first).take(rows).map(|(i, n)| {
        let style = if i == cur { Style::default().fg(Color::Black).bg(Color::Green) } else if i < cur { Style::default().fg(Color::DarkGray) } else { Style::default() };
        Line::from(Span::styled(format!("{} {:>3}  {n}", if i == cur { "▶" } else { " " }, i + 1), style))
    }).collect();
    if !err.is_empty() && lines.len() == rows && rows > 1 {
        lines.pop();
    }
    if !err.is_empty() {
        lines.push(Line::from(Span::styled(format!(" {err}"), Style::default().fg(Color::Yellow))));
    }
    f.render_widget(Paragraph::new(lines).block(boxed(&format!("Playlist ({} tracks)", names.len()))), area);
}

/// The file browser: folders and audio files; Enter plays from the file chosen.
fn draw_browser(f: &mut Frame, b: &files::Browser) {
    let a = f.area();
    let (w, h) = (a.width.saturating_sub(8).min(100), a.height.saturating_sub(4));
    let r = Rect { x: a.x + (a.width - w) / 2, y: a.y + (a.height - h) / 2, width: w, height: h };
    let rows = h.saturating_sub(4) as usize;
    let first = b.sel.saturating_sub(rows.saturating_sub(1)).min(b.items.len().saturating_sub(rows.max(1)));
    let mut lines: Vec<Line> = vec![Line::from(Span::styled(b.dir.display().to_string(), Style::default().fg(Color::DarkGray)))];
    if b.items.is_empty() {
        lines.push(Line::from("  (no folders or audio files here)"));
    }
    for (i, p) in b.items.iter().enumerate().skip(first).take(rows) {
        let name = p.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
        let (text, color) = if p.is_dir() { (format!("{name}/"), Color::Cyan) } else { (name, Color::Reset) };
        let style = if i == b.sel { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default().fg(color) };
        lines.push(Line::from(Span::styled(format!("{} {text}", if i == b.sel { "▶" } else { " " }), style)));
    }
    lines.push(Line::from(Span::styled("Enter play from here / open   a play all   ← up   Esc close", Style::default().fg(Color::DarkGray))));
    f.render_widget(Clear, r);
    f.render_widget(Paragraph::new(lines).block(boxed("Play files")), r);
}

/// A centred box over the frame.
fn popup(f: &mut Frame, w: u16, h: u16, title: &str, lines: Vec<Line<'static>>) {
    let a = f.area();
    let (w, h) = (w.min(a.width), h.min(a.height));
    let need: usize = lines.iter().map(|l| l.width().div_ceil(usize::from(w.saturating_sub(2)).max(1)).max(1)).sum();   // wrapped lines count
    let h = h.max(need as u16 + 2).min(a.height);
    let r = Rect { x: a.x + (a.width - w) / 2, y: a.y + (a.height - h) / 2, width: w, height: h };
    f.render_widget(Clear, r);
    f.render_widget(Paragraph::new(lines).wrap(ratatui::widgets::Wrap { trim: false }).block(boxed(title)), r);
}

fn draw_picker(f: &mut Frame, p: &Picker) {
    let mut lines = Vec::new();
    let row = |sel: bool, current: bool, text: String, note: String, note_color: Color| -> Line<'static> {
        let base = if sel { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default() };
        Line::from(vec![
            Span::styled(format!("{} {} ", if sel { "▶" } else { " " }, if current { "●" } else { "○" }), base),
            Span::styled(text, base),
            Span::styled(note, if sel { base } else { Style::default().fg(note_color) }),
        ])
    };
    lines.push(row(p.sel == 0, p.mode == "auto", format!("{:<34}", "Automatic (wired first, then Wi-Fi)"), String::new(), Color::DarkGray));
    for (i, it) in p.items.iter().enumerate() {
        let wifi = sget(it, "kind") == "wifi";
        let link = it.get("link").and_then(Value::as_bool) == Some(true);
        let current = p.mode != "auto" && sget(it, "name") == p.mode;
        let active = it.get("selected").and_then(Value::as_bool) == Some(true);
        let text = format!(
            "{:<6} {:<22} {:<8} mtu {:<5}",
            sget(it, "name"),
            sget(it, "label"),
            if wifi { "Wi-Fi" } else { "Ethernet" },
            it.get("mtu").and_then(Value::as_u64).map(|m| m.to_string()).unwrap_or_else(|| "—".into())
        );
        let mut note = String::new();
        if !link {
            note.push_str(" no link");
        }
        if active {
            note.push_str(" (in use)");
        }
        if wifi {
            note.push_str(" experimental");
        }
        lines.push(row(p.sel == i + 1, current, text, note, if wifi { Color::Yellow } else { Color::DarkGray }));
    }
    lines.push(Line::from(""));
    if p.confirm.is_some() {
        lines.push(Line::from(Span::styled(WIFI_WARNING, Style::default().fg(Color::Yellow))));
    } else {
        lines.push(Line::from(Span::styled("↑↓ move   Enter select   Esc close", Style::default().fg(Color::DarkGray))));
    }
    let h = lines.len() as u16 + if p.confirm.is_some() { 4 } else { 2 };
    popup(f, 84, h, "Output path", lines);
}

fn draw_default_pick(f: &mut Frame, app: &App, sel: usize) {
    let (cur, grey) = (app.current_default(), Style::default().fg(Color::DarkGray));
    let mut lines = Vec::new();
    for (i, (name, buffer, cycle, note)) in DEFAULTS.iter().enumerate() {
        let base = if i == sel { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default() };
        lines.push(Line::from(vec![
            Span::styled(format!("{} {} {name:<6}  {:>3} ms buffer, {:>3} ms sends  ", if i == sel { "▶" } else { "·" }, if cur == Some(i) { "●" } else { "○" }, ms(*buffer), ms(*cycle)), base),
            Span::styled(*note, if i == sel { base } else { grey }),
        ]));
    }
    let own = format!("  {} Your own: {} ms buffer, {} ms sends", if cur.is_none() { "●" } else { "○" }, ms(app.buffer_us().0), ms(app.cycle_setting()));
    lines.push(Line::from(Span::styled(if cur.is_none() { own } else { "  ○ Your own: set it with b and c".into() }, grey)));
    lines.push(Line::from(""));
    let (_, buffer, cycle, _) = DEFAULTS[sel];
    lines.extend(buffer_view(buffer, cycle, app.buffer_us().1, app.rate(), app.track.level(buffer, cycle)));
    lines.push(Line::from(""));
    lines.push(Line::from(Span::styled("↑↓ move   Enter set (a playing stream restarts)   Esc close", grey)));
    let h = lines.len() as u16 + 2;
    popup(f, 92, h, "Defaults", lines);
}

fn draw_cycle_pick(f: &mut Frame, app: &App, sel: usize) {
    let v = app.status.as_ref().ok();
    let cur = v.and_then(|v| num(v, &["cycle_setting_us"])).unwrap_or(500.0) as u32;
    let ppc = v.and_then(|v| num(v, &["packets_per_cycle"])).filter(|p| *p > 0.0);
    let mut lines = Vec::new();
    for (i, (us, note)) in CYCLES.iter().enumerate() {
        let base = if i == sel { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default() };
        lines.push(Line::from(vec![
            Span::styled(format!("{} {} {:>5} us  {:>12}  ", if i == sel { "▶" } else { "·" }, if *us == cur { "●" } else { "○" }, us, samples(*us, app.rate())), base),
            Span::styled(note.to_string(), if i == sel { base } else { Style::default().fg(Color::DarkGray) }),
        ]));
    }
    lines.push(Line::from(""));
    let (buf, min) = app.buffer_us();
    lines.extend(buffer_view(buf, CYCLES[sel].0, min, app.rate(), app.track.level(buf, CYCLES[sel].0)));
    lines.push(Line::from(""));
    lines.push(Line::from(Span::styled(
        match ppc { Some(p) => format!("Now: {p:.0} packet(s) per cycle. Older receivers take only 500 us; ETA falls back."), None => "Older receivers take only 500 us; ETA falls back to it.".into() },
        Style::default().fg(Color::DarkGray))));
    lines.push(Line::from(Span::styled("↑↓ move   Enter set (a playing stream restarts)   Esc close", Style::default().fg(Color::DarkGray))));
    let h = lines.len() as u16 + 2;
    popup(f, 92, h, "Send cycle", lines);
}

fn draw_buffer_pick(f: &mut Frame, app: &App, sel: u32) {
    let (cur, min) = app.buffer_us();
    let cycle = app.cycle_us();
    let rows = app.buffer_rows(sel);
    let at = rows.iter().position(|r| r.0 == sel).unwrap_or(0);
    let show = usize::from(f.area().height.saturating_sub(15)).clamp(3, rows.len().max(3));   // what the picture and the notes leave
    let first = at.saturating_sub(show / 2).min(rows.len().saturating_sub(show));
    let mut lines = Vec::new();
    for (us, note) in rows.into_iter().skip(first).take(show) {
        let on = us == sel;
        let base = if on { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default() };
        let even = fits(us, cycle);
        let sends = if even { format!("{} sends", us / cycle) } else { "⚠ uneven".into() };
        lines.push(Line::from(vec![
            Span::styled(format!("{} {} {:>4} ms  {:>14}  ", if on { "▶" } else { "·" }, if us == cur { "●" } else { "○" }, ms(us), samples(us, app.rate())), base),
            Span::styled(format!("{sends:>10}  "), if on || even { base } else { Style::default().fg(Color::Yellow) }),
            Span::styled(note.to_string(), if on { base } else { Style::default().fg(Color::DarkGray) }),
        ]));
    }
    lines.push(Line::from(""));
    lines.extend(buffer_view(sel, cycle, min, app.rate(), app.track.level(sel, cycle)));
    let grey = |t: String| Line::from(Span::styled(t, Style::default().fg(Color::DarkGray)));
    lines.push(Line::from(""));
    lines.push(grey(format!("Bigger rides out stalls; smaller is quicker. Down to {} ms here{}", ms(min), if min < 10_000 { "; under 10, use a cable." } else { "." })));
    lines.push(grey("↑↓ move   ←→ one send cycle less or more   Enter set (the stream restarts)   Esc close".into()));
    let h = lines.len() as u16 + 2;
    popup(f, 96, h, "Buffer level", lines);
}

fn draw_outputs(f: &mut Frame, o: &Outputs) {
    let mut lines = Vec::new();
    if o.items.is_empty() {
        lines.push(Line::from(Span::styled("no playback devices found", Style::default().fg(Color::Red))));
    }
    for (i, it) in o.items.iter().enumerate() {
        let sel = i == o.sel;
        let id = sget(it, "id");
        let tick = o.ticked.iter().position(|t| *t == id);
        let current = it.get("current").and_then(Value::as_bool) == Some(true) || it.get("in_use").and_then(Value::as_bool) == Some(true);
        let leader = it.get("leader").and_then(Value::as_bool) == Some(true);
        let base = if sel { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default() };
        let note = match (current, leader) { (true, true) => "  (in use, leads)", (true, false) => "  (in use)", _ => "" };
        lines.push(Line::from(vec![
            Span::styled(format!("{} {} ", if sel { "▶" } else { "·" }, match tick { Some(0) => "[L]".into(), Some(k) => format!("[{}]", k + 1), None => "[·]".into() }), base),   // not a space: wrapping trims those
            Span::styled(format!("{:<28} ", sget(it, "name")), base),
            Span::styled(id, if sel { base } else { Style::default().fg(Color::DarkGray) }),
            Span::styled(note, if sel { base } else { Style::default().fg(Color::Green) }),
        ]));
    }
    lines.push(Line::from(""));
    lines.push(Line::from(Span::styled("↑↓ move   Space tick (≤ 4, first leads)   Enter play on them (stops the stream)   Esc close",
                                       Style::default().fg(Color::DarkGray))));
    let h = lines.len() as u16 + 2;
    popup(f, 96, h, "Output (DACs)", lines);
}

fn draw_pairing(f: &mut Frame, app: &App, p: &Pairing) {
    let gray = Style::default().fg(Color::DarkGray);
    let mut lines = Vec::new();
    match &p.peers {
        Err(e) => lines.push(Line::from(Span::styled(format!("peers: {e}"), Style::default().fg(Color::Red)))),
        Ok(v) => {
            let paired = v.get("paired").filter(|x| !x.is_null());
            let all = v.get("paired_all").and_then(Value::as_array).map_or(0, |a| a.len());
            if all > 1 {
                lines.push(Line::from(vec![
                    Span::styled("paired with  ", gray),
                    Span::styled(format!("{all} senders"), Style::default().fg(Color::Green)),
                    Span::styled(format!(" (up to {}); the first to play has the DAC until it stops", txt(v, &["max_paired"])), gray),
                ]));
            } else {
            lines.push(match paired {
                Some(d) => {
                    let name = sget(d, "name");
                    Line::from(vec![
                        Span::styled("paired with  ", gray),
                        Span::styled(if name.is_empty() { "(unknown)".into() } else { name }, Style::default().fg(Color::Green)),
                        Span::styled(format!("  {}", sget(d, "id")), gray),
                    ])
                }
                None => Line::from(Span::styled("not paired", Style::default().fg(Color::Yellow))),
            });
            }
            lines.push(Line::from(""));
            let items = seen(v);
            if items.is_empty() {
                lines.push(Line::from(Span::styled(format!("(no {} heard in the last 60 s)", if app.sender() { "receivers" } else { "senders" }), gray)));
            }
            for it in &items {
                let sel = sget(it, "id") == p.sel;
                let base = if sel { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default() };
                let status = sget(it, "status");
                let color = match status.as_str() { "paired" => Color::Green, "available" => Color::Yellow, "refused" => Color::Red, _ => Color::Gray };
                let name = sget(it, "name");
                let ago = it.get("last_seen_s").and_then(Value::as_f64).map(|s| format!("{s:.0}s ago")).unwrap_or_default();
                lines.push(Line::from(vec![
                    Span::styled(format!("{} ", if sel { "▶" } else { "·" }), base),   // not a space: the popup trims leading whitespace
                    Span::styled(format!("{:<24.24} {:<22.22} {:<20.20} ", if name.is_empty() { "(unknown)".into() } else { name }, sget(it, "detail"), sget(it, "id")), base),
                    Span::styled(format!("{status:<13}"), if sel { base } else { Style::default().fg(color) }),
                    Span::styled(format!("{ago:>8}"), if sel { base } else { gray }),
                ]));
            }
        }
    }
    lines.push(Line::from(""));
    if let Some(on) = app.auto_switch() {
        lines.push(Line::from(format!("Move to another receiver by itself when yours is gone: {}   (m to change)", if on { "on" } else { "off" })));
    }
    if let Some(id) = &p.unpair_one {
        lines.push(Line::from(Span::styled(format!("Unpair {id}? The other paired senders stay. (y/n)"), Style::default().fg(Color::Yellow))));
    } else if p.confirm.is_some() {
        lines.push(Line::from(Span::styled(
            format!("That {} is paired with someone else: unpair it there too, or it will keep refusing. Pair anyway? (y/n)", app.other()),
            Style::default().fg(Color::Yellow),
        )));
    } else {
        if let Some((m, err)) = &app.msg {
            lines.push(Line::from(Span::styled(m.clone(), Style::default().fg(if *err { Color::Red } else { Color::Green }))));
        }
        lines.push(Line::from(Span::styled(
            if app.sender() { "↑↓ move   Enter pair   u unpair   Esc close" } else { "↑↓ move   Enter pair (or unpair a paired one)   u unpair all   Esc close" },
            gray,
        )));
    }
    lines.push(Line::from(Span::styled(PAIR_NOTE, gray)));
    let h = lines.len() as u16 + if p.confirm.is_some() || p.unpair_one.is_some() { 4 } else { 2 };
    popup(f, 96, h, "Pairing", lines);
}

fn draw_disconnected(f: &mut Frame, socket: &str, why: &str) {
    let area = f.area();
    let h = 7.min(area.height);
    let box_area = Rect { x: area.x, y: area.y + area.height.saturating_sub(h) / 2, width: area.width, height: h };
    let who = if socket.contains("etad") { "etad" } else if socket.contains("eta-send") { "eta-send" } else { "eta-rx" };
    f.render_widget(
        Paragraph::new(vec![
            Line::from(Span::styled(format!("not connected: {why}"), Style::default().fg(Color::Yellow))),
            Line::from(""),
            Line::from(format!("Is {who} running? Socket: {socket}")),
            Line::from("Retrying.   q quits"),
        ])
        .alignment(Alignment::Center)
        .block(boxed("eta-tui")),
        box_area,
    );
}

fn usage() -> ! {
    eprintln!(
        "usage: eta-tui [--socket <path>] [play <files or folders>... | group [<receiver>,... | --off]] [--once | --once-picker | --once-pairing | --once-outputs | --once-buffer | --once-cycle | --once-group] [--svg <file>] [--wait <s>]\n  --svg <file>    save the frame as an SVG picture instead of printing it\n  --wait <s>      poll this long first, so the history graph has data\n  --once          print one frame as text and exit (for scripts and tests)\n  --once-picker   the same, with the output-path picker open (sender only)\n  --once-pairing  the same, with the pairing popup open\n  --once-outputs  the same, with the receiver's output (DAC) picker open\n  --once-buffer   the same, with the receiver's buffer level picker open\n  --once-cycle    the same, with the sender's cycle picker open\n  --once-group    the same, with the sender's group picker open\n  play <files or folders>  start playing them on this sender (FLAC, WAV, AIFF, DSF, DFF; folders\n                  play in name order, up to 200 tracks), then watch; f in the view picks files\n  group           show the receivers this sender plays to in sync: role, sync error, slips\n  group <a>,<b>   play to these receivers in sync (a NAME, or 8+ hex digits of the DEVICE_ID);\n                  the first leads the clock; g in the view picks them. group --off: one receiver\n  default socket: {}", default_socket()
    );
    std::process::exit(2)
}

/// A terminal colour as SVG hex (a dark-theme palette).
fn hex(c: Color, fg: bool) -> String {
    match c {
        Color::Reset => (if fg { "#d4d4d4" } else { "#1e1e1e" }).into(),
        Color::Black => "#000000".into(),
        Color::Red | Color::LightRed => "#f14c4c".into(),
        Color::Green | Color::LightGreen => "#23d18b".into(),
        Color::Yellow | Color::LightYellow => "#e5c07b".into(),
        Color::Blue | Color::LightBlue => "#3b8eea".into(),
        Color::Magenta | Color::LightMagenta => "#d670d6".into(),
        Color::Cyan | Color::LightCyan => "#29b8db".into(),
        Color::Gray => "#cccccc".into(),
        Color::DarkGray => "#7a7a7a".into(),
        Color::White => "#f0f0f0".into(),
        Color::Rgb(r, g, b) => format!("#{r:02x}{g:02x}{b:02x}"),
        Color::Indexed(_) => "#aaaaaa".into(),
    }
}

/// The frame as an SVG picture (README screenshots: `--svg out.svg`).
fn frame_svg(buf: &ratatui::buffer::Buffer) -> String {
    let (cw, ch) = (9.0_f64, 19.0_f64);
    let (w, h) = (buf.area.width as f64 * cw + 24.0, buf.area.height as f64 * ch + 24.0);
    let mut o = format!("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{w}\" height=\"{h}\" viewBox=\"0 0 {w} {h}\">\n\
<rect width=\"100%\" height=\"100%\" rx=\"8\" fill=\"#1e1e1e\"/>\n\
<g font-family=\"Menlo, Consolas, 'DejaVu Sans Mono', monospace\" font-size=\"15\" xml:space=\"preserve\">\n");
    for y in 0..buf.area.height {
        let mut x = 0;
        while x < buf.area.width {
            let c0 = &buf[(x, y)];
            let (fg, bg, bold) = (c0.fg, c0.bg, c0.modifier.contains(Modifier::BOLD));
            let mut run = String::new();
            let start = x;
            while x < buf.area.width {
                let c = &buf[(x, y)];
                if c.fg != fg || c.bg != bg || c.modifier.contains(Modifier::BOLD) != bold { break; }
                run.push_str(c.symbol());
                x += 1;
            }
            let (px, py, n) = (12.0 + start as f64 * cw, 12.0 + y as f64 * ch, (x - start) as f64);
            if bg != Color::Reset {
                o += &format!("<rect x=\"{px}\" y=\"{py}\" width=\"{}\" height=\"{ch}\" fill=\"{}\"/>\n", n * cw, hex(bg, false));
            }
            if run.trim().is_empty() { continue; }
            let esc = run.replace('&', "&amp;").replace('<', "&lt;").replace('>', "&gt;");
            // one x per character: every glyph on the terminal grid, whatever the font's own width
            let xs: Vec<String> = (0..run.chars().count()).map(|i| format!("{:.1}", px + i as f64 * cw)).collect();
            o += &format!("<text x=\"{}\" y=\"{}\" fill=\"{}\"{}>{esc}</text>\n",
                xs.join(" "), py + ch * 0.75, hex(fg, true), if bold { " font-weight=\"bold\"" } else { "" });
            let _ = n;
        }
    }
    o + "</g>\n</svg>\n"
}

fn print_frame(app: &App, svg: Option<&str>) -> std::io::Result<()> {
    let mut t = Terminal::new(TestBackend::new(110, 24))?;
    t.draw(|f| draw(f, app))?;
    let buf = t.backend().buffer();
    if let Some(path) = svg {
        return std::fs::write(path, frame_svg(buf));
    }
    let mut out = std::io::stdout().lock();
    for y in 0..buf.area.height {
        let line: String = (0..buf.area.width).map(|x| buf[(x, y)].symbol()).collect();
        if writeln!(out, "{}", line.trim_end()).is_err() {
            break; // reader went away (e.g. `| head`): not an error
        }
    }
    Ok(())
}

fn main() -> std::io::Result<()> {
    let mut socket = default_socket();
    let (mut once, mut once_picker, mut once_pairing, mut once_outputs, mut once_buffer, mut once_cycle) = (false, false, false, false, false, false);
    let mut once_group = false;
    let (mut svg, mut wait): (Option<String>, f64) = (None, 0.0);
    let mut to_play: Option<Vec<PathBuf>> = None;
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        if let Some(list) = &mut to_play {   // after `play`: files and folders
            list.push(PathBuf::from(a));
            continue;
        }
        match a.as_str() {
            "play" => to_play = Some(Vec::new()),
            "group" => {   // a command, not a view: the rest are receivers
                let rest: Vec<String> = args.collect();
                std::process::exit(group::cli(&socket, &rest));
            }
            "--socket" => socket = args.next().unwrap_or_else(|| usage()),
            "--once" => once = true,
            "--once-picker" => once_picker = true,
            "--once-pairing" => once_pairing = true,
            "--once-outputs" => once_outputs = true,
            "--once-buffer" => once_buffer = true,
            "--once-cycle" => once_cycle = true,
            "--once-group" => once_group = true,
            "--svg" => { svg = Some(args.next().unwrap_or_else(|| usage())); once = true; }
            "--wait" => wait = args.next().and_then(|v| v.parse().ok()).unwrap_or_else(|| usage()),
            _ => usage(),
        }
    }
    let mut app = App {
        socket,
        status: Err("not polled yet".into()),
        was_sender: false,
        track: PlayTrack::default(),
        started: Instant::now(),
        level: VecDeque::new(),
        picker: None,
        outputs: None,
        buffer_pick: None,
        cycle_pick: None,
        default_pick: None,
        want_cycle: None,
        pairing: None,
        group_pick: None,
        unpair_confirm: false,
        msg: None,
        browser: None,
        last_dir: None,
        queue: Vec::new(),
    };
    app.poll();
    if let Some(list) = to_play {
        if list.is_empty() {
            usage();
        }
        app.play(files::gather(&list), 0);
        if let Some((m, true)) = &app.msg {   // nothing played: say why, as a command would
            eprintln!("eta-tui: {m}");
            std::process::exit(1);
        }
    }
    let until = Instant::now() + Duration::from_secs_f64(wait);   // --wait: fill the history graph first
    while Instant::now() < until {
        std::thread::sleep(POLL);
        app.poll();
    }

    if once || once_picker || once_pairing || once_outputs || once_buffer || once_cycle || once_group {
        if once_group {
            app.open_group();
        }
        if once_buffer {
            app.key(KeyCode::Char('b'));
        }
        if once_cycle {
            app.key(KeyCode::Char('c'));
        }
        if once_outputs {
            app.open_outputs();
        }
        if once_picker {
            app.open_picker();
        }
        if once_pairing {
            app.open_pairing();
        }
        if svg.is_some() {
            // a picture shows where a real install connects, not a test socket
            app.socket = if app.sender() { default_socket() } else { "/run/eta-rx/eta-rx.sock".into() };
        }
        return print_frame(&app, svg.as_deref());
    }

    let mut terminal = ratatui::init();
    let result = (|| -> std::io::Result<()> {
        let mut last = Instant::now();
        loop {
            terminal.draw(|f| draw(f, &app))?;
            // standby: poll once a second, not 5 times
            let standby = app.status.as_ref().ok().and_then(|v| v.get("sender_mode")).and_then(Value::as_str) == Some("standby");
            let every = if standby { Duration::from_secs(1) } else { POLL };
            if event::poll(every.saturating_sub(last.elapsed()))? {
                if let Event::Key(k) = event::read()? {
                    if k.kind == KeyEventKind::Press && app.key(k.code) {
                        return Ok(());
                    }
                }
            }
            if last.elapsed() >= every {
                app.poll();
                last = Instant::now();
            }
        }
    })();
    ratatui::restore();
    app.settle();
    result
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_switch_is_told_after_problems() {
        let at = |status: Value| notice(&status).map(|n| n.0);
        assert_eq!(at(serde_json::json!({ "receiver": "Lyte-OS", "last_error": null, "switched_from": null })), None);
        assert_eq!(at(serde_json::json!({ "receiver": "Lyte-OS", "switched_from": "Beta-OS" })).unwrap(), "switched to Lyte-OS: Beta-OS is gone");
        assert_eq!(at(serde_json::json!({ "receiver": "Lyte-OS", "last_error": "busy", "switched_from": "Beta-OS" })).unwrap(), "busy");
        assert_eq!(at(serde_json::json!({ "receiver": "Lyte-OS", "notice": "Using ETA's default settings: 20 ms, 0.5 ms" })).unwrap(), "Using ETA's default settings: 20 ms, 0.5 ms");
    }

    #[test]
    fn samples_follow_the_rate() {
        let mut app = blank();
        assert_eq!(app.rate(), None);
        let mut at = |status: Value| { app.status = Ok(status); samples(20_000, app.rate()) };
        assert_eq!(at(serde_json::json!({ "rate": 44100, "player": null })), "882 samples");
        assert_eq!(at(serde_json::json!({ "rate": 192000, "player": { "rate": 192000, "dsd_rate": 0 } })), "3840 samples");
        assert_eq!(at(serde_json::json!({ "rate": 176400, "player": { "dsd_rate": 2822400, "dop": true } })), "");
        assert_eq!(at(serde_json::json!({ "rate": 0 })), "");
        assert_eq!(at(serde_json::json!({ "role": "receiver", "stream": { "format": "S32_LE", "rate": 96000 } })), "1920 samples");
        assert_eq!(at(serde_json::json!({ "role": "receiver", "stream": { "format": "DSD_U32_BE", "rate": 88200 } })), "");
        assert_eq!(at(serde_json::json!({ "role": "receiver", "stream": null })), "");
        assert_eq!((samples(250, Some(44_100)), samples(500_000, Some(768_000))), ("11 samples".into(), "384000 samples".into()));
        assert!(BUFFERS.iter().all(|b| !b.1.contains("samples")), "a fixed count is wrong at other rates");
    }

    #[test]
    fn sizes_fit_the_cycles() {
        for us in [12_000, 24_000, 48_000, 96_000] {
            assert!(BUFFERS.iter().any(|b| b.0 == us) && CYCLES.iter().all(|c| fits(us, c.0)), "{us} us isn't a whole number of every cycle");
        }
        let step = |us, cycle, up| buffer_step(us, cycle, 10_000, up);
        assert_eq!((step(20_000, 3000, true), step(20_000, 3000, false), step(20_000, 250, true)), (21_000, 18_000, 21_000));
        assert_eq!((step(500_000, 250, true), step(10_000, 4000, false), step(10_000, 250, false)), (500_000, 10_000, 10_000));
        assert_eq!((buffer_step(10_000, 250, 1000, false), buffer_step(1000, 250, 1000, false), buffer_step(2000, 1000, 1000, false)), (9750, 1000, 2000));
        assert_eq!((block_sends(24_000, 2000), block_sends(96_000, 250), block_sends(20_000, 3000)), (1, 12, 1));
        assert!(fit_warning(24_000, 3000, 10_000).is_none());
        let (w, no) = fit_warning(20_000, 3000, 10_000).unwrap();
        assert!(!no && w.contains("6.7 sends") && w.contains("18 or 21 ms fits"), "{w}");
        assert!(fit_warning(1500, 1000, 1000).unwrap().1);
        assert!(fit_warning(350, 125, 10_000).unwrap().0.contains("smallest buffer is 10 ms"));
        assert!(fit_warning(350, 250, 350).unwrap().1 && !fit_warning(350, 125, 350).unwrap().1 && fit_warning(375, 125, 350).is_none());
        for us in [500, 1500, 20_000, 96_000, 500_000] {
            for ((c, _), rate) in CYCLES.iter().copied().flat_map(|c| [None, Some(44_100), Some(768_000)].map(|r| (c, r))) {
                let v = buffer_view(us, c, 500, rate, 1);
                assert_eq!(v.len(), if rate.is_some() { 4 } else { 3 });
                assert!(v.iter().all(|l| l.width() <= 94), "{us} at {c}");
                let want = if us >= 2 * c { Color::Yellow } else { Color::Red };
                assert!(v[1].spans.iter().skip(1).all(|s| s.style.fg == Some(want)), "one colour for every block: {us} at {c}");
            }
        }
        assert_eq!((ms(1500), ms(20_000)), ("1.5".into(), "20".into()));
        assert!(BUFFERS.windows(2).all(|w| w[0].0 < w[1].0));
    }

    fn blank() -> App {
        App {
            socket: String::new(), status: Err(String::new()), was_sender: false, track: PlayTrack::default(), started: Instant::now(), level: VecDeque::new(), picker: None, outputs: None, buffer_pick: None,
            cycle_pick: None, default_pick: None, want_cycle: None, pairing: None, group_pick: None, unpair_confirm: false, msg: None, browser: None, last_dir: None, queue: Vec::new(),
        }
    }

    /// The verdict and the keys stay on an 80 x 24 terminal, whatever size and cycle.
    #[test]
    fn pickers_fit_80_columns() {
        let mut app = blank();
        let mut t = ratatui::Terminal::new(ratatui::backend::TestBackend::new(80, 24)).unwrap();
        for (i, (cycle, _)) in CYCLES.iter().enumerate() {
            app.status = Ok(serde_json::json!({ "role": "sender", "cycle_us": cycle, "cycle_setting_us": cycle, "buffer_ms": 20, "buffer_min_ms": 1, "packets_per_cycle": 2, "rate": 768000 }));
            let mut check = |app: &App, buffer: Option<u32>| {
                t.draw(|f| if let Some(us) = buffer { draw_buffer_pick(f, app, us) } else { draw_cycle_pick(f, app, i) }).unwrap();
                let s: String = t.backend().buffer().content.iter().map(|c| c.symbol()).collect();
                assert!(s.contains("Esc close"), "keys, {cycle} us, {buffer:?}");
                assert!(s.contains('✓') || s.contains("Uneven:") || s.contains("Too small") || s.contains('⚠'), "verdict, {cycle} us, {buffer:?}");
            };
            check(&app, None);
            for (us, _) in BUFFERS { check(&app, Some(us)); }
            for i in 0..DEFAULTS.len() {
                t.draw(|f| draw_default_pick(f, &app, i)).unwrap();
                let s: String = t.backend().buffer().content.iter().map(|c| c.symbol()).collect();
                assert!(s.contains("Esc close") && s.contains(DEFAULTS[i].3), "defaults, {i}");
            }
        }
    }

    #[test]
    fn auto_switch_shows_when_the_sender_has_it() {
        let mut app = blank();
        app.pairing = Some(Pairing { peers: Ok(serde_json::json!({})), sel: String::new(), confirm: None, unpair_one: None, last: Instant::now() });
        let mut t = ratatui::Terminal::new(ratatui::backend::TestBackend::new(80, 24)).unwrap();
        for (status, line) in [
            (serde_json::json!({ "role": "sender", "auto_switch": true }), Some("is gone: on ")),
            (serde_json::json!({ "role": "sender", "auto_switch": false }), Some("is gone: off ")),
            (serde_json::json!({ "role": "sender" }), None),
        ] {
            app.status = Ok(status);
            t.draw(|f| draw_pairing(f, &app, app.pairing.as_ref().unwrap())).unwrap();
            let s: String = t.backend().buffer().content.iter().map(|c| c.symbol()).collect();
            assert_eq!((s.contains("by itself"), s.contains("m to change")), (line.is_some(), line.is_some()));
            assert!(s.contains(line.unwrap_or("Esc close")));
        }
    }

    /// A sender as strict as eta-send and etad: it refuses a cycle over half the buffer, and the receiver answers a buffer later.
    #[test]
    fn a_default_sets_both() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("eta-tui-test-{}.sock", std::process::id()));
        std::fs::remove_file(&path).ok();
        let l = UnixListener::bind(&path).unwrap();
        std::thread::spawn(move || {
            let (mut buffer, mut cycle, mut next) = (0.35, 125.0, None);
            for s in l.incoming() {
                let mut s = s.unwrap();
                let mut line = String::new();
                BufReader::new(s.try_clone().unwrap()).read_line(&mut line).unwrap();
                let line = line.trim();
                let mut ok = true;
                if let Some(b) = line.strip_prefix("rx buffer ") { next = Some((b.parse::<f64>().unwrap(), 3)); }
                else if let Some(c) = line.strip_prefix("cycle ") { let c: f64 = c.parse().unwrap(); ok = 2.0 * c <= buffer * 1000.0; if ok { cycle = c; } }
                else if let Some((b, n)) = next { if n == 0 { (buffer, next) = (b, None); } else { next = Some((b, n - 1)); } }
                writeln!(s, "{}", serde_json::json!({ "ok": ok, "error": "refused", "role": "sender", "buffer_ms": buffer, "buffer_min_ms": 0.35, "cycle_us": cycle, "cycle_setting_us": cycle })).unwrap();
            }
        });
        let mut app = blank();
        app.socket = path.to_string_lossy().into();
        app.poll();
        assert_eq!(app.current_default(), None);
        for (i, d) in DEFAULTS.iter().enumerate().chain(DEFAULTS.iter().enumerate()) {
            app.set_default(i);
            for _ in 0..6 { app.poll(); }
            assert_eq!((app.current_default(), app.want_cycle.is_none()), (Some(i), true), "{}", d.0);
            assert!(!app.msg.as_ref().unwrap().1, "{:?}", app.msg);
        }
        app.want_cycle = Some((50_000, 500, Instant::now() - Duration::from_secs(6)));   // the receiver never took it
        app.poll();
        assert!(app.want_cycle.is_none() && app.msg.as_ref().unwrap().1 && app.current_default() == Some(1));
        app.set_default(0);
        assert!(app.key(KeyCode::Char('q')) && app.want_cycle.is_some());   // quit at once
        app.settle();
        app.poll();
        assert_eq!(app.current_default(), Some(0));
        std::fs::remove_file(&path).ok();
    }

    /// The receiver lists whoever it heard last first, each second anew: the mark stays with the device, not with the row.
    #[test]
    fn the_mark_stays_with_its_device() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("eta-tui-test-mark-{}.sock", std::process::id()));
        std::fs::remove_file(&path).ok();
        let l = UnixListener::bind(&path).unwrap();
        let (list, said) = (std::sync::Arc::new(std::sync::Mutex::new("a b")), std::sync::Arc::new(std::sync::Mutex::new(String::new())));
        let (li, sa) = (list.clone(), said.clone());
        std::thread::spawn(move || {
            for s in l.incoming() {
                let mut s = s.unwrap();
                let mut line = String::new();
                BufReader::new(s.try_clone().unwrap()).read_line(&mut line).unwrap();
                if line.starts_with("pair ") { sa.lock().unwrap().push_str(&line); }
                let seen: Vec<Value> = li.lock().unwrap().split_whitespace().map(|id| serde_json::json!({ "id": id, "name": id, "status": "available" })).collect();
                writeln!(s, "{}", serde_json::json!({ "ok": true, "seen": seen })).unwrap();
            }
        });
        let mut app = blank();
        app.socket = path.to_string_lossy().into();
        let mut t = ratatui::Terminal::new(ratatui::backend::TestBackend::new(100, 24)).unwrap();
        let mut marked = |app: &App| {
            t.draw(|f| draw_pairing(f, app, app.pairing.as_ref().unwrap())).unwrap();
            let s: String = t.backend().buffer().content.iter().map(|c| c.symbol()).collect();
            s.split_once('▶').map(|(_, r)| r.trim()[..1].to_string())
        };
        app.open_pairing();
        assert_eq!(marked(&app).as_deref(), Some("a"));
        *list.lock().unwrap() = "b a";
        app.refresh_peers();
        assert_eq!(marked(&app).as_deref(), Some("a"));
        app.key(KeyCode::Enter);
        app.key(KeyCode::Up);
        app.key(KeyCode::Enter);
        assert_eq!(*said.lock().unwrap(), "pair a\npair b\n");
        *list.lock().unwrap() = "a c";   // b left: its mark goes with it, and doesn't move to a device nobody chose
        app.refresh_peers();
        assert_eq!(marked(&app), None);
        app.key(KeyCode::Enter);
        assert_eq!(*said.lock().unwrap(), "pair a\npair b\n");
        app.key(KeyCode::Down);
        app.key(KeyCode::Down);
        assert_eq!(marked(&app).as_deref(), Some("c"));
        std::fs::remove_file(&path).ok();
    }

    /// Nothing answers while a sender's service starts again. What was opened before still goes to a sender, and no key does
    /// anything until it is back.
    #[test]
    fn a_sender_that_starts_again_stays_one() {
        use std::os::unix::net::UnixListener;
        let path = std::env::temp_dir().join(format!("eta-tui-test-again-{}.sock", std::process::id()));
        std::fs::remove_file(&path).ok();
        let l = UnixListener::bind(&path).unwrap();
        let said = std::sync::Arc::new(std::sync::Mutex::new(String::new()));
        let sa = said.clone();
        std::thread::spawn(move || {
            for s in l.incoming() {
                let mut s = s.unwrap();
                let mut line = String::new();
                BufReader::new(s.try_clone().unwrap()).read_line(&mut line).unwrap();
                if line != "status\n" { sa.lock().unwrap().push_str(&line); }
                writeln!(s, "{}", serde_json::json!({ "ok": true, "role": "sender", "buffer_ms": 20, "rx_outputs": [{ "id": "hw:1", "current": true }] })).unwrap();
            }
        });
        let mut app = blank();
        app.socket = path.to_string_lossy().into();
        let away = |app: &mut App| {
            let there = std::mem::replace(&mut app.socket, "/nowhere/eta.sock".into());
            app.poll();
            app.poll();
            app.socket = there;   // back before the next poll
            assert!(app.status.is_err());
        };
        app.poll();
        for open in ['b', 'o'] {
            app.key(KeyCode::Char(open));
            away(&mut app);
            app.key(KeyCode::Enter);
        }
        assert_eq!(*said.lock().unwrap(), "rx buffer 20\nrx output hw:1\n");
        app.key(KeyCode::Char('u'));
        away(&mut app);
        let mut t = ratatui::Terminal::new(ratatui::backend::TestBackend::new(100, 24)).unwrap();
        t.draw(|f| draw(f, &app)).unwrap();
        let s: String = t.backend().buffer().content.iter().map(|c| c.symbol()).collect();
        assert!(s.contains("Forget the paired receiver? The next receiver"), "{s}");
        app.key(KeyCode::Char('n'));
        for k in "sgfcdipobu".chars() { app.key(KeyCode::Char(k)); }
        assert_eq!(*said.lock().unwrap(), "rx buffer 20\nrx output hw:1\n");
        assert!(app.browser.is_none() && app.cycle_pick.is_none() && app.buffer_pick.is_none() && !app.unpair_confirm);
        assert!(app.key(KeyCode::Char('q')));
        std::fs::remove_file(&path).ok();
    }

    /// Another program may play as many tracks as this eta-tui sent: its list isn't known, so none is shown.
    #[test]
    fn the_playlist_is_the_one_sent_from_here() {
        let mut app = blank();
        app.queue = vec!["01 one.flac".into(), "02 two.flac".into()];
        let mut t = ratatui::Terminal::new(ratatui::backend::TestBackend::new(100, 24)).unwrap();
        let mut shown = |i: usize, count: usize, track: &str| {
            let index = i + cfg!(target_os = "macos") as usize;
            app.status = Ok(serde_json::json!({ "role": "sender", "player": { "state": "playing", "track": track, "index": index, "count": count } }));
            t.draw(|f| draw(f, &app)).unwrap();
            let s: String = t.backend().buffer().content.iter().map(|c| c.symbol()).collect();
            assert_eq!(s.contains("Playlist (2 tracks)"), !s.contains("buffer, last 30 s"));
            assert!(s.contains(&format!("  {}/{count} ", i + 1)), "{s}");
            s.split_once('▶').map(|(_, r)| r.trim()[..14].to_string())
        };
        assert_eq!(shown(0, 2, "01 one.flac").as_deref(), Some("1  01 one.flac"));
        assert_eq!(shown(1, 2, "02 two.flac").as_deref(), Some("2  02 two.flac"));
        assert_eq!(shown(1, 2, "02 t?").as_deref(), Some("2  02 two.flac"));   // etad cuts a long name, maybe within a letter
        assert_eq!(shown(0, 2, "Blue in Green.flac"), None);
        assert_eq!(shown(1, 2, "01 one.flac"), None);
        assert_eq!(shown(0, 3, "01 one.flac"), None);
    }

    #[test]
    fn playback_colours() {
        assert_eq!([(20_000, 500), (2_000, 500), (2_000, 250), (500_000, 4000), (350, 125), (1_000, 1000), (12_000, 3000)].map(|(b, c)| play_forecast(b, c)), [0, 3, 2, 0, 3, 3, 1]);
        let (mut t, k) = (PlayTrack::default(), (2_000, 250));
        for s in 0..=10 { t.update(k, true, 7.0, f64::from(s)); }
        assert_eq!(t.level(2_000, 250), 2);   // the start isn't counted; not 20 s yet: the forecast
        for s in 11..=23 { t.update(k, true, 7.0, f64::from(s)); }
        assert_eq!((t.level(2_000, 250), t.level(2_000, 500)), (0, 3));   // 20 s clean: the receiver knows better, for this pair
        t.update(k, true, 8.0, 24.0);
        assert_eq!(t.level(2_000, 250), 1);   // a gap shows at once
        t.update(k, true, 300.0, 25.0);
        assert_eq!(t.level(2_000, 250), 3);
        t.update(k, false, 0.0, 26.0);
        assert_eq!(t.level(2_000, 250), 0);
        t.update((5_000, 125), true, 0.0, 27.0);
        assert_eq!((t.level(5_000, 125), t.level(1_000, 1000)), (2, 3));
    }
}
