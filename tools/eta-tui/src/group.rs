//! Multi-receiver groups (revision 1.9, docs/designs/multi_receiver.md): the sender plays to several
//! receivers in sync, the first one leading the clock. `eta-tui group`, key g, and the sync lines.
//! SPDX-License-Identifier: MIT
//!
//! Every field is optional: an older sender has no "group" in its status, an older receiver no "sync".

use ratatui::layout::Rect;
use ratatui::style::{Color, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::Paragraph;
use ratatui::Frame;
use serde_json::Value;

use super::{boxed, command, get, num, popup, sget, state_color, txt};

/// The members in a sender's `status`: empty for one receiver (`"group": null`) or an older sender.
pub fn members(status: &Value) -> Vec<Value> {
    status.get("group").and_then(Value::as_array).cloned().unwrap_or_default()
}

/// This sender takes `group` (revision 1.9): its status has the "group" key, even when null.
pub fn supported(status: &Value) -> bool {
    status.get("group").is_some()
}

/// What `group` takes for a receiver: its DEVICE_ID in hex (8 digits at least), else its name.
pub fn selector(id: &str, name: &str) -> String {
    if id.len() >= 8 && id.chars().all(|c| c.is_ascii_hexdigit()) || name.is_empty() { id.into() } else { name.into() }
}

/// A member's name as shown: its NAME, else what it was picked by.
fn label(m: &Value) -> String {
    let n = sget(m, "name");
    if n.is_empty() { sget(m, "select") } else { n }
}

/// The sync error against the leader, µs, with its colour: within the CI's 100 µs green, 1 ms yellow.
fn sync_error(m: &Value) -> (String, Color) {
    match num(m, &["sync_error_us"]) {
        Some(e) if sget(m, "role") == "leader" => (format!("{e:+.1} µs"), Color::DarkGray),
        Some(e) => (format!("{e:+.1} µs"), if e.abs() <= 100.0 { Color::Green } else if e.abs() <= 1000.0 { Color::Yellow } else { Color::Red }),
        None => ("—".into(), Color::DarkGray),
    }
}

fn role_color(r: &str) -> Color {
    match r {
        "leader" => Color::Green,
        "follower" => Color::Cyan,
        _ => Color::Yellow,
    }
}

/// One member as a line of text (`eta-tui group`).
pub fn member_text(m: &Value) -> String {
    let err = get(m, &["last_error"]).and_then(Value::as_str).map(|e| format!("  {e}")).unwrap_or_default();
    format!("{:<20} {:<9} {:<11} sync {:>11}  slips {}  gaps {}  underruns {}{err}",
            label(m), txt(m, &["role"]), txt(m, &["state"]), sync_error(m).0, txt(m, &["slips"]), txt(m, &["gaps"]), txt(m, &["underruns"]))
}

/// The sender view's Group box: a row per member.
pub fn draw_box(f: &mut Frame, area: Rect, members: &[Value]) {
    let gray = Style::default().fg(Color::DarkGray);
    let lines: Vec<Line> = members.iter().map(|m| {
        let (role, state) = (sget(m, "role"), sget(m, "state"));
        let (sync, sc) = sync_error(m);
        let mut row = vec![
            Span::raw(format!("{:<20.20} ", label(m))),
            Span::styled(format!("{role:<9}"), Style::default().fg(role_color(&role))),
            Span::styled(format!("{state:<12}"), Style::default().fg(state_color(&state))),
            Span::styled("sync ", gray),
            Span::styled(format!("{sync:>11}"), Style::default().fg(sc)),
            Span::styled("  slips ", gray),
            Span::raw(format!("{:<6}", txt(m, &["slips"]))),
            Span::styled("gaps ", gray),
            Span::raw(format!("{:<4}", txt(m, &["gaps"]))),
            Span::styled("underruns ", gray),
            Span::raw(txt(m, &["underruns"])),
        ];
        if let Some(e) = get(m, &["last_error"]).and_then(Value::as_str) {
            row.push(Span::styled(format!("  {e}"), Style::default().fg(Color::Red)));
        }
        Line::from(row)
    }).collect();
    f.render_widget(Paragraph::new(lines).block(boxed(&format!("Group, beta ({} receivers, the leader sets the clock; g to change)", members.len()))), area);
}

/// The receiver's sync line (its `status` "sync"), when it is in a group.
pub fn receiver_line(v: &Value) -> Option<Line<'static>> {
    let s = get(v, &["sync"])?;
    let role = sget(s, "role");
    let slips = txt(s, &["slips"]);
    let text = match (num(s, &["error_ns"]), num(s, &["lag_ns"])) {
        (Some(e), _) => format!("{role}, {:+.1} µs, {slips} slips", e / 1e3),
        (None, Some(l)) => format!("{role}, lag {:.3} ms, {slips} slips", l / 1e6),
        _ => format!("{role}, {slips} slips"),
    };
    let colour = match num(s, &["error_ns"]) {
        Some(e) if e.abs() > 1e6 => Color::Red,
        Some(e) if e.abs() > 1e5 => Color::Yellow,
        _ => Color::Green,
    };
    Some(Line::from(vec![Span::styled(format!("{:<12}", "sync"), Style::default().fg(Color::DarkGray)), Span::styled(text, Style::default().fg(colour))]))
}

/// A receiver to pick: what `group` takes for it, and how it shows.
pub struct Row {
    pub select: String,
    pub name: String,
    pub id: String,
}

/// The group picker (key g): members first, ticked in order, then receivers heard lately
/// (the `peers` "seen" rows, docs/status-socket.md; only their id and name are used here).
pub struct Pick {
    pub rows: Vec<Row>,
    pub order: Vec<usize>, // ticked rows, in the order ticked: the first leads
    pub sel: usize,
}

impl Pick {
    /// From the sender's `status` and `peers` replies.
    pub fn open(status: &Value, peers: Option<&Value>) -> Pick {
        let mut rows: Vec<Row> = members(status).iter().map(|m| Row { select: sget(m, "select"), name: label(m), id: sget(m, "id") }).collect();
        if rows.is_empty() {   // one receiver: the paired one, ticked, so ticking another makes a group it leads
            for p in peers.and_then(|p| p.get("group")).and_then(Value::as_array).into_iter().flatten() {
                let (id, name) = (sget(p, "id"), sget(p, "name"));
                rows.push(Row { select: selector(&id, &name), name, id });
            }
        }
        let order = (0..rows.len()).collect();
        for p in peers.and_then(|p| p.get("seen")).and_then(Value::as_array).into_iter().flatten() {
            let (id, name) = (sget(p, "id"), sget(p, "name"));
            if !rows.iter().any(|r| (!id.is_empty() && r.id == id) || (!name.is_empty() && r.name == name)) {
                rows.push(Row { select: selector(&id, &name), name, id });
            }
        }
        Pick { rows, order, sel: 0 }
    }

    pub fn toggle(&mut self) {
        match self.order.iter().position(|&i| i == self.sel) {
            Some(k) => { self.order.remove(k); }
            None if self.sel < self.rows.len() => self.order.push(self.sel),
            None => {}
        }
    }

    /// The `group` command for the ticked rows; none ticked: one receiver, as before groups.
    pub fn command(&self) -> String {
        let sel: Vec<&str> = self.order.iter().map(|&i| self.rows[i].select.as_str()).collect();
        if sel.is_empty() { "group".into() } else { format!("group {}", sel.join(",")) }
    }
}

pub fn draw_pick(f: &mut Frame, p: &Pick, msg: Option<&(String, bool)>) {
    let gray = Style::default().fg(Color::DarkGray);
    let mut lines = Vec::new();
    if p.rows.is_empty() {
        lines.push(Line::from(Span::styled("(no receivers heard in the last 60 s)", gray)));
    }
    for (i, r) in p.rows.iter().enumerate() {
        let sel = i == p.sel;
        let base = if sel { Style::default().fg(Color::Black).bg(Color::Cyan) } else { Style::default() };
        let tick = match p.order.iter().position(|&k| k == i) { Some(0) => "[1] leads".to_string(), Some(k) => format!("[{}]", k + 1), None => "[ ]".into() };
        lines.push(Line::from(vec![
            Span::styled(format!("{} {tick:<10}", if sel { "▶" } else { "·" }), base),   // not a space: the popup trims leading whitespace
            Span::styled(format!("{:<26.26} ", if r.name.is_empty() { "(unknown)" } else { &r.name }), base),
            Span::styled(r.id.clone(), if sel { base } else { gray }),
        ]));
    }
    lines.push(Line::from(""));
    if let Some((m, err)) = msg {
        lines.push(Line::from(Span::styled(m.clone(), Style::default().fg(if *err { Color::Red } else { Color::Green }))));
    }
    lines.push(Line::from(Span::styled("↑↓ move   space tick (the first ticked leads)   Enter set   Esc close", gray)));
    lines.push(Line::from(Span::styled("Nothing ticked: one receiver. Followers slip frames to stay in sync.", gray)));
    let h = lines.len() as u16 + 2;
    popup(f, 84, h, "Group (beta): play to these receivers in sync", lines);
}

/// `eta-tui group [<receiver>,...]`: show the group, or set it. Returns the exit code.
pub fn cli(socket: &str, args: &[String]) -> i32 {
    let list: Vec<String> = args.iter().flat_map(|a| a.split(',')).map(str::trim).filter(|s| !s.is_empty()).map(String::from).collect();
    if args.iter().any(|a| a == "--off") || !list.is_empty() {
        let cmd = if args.iter().any(|a| a == "--off") { "group".to_string() } else { format!("group {}", list.join(",")) };
        return match command(socket, &cmd) {
            Ok(_) if cmd == "group" => { println!("one receiver (the paired one), as before groups"); 0 }
            Ok(_) => { println!("group: {} (leads), then {}", list[0], if list.len() > 1 { list[1..].join(", ") } else { "no others".into() }); 0 }
            Err(e) => { eprintln!("eta-tui: {cmd}: {e}"); 1 }
        };
    }
    let status = match command(socket, "status") {
        Ok(v) => v,
        Err(e) => { eprintln!("eta-tui: {e}"); return 1; }
    };
    if !supported(&status) {
        eprintln!("eta-tui: this sender has no groups (older than revision 1.9, or a receiver's socket)");
        return 1;
    }
    let m = members(&status);
    if m.is_empty() {
        println!("one receiver: {}", txt(&status, &["receiver"]));
    }
    for x in &m {
        println!("{}", member_text(x));
    }
    if let Ok(p) = command(socket, "peers") {
        let pick = Pick::open(&status, Some(&p));   // the rows past the members: heard, not in the group
        let seen: Vec<String> = pick.rows[pick.order.len()..].iter().map(|r| format!("  {:<20} {}", if r.name.is_empty() { "(unknown)" } else { &r.name }, r.select)).collect();
        if !seen.is_empty() {
            println!("also heard (add with eta-tui group <first>,<second>,...):");
            for s in seen {
                println!("{s}");
            }
        }
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_groups_and_older_replies() {
        let st: Value = serde_json::from_str(r#"{"ok":true,"role":"sender","group":[
            {"select":"den-rx","id":"a1b2c3d4e5f60718","name":"den-rx","dac":"Modius","state":"STREAMING","role":"leader","lag_ms":51.2,"sync_error_us":0,"slips":0,"gaps":0,"underruns":0,"last_error":null},
            {"select":"0badc0de","id":null,"name":"","dac":"","state":"DISCOVERING","role":"waiting","lag_ms":null,"sync_error_us":null,"slips":3,"gaps":1,"underruns":0,"last_error":"busy"}]}"#).unwrap();
        let m = members(&st);
        assert_eq!(m.len(), 2);
        assert!(member_text(&m[0]).starts_with("den-rx               leader"));
        let t = member_text(&m[1]);
        assert!(t.starts_with("0badc0de") && t.contains("sync           —") && t.contains("slips 3") && t.ends_with("  busy"), "{t}");
        // one receiver, and an older sender
        assert!(members(&serde_json::json!({"group": null})).is_empty() && supported(&serde_json::json!({"group": null})));
        assert!(!supported(&serde_json::json!({"role": "sender"})));
        // receiver sync: a follower, a leader, an older receiver
        let f = receiver_line(&serde_json::json!({"sync": {"role": "follower", "lag_ns": 51200000, "slips": 4, "target_ns": 51200012, "error_ns": -12}})).unwrap();
        assert!(f.spans[1].content.contains("follower, -0.0 µs, 4 slips"));
        let l = receiver_line(&serde_json::json!({"sync": {"role": "leader", "lag_ns": 51200000, "slips": 0, "target_ns": null, "error_ns": null}})).unwrap();
        assert!(l.spans[1].content.contains("leader, lag 51.200 ms"));
        assert!(receiver_line(&serde_json::json!({"sync": null})).is_none() && receiver_line(&serde_json::json!({})).is_none());
    }

    #[test]
    fn picks_members_then_seen_and_builds_the_command() {
        let peers = serde_json::json!({"ok": true, "paired": {"id": "a1b2c3d4e5f60718", "name": "den-rx"},
            "group": [{"id": "a1b2c3d4e5f60718", "name": "den-rx"}],
            "seen": [{"id": "a1b2c3d4e5f60718", "mac": "", "name": "den-rx", "detail": "Modius", "status": "paired", "last_seen_s": 0.2},
                     {"id": "0badc0de00000001", "mac": "", "name": "kitchen", "detail": "", "status": "available", "last_seen_s": 1.0},
                     {"id": "02:00:00:00:00:3f", "mac": "02:00:00:00:00:3f", "name": "attic", "detail": "", "status": "available", "last_seen_s": 3.0}]});
        let mut p = Pick::open(&serde_json::json!({"group": null}), Some(&peers));
        assert_eq!(p.rows.len(), 3);
        assert_eq!(p.command(), "group a1b2c3d4e5f60718");
        p.sel = 2;
        p.toggle();
        assert_eq!(p.command(), "group a1b2c3d4e5f60718,attic");   // an address is no DEVICE_ID: by name
        p.sel = 0;
        p.toggle();
        assert_eq!(p.command(), "group attic");
        p.toggle();
        assert_eq!(p.command(), "group attic,a1b2c3d4e5f60718");
        p.order.clear();
        assert_eq!(p.command(), "group");
        // an older sender's peers: no group, seen rows with pairing fields
        assert!(Pick::open(&serde_json::json!({}), None).rows.is_empty());
    }
}
