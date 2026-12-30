/* Design item 18: the polling thread. SPDX-License-Identifier: MIT
 *
 * Between 500 µs boundaries: take packets from the packet ring, check them,
 * put audio in the receive ring at its position, queue control packets for
 * the helper. At each boundary: keep about 20 ms queued in the output and
 * publish a snapshot. Busy mode spins; sleep mode waits in ppoll (CI only). */
#include "rx.h"
#include <string.h>
#include <time.h>

static struct {
    rx_cfg cfg;            /* the settings in force */
    bool running;          /* output started */
    bool ran_dry;   /* stopped by an underrun, not started again yet */
    uint64_t trim_until;   /* a small buffer just restarted: drop its backlog */
    bool cant_follow;      /* rx_snap's */
    bool tight_dry;        /* a follower's smaller fill ran dry in this stream: not again */
    uint32_t fill;         /* frames to keep queued to the DAC driver: eta_alsa_fill_ms(buffer level) */
    uint32_t counters[6], missing_cycles;
    uint32_t drop_stranger, drop_closed, drop_header, drop_short;
    uint64_t packets, bytes, last_audio_ns, last_cycle_ts, last_write;
    uint32_t next_seq;
    bool have_seq, have_cycle_ts;
    verify_t verify;
    /* group sync (SPEC 10.3): the DAC position at the last output cycle, to place each arrival against */
    eta_sync sync;
    uint64_t d_ns;          /* when delay was read (CLOCK_MONOTONIC) */
    double d_played;        /* committed - delay then */
    int64_t rt_off;         /* CLOCK_REALTIME - CLOCK_MONOTONIC: software packet stamps are realtime */
    /* revision 1.10: follower DACs on this receiver, each held to the leader DAC (SPEC 10.1) */
    struct {
        bool running;
        eta_sync sync;
        uint32_t underruns, restarts, drops, repeats;
        bool priming;       /* started on silence, not yet aligned */
        uint64_t start_ns;
    } f[RX_MAX_DACS];
} p;

/* Local follower DACs: measured on wft-rx (Questyle M18i Max + Schiit Eitr 2 at 44.1 kHz) the
 * 0.5 s group filter passed +-12 us of timestamp noise and hunted (drops ~ repeats, 2.5/s) for
 * ~4 ppm of real drift. */
#define RX_DAC_TAU_NS  4000000000ull
#define RX_DAC_BAND_NS 20000
/* A USB DAC starts a varying 0-1 ms late (the Eitr 2: 0.2..1 ms from one start to the next), so a
 * follower starts on silence and, once its timestamps say where it plays, joins on the leader's frame. */
#define RX_DAC_PRIME_NS 100000000ull

static void stop_follower(int d);

#define US_FRAMES(us) ((uint32_t)((uint64_t)p.cfg.rate * (us) / 1000000))

static void apply_cfg(void)
{
    if (pthread_mutex_trylock(&rx.cfg_mu)) return;     /* helper is writing: next cycle */
    rx_cfg c = rx.cfg;
    pthread_mutex_unlock(&rx.cfg_mu);
    if (c.seq == p.cfg.seq) return;
    bool new_stream = c.open && (!p.cfg.open || c.gen != p.cfg.gen);
    if (new_stream) {   /* SPEC 12.2: drop buffered audio, start clean */
        ring_reset(&rx.ring, c.fmt, c.rate);
        for (int d = 0; d < rx.ndev; d++) rx.sink->reset(d);
        p.running = p.ran_dry = p.cant_follow = p.tight_dry = false;
        p.trim_until = 0;
        for (int d = 1; d < RX_MAX_DACS; d++) {
            p.f[d].running = false;
            p.f[d].underruns = p.f[d].restarts = p.f[d].drops = p.f[d].repeats = 0;
            eta_sync_reset(&p.f[d].sync, c.rate);
            p.f[d].sync.tau_ns = RX_DAC_TAU_NS;   /* two USB DACs' timestamps jitter more than a frame: hold steadier */
            p.f[d].sync.band_ns = RX_DAC_BAND_NS;
        }
        memset(p.counters, 0, sizeof p.counters);
        p.missing_cycles = 0;
        p.have_seq = p.have_cycle_ts = false;
        p.last_audio_ns = rx_mono();
        eta_histo_reset(&rx.arrival);
        eta_histo_reset(&rx.write);
        verify_reset(&p.verify);
        eta_sync_reset(&p.sync, c.rate);
        if (c.ahead) ahead_open(&rx.ring, c.fmt, c.rate, c.ahead, rx.verify ? &p.verify : NULL, rx_mono());
    }
    if (rx.ring.song && !c.accepting) ahead_end(p.running);
    if (!c.open && p.running) { rx.sink->stop(0); p.running = false; }
    if (!c.open) for (int d = 1; d < RX_MAX_DACS; d++) stop_follower(d);
    p.cfg = c;
}

static void stop_follower(int d)
{
    if (!p.f[d].running) return;
    rx.sink->stop(d);
    rx.sink->reset(d);
    ring_release(&rx.ring, d);
    p.f[d].running = false;
}

/* Revision 1.10 (SPEC 10.1): the follower DACs. lead = the leader DAC's play position (fractional)
 * at CLOCK_MONOTONIC lead_ns. Each follower plays, at every instant, the frame the leader plays
 * plus its latency difference: held by the same filter and slips as a group follower (SPEC 10.3),
 * restarted alone past 2 ms or after its own underrun. */
static void followers(double lead, uint64_t lead_ns)
{
    bool on = p.running && p.cfg.accepting;
    for (int d = 1; d < rx.ndev; d++) {
        __typeof__(p.f[0]) *x = &p.f[d];
        if (!on || !(p.cfg.dacs >> d & 1)) {   /* draining after CLOSE: play out what is queued */
            if (x->running && (on || rx.sink->delay(d, NULL) <= 0)) stop_follower(d);
            continue;
        }
        double off = (double)(atomic_load_explicit(&rx.lat_ns[d], memory_order_relaxed) -
                              atomic_load_explicit(&rx.lat_ns[0], memory_order_relaxed)) * 1e-9 * p.cfg.rate;
        if (!x->running) {   /* start on silence, holding the ring where the leader reads */
            if (rx.dac_quiet_start) {
                ring_seek(&rx.ring, d, rx.ring.base);
                rx.ring.mute[d] = UINT32_MAX;
            } else {   /* dac_quiet_start = off: play at once from where the leader plays now; slips make up the start delay */
                double at = lead + (double)(rx_mono() - lead_ns) * 1e-9 * p.cfg.rate + off;
                ring_seek(&rx.ring, d, at > 0 ? (uint64_t)(at + 0.5) : 0);
            }
            rx.sink->fill(d, &rx.ring, p.fill);
            rx.sink->start(d);
            x->running = true;
            x->priming = rx.dac_quiet_start;
            x->start_ns = rx_mono();
            x->sync.have = false;
            continue;
        }
        uint64_t t;
        int64_t q = rx.sink->delay(d, &t);
        if (q < 0) {   /* its own underrun: only this DAC restarts */
            x->underruns++;
            stop_follower(d);
            continue;
        }
        if (x->priming) {
            if (rx_mono() - x->start_ns >= RX_DAC_PRIME_NS) {
                /* the next frame written plays after the q queued (silent) ones: make it the frame
                 * the leader plays then, plus the latency difference */
                double at = lead + ((double)t - (double)lead_ns) * 1e-9 * p.cfg.rate + off + (double)q;
                ring_seek(&rx.ring, d, at > 0 ? (uint64_t)(at + 0.5) : 0);
                rx.ring.mute[d] = 0;
                x->priming = false;
            } else {
                ring_seek(&rx.ring, d, rx.ring.base);   /* keep holding the ring only from here */
            }
            if ((int64_t)p.fill > q) rx.sink->fill(d, &rx.ring, (uint32_t)((int64_t)p.fill - q));
            continue;
        }
        /* how late it plays (frames): the leader's position at t, plus the latency difference, less its own */
        double late = lead + ((double)t - (double)lead_ns) * 1e-9 * p.cfg.rate + off - ((double)rx.ring.cur[d] - (double)q);
        eta_sync_sample(&x->sync, rx.ring.base, (double)rx.ring.base - late, t);
        x->sync.step = ring_dop(&rx.ring) ? 2 : 1;
        int r = eta_sync_slip(&x->sync, 0, 0);
        if (r == ETA_SLIP_DROP) { ring_take_dac(&rx.ring, d, NULL, x->sync.step); x->drops++; }
        else if (r == ETA_SLIP_REPEAT) { ring_seek(&rx.ring, d, rx.ring.cur[d] - x->sync.step); x->repeats++; }
        else if (r == ETA_SLIP_REALIGN) {   /* restart: it starts on silence and joins aligned */
            x->restarts++;
            stop_follower(d);
            continue;
        }
        if ((int64_t)p.fill > q) rx.sink->fill(d, &rx.ring, (uint32_t)((int64_t)p.fill - q));
    }
}

static void on_audio(const net_pkt *k, uint64_t now)
{
    eta_audio_hdr h;
    if (!p.cfg.open || !p.cfg.accepting) { p.drop_closed++; return; }
    if (eta_audio_hdr_read(k->data, k->len, &h)) { p.drop_header++; return; }
    if (h.generation != p.cfg.gen) { p.counters[C_WRONGGEN]++; return; }
    if (eta_validate(k->data, k->len, rx.ring.bpf) < 0) { p.drop_short++; return; }   /* claims more bytes than arrived */
    p.packets++;
    p.bytes += k->len;
    p.last_audio_ns = now;
    if (p.have_seq && h.seq != p.next_seq) p.missing_cycles++;
    p.next_seq = h.seq + 1;
    p.have_seq = true;
    if (!k->hw) p.counters[C_SWTS]++;
    if (h.flags & ETA_F_CYCLE_START) {   /* arrival spacing: first packet of each cycle */
        if (p.have_cycle_ts) eta_histo_add(&rx.arrival, (uint32_t)((k->ts_ns - p.last_cycle_ts) / 1000));
        p.last_cycle_ts = k->ts_ns;
        p.have_cycle_ts = true;
        if (p.running && p.cfg.accepting) {   /* lag: how far behind this arrival the DAC plays */
            uint64_t t = k->hw ? rx_mono() : k->ts_ns - (uint64_t)p.rt_off;   /* hardware stamps are the NIC's clock */
            if (t > now + 1000 * 1000000ull || t + 1000 * 1000000ull < now) t = rx_mono();   /* not a realtime stamp */
            double played = p.d_played + ((double)t - (double)p.d_ns) * 1e-9 * p.cfg.rate;
            eta_sync_sample(&p.sync, h.pos, played, t);
        }
    }
    const uint8_t *s = k->data + ETA_AUDIO_HDR;
    if (rx.ring.song) {
        int r = ahead_put(h.pos, s, h.frames, now);
        if (r) p.counters[r == RING_LATE ? C_LATE : C_FAR]++;
        return;
    }
    if (rx.verify) verify_packet(&p.verify, p.cfg.fmt, h.pos, s, h.frames);
    int r = ring_put(&rx.ring, h.pos, s, h.frames);
    if (r == RING_LATE) p.counters[C_LATE]++;
    if (r == RING_FAR) p.counters[C_FAR]++;
}

static void on_packet(const net_pkt *k, uint64_t now)
{
    if (k->len < 4 || k->data[0] != ETA_MAGIC0 || k->data[1] != ETA_MAGIC1) return;
    if (p.cfg.paired && !rx_addr_same(&k->src, &p.cfg.peer)) {
        if (k->data[3] == ETA_T_AUDIO) { p.drop_stranger++; return; }   /* audio from strangers: dropped before parsing */
    } else if (k->data[3] == ETA_T_AUDIO) {
        on_audio(k, now);
        return;
    }
    /* Control: the helper decides (including NOT_PAIRED replies). */
    uint32_t head = atomic_load_explicit(&rx.q.head, memory_order_relaxed);
    if (head - atomic_load_explicit(&rx.q.tail, memory_order_acquire) >= RX_CTRLQ || k->len > ETA_MAX_PACKET) {
        rx.q_dropped++;
        return;
    }
    __typeof__(rx.q.slot[0]) *sl = &rx.q.slot[head % RX_CTRLQ];
    sl->len = (uint16_t)k->len;
    sl->src = k->src;
    memcpy(sl->data, k->data, k->len);
    atomic_store_explicit(&rx.q.head, head + 1, memory_order_release);
}

/* Output, once per cycle. Start rule: the buffer level (buffer_ms) received ahead
 * of committed_pos (SPEC 8.1: at least 30, SHOULD 50), then queue 20 ms and
 * start, so the clock loop starts on target. Afterwards keep the fill topped up; any
 * position not received by then plays as silence. */
static void note_delay(uint64_t now, int64_t d)
{
    p.d_ns = now;
    p.d_played = (double)rx.ring.base - (double)d;
}

/* A level under 10 ms holds two sends at least: a sender with a longer cycle would run it dry at every one. */
static uint32_t level_us(void)
{
    uint32_t b = atomic_load_explicit(&rx.buffer_us, memory_order_relaxed), c = 2 * atomic_load_explicit(&rx.cycle_us, memory_order_relaxed);
    return b > c ? b : c;
}

static uint32_t fill_frames(uint32_t level)
{
    return rx.sink->fill_ms ? US_FRAMES(rx.sink->fill_ms(level / 1000) * 1000) : US_FRAMES(eta_alsa_fill_us(level));
}

/* What a follower keeps queued to the DAC to play `need` frames after they arrive: the usual fill, when at least one send fits beside it.
 * Else, for small buffers (1 ms periods), half of need but at least 3 ms, as eta_alsa_fill_ms has it. 0: neither fits, it can't follow. */
static uint32_t follow_fill(int64_t need)
{
    uint32_t level = level_us(), fill = fill_frames(level), send = US_FRAMES(atomic_load_explicit(&rx.cycle_us, memory_order_relaxed));
    if (need >= (int64_t)fill + send) return fill;
    if (p.tight_dry || level >= ETA_LOW_LATENCY_MS * 1000 || need < (int64_t)US_FRAMES(6000)) return 0;
    fill = fill_frames((uint32_t)(need * 1000000 / p.cfg.rate));
    return need >= (int64_t)fill + send ? fill : 0;
}

/* A song sent ahead (SPEC 10.4). Once started the DAC never stops until the end: it gets silence while there is nothing to play. */
static int64_t song_cycle(uint64_t now)
{
    int64_t d = p.running ? rx.sink->delay(0, NULL) : 0;
    if (d < 0) {
        if (p.cfg.accepting) p.counters[C_UNDERRUN]++;
        rx.sink->stop(0);
        p.running = false;
        ahead_dry();
        d = 0;
    }
    if (!p.cfg.accepting) {
        if (!p.running) return 0;
        if (ahead_fading()) rx.sink->fill(0, &rx.ring, ahead_fading());   /* as much as fits */
        else if (d <= 0) { rx.sink->stop(0); p.running = false; }
        return d;
    }
    if (!p.running) p.fill = fill_frames(level_us());
    uint32_t n = ahead_want(d < (int64_t)p.fill ? p.fill - (uint32_t)d : 0, p.running, d <= (int64_t)p.fill / 2, now);
    if (n) rx.sink->fill(0, &rx.ring, n);
    if (n && !p.running) { rx.sink->start(0); p.running = true; }
    return d + n;
}

static int64_t output_cycle(uint64_t now)
{
    if (!p.cfg.open) return 0;
    if (rx.ring.song) return song_cycle(now);
    bool follow = p.cfg.has_target && p.cfg.accepting;
    int64_t need = follow ? eta_sync_start_frames(p.cfg.rate, p.cfg.target_ns, rx.lat_ns[0]) : 0;
    uint32_t fits = follow ? follow_fill(need) : 0;
    p.cant_follow = follow && !fits;
    follow = fits;   /* else it would start later than the target every time, and so start over and over */
    if (!p.running) {
        uint32_t level = level_us();
        uint32_t fill = follow ? fits : fill_frames(level);
        if (!follow) need = US_FRAMES(level);
        int64_t have = ring_ahead(&rx.ring);   /* a follower's lag from here: the fill below is taken from it, not added */
        if (p.cfg.accepting && have >= need) {
            if (follow && have > need) ring_take(&rx.ring, NULL, (uint32_t)(have - need));   /* start on the leader's lag */
            /* Revision 1.12: what came in during the stall that ran a small buffer dry would stay as latency for
             * minutes (the clock closes 0.5 ms a second at most). The sound broke anyway: go on at the level. A sender
             * that stalled sends the rest just after: trimmed below, for 100 ms. */
            else if (p.ran_dry && level < ETA_BUFFER_MIN_MS * 1000 && have > need) ring_take(&rx.ring, NULL, (uint32_t)(have - need) & ~1u);   /* even: DoP pairs */
            p.trim_until = !follow && p.ran_dry && level < ETA_BUFFER_MIN_MS * 1000 ? now + 100000000ull : 0;
            p.ran_dry = false;
            p.fill = fill;
            rx.sink->fill(0, &rx.ring, p.fill);
            rx.sink->start(0);
            p.running = true;
            p.sync.have = false;   /* a new lag from here; slips keep counting */
            p.last_write = now;
            note_delay(now, p.fill);
        }
        return p.running ? p.fill : 0;
    }
    uint64_t t;
    int64_t d = rx.sink->delay(0, &t);
    double lead = (double)rx.ring.base - (double)d;   /* the leader's play position at t */
    if (!p.cfg.accepting) {              /* after CLOSE: play out, then stop; running dry is expected */
        if (d <= 0) { rx.sink->stop(0); p.running = false; }
        followers(lead, t);
        return d > 0 ? d : 0;
    }
    if (d < 0) {                         /* underrun: refill by the start rule; the follower DACs start again with it */
        p.counters[C_UNDERRUN]++;
        p.ran_dry = true;
        p.tight_dry |= follow && p.fill < fill_frames(level_us());
        rx.sink->stop(0);
        p.running = false;
        for (int k = 1; k < RX_MAX_DACS; k++) stop_follower(k);
        return 0;
    }
    /* Write spacing = this output cycle's regularity, recorded every cycle: a
     * USB DAC frees space only once per period, so most cycles write nothing. */
    eta_histo_add(&rx.write, (uint32_t)((now - p.last_write) / 1000));
    p.last_write = now;
    if (follow) {   /* SPEC 10.3: a follower slips one frame (two for DoP) to hold the leader's lag */
        p.sync.step = ring_dop(&rx.ring) ? 2 : 1;
        int r = eta_sync_slip(&p.sync, p.cfg.target_ns, rx.lat_ns[0]);
        if (r == ETA_SLIP_DROP) ring_take(&rx.ring, NULL, p.sync.step);
        else if (r == ETA_SLIP_REPEAT) ring_repeat(&rx.ring, p.sync.step);
        else if (r == ETA_SLIP_REALIGN) {   /* restart on target by the start rule */
            rx.sink->stop(0);
            rx.sink->reset(0);
            p.running = false;
            for (int k = 1; k < RX_MAX_DACS; k++) stop_follower(k);
            return 0;
        }
    }
    if (now < p.trim_until) {
        int64_t level = US_FRAMES(level_us()), over = d + ring_ahead(&rx.ring) - level;
        if (over > level / 2) ring_take(&rx.ring, NULL, (uint32_t)over & ~1u);   /* more than one send's worth: the backlog */
    }
    int64_t want = (int64_t)p.fill - d;
    if (want > 0) {
        rx.sink->fill(0, &rx.ring, (uint32_t)want);
        d += want;
    }
    note_delay(now, d);
    followers(lead, t);
    return d;
}

static void publish(int64_t delay)
{
    if (pthread_mutex_trylock(&rx.snap_mu)) return;   /* helper is reading: next cycle */
    rx_snap *s = &rx.snap;
    s->cfg_seq = p.cfg.seq;
    s->committed = rx.ring.base;
    s->delay = delay;
    s->ring_level = ring_ahead(&rx.ring);
    s->running = p.running;
    p.counters[C_GAPS] = rx.ring.gaps;
    memcpy(s->counters, p.counters, sizeof p.counters);
    s->missing_cycles = p.missing_cycles;
    s->drop_stranger = p.drop_stranger;
    s->drop_closed = p.drop_closed;
    s->drop_header = p.drop_header;
    s->drop_short = p.drop_short;
    s->packets = p.packets;
    s->bytes = p.bytes;
    s->last_audio_ns = s->arrived_ns = p.last_audio_ns;
    s->ended = !p.cfg.accepting && !p.running;
    if (rx.ring.song) ahead_snap(s, delay);
    s->have_lag = p.running && p.sync.have;
    s->lag_ns = p.sync.have ? eta_sync_lag_ns(&p.sync, rx.lat_ns[0]) : 0;
    s->slips = p.sync.slips;
    s->cant_follow = p.cant_follow;
    s->dac[0].running = p.running;
    for (int d = 1; d < RX_MAX_DACS; d++) {
        __typeof__(p.f[0]) *x = &p.f[d];
        s->dac[d].running = x->running;
        s->dac[d].have_err = x->running && x->sync.have;
        s->dac[d].err_ns = x->sync.have ? eta_sync_lag_ns(&x->sync, 0) : 0;
        s->dac[d].slips = x->sync.slips;
        s->dac[d].underruns = x->underruns;
        s->dac[d].restarts = x->restarts;
        s->dac[d].drops = x->drops;
        s->dac[d].repeats = x->repeats;
        s->dac[d].drift_ppm = x->sync.have && x->sync.rate ? x->sync.drift * 1e15 / x->sync.rate : 0;   /* frames/ns -> ppm */
    }
    if (rx.sink == &sim_sink) {
        for (int d = 0; d < rx.ndev; d++) {
            uint64_t w;
            double pl = sim_played(d, &s->dac[d].sim_raw_ns, &w);
            s->dac[d].sim_pos = (double)(d ? rx.ring.cur[d] : rx.ring.base) - (double)w + pl;
        }
        s->sim_raw_ns = s->dac[0].sim_raw_ns;
        s->sim_pos = s->dac[0].sim_pos;
    }
    if (rx.verify) s->verify = p.verify;
    pthread_mutex_unlock(&rx.snap_mu);
}

void *poll_main(void *arg)
{
    (void)arg;
    net_drop_admin();
    uint64_t next = rx_mono();
    int64_t delay = 0;
    while (!atomic_load_explicit(&rx.quit, memory_order_relaxed)) {
        uint64_t now = rx_mono();
        if (now >= next) {
            struct timespec rt;
            clock_gettime(CLOCK_REALTIME, &rt);
            p.rt_off = (int64_t)((uint64_t)rt.tv_sec * 1000000000ull + (uint64_t)rt.tv_nsec) - (int64_t)rx_mono();
            apply_cfg();
            delay = output_cycle(now);
            publish(delay);
            next += ETA_CYCLE_NS;
            if (next <= now) next = now + ETA_CYCLE_NS;   /* fell behind: don't burst */
        }
        net_pkt k;
        int in = 0;
        for (; in < 64 && net_next(&rx.net, &k); in++) {   /* a flood must not keep the DAC waiting */
            on_packet(&k, now);
            net_release(&rx.net, &k);
        }
        if (!rx.busy && in < 64) net_wait(&rx.net, next);
    }
    return NULL;
}
