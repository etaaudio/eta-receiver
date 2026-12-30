/* The receiver itself (helper.c, poll.c, alsa_out.c, ahead.c, both threads) with pretend DACs and no network: what an OPEN does to the
 * stream that is open. The DACs' memory is as large as their buffer: AddressSanitizer sees a sample too many. SPDX-License-Identifier: MIT */
#define PRETEND_ALSA_ONLY
#include "test_alsa_out.c"
#include "eta_timeline.h"
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

#define MS 1000000ull
/* Waits until it is so. 10 s is for a busy machine: only a fault takes that long. */
#define UNTIL(x) do { for (int i_ = 0; !(x); i_++) { if (i_ == 20000) { fprintf(stderr, "test_open.c:%d: never: %s\n", __LINE__, #x); abort(); } usleep(500); } } while (0)

struct rx rx = { .cfg_mu = PTHREAD_MUTEX_INITIALIZER, .snap_mu = PTHREAD_MUTEX_INITIALIZER };
static _Atomic uint64_t later;   /* the clock is this far ahead (a_second) */
uint64_t rx_mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec + later;
}

static rx_cfg cfg(void) { pthread_mutex_lock(&rx.cfg_mu); rx_cfg c = rx.cfg; pthread_mutex_unlock(&rx.cfg_mu); return c; }
static rx_snap snap(void) { pthread_mutex_lock(&rx.snap_mu); rx_snap s = rx.snap; pthread_mutex_unlock(&rx.snap_mu); return s; }

/* ---- the network: what the senders ask goes in, one sender's sound with it, and what the receiver answers comes out ---- */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static struct { rx_addr a; size_t len; uint8_t b[256]; } in[16];
static unsigned in_h, in_t;
static struct { int who; uint16_t gen; uint32_t bpf, lead, seq; uint8_t tone; uint64_t pos, since; } plays;   /* who = 0: nobody. since: it sends 1 ms every ms from then on, as a real one does; 0: as fast as it can */
enum { ELSEWHERE = 100 };          /* who + ELSEWHERE: the same sender at its other address (Wi-Fi beside the cable) */
static struct { bool any; uint16_t code; } said[ELSEWHERE + 4][256];   /* the last of each type to each sender. A CAPS' code is how many formats it lists, a STATUS' the state */
static _Atomic bool stuck;       /* the polling thread stops where it has handed on an OPEN */
static _Atomic bool early;       /* an OPEN_OK came before the polling thread takes that sender's sound */

static rx_addr addr(int who) { return (rx_addr){ .mac = { 2, 0, 0, 0, 0, (uint8_t)who } }; }
void net_drop_admin(void) { }
void net_release(net_t *n, net_pkt *k) { (void)n; while (stuck && k->data[3] == ETA_T_OPEN) usleep(200); }
void net_wait(net_t *n, uint64_t until) { (void)n; (void)until; usleep(100); }
uint32_t net_max_packet(const net_t *n, const rx_addr *a) { (void)n; (void)a; return 1500; }
int net_next(net_t *n, net_pkt *k)
{
    (void)n;
    static uint8_t b[1500];
    int any = 1;
    pthread_mutex_lock(&mu);
    if (in_t != in_h) {
        *k = (net_pkt){ .data = in[in_t % 16].b, .len = (uint32_t)in[in_t % 16].len, .src = in[in_t % 16].a, .ts_ns = rx_mono() };
        in_t++;
    } else if (plays.who && plays.pos < (plays.since ? (rx_mono() - plays.since) / MS * 48 : rx.snap.committed + plays.lead)) {   /* the polling thread's own: no lock */
        eta_audio_hdr h = { .generation = plays.gen, .pos = plays.pos, .seq = plays.seq++, .flags = ETA_F_CYCLE_START };
        h.frames = (uint16_t)((sizeof b - ETA_AUDIO_HDR) / plays.bpf);
        if (plays.since) h.frames = 48;
        eta_audio_hdr_write(b, &h);
        memset(b + ETA_AUDIO_HDR, plays.tone, sizeof b - ETA_AUDIO_HDR);
        if (!plays.pos) b[ETA_AUDIO_HDR] = FIRST;
        *k = (net_pkt){ .data = b, .len = ETA_AUDIO_HDR + h.frames * plays.bpf, .src = addr(plays.who), .ts_ns = rx_mono() };
        plays.pos += h.frames;
    } else any = 0;
    pthread_mutex_unlock(&mu);
    return any;
}
int net_send(net_t *n, const rx_addr *dst, const uint8_t *b, size_t len)
{
    (void)n;
    eta_tlv_index t;
    assert(eta_tlv_index_build(b, len, &t) >= 0);
    if (b[3] == ETA_T_OPEN_OK && snap().cfg_seq != cfg().seq) early = true;
    int tag = b[3] == ETA_T_ERROR ? ETA_TAG_ERROR_CODE : b[3] == ETA_T_OPEN_OK ? ETA_TAG_GENERATION : 0;
    uint16_t code = b[3] == ETA_T_CAPS ? (uint16_t)(t.n[ETA_TAG_FORMATS] / 5) : b[3] == ETA_T_STATUS ? t.v[ETA_TAG_STATE][0] : tag ? eta_get16(t.v[tag]) : 0;
    pthread_mutex_lock(&mu);
    said[dst->mac[5]][b[3]].any = true;
    said[dst->mac[5]][b[3]].code = code;
    pthread_mutex_unlock(&mu);
    return 0;
}
static bool told(int who, uint8_t type, uint16_t code)   /* since the last forget() */
{
    pthread_mutex_lock(&mu);
    bool yes = said[who][type].any && said[who][type].code == code;
    pthread_mutex_unlock(&mu);
    return yes;
}
static void forget(void) { pthread_mutex_lock(&mu); memset(said, 0, sizeof said); pthread_mutex_unlock(&mu); }

/* ---- what helper.c wants besides ---- */
const sink_ops sim_sink, usb_sink;
bool usb_held(rx_output *o) { (void)o; return false; }
bool usb_lost(void) { return false; }
uint32_t usb_bad(void) { return 0; }
double sim_played(int d, uint64_t *r, uint64_t *w) { (void)d; *r = *w = 0; return 0; }
void dnssd_announce(const char *n, const char *i, const uint8_t id[ETA_DEVID_LEN], bool u, bool r) { (void)n; (void)i; (void)id; (void)u; (void)r; }
void dnssd_poll(void) { }
void dnssd_stop(void) { }
static _Atomic unsigned port = 5;     /* the network port's number */
unsigned if_nametoindex(const char *n) { (void)n; return port; }
int status_open(const char *p) { (void)p; return 0; }
static const char *_Atomic command;   /* for the status socket */
static char said_back[16384];         /* the answer to it */
static _Atomic bool agreed;           /* the answer to it: ok */
static _Atomic unsigned turns;        /* of the helper's loop */
void status_serve(int (*handle)(const char *, char *, size_t))
{
    if (command) { handle(command, said_back, sizeof said_back); agreed = !strncmp(said_back, "{\"ok\":true", 10); command = NULL; }
    turns++;
}
static bool tell(const char *c) { command = c; UNTIL(!command); return agreed; }

/* ---- the senders ---- */
static uint8_t m[256];
#define PUT(tag, p, n) eta_ctrl_add_tlv(m, sizeof m, (tag), (p), (uint8_t)(n))
static void say(int who)
{
    int n = eta_ctrl_finish(m);
    pthread_mutex_lock(&mu);
    assert(n > 0 && in_h - in_t < 16);
    in[in_h % 16].a = addr(who);
    in[in_h % 16].len = (size_t)n;
    memcpy(in[in_h++ % 16].b, m, (size_t)n);
    pthread_mutex_unlock(&mu);
}
static void hello(int who)
{
    uint8_t v = ETA_VERSION, id[ETA_DEVID_LEN] = { (uint8_t)(who % ELSEWHERE) };
    eta_ctrl_begin(m, sizeof m, ETA_T_HELLO, (uint16_t)who);
    PUT(ETA_TAG_VERSIONS, &v, 1); PUT(ETA_TAG_DEVICE_ID, id, sizeof id);
    say(who);
}
enum { TAKEOVER = 1, SONG = 2 };
static void ask(int who, uint16_t gen, eta_format f, uint32_t rate, int how)
{
    uint8_t g[2], ra[4], mp[2], cy[2], af[4], ff = (uint8_t)f, ppc = (uint8_t)eta_packets_per_cycle(rate, eta_bytes_per_frame(f), 1500 - ETA_AUDIO_HDR, 1000);
    eta_put16(g, gen); eta_put32(ra, rate); eta_put16(mp, 1500); eta_put16(cy, 1000); eta_put32(af, 10 * rate);
    eta_ctrl_begin(m, sizeof m, ETA_T_OPEN, (uint16_t)who);
    PUT(ETA_TAG_GENERATION, g, 2); PUT(ETA_TAG_FORMAT, &ff, 1); PUT(ETA_TAG_RATE, ra, 4); PUT(ETA_TAG_MAX_PACKET, mp, 2);
    PUT(ETA_TAG_PACKETS_PER_CYCLE, &ppc, 1); PUT(ETA_TAG_CYCLE_US, cy, 2);
    if (how & TAKEOVER) PUT(ETA_TAG_TAKEOVER, "", 0);
    if (how & SONG) PUT(ETA_TAG_AHEAD_FRAMES, af, 4);
    say(who);
}
static void follow(int who, uint16_t gen, uint32_t ms)   /* SYNC: another receiver leads */
{
    uint8_t g[2], lag[4];
    eta_put16(g, gen); eta_put32(lag, (uint32_t)(ms * MS));
    eta_ctrl_begin(m, sizeof m, ETA_T_SYNC, (uint16_t)who);
    PUT(ETA_TAG_GENERATION, g, 2); PUT(ETA_TAG_TARGET_LAG, lag, 4);
    say(who);
}
static void bye(int who, uint16_t gen)
{
    uint8_t g[2];
    eta_put16(g, gen);
    eta_ctrl_begin(m, sizeof m, ETA_T_CLOSE, (uint16_t)who);
    PUT(ETA_TAG_GENERATION, g, 2);
    say(who);
}
static bool plays_for(int who) { rx_cfg c = cfg(); rx_addr a = addr(who); return rx_addr_same(&c.peer, &a); }   /* the active sender, at that address */
static void probe(int who)
{
    uint8_t n[2];
    eta_put16(n, 1500);
    eta_ctrl_begin(m, sizeof m, ETA_T_PROBE, (uint16_t)who);
    PUT(ETA_TAG_PROBE_SIZE, n, 2);
    say(who);
}
static bool hear(uint8_t tone) { for (int d = 0; d < rx.ndev; d++) if (heard[d] != tone) return false; return true; }

/* After its OPEN_OK: that sender's sound, until another's. Every DAC plays it, from its first frame on. */
static void sound(int who, uint16_t gen, eta_format f, uint32_t rate, int how)
{
    static uint8_t tone;
    if (!++tone) tone++;
    for (int i = 1; !told(who, ETA_T_OPEN_OK, gen); i++) {
        assert(i < 20000);
        if (i % 400 == 0) ask(who, gen, f, rate, how);   /* T_OPEN */
        usleep(500);
    }
    from_first = false;
    pthread_mutex_lock(&mu);
    plays = (__typeof__(plays)){ .who = who, .gen = gen, .bpf = eta_bytes_per_frame(f), .lead = how & SONG ? rate : rate / 10, .tone = tone };
    pthread_mutex_unlock(&mu);
    UNTIL(hear(tone));
    rx_snap s = snap();
    assert(!s.counters[C_GAPS] && !s.counters[C_LATE] && !cfg().ahead == !(how & SONG));
    assert(!s.counters[C_UNDERRUN] || rx.buffer_us < 10000);   /* so little runs dry on a busy machine */
    assert(from_first || how & SONG);   /* a song follows on what is still queued */
}
static void play(int who, uint16_t gen, eta_format f, uint32_t rate, int how)
{
    forget();
    ask(who, gen, f, rate, how);
    sound(who, gen, f, rate, how);
}
static void a_second(void)   /* goes by while the sound plays on: each sender may be told an ERROR again (SPEC 7.3) */
{
    later += 1001 * MS;
    uint64_t t = rx_mono();
    UNTIL(snap().last_audio_ns >= t);
}

static void quiet(void)   /* nobody's sound comes any more */
{
    pthread_mutex_lock(&mu);
    plays.who = 0;
    pthread_mutex_unlock(&mu);
}

static void silence(void)   /* its sound just stops: the stream ends after T_IDLE */
{
    quiet();
    later += 2001 * MS;
    UNTIL(!cfg().open && snap().cfg_seq == cfg().seq);
}

static char dir[] = "/tmp/eta-open-XXXXXX";
static volatile int stop_;
static pthread_t threads[2];
static _Atomic bool ended;
static void *helper(void *x) { (void)x; helper_run("test", dir, 0, "", &stop_); ended = true; return NULL; }
static void begin(int dacs)
{
    rx.ndev = dacs;
    rx.net.ifindex = (int)port;
    ended = false;
    stop_ = 0;
    atomic_store(&rx.quit, false);
    pthread_create(&threads[0], NULL, helper, NULL);
    pthread_create(&threads[1], NULL, poll_main, NULL);
}
static void end(void)
{
    stop_ = 1;
    pthread_join(threads[0], NULL);
    atomic_store(&rx.quit, true);
    pthread_join(threads[1], NULL);
}

int main(void)
{
    const eta_format S16 = ETA_FMT_S16_LE, S32 = ETA_FMT_S32_LE;
    uint16_t gen = 10;
    wide = true;
    strcpy(rx.dev[0], "hw:0");
    strcpy(rx.dev[1], "hw:1");
    rx.pair_all = true;
    rx.ifname = "test";
    rx.sink = &alsa_sink;
    atomic_store(&rx.buffer_us, 50000);
    assert(mkdtemp(dir));
    int how;
    if (fork()) {   /* also after a failure, nothing stays behind */
        char f[64];
        wait(&how);
        snprintf(f, sizeof f, "%s/peer", dir); unlink(f);
        snprintf(f, sizeof f, "%s/device_id", dir); unlink(f);
        snprintf(f, sizeof f, "%s/buffer_ms", dir); unlink(f);
        snprintf(f, sizeof f, "%s/latency", dir); unlink(f);
        snprintf(f, sizeof f, "%s/peer.tmp", dir); rmdir(f);
        return rmdir(dir) || how;
    }
    assert(!ring_alloc(&rx.ring));
    ahead_alloc();
    begin(2);

    /* The DAC is unplugged before anyone was ever paired: the first sender hears that there is none (SPEC 12.2). */
    unsigned t = turns;
    UNTIL(turns != t);
    card = 0;
    later += 2001 * MS;
    t = turns;
    UNTIL(turns - t >= 3);
    hello(1);
    UNTIL(told(1, ETA_T_CAPS, 0));
    card = 1;
    later += 1001 * MS;
    UNTIL(told(1, ETA_T_CAPS, 4));
    puts("ok: a DAC unplugged before the first pairing");

    for (int who = 3; who; who--) { hello(who); UNTIL(told(who, ETA_T_CAPS, 4)); }

    /* A new song in a smaller format, and the CLOSE of the one before was lost: its frames are too large for the DACs as they are now. */
    for (int i = 0; i < 5; i++) {
        play(1, gen++, S32, 96000, 0);
        play(1, gen++, S16, 48000, 0);
    }
    puts("ok: a new format without a CLOSE");

    /* The same while this receiver follows another one: only for that stream (SPEC 10.3). */
    play(1, gen, S16, 48000, 0);
    follow(1, gen++, 60);
    UNTIL(cfg().has_target);
    play(1, gen++, S16, 48000, 0);
    assert(!cfg().has_target);
    puts("ok: a new stream follows nobody yet");

    /* A sender vanishes and the DAC, on a small buffer, runs dry: nothing comes to go on with (revision 1.12). The next stream is new and
     * keeps its first moment. */
    atomic_store(&rx.buffer_us, 9000);
    play(1, gen++, S16, 48000, 0);
    pthread_mutex_lock(&mu);
    plays.who = 0;
    pthread_mutex_unlock(&mu);
    UNTIL(!snap().ring_level);
    dry = true;
    UNTIL(!snap().running);
    silence();
    play(1, gen++, S16, 48000, 0);
    atomic_store(&rx.buffer_us, 50000);
    puts("ok: a small buffer that ran dry costs the next stream nothing");

    /* The DAC refuses what it lists: that ends the stream, and says so (SPEC 12.2 knows no STREAMING without a DAC). */
    refuses = true;
    uint64_t since = rx_mono();
    ask(1, gen++, S32, 96000, 0);
    UNTIL(told(1, ETA_T_ERROR, ETA_ERR_UNSUPPORTED_FORMAT));
    assert(!cfg().accepting);
    refuses = false;
    forget();
    ask(1, gen++, S16, 44100, 0);
    hello(1);
    UNTIL(told(1, ETA_T_CAPS, 4));
    assert(!told(1, ETA_T_ERROR, ETA_ERR_UNSUPPORTED_FORMAT) || rx_mono() - since >= 1000 * MS);   /* one ERROR a second */
    later += 5001 * MS;
    UNTIL(opened == closed);   /* hog = off: other programs may have every DAC now, the one beside it too */
    puts("ok: a format the DAC refuses");

    /* A sender that isn't let in asks every second: the others get their answers all the same. */
    play(1, gen++, S16, 48000, 0);
    a_second();
    command = "unpair 03000000000000000000000000000000";
    UNTIL(!command);
    hello(3);
    ask(2, 501, S16, 48000, 0);
    UNTIL(told(3, ETA_T_ERROR, ETA_ERR_NOT_PAIRED));
    UNTIL(told(2, ETA_T_ERROR, ETA_ERR_BUSY));
    puts("ok: an ERROR to one sender holds back no other's");

    /* Only the DAC itself refuses: known when the stream before has let go of it. Both are told, at once. */
    a_second();
    refuses = true;
    ask(2, 502, S32, 96000, TAKEOVER);
    UNTIL(told(2, ETA_T_ERROR, ETA_ERR_UNSUPPORTED_FORMAT));
    assert(told(1, ETA_T_ERROR, ETA_ERR_TAKEN_OVER) && !cfg().accepting);
    refuses = false;
    puts("ok: a takeover the DAC refuses");

    /* Another sender takes over with what this DAC can't play: the music goes on, and that sender is told why. */
    play(1, gen, S16, 48000, 0);
    a_second();
    ask(2, 500, S16, 44100, TAKEOVER);
    UNTIL(told(2, ETA_T_ERROR, ETA_ERR_UNSUPPORTED_FORMAT));
    assert(!told(1, ETA_T_ERROR, ETA_ERR_TAKEN_OVER) && cfg().accepting && cfg().gen == gen);
    puts("ok: a takeover that can't play ends nothing");

    /* Two senders with the same number: a new stream all the same. */
    play(1, 600, S16, 48000, 0);
    play(2, 600, S16, 48000, TAKEOVER);
    puts("ok: the same number from another sender");

    /* A sender on a cable and Wi-Fi says HELLO on both while it plays (SPEC 11.8): it is answered there, and the music goes on. */
    enum { WIFI = 1 + ELSEWHERE };
    play(1, gen, S16, 48000, TAKEOVER);
    for (int i = 0; i < 3; i++) {
        forget();
        hello(WIFI);
        UNTIL(told(WIFI, ETA_T_CAPS, 4));
        hello(1);
        UNTIL(told(1, ETA_T_CAPS, 4));
        a_second();
        t = turns;
        UNTIL(turns - t >= 3);
        assert(cfg().accepting && cfg().gen == gen && plays_for(1));
        assert(!told(WIFI, ETA_T_STATUS, ETA_ST_STREAMING));
    }
    puts("ok: a HELLO from the playing sender's other address moves nothing");

    /* The cable is pulled: the sender goes on over Wi-Fi at once. It asks there before the cable has been quiet for 0.5 s: never told
     * that it isn't paired, or it would give up (SPEC 9.1). */
    forget();
    quiet();
    uint64_t pulled = rx_mono();
    hello(WIFI);
    probe(WIFI);
    ask(WIFI, ++gen, S16, 48000, 0);
    UNTIL(told(WIFI, ETA_T_PROBE_OK, 0));
    sound(WIFI, gen++, S16, 48000, 0);
    assert(rx_mono() - pulled >= 500 * MS && !said[WIFI][ETA_T_ERROR].any);
    printf("ok: a move from the cable to Wi-Fi, after %d ms\n", (int)((rx_mono() - pulled) / MS));

    /* Back, and it only says HELLO: the stream on the old path ends once that is quiet, not after T_IDLE. */
    quiet();
    pulled = rx_mono();
    hello(1);
    UNTIL(!cfg().accepting);
    assert(rx_mono() - pulled >= 450 * MS && rx_mono() - pulled < 1500 * MS && plays_for(1));

    /* It stops on the one path as it should and starts on the other: nothing to wait for. */
    play(1, gen, S16, 48000, 0);
    forget();
    hello(WIFI);
    UNTIL(told(WIFI, ETA_T_CAPS, 4));
    bye(1, gen++);
    UNTIL(!cfg().accepting);
    play(WIFI, gen++, S16, 48000, 0);
    assert(!said[WIFI][ETA_T_ERROR].any);
    puts("ok: a move back, and one after a CLOSE");
    hello(1);
    a_second();
    quiet();
    bye(WIFI, (uint16_t)(gen - 1));
    UNTIL(!cfg().accepting);
    hello(1);
    UNTIL(plays_for(1));

    /* A DAC that takes long to open: its sender has given up when the OPEN_OK comes, and asks again under another number. The DACs stay
     * open for that, or it would never play (SPEC 12.2: reopen if the format changed). Nothing of the stream before is heard. */
    play(1, gen++, S16, 48000, TAKEOVER);
    int n = opened;
    forget();
    ask(1, gen, S16, 48000, 0);
    UNTIL(told(1, ETA_T_OPEN_OK, gen));
    assert(opened == n && !plays_on[0] && !plays_on[1]);
    sound(1, gen++, S16, 48000, 0);
    assert(opened == n);
    for (int i = 0; i < 7; i++) {   /* anything else opens them afresh: a CLOSE, a timeout, another buffer, sender, format or rate, a card that went or came */
        if (i == 0) { bye(1, (uint16_t)(gen - 1)); UNTIL(!cfg().accepting); }
        if (i == 1) silence();
        if (i == 2) { command = "buffer 40"; UNTIL(!command); }
        if (i == 6) for (int k = 0; k < 2; k++) { card2 = k; a_second(); a_second(); t = turns; UNTIL(turns - t >= 3); }
        n = opened;
        play(i < 3 ? 1 : 2, gen++, i < 4 ? S16 : S32, i < 5 ? 48000 : 96000, i == 3 ? TAKEOVER : 0);
        assert(opened == n + 2);
    }
    puts("ok: a slow DAC stays open for the same sender's next OPEN");

    /* The DAC beside the leader is unplugged: the music goes on without it. Back again, it joins in, and the leader never stopped. Also
     * when it was out so shortly that the list of devices never changed. */
    play(2, gen++, S32, 96000, 0);
    for (int shortly = 0; shortly < 2; shortly++) {
        n = opened;
        card2 = 0;
        UNTIL(!plays_on[1] && !(cfg().dacs & 2));
        if (!shortly) for (int k = 0; k < 3; k++) a_second();
        heard[1] = 0;
        card2 = 11;
        for (int k = 0; k < 3; k++) a_second();
        UNTIL(plays_on[1] && heard[1] == heard[0]);
        assert(opened == n + 1 && cfg().dacs == 3 && cfg().accepting && !snap().counters[C_UNDERRUN]);
    }
    puts("ok: a second DAC unplugged and back while it plays");

    /* The polling thread is held up: the DACs stay as they are until it is back, and the helper goes on with the rest. */
    forget();
    stuck = true;
    n = opened;
    ask(2, 601, S32, 96000, 0);
    UNTIL(!cfg().accepting);
    t = turns;
    UNTIL(turns - t >= 20);
    assert(opened == n && !told(2, ETA_T_OPEN_OK, 601));
    stuck = false;
    sound(2, 601, S32, 96000, 0);
    assert(!early);
    puts("ok: an OPEN waits for the polling thread, and so does its OPEN_OK");
    end();

    /* Songs sent ahead, to one DAC: the next stream starts when the last 5 ms have been played (SPEC 10.4). */
    begin(1);
    play(1, 699, S16, 48000, SONG);
    n = opened;
    play(1, 700, S16, 48000, SONG);
    assert(opened == n);
    play(1, 701, S32, 96000, 0);
    play(1, 702, S32, 96000, SONG);
    play(1, 703, S16, 48000, SONG);
    play(2, 703, S32, 96000, SONG | TAKEOVER);
    puts("ok: after a song sent ahead");

    /* Another sender waits for its turn and asks while the next song waits for that end: it isn't its turn. Unless it takes over. */
    a_second();
    forget();
    ask(2, 704, S16, 48000, SONG);
    ask(1, 800, S16, 48000, 0);
    UNTIL(told(1, ETA_T_ERROR, ETA_ERR_BUSY));
    sound(2, 704, S16, 48000, SONG);
    a_second();
    forget();
    ask(2, 705, S16, 48000, SONG);
    ask(1, 801, S32, 96000, TAKEOVER);
    sound(1, 801, S32, 96000, TAKEOVER);
    assert(told(2, ETA_T_ERROR, ETA_ERR_TAKEN_OVER));
    end();
    puts("ok: nobody else's turn between two songs");

    /* A group follower whose DAC adds more latency than its buffer has room for (SPEC 10.3). With 20 ms and 13 of them in the DAC the start
     * still fits with less queued; with 50 and 40, on a DAC that takes 5 ms at a time, it doesn't: the music goes on beside the leader's.
     * Never one start after the other. */
    begin(1);
    static const struct { const char *buffer, *latency; uint32_t lag; bool fits; } late[] = {
        { "buffer 20", "latency hw:0 13000", 20, true }, { "buffer 50", "latency hw:0 40000", 50, false }, { "buffer 50", "latency hw:0 60000", 50, false } };
    for (int i = 0; i < 3; i++) {
        silence();
        assert(tell(late[i].buffer) && tell(late[i].latency));
        forget();
        ask(1, gen, S16, 48000, 0);
        UNTIL(told(1, ETA_T_OPEN_OK, gen));
        pthread_mutex_lock(&mu);
        plays = (__typeof__(plays)){ .who = 1, .gen = gen, .bpf = 4, .tone = 1, .since = rx_mono() };
        pthread_mutex_unlock(&mu);
        UNTIL(snap().running);
        n = started;
        for (int k = 0; k < 25; k++) { follow(1, gen, late[i].lag); usleep(100000); }   /* 2.5 s: SYNC every 100 ms */
        rx_snap s = snap();
        int again = started - n - (int)s.counters[C_UNDERRUN];   /* a busy machine runs so little dry */
        fprintf(stderr, "   %s, %s: started again %d times, %.1f ms behind\n", late[i].buffer, late[i].latency, again, s.lag_ns / 1e6);
        assert(again <= 1 && s.running && cfg().accepting && cfg().has_target);
        bool fits = late[i].fits && !s.counters[C_UNDERRUN];
        if (fits) UNTIL((s = snap()).have_lag && abs(s.lag_ns - (int)(late[i].lag * MS)) < 2000000);
        assert(tell("status") && !strstr(said_back, "\"can_follow\":false") == fits);
        gen++;
    }
    assert(tell("latency hw:0 0") && tell("buffer 50"));
    puts("ok: a follower with a slow DAC doesn't start over and over");
    end();

    /* A sender is unpaired while its next song waits: that OPEN goes with it, and isn't answered later. */
    #define ONE "01000000000000000000000000000000"
    begin(1);
    play(1, 810, S16, 48000, SONG);
    a_second();
    forget();
    stuck = true;
    ask(1, 811, S16, 48000, SONG);
    UNTIL(!cfg().accepting);
    assert(tell("unpair " ONE));
    stuck = false;
    UNTIL(snap().cfg_seq == cfg().seq && snap().ended);
    t = turns;
    UNTIL(turns - t >= 20);
    assert(!told(1, ETA_T_ERROR, ETA_ERR_NOT_PAIRED) && !told(1, ETA_T_OPEN_OK, 811));
    assert(tell("pair " ONE));
    end();
    puts("ok: a sender unpaired while its next song waits");

    /* The DAC is unplugged while nothing plays: the senders hear it, and when it is back (SPEC 12.2). Held by the receiver or not. */
    begin(1);
    for (int held = 0; held < 2; held++) {
        rx.hog = held;
        play(1, gen++, S16, 48000, 0);
        silence();
        if (!held) { later += 5001 * MS; UNTIL(opened == closed); }
        card = 0;
        later += 2001 * MS;
        UNTIL(told(1, ETA_T_CAPS, 0));
        UNTIL(told(1, ETA_T_STATUS, ETA_ST_NO_DAC));
        card = 1;
        later += 1001 * MS;
        UNTIL(told(1, ETA_T_CAPS, 4));
        UNTIL(told(1, ETA_T_STATUS, ETA_ST_IDLE));
    }
    play(1, gen++, S16, 48000, 0);
    silence();
    forget();
    card = 11;   /* out and in again between two looks: what the receiver holds is gone all the same */
    later += 2001 * MS;
    UNTIL(told(1, ETA_T_CAPS, 0) || told(1, ETA_T_CAPS, 4));
    later += 1001 * MS;
    UNTIL(told(1, ETA_T_CAPS, 4));
    puts("ok: a DAC unplugged while nothing plays");

    /* Another DAC in its place: its own formats. */
    rx.hog = false;
    later += 5001 * MS;
    UNTIL(opened == closed);
    card = 2;
    later += 2001 * MS;
    UNTIL(told(1, ETA_T_CAPS, 1));
    puts("ok: another DAC in its place");

    end();

    /* One sender unpaired. If that can't be saved nothing changes, or it would be back after a restart: here a folder is in the way. */
    card = 1;
    begin(1);
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s/peer.tmp", dir);
    play(1, gen, S16, 48000, 0);
    assert(!mkdir(tmp, 0700));
    assert(!tell("unpair " ONE) && !rmdir(tmp));
    a_second();
    assert(cfg().accepting && cfg().gen == gen);
    gen++;
    assert(tell("unpair " ONE) && !cfg().accepting);   /* still there to unpair */
    puts("ok: a sender unpaired, or not if that can't be saved");

    /* The only one: it stays out as well, until someone lets it in (SPEC 11.3), and the next one that comes pairs. */
    assert(tell("unpair"));
    hello(1);
    UNTIL(told(1, ETA_T_STATUS, ETA_ST_IDLE));
    later += 1001 * MS;   /* one ERROR a second */
    assert(tell("unpair " ONE));
    forget();
    hello(1);
    UNTIL(told(1, ETA_T_ERROR, ETA_ERR_NOT_PAIRED));
    assert(!told(1, ETA_T_CAPS, 4));
    hello(2);
    UNTIL(told(2, ETA_T_CAPS, 4));
    assert(tell("pair " ONE) && told(1, ETA_T_CAPS, 4));
    assert(tell("unpair " ONE) && tell("unpair"));   /* every one: all start anew */
    forget();
    hello(1);
    UNTIL(told(1, ETA_T_CAPS, 4));
    end();
    puts("ok: the only sender unpaired stays out, and is let in again");

    /* A USB network adapter out and in again: a new port to Linux. The receiver ends, for its service to start it on that one, but only
     * once the port is there and the music that has arrived has played. */
    card = 1;
    begin(1);
    play(1, gen++, S16, 48000, 0);
    for (int gone = 0; gone < 2; gone++) {
        port = gone ? 0 : 9;
        if (gone) silence();
        later += 1001 * MS;
        t = turns;
        UNTIL(turns - t >= 3 || ended);
        assert(!ended);
    }
    port = 9;
    later += 1001 * MS;
    UNTIL(ended);
    end();
    puts("ok: a network port that is back as another one");

    for (int d = 0; d < 2; d++) alsa_sink.close(d);
    assert(opened == closed);
    return 0;
}
