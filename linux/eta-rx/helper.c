/* Design item 19: the helper thread. SPDX-License-Identifier: MIT
 *
 * The SPEC 12.2 receiver state machine, pairing, every send (CAPS, PROBE_OK,
 * OPEN_OK, STATUS, ERROR), output opens, and the status socket. Normal
 * priority; it only ever blocks for short moments, never the polling thread. */
#include "rx.h"
#include "eta_conf.h"
#include "eta_timeline.h"
#include "eta_update.h"
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#define MS 1000000ull
/* How long the helper sleeps between looks at the control queue. Every wake-up costs the CPUs beside
 * the polling core a timer interrupt and more, so it looks seldom unless a sender is talking to us:
 * nothing else it does is due more often than every 100 ms. */
#define NAP_BUSY_NS  (2 * MS)        /* for a second after a control packet: OPEN, PROBE and CLOSE come in a row */
#define NAP_NS       (10 * MS)
#define NAP_UPDATE_NS (MS / 10)      /* no music plays then */
#define PATH_QUIET_NS (500 * MS)     /* no sound for so long: a sender heard at another address has moved */
#define DAC_RELEASE_NS (5000 * MS)   /* longer than the gap between tracks, short enough to switch players */
enum st { UNPAIRED = ETA_ST_UNPAIRED, IDLE = ETA_ST_IDLE, STREAMING = ETA_ST_STREAMING, NO_DAC = ETA_ST_NO_DAC };
static const char *const stname[] = { "UNPAIRED", "IDLE", "STREAMING", "NO_DAC" };

static struct {
    enum st st;
    uint16_t epoch;
    bool paired;                    /* at least one sender paired */
    rx_addr peer;                   /* the active sender: streaming now, or the last to open */
    char peer_name[64];
    rx_peers pt;                    /* every paired sender (peers.c) */
    uint8_t devid[ETA_DEVID_LEN];   /* ours (SPEC 11.1) */
    char peer_path[512];
    char output_path[512];               /* the chosen DACs, saved across restarts (overrides alsa_device) */
    char conf_dev[64];                  /* alsa_device as the config has it */
    char latency_path[512];              /* revision 1.10: `latency <id> <us>` choices, one "id us" line each */
    struct { char id[64]; int32_t us; } lat[16];
    int nlat;
    char buffer_path[512];               /* the buffer level chosen with `buffer`, saved across restarts */
    const char *name;
    eta_caps caps;
    uint32_t s_max_packet, s_ppc, s_cycle_us;   /* the stream's */
    uint8_t out[RX_MAX_PEERS][ETA_DEVID_LEN];   /* kept_out: the last ones unpaired */
    int n_out;
    uint64_t start_ns, next_status, verify_done_at, rate_t, next_dac_try, next_outputs, next_port;
    uint64_t told;                  /* the last ERROR to any sender that isn't paired */
    bool dac_open;                  /* the sink holds the DAC: from OPEN until DAC_RELEASE_NS after the stream */
    uint8_t away;                   /* follower DACs that were unplugged, or in use elsewhere, as bits like rx_cfg.dacs */
    struct { rx_addr who; eta_format fmt; uint32_t rate, buffer_us; } open_for;   /* what the DACs were opened for, until a CLOSE or a timeout; rate = 0: nothing */
    uint64_t idle_at;               /* when the last stream ended */
    uint64_t target_at;             /* last SYNC (revision 1.9); a follower without one for 2 s stops slipping */
    bool said_cant;                 /* the log has it for this stream: rx_snap.cant_follow */
    uint64_t outputs_hash;   /* the devices CAPS OUTPUTS listed last: a DAC plugged in or out changes it */
    uint64_t rate_packets, rate_bytes;
    uint16_t song_epoch;   /* revision 1.19, a song sent ahead: its sender's */
    uint64_t next_mind;
    uint64_t song_end;     /* when it was ended */
    uint8_t hold[256];     /* an OPEN that waits until the DAC has played that end */
    size_t hold_n;
    rx_addr hold_from;
    struct { bool on; rx_addr from; uint8_t id[ETA_DEVID_LEN]; uint64_t at; } second;   /* the playing sender's other address, and when it last asked there */
    double pps, bps;
    struct { rx_addr a; bool has_id, has_host; uint8_t id[ETA_DEVID_LEN], host[ETA_DEVID_LEN]; char name[64]; uint64_t last; } seen[16];   /* senders heard (HELLO), newest first */
    int nseen;
} h;

/* HELLO's DEVICE_ID (SPEC 11.1), or NULL from a revision 1.2 sender. */
static const uint8_t *devid_of(const eta_tlv_index *t)
{
    return t->v[ETA_TAG_DEVICE_ID] && t->n[ETA_TAG_DEVICE_ID] == ETA_DEVID_LEN ? t->v[ETA_TAG_DEVICE_ID] : NULL;
}

/* HELLO's HOST_ID (revision 1.8, SPEC 11.3), or NULL. */
static const uint8_t *hostid_of(const eta_tlv_index *t)
{
    return t->v[ETA_TAG_HOST_ID] && t->n[ETA_TAG_HOST_ID] == ETA_DEVID_LEN ? t->v[ETA_TAG_HOST_ID] : NULL;
}

/* Remember a sender that said HELLO, for `peers` (docs/status-socket.md): by DEVICE_ID if it sent one, else by address.
 * True when it is new, or wasn't heard in the last 60 s. */
static bool saw(const rx_addr *src, const eta_tlv_index *t)
{
    const uint8_t *id = devid_of(t);
    int i = 0;
    while (i < h.nseen && !(id ? h.seen[i].has_id && !memcmp(h.seen[i].id, id, ETA_DEVID_LEN)
                               : !h.seen[i].has_id && rx_addr_same(&h.seen[i].a, src))) i++;
    bool fresh = i == h.nseen || rx_mono() - h.seen[i].last > 60000 * MS;
    if (i == h.nseen) i = h.nseen < 16 ? h.nseen++ : 15;   /* new: take a free slot or the oldest */
    __typeof__(h.seen[0]) e = h.seen[i];
    const uint8_t *host = hostid_of(t);
    e.has_host = host != NULL;
    if (host) memcpy(e.host, host, ETA_DEVID_LEN);
    e.a = *src;
    e.has_id = id != NULL;
    if (id) memcpy(e.id, id, ETA_DEVID_LEN);
    if (t->v[ETA_TAG_NAME]) {
        size_t n = t->n[ETA_TAG_NAME] < sizeof e.name - 1 ? t->n[ETA_TAG_NAME] : sizeof e.name - 1;
        memcpy(e.name, t->v[ETA_TAG_NAME], n);
        e.name[n] = 0;
    }
    e.last = rx_mono();
    memmove(&h.seen[1], &h.seen[0], (size_t)i * sizeof h.seen[0]);   /* move to the front */
    h.seen[0] = e;
    return fresh;
}

/* The smallest level offered (revision 1.12): 1 ms played clean through ALSA in busy mode on a Pi 4, 0.75 ran dry.
 * Direct USB output queues 4 ms at least, so not there. Simulated DACs offer every size, for tests. */
static uint32_t smallest_us(void) { return rx.sink == &sim_sink ? 350 : rx.busy && rx.sink != &usb_sink ? 1000 : ETA_BUFFER_MIN_MS * 1000; }

/* Senders unpaired here one by one (SPEC 11.3): they stay out until someone lets them in, every sender is unpaired, or a restart. */
static bool kept_out(const uint8_t *id)
{
    for (int i = 0; id && i < RX_MAX_PEERS; i++) if (!memcmp(h.out[i], id, ETA_DEVID_LEN)) return true;
    return false;
}

static uint8_t out[ETA_MAX_PACKET];
#define ADD(tag, p, n) eta_ctrl_add_tlv(out, sizeof out, (tag), (p), (n))

static void go(enum st n)
{
    if (n != h.st) fprintf(stderr, "eta-rx: %s -> %s\n", stname[h.st], stname[n]);
    if (h.st == STREAMING && n != STREAMING) h.idle_at = rx_mono();
    h.st = n;
}

static void send_to(const rx_addr *dst)
{
    int r = net_send(&rx.net, dst, out, (size_t)eta_ctrl_finish(out));
    if (r < 0) fprintf(stderr, "eta-rx: send failed: %s\n", strerror(-r));
}

static void set_cfg(bool open, bool accepting, uint16_t gen, eta_format f, uint32_t rate)
{
    pthread_mutex_lock(&rx.cfg_mu);
    if (rx.cfg.accepting && !accepting) h.song_end = rx_mono();
    if (!open || !accepting || gen != rx.cfg.gen) rx.cfg.has_target = false;   /* a SYNC target is per stream */
    rx.cfg.open = open;
    rx.cfg.accepting = accepting;
    rx.cfg.gen = gen;
    rx.cfg.fmt = f;
    rx.cfg.rate = rate;
    rx.cfg.paired = h.paired;
    rx.cfg.peer = h.peer;
    rx.cfg.seq++;
    pthread_mutex_unlock(&rx.cfg_mu);
}

/* Revision 1.9 (SPEC 10.3): follow the leader's lag, or (has = false) stop following. */
static void set_target(bool has, int32_t ns)
{
    pthread_mutex_lock(&rx.cfg_mu);
    if (rx.cfg.has_target != has || rx.cfg.target_ns != ns) {
        rx.cfg.has_target = has;
        rx.cfg.target_ns = ns;
        rx.cfg.seq++;
    }
    pthread_mutex_unlock(&rx.cfg_mu);
}

static void set_dacs(uint8_t dacs)   /* the stream goes on with these */
{
    pthread_mutex_lock(&rx.cfg_mu);
    rx.cfg.dacs = dacs;
    rx.cfg.seq++;
    pthread_mutex_unlock(&rx.cfg_mu);
}

static rx_cfg get_cfg(void)
{
    pthread_mutex_lock(&rx.cfg_mu);
    rx_cfg c = rx.cfg;
    pthread_mutex_unlock(&rx.cfg_mu);
    return c;
}

static rx_snap get_snap(void)
{
    pthread_mutex_lock(&rx.snap_mu);
    rx_snap s = rx.snap;
    pthread_mutex_unlock(&rx.snap_mu);
    return s;
}

/* A song sent ahead plays, or its last 5 ms still do (SPEC 10.4). */
static bool song_on(void)
{
    rx_cfg c = get_cfg();
    if (!c.ahead) return false;
    if (c.accepting) return true;
    pthread_mutex_lock(&rx.snap_mu);
    bool ended = rx.snap.cfg_seq == c.seq && rx.snap.ended;
    pthread_mutex_unlock(&rx.snap_mu);
    return !ended && rx_mono() - h.song_end < 1000 * MS;
}

/* ---- sends ---- */

/* Which DAC in use names this output (0 = the leader), or -1: exactly, by card number, or by card name without DEV. */
static int output_index(const rx_output *o)
{
    char card[16];
    snprintf(card, sizeof card, "hw:%d", o->card);
    for (int d = 0; d < rx.ndev; d++) {
        size_t l = strlen(rx.dev[d]);
        if (!strcmp(rx.dev[d], o->id) || !strcmp(rx.dev[d], card) || (!strncmp(o->id, rx.dev[d], l) && o->id[l] == ',')) return d;
    }
    return -1;
}

int rx_parse_devs(const char *s, char dev[][64], int max)
{
    int n = 0;
    for (;;) {
        s += strspn(s, " \t");
        size_t l = strcspn(s, " \t");
        if (!l) return n;
        if (n == max || l >= 64) return -1;
        memcpy(dev[n], s, l);
        dev[n++][l] = 0;
        s += l;
    }
}

/* Each DAC's latency: its own from `latency`, else config dac_latency_us. */
static void apply_latencies(void)
{
    for (int d = 0; d < RX_MAX_DACS; d++) {
        int32_t ns = rx.dac_latency_ns;
        bool own = false;
        /* direct USB output renames the config's "hw:0" by the DAC's id: one saved as "hw:0" counts too, after the DAC's own */
        bool conf = d == 0 && !strcmp(rx.dev[0], rx.alsa_config);
        for (int i = 0; d < rx.ndev && i < h.nlat; i++) {
            if (!strcmp(h.lat[i].id, rx.dev[d])) { ns = h.lat[i].us * 1000; own = true; }
            else if (conf && !own && !strcmp(h.lat[i].id, h.conf_dev)) ns = h.lat[i].us * 1000;
        }
        atomic_store(&rx.lat_ns[d], ns);
    }
}

static void send_caps(const rx_addr *dst)
{
    uint8_t v = ETA_VERSION, mp[2], st = (uint8_t)h.st, fm[ETA_CAPS_MAX * 5];
    eta_put16(mp, (uint16_t)net_max_packet(&rx.net, dst));   /* SPEC 2.5: 48 bytes less on UDP */
    for (uint32_t i = 0; i < h.caps.n; i++) {
        fm[i * 5] = h.caps.e[i].format;
        eta_put32(fm + i * 5 + 1, h.caps.e[i].rate);
    }
    eta_ctrl_begin(out, sizeof out, ETA_T_CAPS, h.epoch);
    ADD(ETA_TAG_VERSIONS, &v, 1);
    ADD(ETA_TAG_NAME, h.name, (uint8_t)strlen(h.name));
    for (uint32_t i = 0; i < h.caps.n || i == 0; i += 51)   /* 51 entries = 255 bytes per TLV; empty list allowed */
        ADD(ETA_TAG_FORMATS, fm + i * 5, (uint8_t)((h.caps.n - i < 51 ? h.caps.n - i : 51) * 5));
    ADD(ETA_TAG_MAX_PACKET, mp, 2);
    ADD(ETA_TAG_STATE, &st, 1);
    if (rx.dac_name[0]) ADD(ETA_TAG_DAC_NAME, rx.dac_name, (uint8_t)strlen(rx.dac_name));
    ADD(ETA_TAG_DEVICE_ID, h.devid, ETA_DEVID_LEN);   /* SPEC 11.1: in every CAPS */
    if (*update_says()) ADD(ETA_TAG_SYSTEM, update_says(), (uint8_t)strlen(update_says()));   /* revision 1.17 */
    uint8_t bm[2], bu[8];
    uint32_t us = atomic_load(&rx.buffer_us);
    eta_put16(bm, (uint16_t)(us < 10000 ? 10 : us / 1000));   /* an older sender holds 10 ms, the least it knows */
    ADD(ETA_TAG_BUFFER_MS, bm, 2);   /* SPEC 1.4: the level senders aim for */
    eta_put32(bu, us);
    eta_put32(bu + 4, smallest_us());
    ADD(ETA_TAG_BUFFER_US, bu, 8);   /* revision 1.12 */
    uint64_t room = rx.ndev == 1 ? ahead_room() : 0;
    if (room) {   /* revision 1.19. ponytail: one DAC only; several would each need their place in the song */
        uint8_t ab[8];
        eta_put64(ab, room);
        ADD(ETA_TAG_AHEAD_BYTES, ab, 8);
    }
    if (rx.sink != &sim_sink) {   /* SPEC 1.5: the devices a sender may switch to with SET (at most 8, names cut to 40) */
        rx_output o[8];
        uint8_t e[255];
        int k = alsa_outputs(o, 8);
        for (int i = 0; i < k; i++) {
            size_t il = strlen(o[i].id), nl = strlen(o[i].name);
            if (il > 64) continue;
            if (nl > 40) nl = 40;
            int d = output_index(&o[i]);
            e[0] = d < 0 ? 0 : d ? 1 : 3;   /* bit 0: in use; bit 1 (revision 1.10): the leader DAC */
            e[1] = (uint8_t)il;
            memcpy(e + 2, o[i].id, il);
            e[2 + il] = (uint8_t)nl;
            memcpy(e + 3 + il, o[i].name, nl);
            ADD(ETA_TAG_OUTPUTS, e, (uint8_t)(3 + il + nl));
        }
    }
    /* Revision 1.8: senders heard in the last minute that aren't paired, so a paired sender can let one in
     * (SET PAIR_ID). At most 4, names cut to 40. */
    uint64_t now = rx_mono();
    for (int i = 0, k = 0; i < h.nseen && k < 4; i++) {
        if (!h.seen[i].has_id || now - h.seen[i].last > 60000 * MS ||
            rx_peers_match_hello(&h.pt, &h.seen[i].a, h.seen[i].id) >= 0) continue;
        uint8_t e[ETA_DEVID_LEN + 41];
        size_t nl = strlen(h.seen[i].name);
        if (nl > 40) nl = 40;
        while (nl && (h.seen[i].name[nl] & 0xC0) == 0x80) nl--;   /* never cut inside a UTF-8 character */
        memcpy(e, h.seen[i].id, ETA_DEVID_LEN);
        e[ETA_DEVID_LEN] = (uint8_t)nl;
        memcpy(e + ETA_DEVID_LEN + 1, h.seen[i].name, nl);
        ADD(ETA_TAG_WAITING, e, (uint8_t)(ETA_DEVID_LEN + 1 + nl));
        k++;
    }
    send_to(dst);
}

/* When this sender got its last ERROR. All that aren't paired share one: any number of them may ask. */
static uint64_t *told(const rx_addr *a)
{
    int i = rx_peers_by_addr(&h.pt, a);
    return i < 0 ? &h.told : &h.pt.p[i].told;
}

/* At most one ERROR per second to each (SPEC 7.3). */
static void send_error(const rx_addr *dst, uint16_t code, const char *text)
{
    uint64_t now = rx_mono(), *last = told(dst);
    if (*last && now - *last < 1000 * MS) return;
    *last = now;
    uint8_t c[2], v = ETA_VERSION;
    eta_put16(c, code);
    eta_ctrl_begin(out, sizeof out, ETA_T_ERROR, h.epoch);
    ADD(ETA_TAG_ERROR_CODE, c, 2);
    if (code == ETA_ERR_UNSUPPORTED_VERSION) ADD(ETA_TAG_VERSIONS, &v, 1);
    ADD(ETA_TAG_ERROR_TEXT, text, (uint8_t)strlen(text));
    send_to(dst);
    fprintf(stderr, "eta-rx: sent ERROR 0x%04x: %s\n", code, text);
}

static void send_status(const rx_snap *s)
{
    uint8_t st = (uint8_t)h.st, run = s->running;
    eta_ctrl_begin(out, sizeof out, ETA_T_STATUS, h.epoch);
    ADD(ETA_TAG_STATE, &st, 1);
    ADD(ETA_TAG_OUTPUT_RUNNING, &run, 1);
    if (h.st == STREAMING) {
        uint8_t g[2], pp[8], d[4], rl[4], c[24], a[8], w[8];
        eta_put16(g, get_cfg().gen);
        eta_put64(pp, s->committed - (uint64_t)s->delay);
        eta_put32(d, (uint32_t)s->delay);
        eta_put32(rl, (uint32_t)(s->ring_level > 0 ? s->ring_level : 0));
        for (int i = 0; i < 6; i++) eta_put32(c + 4 * i, s->counters[i]);
        eta_histo_snap hs;
        uint16_t v[4];
        eta_histo_snapshot(&rx.arrival, &hs);
        eta_histo_summary(&hs, &v[0], &v[1], &v[2], &v[3]);
        for (int i = 0; i < 4; i++) eta_put16(a + 2 * i, v[i]);
        eta_histo_snapshot(&rx.write, &hs);
        eta_histo_summary(&hs, &v[0], &v[1], &v[2], &v[3]);
        for (int i = 0; i < 4; i++) eta_put16(w + 2 * i, v[i]);
        ADD(ETA_TAG_GENERATION, g, 2);
        ADD(ETA_TAG_PLAYED_POS, pp, 8);
        ADD(ETA_TAG_OUTPUT_DELAY, d, 4);
        ADD(ETA_TAG_RING_LEVEL, rl, 4);
        ADD(ETA_TAG_COUNTERS, c, 24);
        ADD(ETA_TAG_ARRIVAL_SUMMARY, a, 8);
        ADD(ETA_TAG_WRITE_SUMMARY, w, 8);
        if (s->have_lag) {   /* revision 1.9: the group leader's lag is what its followers hold */
            uint8_t l[8];
            eta_put32(l, (uint32_t)s->lag_ns);
            eta_put32(l + 4, s->slips);
            ADD(ETA_TAG_SYNC_LAG, l, 8);
        }
    }
    rx_cfg c = get_cfg();
    bool song = c.ahead && c.open && s->cfg_seq == c.seq;
    if (song && h.st == STREAMING) {
        uint8_t to[8];
        eta_put64(to, s->arrived_to);
        ADD(ETA_TAG_ARRIVED_TO, to, 8);
    } else if (song && s->ended) {   /* where it ended: the sender goes on from there */
        uint8_t g[2], pp[8];
        eta_put16(g, c.gen);
        eta_put64(pp, s->song_base);
        ADD(ETA_TAG_GENERATION, g, 2);
        ADD(ETA_TAG_PLAYED_POS, pp, 8);
    }
    for (int i = 0; i < h.pt.n; i++) send_to(&h.pt.p[i].a);   /* waiting senders learn when we go IDLE */
    if (!song || h.st != STREAMING || !s->holes) return;
    static eta_ahead a;
    uint8_t g[2];
    a.n = s->holes;
    memcpy(a.hole, s->hole, (size_t)a.n * sizeof *a.hole);
    eta_put16(g, c.gen);
    eta_ctrl_begin(out, sizeof out, ETA_T_NACK, h.epoch);
    ADD(ETA_TAG_GENERATION, g, 2);
    if (!eta_ahead_nack(&a, out, net_max_packet(&rx.net, &h.peer))) send_to(&h.peer);
}

static void caps_to_all(void)
{
    for (int i = 0; i < h.pt.n; i++) send_caps(&h.pt.p[i].a);
}

/* ---- receive ---- */

/* The pairing file's format is in peers.c. */
static int save_peers(void)
{
    char b[RX_PEERS_FILE_MAX];
    size_t n = rx_peers_format(&h.pt, b, sizeof b);
    if (!n) return unlink(h.peer_path) && errno != ENOENT ? -1 : 0;
    return eta_state_save(h.peer_path, b, n);
}

static void load_peers(void)
{
    char b[RX_PEERS_FILE_MAX];
    ssize_t n = eta_state_load(h.peer_path, b, sizeof b);
    h.pt.n = 0;
    if (n > 0) rx_peers_parse(&h.pt, b, (size_t)n);
    h.paired = h.pt.n > 0;
    if (h.paired) h.peer = h.pt.p[0].a;
}

/* The polling thread accepts audio only from the active sender. */
static void set_active(int i)
{
    h.peer = h.pt.p[i].a;
    snprintf(h.peer_name, sizeof h.peer_name, "%s", h.pt.p[i].name);
    rx_cfg c = get_cfg();
    set_cfg(c.open, c.accepting, c.gen, c.fmt, c.rate);
}

/* SPEC 12.3 T_IDLE: the stream ends, the receiver is IDLE. */
static void end_stream_idle(void)
{
    rx_cfg c = get_cfg();
    set_cfg(c.open && c.ahead, false, c.gen, c.fmt, c.rate);   /* a song sent ahead fades out */
    go(IDLE);
}

/* Add a sender to the paired list. Returns its index, or -1 when the list is full. */
static int pair(const rx_addr *src, const uint8_t *id, const uint8_t *host, const char *name)
{
    char who[96];
    int i = rx_peers_match_hello(&h.pt, src, id);
    if (i < 0) {
        if ((i = rx_peers_add(&h.pt, src, id)) < 0) return -1;
        int r = save_peers();
        fprintf(stderr, "eta-rx: paired with %s (%d paired)%s\n", rx_peer_id(src, id != NULL, id, who, sizeof who), h.pt.n,
                r ? " (could not save pairing)" : "");
    }
    for (int k = 0; id && k < RX_MAX_PEERS; k++) if (!memcmp(h.out[k], id, ETA_DEVID_LEN)) memset(h.out[k], 0, ETA_DEVID_LEN);
    if (name && name[0]) snprintf(h.pt.p[i].name, sizeof h.pt.p[i].name, "%s", name);
    if (host && (!h.pt.p[i].has_host || memcmp(h.pt.p[i].host, host, ETA_DEVID_LEN))) {
        h.pt.p[i].has_host = true;
        memcpy(h.pt.p[i].host, host, ETA_DEVID_LEN);
        if (save_peers()) fprintf(stderr, "eta-rx: could not save pairing\n");
    }
    bool first = !h.paired;
    h.paired = true;
    if (first) set_active(i);
    return i;
}

/* A valid HELLO from paired sender i (SPEC 11.1): take its address and binding.
 * Matched by DEVICE_ID from somewhere new, it has moved: answer there from now on,
 * and a stream to it on the old path ends as if T_IDLE had expired. */
static void heard_hello(int i, const rx_addr *src, const uint8_t *id, const uint8_t *host, const char *name)
{
    rx_addr old = h.pt.p[i].a;
    bool was_active = rx_addr_same(&old, &h.peer);
    unsigned r = rx_peers_heard(&h.pt, i, src, id);
    if (host && (!h.pt.p[i].has_host || memcmp(h.pt.p[i].host, host, ETA_DEVID_LEN))) {   /* learn its computer */
        h.pt.p[i].has_host = true;
        memcpy(h.pt.p[i].host, host, ETA_DEVID_LEN);
        r |= RX_PEER_SAVE;
    }
    if (name[0]) snprintf(h.pt.p[i].name, sizeof h.pt.p[i].name, "%s", name);
    if (r & RX_PEER_SAVE && save_peers()) fprintf(stderr, "eta-rx: could not save pairing\n");
    if (r & RX_PEER_MOVED) {
        char from[96], to[96], who[96];
        fprintf(stderr, "eta-rx: sender %s moved from %s to %s\n", rx_peer_id(src, true, id, who, sizeof who),
                rx_addr_id(&old, from, sizeof from), rx_addr_id(src, to, sizeof to));
    }
    if (!was_active) return;
    set_active(i);   /* the polling thread follows it to the new address */
    if (r & RX_PEER_MOVED && h.st == STREAMING) {
        fprintf(stderr, "eta-rx: ending the stream on the old path\n");
        end_stream_idle();
    }
}

/* The sound of paired sender i still comes from its saved address. */
static bool plays_there(int i)
{
    return h.st == STREAMING && rx_addr_same(&h.pt.p[i].a, &h.peer) && (int64_t)(rx_mono() - get_snap().arrived_ns) < (int64_t)PATH_QUIET_NS;
}

/* It has moved to the other address after all. */
static void second_takes_over(int i)
{
    h.second.on = false;
    heard_hello(i, &h.second.from, h.second.id, NULL, "");
}

static void stop_stream(void)
{
    rx_cfg c = get_cfg();
    if (c.open) set_cfg(false, false, c.gen, c.fmt, c.rate);
}

static bool applied(void) { return get_snap().cfg_seq == get_cfg().seq; }   /* the polling thread has the latest settings */
static bool settled(void) { return applied() && !song_on(); }   /* and no song's last 5 ms still play */

/* Waits until it is so: for a cycle as a rule, 100 ms at most. */
static bool wait_for(bool (*so)(void))
{
    for (int w = 0; w < 100 && !so(); w++) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return so();
}

/* Ends the stream. True once the polling thread is out of it: it writes frames of the stream's size to the DACs, so only then may
 * they open in another format. */
static bool let_go(void)
{
    if (!song_on()) stop_stream(); else if (h.st == STREAMING) end_stream_idle();
    if (h.st == STREAMING) go(IDLE);
    return wait_for(settled);
}

/* The DAC is gone, or another program on this machine (AirPlay, Roon...) has it (SPEC 12.2: DAC lost).
 * The main loop looks for it every second and sends CAPS when it is back: senders wait for that. */
static void dac_lost(void)
{
    rx_cfg c = get_cfg();
    if (h.st == STREAMING) go(IDLE);
    if (c.open) set_cfg(false, false, c.gen, c.fmt, c.rate);
    h.open_for.rate = 0;
    h.caps.n = 0;
    h.next_dac_try = rx_mono() + 1000 * MS;
    go(NO_DAC);
    caps_to_all();
}

/* What is wrong with an OPEN: an ETA_ERR_* code and why, 0 if it can play, -1 if a required TLV is missing. */
static int open_wrong(const eta_tlv_index *t, const rx_addr *src, const char **why)
{
    if (!t->v[ETA_TAG_GENERATION] || t->n[ETA_TAG_GENERATION] != 2 || !t->v[ETA_TAG_FORMAT] || t->n[ETA_TAG_FORMAT] != 1 ||
        !t->v[ETA_TAG_RATE] || t->n[ETA_TAG_RATE] != 4 || !t->v[ETA_TAG_MAX_PACKET] || t->n[ETA_TAG_MAX_PACKET] != 2 ||
        !t->v[ETA_TAG_PACKETS_PER_CYCLE] || t->n[ETA_TAG_PACKETS_PER_CYCLE] != 1 || !t->v[ETA_TAG_CYCLE_US] ||
        t->n[ETA_TAG_CYCLE_US] != 2) return -1;
    eta_format f = (eta_format)t->v[ETA_TAG_FORMAT][0];
    uint32_t rate = eta_get32(t->v[ETA_TAG_RATE]), mp = eta_get16(t->v[ETA_TAG_MAX_PACKET]);
    uint32_t ppc = t->v[ETA_TAG_PACKETS_PER_CYCLE][0], cyc = eta_get16(t->v[ETA_TAG_CYCLE_US]);
    if (h.st == NO_DAC) { *why = "no DAC"; return ETA_ERR_NO_DAC; }
    bool listed = false;
    for (uint32_t i = 0; i < h.caps.n; i++) listed |= h.caps.e[i].format == f && h.caps.e[i].rate == rate;
    if (!listed || !eta_bytes_per_frame(f)) { *why = "format/rate not in CAPS"; return ETA_ERR_UNSUPPORTED_FORMAT; }
    if (mp > net_max_packet(&rx.net, src) || mp <= (uint32_t)ETA_AUDIO_HDR + eta_bytes_per_frame(f) ||
        !eta_cycle_ok(cyc) ||   /* SPEC 1.6: the sender's cycle, 125..4000 us */
        ppc != eta_packets_per_cycle(rate, eta_bytes_per_frame(f), (uint16_t)(mp - ETA_AUDIO_HDR), cyc)) {
        *why = "max_packet, packets_per_cycle or cycle";
        return ETA_ERR_BAD_PACKET_SIZE;
    }
    return 0;
}

/* Revision 1.10: opens a follower DAC. False: it sits this stream out, and the others play. */
static bool join(int d, eta_format f, uint32_t rate)
{
    int e = rx.sink->open(d, f, rate);
    bool was = h.away >> d & 1, is = e == ETA_ERR_NO_DAC;
    h.away = (uint8_t)((h.away & ~(1u << d)) | (unsigned)is << d);
    if (!e) return true;
    rx.sink->close(d);
    if (is && !was) fprintf(stderr, "eta-rx: %s is unplugged or in use: the leader DAC plays alone\n", rx.dev[d]);
    if (!is) fprintf(stderr, "eta-rx: %s can't play format 0x%02x at %u Hz: the leader DAC plays alone\n", rx.dev[d], f, rate);
    return false;
}

static bool on_open(const eta_tlv_index *t, const rx_addr *src, uint16_t epoch)   /* false: once more when the stream before has ended */
{
    const char *why;
    int e = open_wrong(t, src, &why);
    if (e < 0) return true;   /* missing required TLV: drop */
    uint16_t gen = eta_get16(t->v[ETA_TAG_GENERATION]);
    eta_format f = (eta_format)t->v[ETA_TAG_FORMAT][0];
    uint32_t rate = eta_get32(t->v[ETA_TAG_RATE]), mp = eta_get16(t->v[ETA_TAG_MAX_PACKET]);
    uint32_t ppc = t->v[ETA_TAG_PACKETS_PER_CYCLE][0], cyc = eta_get16(t->v[ETA_TAG_CYCLE_US]);
    rx_cfg c = get_cfg();
    uint8_t g[2];
    eta_put16(g, gen);
    if (h.st == STREAMING && c.open && c.gen == gen) goto ok;   /* repeat: answer again, change nothing */
    if (e) { send_error(src, (uint16_t)e, why); return true; }
    if (song_on()) {
        if (c.accepting) end_stream_idle();
        return false;
    }
    if (!let_go()) return false;
    /* SPEC 12.2: opened afresh if the format changed. Without a CLOSE they stay open for the same sender's next stream: it may ask again only
     * because they took so long to open, and would never play if they did so each time. */
    bool same = h.open_for.rate == rate && h.open_for.fmt == f && h.open_for.buffer_us == atomic_load(&rx.buffer_us) && rx_addr_same(&h.open_for.who, src);
    h.open_for.rate = 0;
    e = same ? 0 : rx.sink->open(0, f, rate);
    if (!e) h.dac_open = true;   /* else the DACs beside it may still be open: released with the rest */
    if (e) {
        send_error(src, (uint16_t)e, e == ETA_ERR_NO_DAC ? "DAC unavailable" : "DAC refused format");
        if (e == ETA_ERR_NO_DAC) dac_lost();
        return true;
    }
    uint8_t dacs = 1;   /* revision 1.10: the follower DACs that take this format too; the others sit this stream out */
    for (int d = 1; d < rx.ndev; d++) if ((same && c.dacs >> d & 1) || join(d, f, rate)) dacs |= (uint8_t)(1u << d);
    uint64_t ahead = 0;   /* revision 1.19: as much as there is memory for now; even, for DSD inside PCM */
    if (t->v[ETA_TAG_AHEAD_FRAMES] && t->n[ETA_TAG_AHEAD_FRAMES] == 4 && rx.ndev == 1) {
        uint64_t most = ahead_room() / eta_bytes_per_frame(f);
        ahead = eta_get32(t->v[ETA_TAG_AHEAD_FRAMES]);
        ahead = (ahead < most ? ahead : most) & ~1ull;
        if (ahead < 2ull * rate) ahead = 0;
    }
    h.open_for = (__typeof__(h.open_for)){ *src, f, rate, atomic_load(&rx.buffer_us) };
    h.song_epoch = epoch;
    h.said_cant = false;
    pthread_mutex_lock(&rx.cfg_mu);
    rx.cfg.ahead = (uint32_t)ahead;
    rx.cfg.dacs = dacs;
    pthread_mutex_unlock(&rx.cfg_mu);
    h.s_max_packet = mp;
    h.s_ppc = ppc;
    h.s_cycle_us = cyc;
    atomic_store(&rx.cycle_us, cyc);
    set_cfg(true, true, gen, f, rate);
    fprintf(stderr, "eta-rx: stream %u: format 0x%02x at %u Hz, max_packet %u, %u packets per %u us cycle\n", gen, f, rate, mp, ppc, cyc);
    go(STREAMING);
ok:
    if (!wait_for(applied)) return true;   /* SPEC 7.3: once its sound is accepted. The sender asks again */
    eta_ctrl_begin(out, sizeof out, ETA_T_OPEN_OK, h.epoch);
    ADD(ETA_TAG_GENERATION, g, 2);
    if ((c = get_cfg()).ahead) {
        uint8_t af[4];
        eta_put32(af, c.ahead);
        ADD(ETA_TAG_AHEAD_FRAMES, af, 4);
    }
    send_to(src);
    return true;
}

static const char *apply_output(char ids[][64], int n);
static const char *apply_buffer(uint32_t us);

/* Revision 1.8 SET PAIR_ID: a paired sender lets in a sender heard lately, by its DEVICE_ID. */
static const char *apply_pair(const uint8_t *id, const char *by)
{
    int i = 0;
    while (i < h.nseen && !(h.seen[i].has_id && !memcmp(h.seen[i].id, id, ETA_DEVID_LEN))) i++;
    if (i == h.nseen) return "unknown sender";
    if (pair(&h.seen[i].a, h.seen[i].id, h.seen[i].has_host ? h.seen[i].host : NULL, h.seen[i].name) < 0)
        return "already 8 senders paired: unpair one first";
    fprintf(stderr, "eta-rx: paired %s, allowed by %s\n", h.seen[i].name[0] ? h.seen[i].name : "a sender", by[0] ? by : "a paired sender");
    return NULL;
}

static void on_ctrl(const uint8_t *b, size_t len, const rx_addr *src)
{
    eta_ctrl_hdr ch;
    eta_tlv_index t;
    if (eta_ctrl_hdr_read(b, len, &ch) || eta_tlv_index_build(b, len, &t) < 0) return;
    const uint8_t *id = ch.type == ETA_T_HELLO ? devid_of(&t) : NULL, *host = ch.type == ETA_T_HELLO ? hostid_of(&t) : NULL;
    char nm[64] = { 0 };
    if (ch.type == ETA_T_HELLO && t.v[ETA_TAG_NAME]) memcpy(nm, t.v[ETA_TAG_NAME], t.n[ETA_TAG_NAME] < sizeof nm - 1 ? t.n[ETA_TAG_NAME] : sizeof nm - 1);
    int pi = ch.type == ETA_T_HELLO ? rx_peers_match_hello(&h.pt, src, id) : rx_peers_by_addr(&h.pt, src);
    if (pi >= 0 && src->udp && rx_addr_same(src, &h.pt.p[pi].a)) {   /* answer the port it last used */
        h.pt.p[pi].a.in6.sin6_port = src->in6.sin6_port;
        if (rx_addr_same(src, &h.peer)) h.peer.in6.sin6_port = src->in6.sin6_port;
    }
    /* A HELLO there was answered, so the sender goes on with PROBE and OPEN. NOT_PAIRED would make it give up (SPEC 9.1): while the
     * sound still comes the old way its OPEN isn't answered, and it asks again. */
    if (pi < 0 && h.second.on && rx_addr_same(src, &h.second.from) && (ch.type == ETA_T_PROBE || ch.type == ETA_T_OPEN) &&
        (pi = rx_peers_match_hello(&h.pt, src, h.second.id)) >= 0) {
        h.second.from = *src;
        h.second.at = rx_mono();
        if (ch.type == ETA_T_OPEN) {
            if (plays_there(pi)) return;
            second_takes_over(pi);
        }
    }
    bool asks = ch.type == ETA_T_HELLO || ch.type == ETA_T_PROBE || ch.type == ETA_T_OPEN;
    bool fresh = ch.type == ETA_T_HELLO && saw(src, &t);
    int same = h.paired && pi < 0 && id ? rx_peers_by_host(&h.pt, host) : -1;
    if (kept_out(id)) same = -1;
    if (rx.pair_all && ch.type == ETA_T_HELLO && h.paired && pi < 0 && same < 0 && !kept_out(id)) {   /* revision 1.12 */
        if ((pi = pair(src, id, host, nm)) >= 0) caps_to_all();
    }
    if (same >= 0) {   /* revision 1.8: a new sender on a computer already paired pairs by itself (SPEC 11.3) */
        char was[64];
        snprintf(was, sizeof was, "%s", h.pt.p[same].name);
        if ((pi = pair(src, id, host, nm)) >= 0) {
            fprintf(stderr, "eta-rx: paired %s: same computer as %s\n", nm[0] ? nm : "a sender", was[0] ? was : "a paired sender");
            caps_to_all();   /* it leaves the others' waiting lists */
        }
    } else if (fresh && h.paired && pi < 0) {
        caps_to_all();   /* revision 1.8: tell the paired senders someone is waiting (CAPS WAITING) */
    }
    if (pi < 0 && (h.paired || kept_out(id))) {
        if (asks) send_error(src, ETA_ERR_NOT_PAIRED, "not paired with this sender");
        return;
    }
    bool active = h.paired && rx_addr_same(src, &h.peer);
    if (active && h.st == STREAMING && get_cfg().ahead && ch.epoch != h.song_epoch) end_stream_idle();   /* it started again and doesn't know this stream */
    switch (ch.type) {
    case ETA_T_HELLO: {
        uint8_t vers[256];
        int nv = eta_tlv_join(b, len, ETA_TAG_VERSIONS, vers, sizeof vers);
        if (nv <= 0) return;
        if (!memchr(vers, ETA_VERSION, (size_t)nv)) { send_error(src, ETA_ERR_UNSUPPORTED_VERSION, "no common version"); return; }
        bool was_unpaired = !h.paired;
        if (was_unpaired) pair(src, id, host, nm);   /* unpaired: the first sender to say HELLO pairs */
        else if (id && !rx_addr_same(src, &h.pt.p[pi].a) && plays_there(pi)) {   /* a cable and Wi-Fi at once (SPEC 11.8): the music goes on */
            h.second.on = true;
            h.second.from = *src;
            memcpy(h.second.id, id, ETA_DEVID_LEN);
            h.second.at = rx_mono();
        } else heard_hello(pi, src, id, host, nm);   /* paired: its address, binding and name; it may have moved */
        if (rx_addr_same(src, &h.peer)) snprintf(h.peer_name, sizeof h.peer_name, "%s", nm);
        if (was_unpaired) go(h.caps.n ? IDLE : NO_DAC);
        send_caps(src);
        break;
    }
    case ETA_T_PROBE:
        if (t.v[ETA_TAG_PROBE_SIZE] && t.n[ETA_TAG_PROBE_SIZE] == 2) {
            eta_ctrl_begin(out, sizeof out, ETA_T_PROBE_OK, h.epoch);
            ADD(ETA_TAG_PROBE_SIZE, t.v[ETA_TAG_PROBE_SIZE], 2);
            send_to(src);
        }
        break;
    case ETA_T_UPDATE: {   /* revision 1.17, SPEC 7.5 */
        uint8_t is[2], at[4];
        uint32_t place = 0;
        if (pi < 0 || !h.pt.p[pi].has_id || !update_message(h.pt.p[pi].id, h.st == STREAMING || h.hold_n || song_on(), b, len, rx_mono(), is, &place)) break;
        eta_ctrl_begin(out, sizeof out, ETA_T_UPDATE_STATE, h.epoch);
        ADD(ETA_TAG_UPDATE_RESULT, is, 2);
        eta_put32(at, place);
        if (is[0] == ETA_UPD_RECEIVING) ADD(ETA_TAG_UPDATE_PLACE, at, 4);
        send_to(src);
        break;
    }
    case ETA_T_OPEN:
        if (update_busy(rx_mono())) { send_error(src, ETA_ERR_BUSY, "the receiver is being updated"); break; }
        if ((h.st == STREAMING || h.hold_n) && !active) {   /* one stream at a time; the held OPEN is the active sender's next one */
            if (!t.v[ETA_TAG_TAKEOVER] || pi < 0) {   /* the first sender to play keeps the DAC */
                send_error(src, ETA_ERR_BUSY, "playing from another sender");
                break;
            }
            const char *why;
            int e = open_wrong(&t, src, &why);
            if (e) {   /* it can't play here: no reason to end the other's stream */
                if (e > 0) send_error(src, (uint16_t)e, why);
                break;
            }
            /* SPEC 1.7: newest audio wins. End the stream as if its sender had sent CLOSE, and say why. */
            rx_cfg c = get_cfg();
            set_cfg(c.open, false, c.gen, c.fmt, c.rate);
            go(IDLE);
            rx_addr old = h.peer;
            *told(&old) = 0;   /* not rate-limited away: it would go on sending */
            send_error(&old, ETA_ERR_TAKEN_OVER, "another sender started playing");
            fprintf(stderr, "eta-rx: %s took over from %s\n", h.pt.p[pi].name[0] ? h.pt.p[pi].name : "a sender", h.peer_name[0] ? h.peer_name : "the other sender");
        }
        if (!active && pi >= 0) set_active(pi);
        h.hold_n = 0;
        if ((h.st == IDLE || h.st == STREAMING || h.st == NO_DAC) && !on_open(&t, src, ch.epoch) && len <= sizeof h.hold) {
            memcpy(h.hold, b, len);
            h.hold_n = len;
            h.hold_from = *src;
        }
        break;
    case ETA_T_CLOSE: {
        rx_cfg c = get_cfg();
        if (active && h.st == STREAMING && t.v[ETA_TAG_GENERATION] && t.n[ETA_TAG_GENERATION] == 2 &&
            eta_get16(t.v[ETA_TAG_GENERATION]) == c.gen) {
            set_cfg(true, false, c.gen, c.fmt, c.rate);   /* stop accepting; the polling thread plays out ~20 ms */
            h.open_for.rate = 0;
            go(IDLE);
            if (rx.verify) h.verify_done_at = rx_mono() + 100 * MS;
        }
        break;
    }
    case ETA_T_SET: {   /* SPEC 7.4: a paired sender changes our buffer level or device */
        if (pi < 0 || !rx.remote_control) break;
        const char *err = NULL;
        if (t.v[ETA_TAG_BUFFER_US] && t.n[ETA_TAG_BUFFER_US] == 4) err = apply_buffer(eta_get32(t.v[ETA_TAG_BUFFER_US]));   /* revision 1.12 */
        else if (t.v[ETA_TAG_BUFFER_MS] && t.n[ETA_TAG_BUFFER_MS] == 2) err = apply_buffer(eta_get16(t.v[ETA_TAG_BUFFER_MS]) * 1000u);
        if (!err && t.v[ETA_TAG_OUTPUT_ID]) {   /* revision 1.10: up to 4, in order; the first leads */
            char ids[RX_MAX_DACS][64];
            int n = 0;
            size_t off = ETA_CTRL_HDR;
            uint8_t tag, vl;
            const uint8_t *v;
            while (!err && eta_ctrl_next_tlv(b, len, &off, &tag, &v, &vl) > 0) {
                if (tag != ETA_TAG_OUTPUT_ID) continue;
                if (!vl || vl >= 64 || n == RX_MAX_DACS) err = "at most 4 outputs, ids under 64 bytes";
                else { memcpy(ids[n], v, vl); ids[n++][vl] = 0; }
            }
            if (!err) err = apply_output(ids, n);
        }
        bool paired_one = false;
        if (!err && t.v[ETA_TAG_PAIR_ID] && t.n[ETA_TAG_PAIR_ID] == ETA_DEVID_LEN) {   /* revision 1.8 */
            err = apply_pair(t.v[ETA_TAG_PAIR_ID], h.pt.p[pi].name);
            paired_one = !err;
        }
        if (err) send_error(src, ETA_ERR_BAD_SETTING, err);
        else if (paired_one) caps_to_all();   /* the new sender learns at once; the reply to src is among them */
        else send_caps(src);   /* the reply, even when nothing changed */
        break;
    }
    case ETA_T_SYNC: {   /* revision 1.9: we are a group follower; hold the leader's lag (SPEC 10.3) */
        rx_cfg c = get_cfg();
        if (!active || c.ahead || h.st != STREAMING || !t.v[ETA_TAG_GENERATION] || t.n[ETA_TAG_GENERATION] != 2 ||
            eta_get16(t.v[ETA_TAG_GENERATION]) != c.gen || !t.v[ETA_TAG_TARGET_LAG] || t.n[ETA_TAG_TARGET_LAG] != 4) break;
        int32_t ns = (int32_t)eta_get32(t.v[ETA_TAG_TARGET_LAG]);
        if (ns <= 0 || ns > 1000000000) break;   /* not a lag any receiver could hold */
        if (!c.has_target) fprintf(stderr, "eta-rx: following the group leader's lag, %.3f ms\n", ns * 1e-6);
        set_target(true, ns);
        h.target_at = rx_mono();
        break;
    }
    default:
        break;   /* ignored */
    }
}

/* ---- status socket JSON (docs/status-socket.md) ---- */

/* Names come from the network or config: valid UTF-8 kept (a sender's "Alice’s MacBook Air"), and
 * control characters and invalid bytes '?', so the JSON is always valid. */
static int jstr(char *o, size_t cap, const char *s)
{
    size_t n = 0;
    if (cap < 3) return 0;
    o[n++] = '"';
    for (; *s && n + 3 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        int k = c >= 0x80 ? eta_utf8_len((const unsigned char *)s) : 1;
        if (c == '"' || c == '\\') { o[n++] = '\\'; o[n++] = (char)c; }
        else if (c >= 0x80 && k && n + (size_t)k + 2 < cap) { memcpy(o + n, s, (size_t)k); n += (size_t)k; s += k - 1; }
        else o[n++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
    }
    o[n++] = '"';
    o[n] = 0;
    return (int)n;
}

static const char *fmt_name(eta_format f)
{
    switch (f) {
    case ETA_FMT_S16_LE: return "S16_LE";         case ETA_FMT_S24_3LE: return "S24_3LE";
    case ETA_FMT_S24_LE: return "S24_LE";         case ETA_FMT_S32_LE: return "S32_LE";
    case ETA_FMT_DSD_U32_BE: return "DSD_U32_BE"; case ETA_FMT_DSD_U32_LE: return "DSD_U32_LE";
    default: return "?";
    }
}

#define P(...) do { int k_ = snprintf(o + n, cap - n, __VA_ARGS__); if (k_ < 0 || (size_t)k_ >= cap - n) return -1; n += (size_t)k_; } while (0)
#define S(str) do { char q_[160]; jstr(q_, sizeof q_, (str)); P("%s", q_); } while (0)

static int histo_json(char *o, size_t cap, eta_histo *hg)
{
    size_t n = 0;
    eta_histo_snap hs;
    uint16_t v[4];
    eta_histo_snapshot(hg, &hs);
    eta_histo_summary(&hs, &v[0], &v[1], &v[2], &v[3]);
    P("{\"p50\":%u,\"p99\":%u,\"p999\":%u,\"max\":%u,\"count\":%llu}", v[0], v[1], v[2], v[3], (unsigned long long)hs.n);
    return (int)n;
}

/* A peer's identity fields: "id" is its DEVICE_ID hex when known, else its address (as before
 * revision 1.3); "address" is where it was last heard; "mac" is the MAC on raw Ethernet, else "". */
static int peer_fields(char *o, size_t cap, const rx_addr *a, bool has_id, const uint8_t *devid)
{
    size_t n = 0;
    char id[96], ad[96];
    rx_addr_id(a, ad, sizeof ad);
    rx_peer_id(a, has_id, devid, id, sizeof id);
    P("\"id\":\"%s\",\"address\":\"%s\",\"mac\":\"%s\"", id, ad, a->udp ? "" : ad);
    return (int)n;
}
#define PEER(a, has_id, devid) do { int k_ = peer_fields(o + n, cap - n, (a), (has_id), (devid)); if (k_ < 0) return -1; n += (size_t)k_; } while (0)

/* The active sender's table entry (for its DEVICE_ID), or NULL. */
static const rx_peer *active_peer(void)
{
    int i = h.paired ? rx_peers_by_addr(&h.pt, &h.peer) : -1;
    return i < 0 ? NULL : &h.pt.p[i];
}

static int build_status(char *o, size_t cap)
{
    size_t n = 0;
    rx_snap s = get_snap();
    rx_cfg c = get_cfg();
    P("{\"ok\":true,\"version\":1,\"role\":\"receiver\",\"uptime_s\":%.1f,\"state\":\"%s\",\"buffer_ms\":%g,\"buffer_min_ms\":%g,\"name\":", (double)(rx_mono() - h.start_ns) * 1e-9, stname[h.st],
      atomic_load(&rx.buffer_us) / 1000.0, smallest_us() / 1000.0);
    S(h.name);
    static const char *const modename[] = { [MODE_SLEEP] = "sleep", [MODE_BUSY] = "busy", [MODE_AUTO] = "auto" };
    P(",\"mode\":\"%s\",\"realtime\":%s,\"realtime_reason\":", modename[rx.mode], rx.busy ? "true" : "false");
    S(rx.busy_reason);
    P(",\"interface\":");
    S(rx.ifname);
    P(",\"mtu\":%u,\"udp\":%s,\"net_collect\":%s,\"binding\":", rx.net.mtu, rx.net.udp_fd >= 0 ? "true" : "false", atomic_load(&rx.collect) ? "true" : "false");
    if (h.paired) P("\"%s\"", h.peer.udp ? "udp" : "raw"); else P("null");
    P(",\"peer\":");
    if (h.paired) {
        const rx_peer *ap = active_peer();
        P("{");
        PEER(&h.peer, ap && ap->has_id, ap ? ap->id : NULL);
        P(",\"name\":");
        if (h.peer_name[0]) S(h.peer_name); else P("null");
        P("}");
    } else P("null");
    P(",\"senders\":[");   /* every paired sender; peer is the active one */
    for (int i = 0; i < h.pt.n; i++) {
        const rx_peer *p = &h.pt.p[i];
        P("%s{", i ? "," : "");
        PEER(&p->a, p->has_id, p->id);
        P(",\"name\":");
        if (p->name[0]) S(p->name); else P("null");
        P(",\"active\":%s}", rx_addr_same(&p->a, &h.peer) ? "true" : "false");
    }
    P("]");
    P(",\"dac\":{\"name\":");
    if (rx.dac_name[0]) S(rx.dac_name); else P("null");
    P(",\"output\":\"%s\",\"usb_bad\":%u},\"dacs\":[", rx.sink == &sim_sink ? "simulated" : usb_held(NULL) ? "usb" : "alsa", usb_bad());
    for (int d = 0; d < rx.ndev; d++) {   /* revision 1.10: every DAC in use, the leader first */
        bool on = h.st == STREAMING && s.cfg_seq == c.seq && c.dacs >> d & 1;
        P("%s{\"id\":", d ? "," : "");
        S(rx.dev[d]);
        P(",\"leader\":%s,\"state\":\"%s\",\"latency_us\":%d", d ? "false" : "true",
          h.st != STREAMING ? "idle" : h.away >> d & 1 ? "unplugged or in use: the leader plays alone" : !on ? "format not shared: the leader plays alone" : s.dac[d].running ? "playing" : "starting",
          (int)(atomic_load(&rx.lat_ns[d]) / 1000));
        if (d) {
            P(",\"error_ns\":");
            if (on && s.dac[d].have_err) P("%d", (int)s.dac[d].err_ns); else P("null");
            P(",\"slips\":%u,\"drops\":%u,\"repeats\":%u,\"drift_ppm\":%.1f,\"underruns\":%u,\"restarts\":%u", s.dac[d].slips, s.dac[d].drops, s.dac[d].repeats, s.dac[d].drift_ppm, s.dac[d].underruns, s.dac[d].restarts);
        }
        if (rx.sink == &sim_sink && on && s.dac[d].running) {
            P(",\"sim_play\":{\"raw_ns\":%llu,\"pos\":%.3f,\"signal\":", (unsigned long long)s.dac[d].sim_raw_ns, s.dac[d].sim_pos);
            if (rx.verify && s.verify.synced) P("%.3f}", s.dac[d].sim_pos - (double)s.verify.sig_pos0 + (double)s.verify.ts.start); else P("null}");
        }
        P("}");
    }
    P("],\"stream\":");
    if (h.st == STREAMING && s.cfg_seq == c.seq) {
        int64_t buffered = s.delay + (s.ring_level > 0 ? s.ring_level : 0);
        P("{\"generation\":%u,\"format\":\"%s\",\"rate\":%u,\"max_packet\":%u,\"packets_per_cycle\":%u,\"cycle_us\":%u,"
          "\"played_pos\":%llu,\"committed_pos\":%llu,\"output_delay_frames\":%lld,\"ring_level_frames\":%lld,"
          "\"buffered_ms\":%.2f,\"output_running\":%s}",
          c.gen, fmt_name(c.fmt), c.rate, h.s_max_packet, h.s_ppc, h.s_cycle_us, (unsigned long long)(s.committed - (uint64_t)s.delay),
          (unsigned long long)s.committed, (long long)s.delay, (long long)s.ring_level,
          c.rate ? buffered * 1000.0 / c.rate : 0.0, s.running ? "true" : "false");
    } else P("null");
    P(",\"sync\":");   /* revision 1.9 (SPEC 10.3) */
    if (h.st == STREAMING && s.have_lag) {
        P("{\"role\":\"%s\",\"lag_ns\":%d,\"slips\":%u,\"target_ns\":", c.has_target ? "follower" : "leader", (int)s.lag_ns, s.slips);
        if (c.has_target) P("%d,\"error_ns\":%d,\"can_follow\":%s}", (int)c.target_ns, (int)(s.lag_ns - c.target_ns), s.cant_follow ? "false" : "true"); else P("null,\"error_ns\":null}");
    } else P("null");
    if (rx.sink == &sim_sink && s.sim_raw_ns) {   /* the CI sync check: which test-signal frame plays at a CLOCK_MONOTONIC_RAW time */
        P(",\"sim_play\":{\"raw_ns\":%llu,\"pos\":%.3f,\"signal\":", (unsigned long long)s.sim_raw_ns, s.sim_pos);
        if (rx.verify && s.verify.synced) P("%.3f}", s.sim_pos - (double)s.verify.sig_pos0 + (double)s.verify.ts.start); else P("null}");
    }
    P(",\"net\":{\"packets_per_s\":%.1f,\"bytes_per_s\":%.1f}", h.pps, h.bps);
    P(",\"counters\":{\"packets\":%llu,\"bytes\":%llu,\"gaps\":%u,\"late\":%u,\"too_far\":%u,\"underruns\":%u,"
      "\"sw_timestamps\":%u,\"wrong_generation\":%u,\"missing_cycles\":%u}",
      (unsigned long long)s.packets, (unsigned long long)s.bytes, s.counters[C_GAPS], s.counters[C_LATE], s.counters[C_FAR],
      s.counters[C_UNDERRUN], s.counters[C_SWTS], s.counters[C_WRONGGEN], s.missing_cycles);
    P(",\"drops\":{\"stranger\":%u,\"no_stream\":%u,\"bad_header\":%u,\"short\":%u}",
      s.drop_stranger, s.drop_closed, s.drop_header, s.drop_short);
    P(",\"arrival_us\":");
    int k = histo_json(o + n, cap - n, &rx.arrival);
    if (k < 0) return -1;
    n += (size_t)k;
    P(",\"write_us\":");
    if ((k = histo_json(o + n, cap - n, &rx.write)) < 0) return -1;
    n += (size_t)k;
    P(",\"verify\":");
    if (rx.verify)
        P("{\"synced\":%s,\"checked\":%llu,\"mismatches\":%llu,\"missing\":%llu}", s.verify.synced ? "true" : "false",
          (unsigned long long)s.verify.checked, (unsigned long long)s.verify.mismatches, (unsigned long long)s.verify.missing);
    else P("null");
    P("}\n");
    return (int)n;
}

/* ---- socket commands (docs/status-socket.md): status, peers, pair <id>, unpair ---- */

static int build_peers(char *o, size_t cap)
{
    size_t n = 0;
    uint64_t now = rx_mono();
    P("{\"ok\":true,\"paired\":");
    if (h.paired) {
        const rx_peer *ap = active_peer();
        P("{");
        PEER(&h.peer, ap && ap->has_id, ap ? ap->id : NULL);
        P(",\"name\":");
        S(h.peer_name);
        P("}");
    } else P("null");
    P(",\"paired_all\":[");
    for (int i = 0; i < h.pt.n; i++) {
        const rx_peer *p = &h.pt.p[i];
        P("%s{", i ? "," : "");
        PEER(&p->a, p->has_id, p->id);
        P(",\"name\":");
        S(p->name);
        P(",\"active\":%s}", rx_addr_same(&p->a, &h.peer) ? "true" : "false");
    }
    P("],\"max_paired\":%d", RX_MAX_PEERS);
    P(",\"seen\":[");
    int shown = 0;
    for (int i = 0; i < h.nseen; i++) {
        if (now - h.seen[i].last > 60000 * MS) continue;   /* heard in the last 60 s */
        bool is_peer = rx_peers_match_hello(&h.pt, &h.seen[i].a, h.seen[i].has_id ? h.seen[i].id : NULL) >= 0;
        P("%s{", shown++ ? "," : "");
        PEER(&h.seen[i].a, h.seen[i].has_id, h.seen[i].id);
        P(",\"name\":");
        S(h.seen[i].name);
        P(",\"detail\":\"\",\"status\":\"%s\",\"last_seen_s\":%.1f}",
          is_peer ? "paired" : h.pt.n == RX_MAX_PEERS ? "refused" : "available", (double)(now - h.seen[i].last) * 1e-9);
    }
    P("]}\n");
    return (int)n;
}

static int ok_reply(char *o, size_t cap, const char *err)
{
    return err ? snprintf(o, cap, "{\"ok\":false,\"error\":\"%s\"}\n", err) : snprintf(o, cap, "{\"ok\":true}\n");
}

static int build_outputs(char *o, size_t cap)
{
    size_t n = 0;
    rx_output out[16];
    int k = alsa_outputs(out, 16);
    P("{\"ok\":true,\"current\":");
    S(rx.dev[0]);
    P(",\"in_use\":[");   /* revision 1.10: every DAC in use, the leader first */
    for (int d = 0; d < rx.ndev; d++) {
        P("%s", d ? "," : "");
        S(rx.dev[d]);
    }
    P("],\"dac\":");
    if (rx.dac_name[0]) S(rx.dac_name); else P("null");
    P(",\"outputs\":[");
    for (int i = 0; i < k; i++) {
        int d = output_index(&out[i]);
        P("%s{\"id\":", i ? "," : "");
        S(out[i].id);
        P(",\"name\":");
        S(out[i].name);
        P(",\"card\":%d,\"current\":%s,\"leader\":%s,\"latency_us\":%d}", out[i].card, d >= 0 ? "true" : "false", d == 0 ? "true" : "false",
          (int)(d >= 0 ? atomic_load(&rx.lat_ns[d]) / 1000 : rx.dac_latency_ns / 1000));
    }
    P("]}\n");
    return (int)n;
}

static void release_dacs(void)
{
    for (int d = 0; d < RX_MAX_DACS; d++) rx.sink->close(d);
    h.dac_open = false;
    h.open_for.rate = 0;
}

/* Switch DACs: stop the stream, release the old devices, probe the new leader,
 * tell the sender its new formats (SPEC 7.3: CAPS whenever formats change).
 * From the status socket (`output <id> ...`) or a sender's SET (SPEC 7.4). Revision 1.10:
 * up to 4 ids, the first leads. NULL, or why not. */
static const char *apply_output(char ids[][64], int n)
{
    rx_output out[16];
    int k = alsa_outputs(out, 16);
    if (n < 1 || n > RX_MAX_DACS) return "1 to 4 outputs";
    for (int j = 0; j < n; j++) {
        int i = 0;
        while (i < k && strcmp(out[i].id, ids[j])) i++;
        if (i == k) return "unknown output (see outputs)";
        for (int m = 0; m < j; m++) if (!strcmp(ids[m], ids[j])) return "an output is listed twice";
    }
    let_go();
    release_dacs();
    char line[RX_MAX_DACS * 64] = "";
    for (int j = 0; j < n; j++) {
        snprintf(rx.dev[j], sizeof rx.dev[j], "%s", ids[j]);
        if (j) strcat(line, " ");
        strcat(line, ids[j]);
    }
    rx.ndev = n;
    apply_latencies();
    if (eta_state_save(h.output_path, line, strlen(line))) fprintf(stderr, "eta-rx: could not save the output choice\n");
    rx.sink->caps(&h.caps);
    fprintf(stderr, "eta-rx: output %s: %s, %u formats\n", line, rx.dac_name[0] ? rx.dac_name : "(no DAC)", h.caps.n);
    if (h.paired) {
        go(h.caps.n ? IDLE : NO_DAC);
        caps_to_all();
    }
    if (!h.caps.n) fprintf(stderr, "eta-rx: %s is busy or offers no usable format (retrying every second)\n", ids[0]);
    return NULL;
}

static int switch_output(const char *arg, char *o, size_t cap)
{
    char ids[RX_MAX_DACS][64];
    int n = rx_parse_devs(arg, ids, RX_MAX_DACS);
    if (n < 1) return ok_reply(o, cap, "1 to 4 outputs, space-separated");
    if (rx.sink == &sim_sink) return ok_reply(o, cap, "simulated DACs (--no-alsa): set sim_ppm instead");
    const char *err = apply_output(ids, n);
    return ok_reply(o, cap, err ? err : h.caps.n ? NULL : "switched; the device is busy or offers no usable format (retrying every second)");
}

/* SPEC 1.4: a new buffer level. Saved; senders hear it in CAPS; a running stream ends
 * (as T_IDLE) so the next one starts at the new level instead of drifting there slowly. */
static const char *apply_buffer(uint32_t us)
{
    if (us < smallest_us()) return smallest_us() < 10000 ? "this receiver's smallest buffer is 1 ms" : "this receiver's smallest buffer is 10 ms: less needs busy mode";
    if (us > ETA_BUFFER_MAX_MS * 1000) return "buffer must be at most 500 ms";
    if (us == atomic_load(&rx.buffer_us)) return NULL;
    atomic_store(&rx.buffer_us, us);
    char v[16];
    int n = snprintf(v, sizeof v, "%g", us / 1000.0);
    if (eta_state_save(h.buffer_path, v, (size_t)n)) fprintf(stderr, "eta-rx: could not save the buffer level\n");
    fprintf(stderr, "eta-rx: buffer level %g ms\n", us / 1000.0);
    if (h.st == STREAMING) end_stream_idle();
    if (h.paired) caps_to_all();
    return NULL;
}

static int set_buffer(const char *arg, char *o, size_t cap)
{
    uint32_t us = eta_buffer_parse(arg);
    return ok_reply(o, cap, us ? apply_buffer(us) : "buffer must be 10..500 ms, or 1 to 10 in busy mode (1.5)");
}

/* Revision 1.10: `latency <id> <us>`, one DAC's latency past its driver (overriding dac_latency_us).
 * Saved. A follower DAC plays its latency difference to the leader early; the leader's goes into group sync. */
static int set_latency(const char *arg, char *o, size_t cap)
{
    char id[64], *end;
    size_t l = strcspn(arg, " ");
    if (!l || l >= sizeof id || !arg[l]) return ok_reply(o, cap, "usage: latency <id> <us>");
    long us = strtol(arg + l + 1, &end, 10);
    if (end == arg + l + 1 || *end || us < -100000 || us > 100000) return ok_reply(o, cap, "latency must be -100000..100000 us");
    memcpy(id, arg, l);
    id[l] = 0;
    int i = 0;
    while (i < h.nlat && strcmp(h.lat[i].id, id)) i++;
    if (i == h.nlat) {
        if (h.nlat == 16) return ok_reply(o, cap, "at most 16 latencies kept");
        h.nlat++;
    }
    snprintf(h.lat[i].id, sizeof h.lat[i].id, "%s", id);
    h.lat[i].us = (int32_t)us;
    char b[16 * 80];
    size_t n = 0;
    for (int j = 0; j < h.nlat; j++) n += (size_t)snprintf(b + n, sizeof b - n, "%s %d\n", h.lat[j].id, (int)h.lat[j].us);
    if (eta_state_save(h.latency_path, b, n)) return ok_reply(o, cap, "could not save the latency");
    apply_latencies();
    fprintf(stderr, "eta-rx: %s latency %ld us\n", id, us);
    return ok_reply(o, cap, NULL);
}

static void load_latencies(void)
{
    char b[16 * 80 + 1];
    ssize_t n = eta_state_load(h.latency_path, b, sizeof b - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *line = strtok(b, "\n"); line && h.nlat < 16; line = strtok(NULL, "\n")) {
        char *sp = strchr(line, ' ');
        if (!sp || sp == line || sp - line >= 64) continue;
        *sp = 0;
        snprintf(h.lat[h.nlat].id, sizeof h.lat[h.nlat].id, "%s", line);
        h.lat[h.nlat++].us = (int32_t)strtol(sp + 1, NULL, 10);
    }
}

static int handle_cmd(const char *cmd, char *o, size_t cap)
{
    if (!strncmp(cmd, "latency ", 8)) return set_latency(cmd + 8, o, cap);
    if (!strncmp(cmd, "buffer ", 7)) return set_buffer(cmd + 7, o, cap);
    if (!strcmp(cmd, "outputs")) return build_outputs(o, cap);
    if (!strncmp(cmd, "output ", 7)) return switch_output(cmd + 7, o, cap);
    if (!strcmp(cmd, "status")) return build_status(o, cap);
    if (!strcmp(cmd, "peers")) return build_peers(o, cap);
    if (!strcmp(cmd, "unpair")) {   /* every sender */
        if (unlink(h.peer_path) && errno != ENOENT) return ok_reply(o, cap, "could not remove the pairing file");
        stop_stream();
        h.hold_n = 0;
        h.paired = false;
        h.pt.n = 0;
        memset(h.out, 0, sizeof h.out);
        memset(&h.peer, 0, sizeof h.peer);
        h.peer_name[0] = 0;
        set_cfg(false, false, 0, 0, 0);   /* the polling thread stops accepting audio from the old peers */
        go(UNPAIRED);
        fprintf(stderr, "eta-rx: unpaired every sender from the status socket\n");
        return ok_reply(o, cap, NULL);
    }
    if (!strncmp(cmd, "unpair ", 7)) {   /* one sender */
        int i = rx_peers_by_text(&h.pt, cmd + 7);   /* DEVICE_ID hex or address */
        if (i < 0) return ok_reply(o, cap, "not a paired device");
        bool was_active = rx_addr_same(&h.pt.p[i].a, &h.peer);
        rx_peers was = h.pt;
        rx_peers_del(&h.pt, i);
        if (save_peers()) {   /* it would be back after a restart: nothing changes */
            h.pt = was;
            return ok_reply(o, cap, "could not save the pairing file");
        }
        if (was.p[i].has_id) {
            memcpy(h.out[h.n_out], was.p[i].id, ETA_DEVID_LEN);
            h.n_out = (h.n_out + 1) % RX_MAX_PEERS;
        }
        fprintf(stderr, "eta-rx: unpaired %s from the status socket (%d paired)\n", cmd + 7, h.pt.n);
        if (was_active) {
            stop_stream();
            h.hold_n = 0;   /* a held OPEN is the active sender's */
            if (h.pt.n) {
                set_active(0);
                if (h.st == STREAMING) go(h.caps.n ? IDLE : NO_DAC);
            } else {
                h.paired = false;
                memset(&h.peer, 0, sizeof h.peer);
                h.peer_name[0] = 0;
                set_cfg(false, false, 0, 0, 0);
                go(UNPAIRED);
            }
        }
        return ok_reply(o, cap, NULL);
    }
    if (!strncmp(cmd, "pair ", 5)) {   /* add a sender; the ones already paired stay */
        int i = 0;   /* a sender heard lately, by DEVICE_ID hex or address */
        while (i < h.nseen && !rx_peer_is(&h.seen[i].a, h.seen[i].has_id, h.seen[i].id, cmd + 5)) i++;
        if (i == h.nseen) return ok_reply(o, cap, "unknown device");
        bool was_unpaired = !h.paired;
        if (pair(&h.seen[i].a, h.seen[i].has_id ? h.seen[i].id : NULL, h.seen[i].has_host ? h.seen[i].host : NULL, h.seen[i].name) < 0) return ok_reply(o, cap, "already 8 senders paired: unpair one first");   /* the seen entry carries the UDP port */
        if (was_unpaired) go(h.caps.n ? IDLE : NO_DAC);
        send_caps(&h.seen[i].a);   /* tell the new sender at once */
        return ok_reply(o, cap, NULL);
    }
    return ok_reply(o, cap, "unknown command");
}

/* ---- main loop ---- */

static int verify_summary(void)
{
    rx_snap s = get_snap();
    verify_t *v = &s.verify;
    bool pass = v->synced && v->checked && !v->mismatches && !v->missing;
    printf("verify: %s: %llu frames checked, %llu mismatched samples, %llu frames missing, %u gaps, %u underruns\n",
           pass ? "PASS" : "FAIL", (unsigned long long)v->checked, (unsigned long long)v->mismatches,
           (unsigned long long)v->missing, s.counters[C_GAPS], s.counters[C_UNDERRUN]);
    eta_histo_snap hs;
    uint16_t a[4];
    eta_histo_snapshot(&rx.arrival, &hs);
    eta_histo_summary(&hs, &a[0], &a[1], &a[2], &a[3]);
    printf("arrival us: p50 %u p99 %u p99.9 %u max %u\n", a[0], a[1], a[2], a[3]);
    if (!v->synced) printf("verify: never locked onto the test-signal preamble\n");
    if (!pass)   /* why: did audio arrive at all, and was it thrown away? */
        printf("receive: %llu audio packets, %u wrong generation, drops stranger %u no_stream %u bad_header %u short %u\n",
               (unsigned long long)s.packets, s.counters[C_WRONGGEN], s.drop_stranger, s.drop_closed, s.drop_header, s.drop_short);
    if (v->have_first) {
        uint16_t bps = eta_bytes_per_frame(get_cfg().fmt) / 2;
        printf("verify: first mismatch at signal frame %llu, channel %u: expected", (unsigned long long)v->first.index, v->first.channel);
        for (int i = 0; i < bps; i++) printf(" %02x", v->first.expected[i]);
        printf(", got");
        for (int i = 0; i < bps; i++) printf(" %02x", v->first.got[i]);
        printf("\n");
    }
    return pass ? 0 : 1;
}

int helper_run(const char *name, const char *state_dir, double seconds, const char *status_path, volatile int *stop)
{
    h.name = name;
    h.start_ns = h.rate_t = rx_mono();
    if (getrandom(&h.epoch, sizeof h.epoch, 0) != sizeof h.epoch) h.epoch = (uint16_t)h.start_ns;
    snprintf(h.peer_path, sizeof h.peer_path, "%s/peer", state_dir);
    snprintf(h.output_path, sizeof h.output_path, "%s/output", state_dir);
    snprintf(h.latency_path, sizeof h.latency_path, "%s/latency", state_dir);
    snprintf(h.buffer_path, sizeof h.buffer_path, "%s/buffer_ms", state_dir);
    char bv[16];
    ssize_t bl = eta_state_load(h.buffer_path, bv, sizeof bv - 1);
    if (bl > 0) {   /* a level chosen with `buffer` wins over the config file */
        bv[bl] = 0;
        bv[strcspn(bv, "\r\n")] = 0;
        uint32_t us = eta_buffer_parse(bv);
        if (us) atomic_store(&rx.buffer_us, us);
    }
    if (atomic_load(&rx.buffer_us) < smallest_us()) {   /* e.g. chosen in busy mode, which isn't running now */
        fprintf(stderr, "eta-rx: a %g ms buffer needs busy mode; using %g\n", atomic_load(&rx.buffer_us) / 1000.0, smallest_us() / 1000.0);
        atomic_store(&rx.buffer_us, smallest_us());
    }
    char ob[RX_MAX_DACS * 64 + 1], od[RX_MAX_DACS][64];
    ssize_t ol = eta_state_load(h.output_path, ob, sizeof ob - 1);
    if (ol > 0 && rx.sink != &sim_sink) {   /* DACs chosen with `output` win over the config file */
        ob[ol] = 0;
        int n = rx_parse_devs(ob, od, RX_MAX_DACS);
        if (n > 0) {
            memcpy(rx.dev, od, sizeof od);
            rx.ndev = n;
        }
    }
    snprintf(h.conf_dev, sizeof h.conf_dev, "%s", rx.alsa_config);
    load_latencies();
    apply_latencies();
    char idpath[512], hex[2 * ETA_DEVID_LEN + 1];
    snprintf(idpath, sizeof idpath, "%s/device_id", state_dir);
    int ir = eta_device_id(idpath, h.devid);   /* on failure the ID is still random, just not kept */
    eta_devid_hex(h.devid, hex);
    fprintf(stderr, "eta-rx: device id %s%s%s\n", hex, ir ? ": could not save it in " : "", ir ? idpath : "");
    load_peers();
    if (h.paired) set_cfg(false, false, 0, 0, 0);
    rx.sink->caps(&h.caps);
    apply_latencies();   /* again: direct USB output names "hw:0" by its id */
    h.st = !h.paired ? UNPAIRED : h.caps.n ? IDLE : NO_DAC;
    fprintf(stderr, "eta-rx: %s on %s, mtu %u, output %s%s%s, %u formats; %s\n", name, rx.ifname, rx.net.mtu, rx.sink->name,
            rx.dac_name[0] ? " " : "", rx.dac_name, h.caps.n, stname[h.st]);
    if (status_open(status_path)) fprintf(stderr, "eta-rx: warning: no status socket at %s\n", status_path);
    /* Paired from a previous run: our formats are new to the sender (SPEC 7.3: CAPS whenever formats change),
     * e.g. after a DAC swap and restart. Tell it now rather than waiting for a HELLO. */
    if (h.paired) caps_to_all();   /* a UDP peer's port is learned from its next packet */

    uint64_t heard = 0;   /* when the last control packet came */
    while (!*stop) {
        uint64_t now = rx_mono();
        uint32_t tail = atomic_load_explicit(&rx.q.tail, memory_order_relaxed);
        while (tail != atomic_load_explicit(&rx.q.head, memory_order_acquire)) {
            __typeof__(rx.q.slot[0]) *sl = &rx.q.slot[tail % RX_CTRLQ];
            on_ctrl(sl->data, sl->len, &sl->src);
            heard = now;
            atomic_store_explicit(&rx.q.tail, ++tail, memory_order_release);
        }
        rx_snap s = get_snap();
        if (now - h.rate_t >= 1000 * MS) {   /* network rate over the last second */
            double dt = (double)(now - h.rate_t) * 1e-9;
            h.pps = (double)(s.packets - h.rate_packets) / dt;
            h.bps = (double)(s.bytes - h.rate_bytes) / dt;
            h.rate_packets = s.packets;
            h.rate_bytes = s.bytes;
            h.rate_t = now;
        }
        rx_cfg c = get_cfg();
        bool fresh = s.cfg_seq == c.seq;   /* the polling thread has applied the latest settings */
        /* signed: the polling thread may have stamped last_audio_ns after `now` was read (a new stream does at
         * once); unsigned, that wrapped to a huge gap and ended fresh streams at random ("no audio for 2 s") */
        if (h.st == STREAMING && fresh && (int64_t)(now - s.last_audio_ns) > (int64_t)ETA_RX_IDLE_TIMEOUT_NS) {   /* SPEC 12.3 T_IDLE */
            fprintf(stderr, "eta-rx: no audio for 2 s\n");
            end_stream_idle();
            h.open_for.rate = 0;
        }
        /* No sound since the sender asked at its other address: it has moved there. */
        if (h.second.on && h.st == STREAMING && fresh && s.arrived_ns <= h.second.at && (int64_t)(now - s.arrived_ns) >= (int64_t)PATH_QUIET_NS) {
            int i = rx_peers_match_hello(&h.pt, &h.second.from, h.second.id);
            if (i >= 0 && rx_addr_same(&h.pt.p[i].a, &h.peer)) second_takes_over(i); else h.second.on = false;
        }
        /* Let other players on this machine use the DAC between streams. */
        if (!rx.hog && h.dac_open && h.st != STREAMING && (int64_t)(now - h.idle_at) > (int64_t)DAC_RELEASE_NS) {
            release_dacs();
            fprintf(stderr, "eta-rx: idle: DAC released\n");
        }
        /* signed, like T_IDLE above: a SYNC handled after `now` was read stamps target_at later than it */
        if (c.has_target && (int64_t)(now - h.target_at) > (int64_t)(2000 * MS)) {   /* the sender stopped sending SYNC: we lead, or play alone */
            fprintf(stderr, "eta-rx: no SYNC for 2 s; no longer following a group leader\n");
            set_target(false, 0);
        }
        if (s.cant_follow && fresh && c.has_target && h.st == STREAMING && !h.said_cant) {
            h.said_cant = true;
            fprintf(stderr, "eta-rx: can't follow: this DAC's latency of %.3f ms leaves too little of the leader's %.3f ms; it plays on at its own lag\n",
                    atomic_load(&rx.lat_ns[0]) * 1e-6, c.target_ns * 1e-6);
        }
        if (h.hold_n && settled()) {   /* the stream before has ended: now the next */
            uint8_t b[sizeof h.hold];
            size_t n = h.hold_n;
            h.hold_n = 0;
            memcpy(b, h.hold, n);
            on_ctrl(b, n, &h.hold_from);
            continue;
        }
        if (now >= h.next_mind) { ahead_mind(song_on()); h.next_mind = now + (song_on() ? 100 : 5) * MS; }
        if (h.paired && now >= h.next_status && (fresh || h.st != STREAMING)) {
            send_status(&s);
            h.next_status = now + 100 * MS;
        }
        for (int d = 1; d < rx.ndev; d++) if (alsa_lost(d)) {   /* the music goes on without it */
            fprintf(stderr, "eta-rx: %s was unplugged\n", rx.dev[d]);
            rx.sink->close(d);
            h.away |= (uint8_t)(1u << d);   /* until it is listed again, below */
            set_dacs(get_cfg().dacs & (uint8_t)~(1u << d));
        }
        bool unplugged = alsa_lost(0);
        if (h.caps.n && (usb_lost() || unplugged)) {
            fprintf(stderr, "eta-rx: the DAC stopped\n");
            if (h.paired) dac_lost();
            else h.caps.n = 0;
            if (unplugged) release_dacs();
        }
        if (!h.caps.n && now >= h.next_dac_try) {   /* no DAC (absent or busy): retry every second (SPEC 12.3) */
            h.next_dac_try = now + 1000 * MS;
            rx.sink->caps(&h.caps);
            if (h.caps.n) {
                apply_latencies();   /* its name may have changed, as at the start */
                fprintf(stderr, "eta-rx: DAC found: %s, %u formats\n", rx.dac_name, h.caps.n);
                if (h.st == NO_DAC) {
                    go(IDLE);
                    caps_to_all();   /* SPEC 12.2: NO_DAC + DAC found -> send CAPS */
                }
            }
        }
        if (rx.sink != &sim_sink && now >= h.next_outputs) {   /* SPEC 1.5: a device came or went: */
            h.next_outputs = now + 2000 * MS;                   /* the paired senders' DAC lists follow */
            if (h.st != STREAMING && fresh && !s.running) rx.sink->delay(0, NULL);   /* a DAC we hold: the polling thread only sees it go while it plays */
            rx_output o[8];
            int k = alsa_outputs(o, 8);
            uint64_t x = 1469598103934665603ULL;
            for (int i = 0; i < k; i++)
                for (const char *c = o[i].id; *c; c++) x = (x ^ (uint8_t)*c) * 1099511628211ULL;
            if (h.outputs_hash && x != h.outputs_hash) {
                fprintf(stderr, "eta-rx: playback devices changed (%d now)\n", k);
                if (h.caps.n && !h.dac_open) {   /* one we don't hold may be the one that went, or another has its place */
                    rx.sink->caps(&h.caps);
                    apply_latencies();
                }
                h.open_for.rate = 0;   /* a DAC beside the leader may be one that is back */
                if (!h.caps.n && h.st == IDLE) dac_lost(); else caps_to_all();   /* SPEC 12.2: IDLE + DAC lost -> NO_DAC */
            }
            h.outputs_hash = x;
            for (int i = 0, d; i < k && h.st == STREAMING; i++)   /* a follower DAC that was away joins the stream */
                if ((d = output_index(&o[i])) > 0 && h.away >> d & 1 && join(d, c.fmt, c.rate)) set_dacs(get_cfg().dacs | (uint8_t)(1u << d));
        }
        if (now >= h.next_port) {   /* a USB network adapter that is back is a new port, and the sockets are the old one's */
            h.next_port = now + 1000 * MS;
            unsigned port = if_nametoindex(rx.ifname);
            if (port && port != (unsigned)rx.net.ifindex && h.st != STREAMING) {   /* songs sent ahead play to their end first */
                fprintf(stderr, "eta-rx: %s is a new port: starting again\n", rx.ifname);   /* the service does that, with eta-tune */
                break;
            }
        }
        status_serve(handle_cmd);
        if (rx.dnssd) dnssd_announce(h.name, rx.ifname, h.devid, rx.net.udp_fd >= 0, true);   /* re-registers only on a change or after an error */
        dnssd_poll();
        if (h.verify_done_at && now >= h.verify_done_at) break;
        if (seconds > 0 && now - h.start_ns >= (uint64_t)(seconds * 1e9)) break;
        bool update = update_busy(now);   /* one piece at a time, each after the last one's answer */
        struct timespec ts = { 0, (long)(now - heard >= 1000 * MS ? NAP_NS : update ? NAP_UPDATE_NS : NAP_BUSY_NS) };
        nanosleep(&ts, NULL);
    }
    dnssd_stop();
    return rx.verify ? verify_summary() : 0;
}
