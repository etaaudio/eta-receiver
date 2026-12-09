/* Design item 18: the polling thread. SPDX-License-Identifier: MIT
 *
 * Between 500 µs boundaries: take packets from the packet ring, check them,
 * put audio in the receive ring at its position, queue control packets for
 * the helper. At each boundary: keep about 20 ms queued in the output and
 * publish a snapshot. Busy mode spins; sleep mode waits in ppoll (CI only). */
#include "rx.h"
#include <string.h>

static struct {
    rx_cfg cfg;            /* the settings in force */
    bool running;          /* output started */
    uint32_t fill;         /* frames to keep queued to the DAC driver: eta_alsa_fill_ms(buffer level) */
    uint32_t counters[6], missing_cycles;
    uint32_t drop_stranger, drop_closed, drop_header, drop_short;
    uint64_t packets, bytes, last_audio_ns, last_cycle_ts, last_write;
    uint32_t next_seq;
    bool have_seq, have_cycle_ts;
    verify_t verify;
} p;

#define MS_FRAMES(ms) ((uint32_t)((uint64_t)p.cfg.rate * (ms) / 1000))

static void apply_cfg(void)
{
    if (pthread_mutex_trylock(&rx.cfg_mu)) return;     /* helper is writing: next cycle */
    rx_cfg c = rx.cfg;
    pthread_mutex_unlock(&rx.cfg_mu);
    if (c.seq == p.cfg.seq) return;
    bool new_stream = c.open && (!p.cfg.open || c.gen != p.cfg.gen);
    if (new_stream) {   /* SPEC 12.2: drop buffered audio, start clean */
        ring_reset(&rx.ring, c.fmt, c.rate);
        rx.sink->reset();
        p.running = false;
        memset(p.counters, 0, sizeof p.counters);
        p.missing_cycles = 0;
        p.have_seq = p.have_cycle_ts = false;
        p.last_audio_ns = rx_mono();
        eta_histo_reset(&rx.arrival);
        eta_histo_reset(&rx.write);
        verify_reset(&p.verify);
    }
    if (!c.open && p.running) { rx.sink->stop(); p.running = false; }
    p.cfg = c;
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
    }
    const uint8_t *s = k->data + ETA_AUDIO_HDR;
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
static int64_t output_cycle(uint64_t now)
{
    if (!p.cfg.open) return 0;
    if (!p.running) {
        uint32_t level = atomic_load_explicit(&rx.buffer_ms, memory_order_relaxed);
        if (p.cfg.accepting && ring_ahead(&rx.ring) >= MS_FRAMES(level)) {
            p.fill = MS_FRAMES(eta_alsa_fill_ms(level));
            rx.sink->fill(&rx.ring, p.fill);
            rx.sink->start();
            p.running = true;
            p.last_write = now;
        }
        return p.running ? p.fill : 0;
    }
    int64_t d = rx.sink->delay();
    if (!p.cfg.accepting) {              /* after CLOSE: play out, then stop; running dry is expected */
        if (d <= 0) { rx.sink->stop(); p.running = false; }
        return d > 0 ? d : 0;
    }
    if (d < 0) {                         /* underrun: refill by the start rule */
        p.counters[C_UNDERRUN]++;
        rx.sink->stop();
        p.running = false;
        return 0;
    }
    /* Write spacing = this output cycle's regularity, recorded every cycle: a
     * USB DAC frees space only once per period, so most cycles write nothing. */
    eta_histo_add(&rx.write, (uint32_t)((now - p.last_write) / 1000));
    p.last_write = now;
    int64_t want = (int64_t)p.fill - d;
    if (want > 0) {
        rx.sink->fill(&rx.ring, (uint32_t)want);
        d += want;
    }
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
    s->last_audio_ns = p.last_audio_ns;
    if (rx.verify) s->verify = p.verify;
    pthread_mutex_unlock(&rx.snap_mu);
}

void *poll_main(void *arg)
{
    (void)arg;
    uint64_t next = rx_mono();
    int64_t delay = 0;
    while (!atomic_load_explicit(&rx.quit, memory_order_relaxed)) {
        uint64_t now = rx_mono();
        if (now >= next) {
            apply_cfg();
            delay = output_cycle(now);
            publish(delay);
            next += ETA_CYCLE_NS;
            if (next <= now) next = now + ETA_CYCLE_NS;   /* fell behind: don't burst */
        }
        net_pkt k;
        while (net_next(&rx.net, &k)) {
            on_packet(&k, now);
            net_release(&rx.net, &k);
        }
        if (!rx.busy) net_wait(&rx.net, next);
    }
    return NULL;
}
