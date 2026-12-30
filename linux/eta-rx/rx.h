/* eta-rx shared state (design items 17-25). SPDX-License-Identifier: MIT
 *
 * Two threads. The polling thread owns the packet ring, the receive ring and
 * the output; it makes no system calls in busy mode. The helper thread owns
 * the state machine and every send. They talk through:
 *   rx.cfg  helper -> poll   stream settings, under cfg_mu
 *   rx.snap poll -> helper   positions and counters, under snap_mu
 *   rx.q    poll -> helper   control packets, single-producer queue
 * The polling thread only ever trylocks, so it never waits on the helper. */
#ifndef RX_H
#define RX_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include "eta_ahead.h"
#include "eta_format.h"
#include "eta_histo.h"
#include "eta_proto.h"
#include "eta_sync.h"
#include "eta_testsignal.h"
#include "eta_tuning.h"

#define RX_MAX_PEERS   8   /* paired senders; one streams at a time */
#define RX_MAX_RATE    1411200                                   /* DSD1024 word rate */
#define RX_MAX_BPF     8
#define RX_RING_FRAMES (RX_MAX_RATE / 1000 * ETA_RX_RING_MS)
#define RX_CTRLQ       64
#define RX_MAX_DACS    4   /* revision 1.10: DACs playing at once; the first leads (SPEC 10.1) */
#define ETA_UDP_PORT   47111   /* SPEC 2.5, until registered */
#define ETA_UDP_HEADERS 48     /* IPv6 + UDP: off max_packet on the UDP binding */

uint64_t rx_mono(void);

/* ---- net.c: raw Ethernet (AF_PACKET + TPACKET_V2 ring) and UDP (SPEC 2.5) ---- */

/* A peer's address on either binding. Identity is the MAC, or the link-local
 * IPv6 address + interface; the UDP port only says where to send. */
typedef struct {
    bool udp;
    uint8_t mac[6];             /* raw */
    struct sockaddr_in6 in6;    /* udp: address, scope id, port */
} rx_addr;

bool        rx_addr_same(const rx_addr *a, const rx_addr *b);
const char *rx_addr_id(const rx_addr *a, char *out, size_t cap);   /* "aa:bb:..." or "udp:[fe80::1%wlan0]" */
int         rx_addr_parse(const char *id, rx_addr *a);              /* 0 or -1 */

/* ---- peers.c: the paired-sender table (SPEC 11, 11.1) ---- */
typedef struct {
    rx_addr a;                    /* last address and binding: sent to, and the only source accepted */
    bool has_id;                  /* its HELLO carried DEVICE_ID: known by id, and can move */
    uint8_t id[ETA_DEVID_LEN];
    bool has_host;                /* revision 1.8: its HELLO carried HOST_ID, the computer it runs on (SPEC 11.3) */
    uint8_t host[ETA_DEVID_LEN];
    char name[64];
    uint64_t told;                /* when it last got an ERROR: at most one a second to each (SPEC 7.3) */
} rx_peer;
typedef struct { rx_peer p[RX_MAX_PEERS]; int n; } rx_peers;

enum { RX_PEER_MOVED = 1, RX_PEER_SAVE = 2 };
#define RX_PEERS_FILE_MAX (RX_MAX_PEERS * 160)
int         rx_devid_parse(const char *hex, uint8_t id[ETA_DEVID_LEN]);   /* 32 hex digits: 0 or -1 */
/* For the status socket: DEVICE_ID hex when known, else the address (rx_addr_id). */
const char *rx_peer_id(const rx_addr *a, bool has_id, const uint8_t *id, char *out, size_t cap);
bool        rx_peer_is(const rx_addr *a, bool has_id, const uint8_t *id, const char *text);   /* text: hex or address */
int         rx_peers_by_addr(const rx_peers *t, const rx_addr *a);       /* index or -1 */
int         rx_peers_by_text(const rx_peers *t, const char *text);       /* hex or address */
int         rx_peers_match_hello(const rx_peers *t, const rx_addr *src, const uint8_t *id);   /* id: NULL if none */
unsigned    rx_peers_heard(rx_peers *t, int i, const rx_addr *src, const uint8_t *id);        /* RX_PEER_* */
int         rx_peers_add(rx_peers *t, const rx_addr *a, const uint8_t *id);                  /* -1 when full */
int         rx_peers_by_host(const rx_peers *t, const uint8_t *host);                       /* a peer on that computer, or -1 */
void        rx_peers_del(rx_peers *t, int i);
size_t      rx_peers_format(const rx_peers *t, char *buf, size_t cap);   /* the pairing file */
void        rx_peers_parse(rx_peers *t, const char *buf, size_t len);

/* ---- update.c: a new version for this system from a paired sender (SPEC 7.5), helper thread only ---- */
bool        update_init(const char *system, const char *key, const char *path, const char *command);   /* the config's; false: no updates */
const char *update_says(void);           /* for CAPS: "ode-os 2.5.0", or "" */
bool        update_busy(uint64_t now);   /* one is under way: no music */
bool        update_message(const uint8_t who[ETA_DEVID_LEN], bool playing, const uint8_t *b, size_t n, uint64_t now, uint8_t is[2], uint32_t *place);

/* ---- dnssd.c: DNS-SD announcement (SPEC 2.6), helper thread only ---- */
/* (Re)register when anything changed; retries after errors. A no-op when libdns_sd.so.1 isn't installed. */
void dnssd_announce(const char *name, const char *ifname, const uint8_t id[ETA_DEVID_LEN], bool udp, bool raw);
void dnssd_poll(void);   /* service the daemon connection; never blocks */
void dnssd_stop(void);

typedef struct {
    int fd, ifindex;
    int udp_fd;                 /* -1 if the UDP binding couldn't be opened */
    uint32_t mtu, next;
    uint8_t *map;
    size_t map_len;
} net_t;

typedef struct {
    const uint8_t *data;
    uint32_t len;
    rx_addr src;
    uint64_t ts_ns;
    bool hw;          /* hardware timestamp */
    void *slot;       /* ring slot; NULL for a UDP packet */
} net_pkt;

int  net_open(net_t *n, const char *ifname);
extern bool net_collect_later;
void *net_collect_main(void *ifname);   /* a thread: sets rx.collect once the polling thread collects the packets itself */
void net_drop_admin(void);
int  net_next(net_t *n, net_pkt *p);                 /* 1 = packet, 0 = none */
void net_release(net_t *n, net_pkt *p);
void net_wait(net_t *n, uint64_t until_ns);          /* sleep mode only */
int  net_send(net_t *n, const rx_addr *dst, const uint8_t *buf, size_t len);   /* helper only */
uint32_t net_max_packet(const net_t *n, const rx_addr *peer);   /* MTU, minus 48 on UDP; capped at 8,960 */

/* ---- ring.c: receive ring addressed by wire position ---- */
typedef struct ring {
    uint8_t *buf, *have;
    uint32_t cap;
    uint16_t bpf;
    eta_format f;
    uint64_t base;    /* next position to hand to the leader DAC = committed_pos */
    uint64_t hi;      /* just past the highest position received */
    uint64_t tail;    /* lowest position some DAC still needs: min(base, live follower cursors) */
    uint64_t cur[RX_MAX_DACS];   /* follower DACs' cursors (cur[0] unused: the leader's is base) */
    uint8_t live;     /* follower cursors that hold the ring */
    uint32_t mute[RX_MAX_DACS];   /* follower DACs: silent frames to give before reading again (a start) */
    uint32_t gaps;
    bool in_gap;
    void (*song)(struct ring *r, uint8_t *dst, uint32_t frames);   /* the leader DAC plays a song sent ahead (ahead.c), not this ring */
} ring_t;

enum { RING_OK, RING_LATE, RING_FAR };
int      ring_alloc(ring_t *r);
void     ring_reset(ring_t *r, eta_format f, uint32_t rate);
int      ring_put(ring_t *r, uint64_t pos, const uint8_t *s, uint32_t frames);
uint32_t ring_take(ring_t *r, uint8_t *dst, uint32_t frames);   /* the leader DAC; silence for missing positions */
uint32_t ring_take_dac(ring_t *r, int d, uint8_t *dst, uint32_t frames);   /* DAC d: 0 = leader (ring_take) */
void     ring_seek(ring_t *r, int d, uint64_t pos);   /* follower DAC d reads from pos on, and holds the ring */
/* ring_take_dac on a follower gives r->mute[d] silent frames first, without moving its cursor */
void     ring_release(ring_t *r, int d);              /* follower DAC d stopped: no longer holds the ring */
int64_t  ring_ahead(const ring_t *r);
void     ring_repeat(ring_t *r, uint32_t n);   /* group sync: play the last n frames taken again (SPEC 10.3) */
bool     ring_dop(const ring_t *r);             /* the stream carries DoP markers */

/* ---- output: sim_sink.c (--no-alsa) and alsa_out.c. d = the DAC, 0..rx.ndev-1; 0 leads ---- */
typedef struct {
    const char *name;
    void     (*caps)(eta_caps *out);                     /* helper: the leader's; n = 0 means no DAC; also sets rx.dac_name */
    int      (*open)(int d, eta_format f, uint32_t rate);   /* helper: 0, or a ETA_ERR_* code for ERROR */
    void     (*reset)(int d);                            /* poll: new stream, nothing queued */
    int64_t  (*delay)(int d, uint64_t *at_ns);           /* poll: frames queued at CLOCK_MONOTONIC *at_ns; < 0 = underrun */
    void     (*fill)(int d, ring_t *r, uint32_t frames); /* poll: ring -> device */
    void     (*start)(int d);                            /* poll */
    void     (*stop)(int d);                             /* poll: after underrun or drain */
    void     (*close)(int d);                            /* helper: release the device (switching DACs) */
    uint32_t (*fill_ms)(uint32_t buffer_ms);             /* poll: ms to keep queued; NULL: eta_alsa_fill_ms */
} sink_ops;
extern const sink_ops sim_sink, alsa_sink, usb_sink;   /* usb_sink: usb_out.c, passes on to alsa_sink what it can't drive */
/* --no-alsa only, poll thread: frames DAC d played (fractional) at CLOCK_MONOTONIC_RAW *raw_ns, and frames
 * written, so the exact wire position playing is its cursor - written + played (the CI sync check). */
double sim_played(int d, uint64_t *raw_ns, uint64_t *written);

/* Playback devices for `outputs` (alsa_out.c). id is stable across reboots and
 * replugging ("hw:CARD=E2,DEV=0"), unlike card numbers. */
typedef struct { char id[48]; char name[80]; int card; } rx_output;
int alsa_outputs(rx_output *out, int max);
bool alsa_lost(int d);         /* DAC d was unplugged while ALSA played it: close it; the leader: look for it again (dac_lost) */
bool usb_held(rx_output *o);   /* usb_out.c: ETA drives the DAC itself; o (may be NULL): which */
bool usb_lost(void);           /* the DAC ETA holds takes no more sound: let go of it (dac_lost) */
uint32_t usb_bad(void);        /* packets the USB controller or DAC reported as failed */

/* ---- verify.c ---- */
typedef struct {
    bool synced;
    eta_ts_sync_state st;
    eta_ts ts;
    uint64_t sig_pos0, next, checked, mismatches, missing;
    bool have_first;
    eta_mismatch first;
} verify_t;

void verify_reset(verify_t *v);
void verify_packet(verify_t *v, eta_format f, uint64_t pos, const uint8_t *s, uint32_t n);

/* ---- shared between the threads ---- */
typedef struct {
    uint32_t seq;          /* bumped on every change */
    bool open;             /* a stream exists (streaming or draining) */
    bool accepting;        /* false after CLOSE: play out what is queued */
    uint16_t gen;
    eta_format fmt;
    uint32_t rate;
    bool paired;
    rx_addr peer;
    bool has_target;       /* revision 1.9: a group follower, holding the leader's lag (SPEC 10.3) */
    int32_t target_ns;
    uint32_t ahead;        /* revision 1.19: a song sent ahead, this many frames at most; 0: an ordinary stream */
    uint8_t dacs;          /* revision 1.10: the DACs open for this stream, bit d = DAC d (bit 0, the leader, always) */
} rx_cfg;

enum { C_GAPS, C_LATE, C_FAR, C_UNDERRUN, C_SWTS, C_WRONGGEN };
typedef struct {
    uint32_t cfg_seq;      /* the rx_cfg this snapshot reflects */
    uint64_t committed;    /* just past the last frame given to the output */
    int64_t  delay, ring_level;
    bool running;
    uint32_t counters[6], missing_cycles;
    uint32_t drop_stranger, drop_closed, drop_header, drop_short;   /* audio dropped before the ring, by reason */
    uint64_t packets, bytes, last_audio_ns;
    uint64_t arrived_ns;   /* when its newest AUDIO came; last_audio_ns goes on while a song sent ahead plays */
    bool have_lag;         /* revision 1.9: the lag estimate (SPEC 10.3), DAC latency included */
    int32_t lag_ns;
    uint32_t slips;
    bool cant_follow;      /* the leader's lag has no room for this DAC's latency: it plays on at its own */
    uint64_t sim_raw_ns;   /* --no-alsa: the wire position (fractional) playing at this CLOCK_MONOTONIC_RAW time */
    double sim_pos;
    struct {               /* revision 1.10: each DAC; [0] is the leader (its lag is above) */
        bool running, have_err;
        int32_t err_ns;    /* a follower: how late it plays against the leader, latencies included */
        uint32_t slips, underruns, restarts, drops, repeats;
        double drift_ppm;   /* the follower's clock against the leader's, > 0: it plays slower */
        uint64_t sim_raw_ns;
        double sim_pos;
    } dac[RX_MAX_DACS];
    verify_t verify;
    bool ended;            /* revision 1.19: after CLOSE, the DAC has played the end */
    uint64_t arrived_to, song_base;   /* a song sent ahead: SPEC 10.4 */
    int holes;
    eta_range hole[ETA_NACK_MAX];
} rx_snap;

/* ---- ahead.c: songs sent ahead (SPEC 10.4) ---- */
extern const char *ahead_meminfo;
void     ahead_alloc(void);            /* once, after mlockall */
uint64_t ahead_room(void);             /* helper: bytes a song may take now */
uint64_t ahead_free(void);             /* helper: memory no program uses, that of the last song included */
void     ahead_mind(bool playing);     /* helper: looks at the memory, or gives it back a piece at a time */
void     ahead_open(ring_t *r, eta_format f, uint32_t rate, uint32_t cap, verify_t *v, uint64_t now);   /* poll, from here on */
int      ahead_put(uint64_t pos, const uint8_t *s, uint32_t frames, uint64_t now);
uint32_t ahead_want(uint32_t want, bool running, bool low, uint64_t now);   /* frames to give the DAC now */
void     ahead_dry(void);
void     ahead_end(bool running);
uint32_t ahead_fading(void);           /* frames of the end the DAC hasn't got yet */
void     ahead_snap(rx_snap *o, int64_t delay);

typedef struct {
    _Atomic uint32_t head, tail;
    struct { uint16_t len; rx_addr src; uint8_t data[ETA_MAX_PACKET]; } slot[RX_CTRLQ];
} rx_ctrlq;

extern struct rx {
    net_t net;
    ring_t ring;
    const sink_ops *sink;
    pthread_mutex_t cfg_mu, snap_mu;
    rx_cfg cfg;
    rx_snap snap;
    rx_ctrlq q;
    eta_histo arrival, write;
    _Atomic bool quit;
    bool busy, verify;
    _Atomic bool collect;          /* config net_collect, and it works: the polling thread empties the network adapter itself */
    enum rx_mode { MODE_SLEEP, MODE_BUSY, MODE_AUTO } mode;   /* config mode; busy is whether busy mode runs */
    char busy_reason[32];      /* the first failed busy-mode check, or SCHED_FIFO; "" while busy */
    bool dnssd;                /* config dnssd: announce with DNS-SD (SPEC 2.6) */
    _Atomic uint32_t buffer_us;   /* the buffer level (SPEC 1.4, 1.12): config buffer_ms, or `buffer <ms>` */
    _Atomic uint32_t cycle_us;    /* the stream's send cycle */
    bool pair_all;                /* config: any sender that says HELLO pairs, up to RX_MAX_PEERS */
    bool hog;                  /* config hog: keep the DAC between streams */
    bool remote_control;       /* config remote_control: paired senders may SET buffer and device (SPEC 7.4) */
    double sim_ppm[RX_MAX_DACS];   /* config sim_ppm: one simulated DAC per value (--no-alsa) */
    bool dac_quiet_start;      /* config dac_quiet_start: followers start on silence, then join aligned */
    int32_t dac_latency_ns;    /* config dac_latency_us: a DAC's own latency past the driver, unless `latency` set it */
    _Atomic int32_t lat_ns[RX_MAX_DACS];   /* each DAC's: group sync uses the leader's, a follower DAC its own */
    char dev[RX_MAX_DACS][64]; /* the DACs in use: config alsa_device, or an `output` choice; dev[0] leads */
    int ndev;
    char alsa_config[64];      /* config alsa_device's first id (dac_label names it) */
    const char *dac_label;     /* config dac_label: the name shown while alsa_config is in use */
    const char *ifname;
    char dac_name[64];         /* set by sink caps() */
    uint64_t q_dropped;
} rx;

void *poll_main(void *arg);
/* Runs until *stop, --seconds, or (with --verify) the sender's CLOSE. Returns the exit code. */
int   helper_run(const char *name, const char *state_dir, double seconds, const char *status_path, volatile int *stop);
int   status_open(const char *path);
void  status_serve(int (*handle)(const char *cmd, char *out, size_t cap));   /* one command line in, one reply out */
int   status_query(const char *path, const char *cmd);   /* client for --status */
int   rx_parse_devs(const char *s, char dev[][64], int max);   /* space-separated ids: how many, or -1 */

#endif
