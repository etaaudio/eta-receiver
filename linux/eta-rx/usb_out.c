/* Direct USB output, experimental (hog = on and usb_direct = on). SPDX-License-Identifier: MIT
 *
 * A USB Audio Class 2 DAC is taken from snd-usb-audio through usbfs and fed from memory its
 * controller reads (usbfs mmap: no copy after ring_take_dac): no ALSA queue in between, 2-4 ms
 * per interrupt instead of a fraction of one, and 4-12 ms queued, so packets may come later. The
 * DAC's explicit feedback sets how many frames each packet carries.
 *
 * Whatever it can't drive (several DACs, no feedback endpoint, UAC1, no permission, formats only ALSA
 * offers, more audio or MIDI interfaces) plays through ALSA as always: every call here passes on to
 * alsa_sink then. So does a DAC that was taken and then failed, until another output is chosen. The polling thread submits and
 * reaps transfers (short system calls; it never waits for the DAC); the helper opens and closes,
 * with the same live/busy handshake as alsa_out.c. The DAC goes back to snd-usb-audio on close;
 * after a crash eta-tune gives it back. */
#include "rx.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define N_OUT 8
#define N_FB 4
#define MAX_PACKS 32
#define XFER_BYTES (MAX_PACKS * 1024)
#define MEM_BYTES ((size_t)(N_OUT + N_FB) * XFER_BYTES)
#define HIGH_SPEED 3
#ifndef ASOUND
#define ASOUND "/proc/asound"   /* the test has its own two */
#define USBDEV "/dev/bus/usb"
#endif

typedef struct {
    uint8_t alt, ep_out, ep_fb, subslot, bits, ch, term;
    unsigned out_max, out_shift, fb_max, fb_shift;   /* bytes a packet; one every 1 << shift microframes */
} usb_alt;

typedef struct { struct usbdevfs_urb *u; uint8_t *buf; uint32_t frames, filled; bool busy, fb; } xfer;

static struct {
    /* helper */
    _Atomic bool direct;         /* the DAC is ours; false: ALSA plays */
    int fd, ac_if, as_if, clock;
    char dev[64], name[64];      /* rx.dev[0] and its name when it was taken */
    char refused[64];            /* it was taken and couldn't be driven: left to ALSA */
    int card;
    usb_alt alt[4];              /* S16_LE, S24_3LE, S32_LE, native DSD; alt 0: not offered */
    eta_format dsd;              /* the last one's: DSD_U32_BE or _LE */
    eta_caps caps;
    uint32_t rate;
    int cur;                     /* the alt set, or -1 */
    uint8_t *mem;
    char said[160];              /* the last reason logged */
    /* handshake */
    _Atomic bool live;
    _Atomic int busy;
    _Atomic uint32_t fill_ms, bad;
    _Atomic bool dead;           /* the DAC doesn't take transfers any more: the helper lets go of it */
    _Atomic bool odd_fb;         /* it asked for a rate far from the one that plays */
    /* polling thread (or the helper while !live) */
    xfer x[N_OUT + N_FB];
    unsigned head, count, ready;  /* transfers in order from head: count holding frames, ready of them full */
    unsigned packs, stride, inflight;
    uint32_t nominal, fb, phase;  /* 16.16 frames a microframe */
    uint64_t last_done;           /* when the transfer now playing started, as well as is known */
    uint64_t xfer_ns;             /* how long one transfer lasts */
    uint64_t looked;              /* when finished transfers were last looked for */
    uint64_t queued;              /* frames in transfers not yet played, the one being filled included */
    bool running;
} u = { .fd = -1, .cur = -1 };

static eta_format fmt(int k) { return k == 0 ? ETA_FMT_S16_LE : k == 1 ? ETA_FMT_S24_3LE : k == 2 ? ETA_FMT_S32_LE : u.dsd; }

static void say(const char *why)   /* once per reason: caps() runs every second while there is no DAC */
{
    if (!strcmp(why, u.said)) return;
    snprintf(u.said, sizeof u.said, "%s", why);
    fprintf(stderr, "eta-rx: direct USB: %s\n", why);
}

static int control(uint8_t type, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    struct usbdevfs_ctrltransfer c = { type, req, value, index, len, 1000, data };
    return ioctl(u.fd, USBDEVFS_CONTROL, &c);
}

/* ---- descriptors (untrusted: they come from the device) ---- */
static unsigned ep_bytes(const uint8_t *d) { unsigned w = d[4] | d[5] << 8; return (w & 0x7ff) * (1 + (w >> 11 & 3)); }

/* A terminal's clock source; 0: none. A selector is asked which input it is on (the interface is ours by then). */
static int find_clock(const uint8_t *b, size_t n, int term)
{
    int id = 0;
    for (int hop = 0; hop < 4; hop++) {
        int next = 0;
        for (size_t i = 0; i + 2 < n && b[i] >= 2 && i + b[i] <= n; i += b[i]) {
            const uint8_t *d = b + i;
            if (d[1] != 0x24 || d[0] < 5) continue;
            if (!hop && d[2] == 0x02 && d[0] >= 17 && d[3] == term) next = d[7];   /* input terminal */
            if (!hop && d[2] == 0x03 && d[0] >= 12 && d[3] == term) next = d[8];   /* output terminal */
            if (hop && d[3] == id) {
                if (d[2] == 0x0a && d[0] == 8) return id;                           /* clock source */
                uint8_t pin = 0;                                                    /* selector: 1 is its first input */
                if (d[2] == 0x0b && control(0xa1, 1, 0x0100, (uint16_t)(id << 8 | u.ac_if), &pin, 1) == 1 &&
                    pin && pin <= d[4] && pin + 4 < d[0]) next = d[4 + pin];
                if (d[2] == 0x0c && d[0] == 7) next = d[4];                         /* multiplier */
            }
        }
        if (!next) return 0;
        id = next;
    }
    return 0;
}

/* Fills u.ac_if, as_if and alt[] from device + configuration descriptors. False: not a DAC for this file, or one
 * with more audio or MIDI interfaces, which snd-usb-audio wouldn't get back whole. */
static bool find_alts(const uint8_t *b, size_t n)
{
    usb_alt c = { 0 };
    int ac = -1, as_if = -1;
    bool as = false, pcm = false, raw = false;
    memset(u.alt, 0, sizeof u.alt);
    u.ac_if = u.as_if = -1;
    for (size_t i = 0;;) {
        bool end = i + 2 > n || b[i] < 2 || i + b[i] > n;
        const uint8_t *d = b + i;
        if (end || d[1] == 4) {   /* a new interface setting: is the one before it usable? */
            int k = c.subslot > 4 ? -1 : c.subslot - 2;
            if (raw) { k = c.subslot == 4 ? 3 : -1; c.bits = 32; }   /* 32 DSD bits, whatever it calls them */
            if (as && (pcm || raw) && c.ch == 2 && c.ep_out && c.ep_fb && k >= 0 && k <= 3 && c.bits <= c.subslot * 8 && c.bits >= (k ? 24 : 16) && c.out_max && c.out_max <= 1024 &&
                c.out_shift <= 3 && c.fb_shift <= 5 && c.fb_max >= 3 && c.bits > u.alt[k].bits && (u.as_if < 0 || u.as_if == as_if)) {
                u.alt[k] = c;
                u.as_if = as_if;
                u.ac_if = ac;
            }
            as = false;
            if (end) break;
            if (d[0] >= 9 && d[5] == 1 && d[6] == 1 && d[7] == 0x20) ac = d[2];
            if (d[0] >= 9 && d[5] == 1 && d[6] == 2 && d[7] == 0x20 && d[3]) {
                c = (usb_alt){ .alt = d[3] };
                as_if = d[2];
                as = true;
                pcm = raw = false;
            }
        } else if (as && d[1] == 0x24 && d[0] >= 16 && d[2] == 1) {
            c.term = d[3]; pcm = d[5] == 1 && (d[6] & 1); c.ch = d[10];
            raw = d[5] == 1 && !(d[6] | d[7] | d[8]) && d[9] == 0x80;   /* "raw data" and nothing else */
        } else if (as && d[1] == 0x24 && d[0] >= 6 && d[2] == 2) {
            c.subslot = d[4]; c.bits = d[5];
        } else if (as && d[1] == 5 && d[0] >= 7 && (d[3] & 3) == 1) {
            unsigned shift = d[6] ? d[6] - 1u : 0;
            if (!(d[2] & 0x80)) { c.ep_out = d[2]; c.out_max = ep_bytes(d); c.out_shift = shift; }
            else if ((d[3] >> 4 & 3) == 1) { c.ep_fb = d[2]; c.fb_max = ep_bytes(d); c.fb_shift = shift; }
        }
        i += b[i];
    }
    for (size_t i = 0; i + 2 <= n && b[i] >= 2 && i + b[i] <= n; i += b[i])
        if (b[i + 1] == 4 && b[i] >= 9 && b[i + 5] == 1 && b[i + 2] != u.ac_if && b[i + 2] != u.as_if) return false;
    return u.as_if >= 0 && u.ac_if >= 0;
}

/* ---- the device: helper ---- */
static int set_alt(int alt)
{
    struct usbdevfs_setinterface s = { (unsigned)u.as_if, (unsigned)alt };
    return ioctl(u.fd, USBDEVFS_SETINTERFACE, &s);
}

static uint32_t clock_rate(void)
{
    uint8_t r[4] = { 0 };
    return control(0xa1, 1, 0x0100, (uint16_t)(u.clock << 8 | u.ac_if), r, 4) == 4 ? eta_get32(r) : 0;
}

static bool set_rate(uint32_t rate)
{
    if (clock_rate() == rate) return true;
    uint8_t w[4];
    eta_put32(w, rate);
    control(0x21, 1, 0x0100, (uint16_t)(u.clock << 8 | u.ac_if), w, 4);
    for (int i = 0; i < 10; i++) {   /* clocks need a moment to settle */
        struct timespec ts = { 0, 50000000 };
        nanosleep(&ts, NULL);
        if (clock_rate() == rate) return true;
    }
    return false;
}

static uint32_t nominal_fb(uint32_t rate) { return (uint32_t)(((uint64_t)rate << 16) / 8000); }

static unsigned pack_frames(const usb_alt *a) { return a->out_max / (a->subslot * 2u); }   /* the most a packet holds */

/* Fits the packets, with a frame to spare for a DAC that runs fast (take_fb never asks for more than fits). */
static bool rate_fits(const usb_alt *a, uint32_t rate)
{
    return ((((uint64_t)nominal_fb(rate) << a->out_shift) + 0xffff) >> 16) + 1 <= pack_frames(a);
}

static void read_caps(void)   /* the clock's rates x the formats */
{
    static const uint32_t rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000 };
    static uint8_t r[2 + 12 * 32];
    int n = control(0xa1, 2, 0x0100, (uint16_t)(u.clock << 8 | u.ac_if), r, sizeof r);
    unsigned k = n >= 14 ? r[0] | r[1] << 8 : 0;
    if (n >= 14 && k > (unsigned)(n - 2) / 12) k = (unsigned)(n - 2) / 12;
    u.caps.n = 0;
    for (int f = 0; f < 4; f++)
        for (size_t i = 0; u.alt[f].alt && i < sizeof rates / sizeof rates[0]; i++)
            for (unsigned j = 0; j < k; j++) {
                uint32_t lo = eta_get32(r + 2 + 12 * j), hi = eta_get32(r + 6 + 12 * j), step = eta_get32(r + 10 + 12 * j);
                if (rates[i] < lo || rates[i] > hi || (step && (rates[i] - lo) % step) || !rate_fits(&u.alt[f], rates[i])) continue;
                if (u.caps.n < ETA_CAPS_MAX) u.caps.e[u.caps.n++] = (eta_cap_entry){ (uint8_t)fmt(f), rates[i] };
                break;
            }
}

static bool has(const eta_caps *c, eta_cap_entry e)
{
    for (uint32_t i = 0; i < c->n; i++) if (c->e[i].format == e.format && c->e[i].rate == e.rate) return true;
    return false;
}

static void give_back(void)
{
    if (u.fd < 0) return;
    unsigned ifs[2] = { (unsigned)u.ac_if, (unsigned)u.as_if };   /* the control interface first: snd-usb-audio takes the other with it */
    set_alt(0);
    for (int i = 0; i < 2; i++) ioctl(u.fd, USBDEVFS_RELEASEINTERFACE, &ifs[i]);
    for (int i = 0; i < 2; i++) {
        struct usbdevfs_ioctl c = { .ifno = (int)ifs[i], .ioctl_code = USBDEVFS_CONNECT };
        ioctl(u.fd, USBDEVFS_IOCTL, &c);
    }
    for (int i = 0; i < N_OUT + N_FB; i++) { free(u.x[i].u); u.x[i].u = NULL; }
    if (u.mem) munmap(u.mem, MEM_BYTES);
    close(u.fd);
    u.mem = NULL;
    u.fd = u.cur = -1;
    u.direct = false;
}

/* Lets go of a DAC that failed. Unless it was unplugged, ALSA plays it from now on. Nothing is under way (halt). */
static void drop(void)
{
    void *b;
    if (ioctl(u.fd, USBDEVFS_REAPURBNDELAY, &b) && errno == ENODEV) say("the DAC is gone");
    else {
        snprintf(u.refused, sizeof u.refused, "%s", u.dev);
        say("the DAC stopped taking sound this way: ALSA plays, until another output is chosen or eta-rx starts again");
    }
    give_back();
}

/* "hw:CARD=E2,DEV=0" -> /dev/bus/usb/001/003. False: not a USB DAC. "hw:1" becomes the first form: the numbers
 * may change while the DAC is away from ALSA. */
static bool usb_path(char dev[64], char *out, size_t cap)
{
    char id[48] = "", path[96], line[48] = "";
    int num = -1, sub = 0, bus, addr;
    const char *c = strstr(dev, "CARD=");
    if (c) snprintf(id, sizeof id, "%.*s", (int)strcspn(c + 5, ","), c + 5);
    else if (sscanf(dev, "hw:%d,%d", &num, &sub) >= 1) snprintf(id, sizeof id, "card%d", num);
    if (!id[0] || strchr(id, '/')) return false;
    snprintf(path, sizeof path, ASOUND "/%s/usbbus", id);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = fgets(line, sizeof line, f) && sscanf(line, "%d/%d", &bus, &addr) == 2;
    fclose(f);
    if (!ok) return false;
    snprintf(out, cap, USBDEV "/%03d/%03d", bus, addr);
    if (num < 0) return true;
    snprintf(path, sizeof path, ASOUND "/%s/id", id);
    if (!(f = fopen(path, "r"))) return false;
    ok = fgets(line, 32, f) && line[0] != '\n';
    fclose(f);
    line[strcspn(line, "\n")] = 0;
    if (ok) snprintf(dev, 64, "hw:CARD=%s,DEV=%d", line, sub);
    return ok;
}

/* Native DSD. The descriptors say "raw data" at most; that it is DSD, and in which byte order, snd-usb-audio knows
 * from its own list of DACs, and says in stream0. True: that is the one setting the descriptors call raw, and nothing
 * else plays there. Anything less certain would be loud noise. */
static bool find_dsd(const uint8_t *b, const char *dev)
{
    /* These switch between PCM and DSD with a request of their own (snd_usb_select_mode_quirk): TEAC and Esoteric,
     * Denon and Marantz, Luxman (two), HiBy. ponytail: by maker, as Linux 6.18 has them; ALSA doesn't tell. */
    static const uint16_t ask[] = { 0x0644, 0x154e, 0x1852, 0x3255, 0xc502 };
    char id[48], path[96], line[160];
    int sub = 0, itf = -1, alt = -1, n = 0;
    bool ok = u.alt[3].alt;
    for (size_t i = 0; i < sizeof ask / sizeof ask[0]; i++) if ((b[8] | b[9] << 8) == ask[i]) return false;
    if (sscanf(dev, "hw:CARD=%47[^,],DEV=%d", id, &sub) < 1) return false;
    snprintf(path, sizeof path, ASOUND "/%s/stream%d", id, sub);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    while (fgets(line, sizeof line, f) && strncmp(line, "Capture", 7)) {
        if (sscanf(line, " Interface %d", &itf) == 1 || sscanf(line, " Altset %d", &alt) == 1) continue;
        char *p = strstr(line, " Format:"), *save;
        if (!p || !strstr(p, "DSD")) continue;
        n++;
        ok = ok && itf == u.as_if && alt == u.alt[3].alt;
        int orders = 0;
        for (p = strtok_r(p + 8, " \n", &save); p; p = strtok_r(NULL, " \n", &save)) {
            if (!strcmp(p, "DSD_U32_BE")) { u.dsd = ETA_FMT_DSD_U32_BE; orders++; }
            else if (!strcmp(p, "DSD_U32_LE")) { u.dsd = ETA_FMT_DSD_U32_LE; orders++; }
            else if (strcmp(p, "SPECIAL")) ok = false;
        }
        ok = ok && orders == 1;
    }
    fclose(f);
    return ok && n == 1;
}

/* Takes the leader DAC, for which ALSA offers `alsa`, from snd-usb-audio. NULL, or why not (ALSA plays then). */
static const char *take(const eta_caps *alsa)
{
    static uint8_t b[16384];
    static char why[160];
    char path[64], dev[64];
    if (rx.ndev != 1) return "several DACs in use: they play through ALSA";
    snprintf(dev, sizeof dev, "%s", rx.dev[0]);
    if (!strcmp(dev, u.refused)) return "this DAC couldn't be driven before: ALSA plays";
    u.refused[0] = 0;
    if (!usb_path(dev, path, sizeof path)) return "not a USB DAC: it plays through ALSA";
    if ((u.fd = open(path, O_RDWR | O_CLOEXEC)) < 0) {
        snprintf(why, sizeof why, "can't open %s (%s): ALSA plays", path, strerror(errno));
        return why;
    }
    ssize_t n = read(u.fd, b, sizeof b);
    const char *r = NULL;
    if (n <= 0 || ioctl(u.fd, USBDEVFS_GET_SPEED) != HIGH_SPEED || !find_alts(b, (size_t)n)) r = "this DAC isn't a high speed USB Audio 2 device with feedback and nothing but one output: ALSA plays";
    else if (!find_dsd(b, dev)) {
        u.alt[3].alt = 0;
        for (uint32_t i = 0; i < alsa->n; i++)
            if (alsa->e[i].format == ETA_FMT_DSD_U32_BE || alsa->e[i].format == ETA_FMT_DSD_U32_LE) r = "this DAC's native DSD needs ALSA: ALSA plays";
    }
    if (!r && (u.mem = mmap(NULL, MEM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, u.fd, 0)) == MAP_FAILED) { u.mem = NULL; r = "no USB memory: ALSA plays"; }
    if (r) {
        close(u.fd);
        u.fd = -1;
        return r;
    }
    int cards = -1;   /* its number, for the output lists */
    rx_output o[16];
    for (int i = alsa_outputs(o, 16) - 1; i >= 0; i--) if (!strcmp(o[i].id, dev)) cards = o[i].card;
    for (int i = 0; i < N_OUT + N_FB; i++) {
        u.x[i] = (xfer){ .buf = u.mem + (size_t)i * XFER_BYTES, .fb = i >= N_OUT };
        u.x[i].u = calloc(1, sizeof *u.x[i].u + MAX_PACKS * sizeof(struct usbdevfs_iso_packet_desc));
        if (!u.x[i].u) r = "out of memory: ALSA plays";
    }
    int ifs[2] = { u.ac_if, u.as_if };
    for (int i = 0; i < 2 && !r; i++) {
        struct usbdevfs_disconnect_claim c = { .interface = (unsigned)ifs[i] };
        if (ioctl(u.fd, USBDEVFS_DISCONNECT_CLAIM, &c)) { snprintf(why, sizeof why, "can't take the DAC (%s): ALSA plays", strerror(errno)); r = why; }
    }
    if (!r) {
        int k = u.alt[0].alt ? 0 : u.alt[1].alt ? 1 : 2;
        set_alt(0);
        u.clock = find_clock(b, (size_t)n, u.alt[k].term);
        u.caps.n = 0;
        if (u.clock) read_caps();
        else r = "this DAC's clock can't be found: ALSA plays";
        for (uint32_t i = 0; i < alsa->n && !r; i++)
            if (!has(&u.caps, alsa->e[i])) {
                snprintf(why, sizeof why, "it can't play all this DAC takes (format 0x%02x at %u Hz): ALSA plays", alsa->e[i].format, alsa->e[i].rate);
                r = why;
            }
        u.caps = *alsa;   /* no more than ALSA either: it knows some DACs' faults */
    }
    if (r) { give_back(); return r; }
    if (!strcmp(rx.alsa_config, rx.dev[0])) snprintf(rx.alsa_config, sizeof rx.alsa_config, "%s", dev);   /* dac_label goes by it */
    snprintf(rx.dev[0], sizeof rx.dev[0], "%s", dev);
    snprintf(u.dev, sizeof u.dev, "%s", dev);
    snprintf(u.name, sizeof u.name, "%s", rx.dac_name);
    u.card = cards;
    u.direct = true;
    u.dead = false;
    u.cur = -1;
    u.rate = 0;
    return NULL;
}

/* ---- transfers: the polling thread, or the helper while the polling thread is kept out ---- */
static bool submit(xfer *x)
{
    if (ioctl(u.fd, USBDEVFS_SUBMITURB, x->u)) { u.dead = true; return false; }
    if (!x->fb) u.inflight++;
    return x->busy = true;
}

static void submit_fb(xfer *x)
{
    const usb_alt *a = &u.alt[u.cur];
    unsigned packs = 32u >> a->fb_shift, len = a->fb_max < 4 ? a->fb_max : 4;   /* 4 ms each */
    if (!packs) packs = 1;
    for (unsigned i = 0; i < packs; i++) x->u->iso_frame_desc[i].length = len;
    *x->u = (struct usbdevfs_urb){ .type = USBDEVFS_URB_TYPE_ISO, .endpoint = a->ep_fb, .flags = USBDEVFS_URB_ISO_ASAP, .buffer = x->buf,
                                   .buffer_length = (int)(packs * len), .number_of_packets = (int)packs, .usercontext = x };
    submit(x);
}

/* The average of a feedback transfer's valid values: 16.16 frames a microframe. */
static void take_fb(const xfer *x)
{
    const usb_alt *a = &u.alt[u.cur];
    uint32_t most = (uint32_t)(((uint64_t)pack_frames(a) << 16) >> a->out_shift);
    uint64_t sum = 0;
    unsigned n = 0, odd = 0, off = 0;
    for (int i = 0; i < x->u->number_of_packets; off += x->u->iso_frame_desc[i].length, i++) {
        const struct usbdevfs_iso_packet_desc *p = &x->u->iso_frame_desc[i];
        if (p->status || p->actual_length < 3) continue;
        uint32_t f = x->buf[off] | (uint32_t)x->buf[off + 1] << 8 | (uint32_t)x->buf[off + 2] << 16 | (p->actual_length > 3 ? (uint32_t)x->buf[off + 3] << 24 : 0);
        if (f < u.nominal - u.nominal / 8 || f > u.nominal + u.nominal / 8) { odd += f != 0; continue; }   /* 0: not running yet */
        sum += f < most ? f : most;
        n++;
    }
    if (n) u.fb = (uint32_t)((sum + n / 2) / n);
    else if (odd) atomic_store_explicit(&u.odd_fb, true, memory_order_relaxed);
}

static void reap(uint64_t now)
{
    struct usbdevfs_urb *b;
    while (!ioctl(u.fd, USBDEVFS_REAPURBNDELAY, &b)) {
        xfer *x = b->usercontext;
        x->busy = false;
        if (x->fb) {
            take_fb(x);
            if (u.running && !u.dead) submit_fb(x);
            continue;
        }
        unsigned bad = b->status != 0;
        for (int i = 0; i < b->number_of_packets; i++) bad += b->iso_frame_desc[i].status != 0;
        if (bad && u.running) atomic_fetch_add_explicit(&u.bad, bad, memory_order_relaxed);
        u.inflight--;
        u.queued -= x->frames;
        u.head = (u.head + 1) % N_OUT;   /* a DAC plays them in order */
        u.count--;
        u.ready--;
        /* It finished between the last look and now. A transfer takes its packets' time exactly, so this goes
         * steadily, at most one look (500 us) off; without it the position would jump by that much. */
        if (now) now = rx_mono();   /* afresh: this thread may have been held up since */
        uint64_t t = u.last_done + u.xfer_ns;
        if (t < u.looked && !u.inflight) t = now;
        u.last_done = t > now ? now : t < u.looked ? u.looked : t;
    }
    if (errno == ENODEV) u.dead = true;
    u.looked = now;
}

static bool wait_idle(void)   /* after a discard: the kernel gives every transfer back within milliseconds */
{
    for (int i = 0; i < 100; i++) {
        bool any = false;
        reap(0);
        for (int k = 0; k < N_OUT + N_FB; k++) any |= u.x[k].busy;
        if (!any) return true;
        struct timespec ts = { 0, 500000 };
        nanosleep(&ts, NULL);
    }
    return false;
}

static void halt(void)   /* nothing queued, nothing playing */
{
    u.running = false;
    for (int i = 0; i < N_OUT + N_FB; i++) if (u.x[i].busy) ioctl(u.fd, USBDEVFS_DISCARDURB, u.x[i].u);
    if (!wait_idle()) u.dead = true;
    u.head = u.count = u.ready = u.inflight = 0;
    u.queued = 0;
}

static bool enter(void)
{
    atomic_store(&u.busy, 1);
    if (atomic_load(&u.live)) return true;
    atomic_store(&u.busy, 0);
    return false;
}
static void leave(void) { atomic_store(&u.busy, 0); }
static void keep_out(void) { atomic_store(&u.live, false); while (atomic_load(&u.busy)) sched_yield(); }

/* ---- the sink ---- */
static void caps(eta_caps *c)
{
    if (u.direct) {
        if (!u.dead && clock_rate()) { *c = u.caps; snprintf(rx.dac_name, sizeof rx.dac_name, "%s", u.name); return; }
        keep_out();
        halt();
        drop();
    }
    alsa_sink.caps(c);   /* names the DAC too */
    if (!c->n) return;
    const char *why = take(c);
    if (why) { say(why); return; }
    *c = u.caps;
    say("in use: the DAC is ETA's alone");
}

static int open_(int d, eta_format f, uint32_t rate)
{
    if (!u.direct) return (alsa_sink.open)(d, f, rate);
    if (d) return ETA_ERR_NO_DAC;
    int k = 0;
    while (k < 4 && (fmt(k) != f || !u.alt[k].alt)) k++;
    if (k == 4) return ETA_ERR_UNSUPPORTED_FORMAT;
    keep_out();
    halt();
    if (!u.dead && (k != u.cur || rate != u.rate)) {
        u.cur = -1;
        if (set_alt(0) || !set_rate(rate) || set_alt(u.alt[k].alt)) u.dead = true;
        else {
            u.cur = k;
            u.rate = rate;
            u.nominal = u.fb = nominal_fb(rate);
        }
    }
    if (u.dead) { drop(); return ETA_ERR_NO_DAC; }   /* the helper looks for the DAC again in a second: ALSA has it then */
    uint32_t b = atomic_load(&rx.buffer_us) / 1000;   /* 3 x 4 ms queued, 3 x 2 for small buffers, 4 x 1 for the smallest */
    atomic_store(&u.fill_ms, b >= 40 ? 12 : b >= 15 ? 6 : 4);
    u.packs = (b >= 40 ? 32u : b >= 15 ? 16u : 8u) >> u.alt[k].out_shift;
    u.stride = u.alt[k].subslot * 2u;
    u.xfer_ns = (uint64_t)(u.packs << u.alt[k].out_shift) * 125000;
    u.phase = 0;
    atomic_store(&u.live, true);
    return 0;
}

static void close_(int d)
{
    if (!u.direct) { (alsa_sink.close)(d); return; }
    if (d) return;
    keep_out();
    halt();
    give_back();
}

static void stop(int d)
{
    if (!u.direct) { alsa_sink.stop(d); return; }
    if (d || !enter()) return;
    halt();
    leave();
}

static int64_t delay(int d, uint64_t *at)
{
    if (!u.direct) return alsa_sink.delay(d, at);
    uint64_t now = rx_mono();
    if (at) *at = now;
    if (d || !enter()) return 0;
    reap(now);
    int64_t q = -1;   /* underrun */
    if (!u.running) q = (int64_t)u.queued;
    else if (u.inflight && !u.dead) {   /* the transfer at the head is playing: how far it is, by the clock */
        uint64_t part = now > u.last_done ? (now - u.last_done) * u.x[u.head].frames / u.xfer_ns : 0;
        if (part > u.x[u.head].frames) part = u.x[u.head].frames;
        q = (int64_t)(u.queued - part);
    }
    leave();
    return q;
}

static void fill(int d, ring_t *r, uint32_t frames)
{
    if (!u.direct) { alsa_sink.fill(d, r, frames); return; }
    if (d || !enter()) return;
    const usb_alt *a = &u.alt[u.cur];
    while (frames && !u.dead) {
        if (u.ready == u.count) {   /* the next transfer: as many frames a packet as the DAC asks for */
            if (u.count == N_OUT) break;
            xfer *x = &u.x[(u.head + u.count) % N_OUT];
            *x->u = (struct usbdevfs_urb){ .type = USBDEVFS_URB_TYPE_ISO, .endpoint = a->ep_out, .flags = USBDEVFS_URB_ISO_ASAP, .buffer = x->buf,
                                           .number_of_packets = (int)u.packs, .usercontext = x };
            x->frames = x->filled = 0;
            for (unsigned i = 0; i < u.packs; i++) {
                uint64_t p = u.phase + ((uint64_t)u.fb << a->out_shift);
                uint32_t n = (uint32_t)(p >> 16);
                u.phase = (uint32_t)(p & 0xffff);
                if (n * u.stride > a->out_max) n = a->out_max / u.stride;
                x->u->iso_frame_desc[i].length = n * u.stride;
                x->frames += n;
            }
            x->u->buffer_length = (int)(x->frames * u.stride);
            u.count++;
        }
        xfer *x = &u.x[(u.head + u.count - 1) % N_OUT];
        uint32_t n = x->frames - x->filled < frames ? x->frames - x->filled : frames;
        ring_take_dac(r, 0, x->buf + (size_t)x->filled * u.stride, n);
        x->filled += n;
        u.queued += n;
        frames -= n;
        if (x->filled == x->frames) {
            u.ready++;
            if (u.running) submit(x);
        }
    }
    leave();
}

static void start(int d)
{
    if (!u.direct) { alsa_sink.start(d); return; }
    if (d || !enter()) return;
    if (!u.running) {
        u.running = true;
        for (int i = N_OUT; i < N_OUT + N_FB && !u.dead; i++) submit_fb(&u.x[i]);
        for (unsigned i = 0; i < u.ready && !u.dead; i++) submit(&u.x[(u.head + i) % N_OUT]);
        u.looked = rx_mono();
        u.last_done = u.looked + 500000;   /* it starts within a millisecond; the first ones back say when */
    }
    leave();
}

static uint32_t fill_ms(uint32_t buffer_ms) { return u.direct ? atomic_load(&u.fill_ms) : eta_alsa_fill_ms(buffer_ms); }

bool usb_held(rx_output *o)   /* the DAC ETA holds: ALSA doesn't list it meanwhile */
{
    if (!u.direct) return false;
    if (o) {
        snprintf(o->id, sizeof o->id, "%.47s", u.dev);
        snprintf(o->name, sizeof o->name, "%s", u.name);
        o->card = u.card;
    }
    return true;
}

bool usb_lost(void)   /* helper, all the time: the DAC failed while it played */
{
    if (atomic_exchange(&u.odd_fb, false)) say("the DAC asks for a rate far from the one that plays: ignored");
    return u.direct && u.dead;
}

uint32_t usb_bad(void) { return atomic_load_explicit(&u.bad, memory_order_relaxed); }

const sink_ops usb_sink = { "alsa", caps, open_, stop, delay, fill, start, stop, close_, fill_ms };
