/* usb_out.c without a DAC. What it reads from one, which may say anything: descriptors, the clock's rates,
 * feedback; whole, cut short and damaged. And against a pretend DAC: which ones are taken, that every sample
 * arrives, and that ALSA gets a DAC that fails. SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
static int fake_ioctl(int fd, unsigned long req, ...);
#define ioctl fake_ioctl
#define ASOUND "asound"   /* in a new empty folder */
#define USBDEV "usb"
#include "../linux/eta-rx/usb_out.c"
#undef ioctl

struct rx rx;
static uint64_t now_ns = 1000000000;
uint64_t rx_mono(void) { return now_ns; }
int alsa_outputs(rx_output *o, int max) { (void)o; (void)max; return 0; }

static eta_caps alsa_has;             /* what ALSA offers for the DAC */
static int alsa_opened;
static void a_caps(eta_caps *c) { *c = alsa_has; snprintf(rx.dac_name, sizeof rx.dac_name, "Test DAC"); }
static int a_open(int d, eta_format f, uint32_t rate) { (void)d; (void)f; (void)rate; alsa_opened++; return 0; }
static void a_close(int d) { (void)d; }
const sink_ops alsa_sink = { .name = "alsa", .caps = a_caps, .open = a_open, .close = a_close };

/* ---- the pretend DAC ---- */
static uint8_t ranges[2 + 12 * 40];   /* the clock's answer to "which rates?" */
static int answer;                    /* how many bytes of it come back */
static int pin = 1;                   /* the input its clock selector is on */
static uint32_t clock_hz = 48000, asks;   /* its rate; the feedback it gives */
static bool unplugged, no_transfers, stuck_clock;
static int claimed, given_back;
static int setting;                   /* the interface setting it is in */
static char steps[64];                /* what was set on the way there: 0, r (rate), 3... */
static struct { struct usbdevfs_urb *u; uint64_t end; } q[2][16];   /* [1]: feedback */
static int qn[2];
static uint64_t qend[2];
static unsigned longest;
static uint8_t *heard;
static size_t nheard;

static void step(const char *s) { if (strlen(steps) + 1 < sizeof steps) strcat(steps, s); }

static int control_(struct usbdevfs_ctrltransfer *c)
{
    if (c->bRequest == 2) {
        int n = answer < c->wLength ? answer : c->wLength;
        if (n > 0) memcpy(c->data, ranges, (size_t)n);
        return n;
    }
    if (c->wLength == 1) { *(uint8_t *)c->data = (uint8_t)pin; return 1; }
    if (c->bRequestType & 0x80) eta_put32(c->data, clock_hz);
    else if (!stuck_clock) { clock_hz = eta_get32(c->data); step("r"); }
    return 4;
}

static int submit_(struct usbdevfs_urb *x)
{
    int k = x->endpoint >> 7;
    unsigned all = 0;
    assert(setting && setting == u.alt[u.cur].alt);
    if (no_transfers) { errno = ENOSPC; return -1; }
    for (int i = 0; i < x->number_of_packets; i++) {
        unsigned l = x->iso_frame_desc[i].length;
        all += l;
        if (!k && l > longest) longest = l;
    }
    assert(all == (unsigned)x->buffer_length && qn[k] < 16);
    qend[k] = (qend[k] > now_ns ? qend[k] : now_ns) + (uint64_t)x->number_of_packets * 125000 * (k ? 8 : 1);
    q[k][qn[k]].u = x;
    q[k][qn[k]++].end = qend[k];
    return 0;
}

static int reap_(struct usbdevfs_urb **out)
{
    for (int k = 0; k < 2; k++) {
        if (!qn[k] || (q[k][0].end > now_ns && !unplugged)) continue;
        struct usbdevfs_urb *x = q[k][0].u;
        memmove(q[k], q[k] + 1, (size_t)--qn[k] * sizeof q[k][0]);
        x->status = 0;
        for (int i = 0; i < x->number_of_packets; i++) {
            x->iso_frame_desc[i].status = 0;
            if (k) { eta_put32((uint8_t *)x->buffer + 4 * i, asks); x->iso_frame_desc[i].actual_length = 4; }
        }
        if (!k && heard) { memcpy(heard + nheard, x->buffer, (size_t)x->buffer_length); nheard += (size_t)x->buffer_length; }
        *out = x;
        return 0;
    }
    errno = unplugged ? ENODEV : EAGAIN;
    return -1;
}

static int fake_ioctl(int fd, unsigned long req, ...)
{
    (void)fd;
    va_list ap;
    va_start(ap, req);
    void *a = va_arg(ap, void *);
    va_end(ap);
    if (req == USBDEVFS_REAPURBNDELAY) return reap_(a);
    if (unplugged) { errno = ENODEV; return -1; }
    if (req == USBDEVFS_CONTROL) return control_(a);
    if (req == USBDEVFS_SUBMITURB) return submit_(a);
    if (req == USBDEVFS_GET_SPEED) return HIGH_SPEED;
    if (req == USBDEVFS_SETINTERFACE) {
        assert(!qn[0] && !qn[1]);   /* never while something plays */
        setting = (int)((struct usbdevfs_setinterface *)a)->altsetting;
        step((char[]){ (char)('0' + setting), 0 });
    }
    if (req == USBDEVFS_DISCONNECT_CLAIM) claimed++;
    if (req == USBDEVFS_IOCTL) given_back++;
    if (req == USBDEVFS_DISCARDURB)
        for (int k = 0; k < 2; k++) { for (int i = 0; i < qn[k]; i++) q[k][i].end = 0; qend[k] = 0; }
    return 0;
}

#define AS(alt, sub, bits, max) \
    9, 4, 1, alt, 2, 1, 2, 0x20, 0,   16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,   6, 0x24, 2, 1, sub, bits, \
    7, 5, 0x01, 5, (max) & 255, (max) >> 8, 1,   8, 0x25, 1, 0, 0, 0, 0, 0,   7, 5, 0x81, 0x11, 4, 0, 4
#define RAW(alt, also, max) \
    9, 4, 1, alt, 2, 1, 2, 0x20, 0,   16, 0x24, 1, 1, 0, 1, also, 0, 0, 0x80, 2, 3, 0, 0, 0, 0,   6, 0x24, 2, 1, 4, 32, \
    7, 5, 0x01, 5, (max) & 255, (max) >> 8, 1,   8, 0x25, 1, 0, 0, 0, 0, 0,   7, 5, 0x81, 0x11, 4, 0, 4
#define HEAD HEAD_OF(1, 2)
#define HEAD_OF(vl, vh) \
    18, 1, 0, 2, 0xef, 2, 1, 64, vl, vh, 3, 4, 0, 1, 1, 2, 3, 1,                           \
    9, 2, 0, 0, 2, 1, 0, 0x80, 50,                                                       \
    9, 4, 0, 0, 0, 1, 1, 0x20, 0,                                                  /* control interface */ \
    9, 0x24, 1, 0, 2, 8, 0, 0, 0,                                                        \
    8, 0x24, 0x0a, 41, 3, 7, 0, 0,                                                 /* clock source 41 */ \
    8, 0x24, 0x0b, 40, 1, 41, 0, 0,                                                /* selector 40, its input 41 */ \
    17, 0x24, 2, 1, 1, 1, 0, 40, 2, 3, 0, 0, 0, 0, 0, 0, 0,                        /* input terminal 1, clock 40 */ \
    9, 4, 1, 0, 0, 1, 2, 0x20, 0                                                  /* streaming interface, off */
static const uint8_t dac[] = { HEAD, AS(1, 2, 16, 392), AS(2, 3, 24, 588), AS(3, 4, 32, 784) };

static void range(int i, uint32_t lo, uint32_t hi, uint32_t step)
{
    eta_put32(ranges + 2 + 12 * i, lo); eta_put32(ranges + 6 + 12 * i, hi); eta_put32(ranges + 10 + 12 * i, step);
}

static bool offers(eta_format f, uint32_t rate)
{
    return has(&u.caps, (eta_cap_entry){ (uint8_t)f, rate });
}

static bool parse(const uint8_t *b, size_t n)   /* from a block of exactly n bytes: AddressSanitizer sees a read past it */
{
    uint8_t *m = malloc(n ? n : 1);
    memcpy(m, b, n);
    bool ok = find_alts(m, n);
    u.clock = ok ? find_clock(m, n, 1) : 0;
    free(m);
    for (int k = 0; k < 4; k++)   /* whatever it said: only what the rest of the file can play */
        assert(!u.alt[k].alt || (u.alt[k].subslot == (k == 3 ? 4 : k + 2) && u.alt[k].ch == 2 && u.alt[k].ep_out && u.alt[k].ep_fb && u.alt[k].out_max &&
                                 u.alt[k].out_max <= 1024 && u.alt[k].out_shift <= 3 && u.alt[k].fb_shift <= 5 && u.alt[k].fb_max >= 3));
    return ok;
}

/* ---- a whole DAC: as eta-rx meets it ---- */
static const uint8_t *desc;
static size_t ndesc;
static void plug(const uint8_t *b, size_t n)   /* another DAC, not played yet */
{
    desc = b;
    ndesc = n;
    unplugged = no_transfers = stuck_clock = false;
    if (u.direct) usb_sink.close(0);
    u.refused[0] = 0;
    snprintf(rx.dev[0], sizeof rx.dev[0], "hw:0");
    claimed = given_back = 0;
}
static bool taken(void)
{
    eta_caps c;
    if (!u.direct) {   /* its file afresh: usb_out.c maps it for the sound, which a real one keeps apart */
        FILE *f = fopen("usb/001/003", "w");
        assert(f && fwrite(desc, 1, ndesc, f) == ndesc && !fflush(f) && !ftruncate(fileno(f), MEM_BYTES) && !fclose(f));
    }
    usb_sink.caps(&c);
    assert(c.n == alsa_has.n);
    return u.direct;
}
#define PLUG(...) do { static const uint8_t b[] = { HEAD, __VA_ARGS__ }; plug(b, sizeof b); } while (0)

static void alsa_offers(int formats, uint32_t top)
{
    static const uint32_t r[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000 };
    static const eta_format f[] = { ETA_FMT_S16_LE, ETA_FMT_S24_3LE, ETA_FMT_S32_LE, ETA_FMT_DSD_U32_BE, ETA_FMT_DSD_U32_LE };
    alsa_has.n = 0;
    for (int k = 0; k < 5; k++)
        for (int i = 0; formats >> k & 1 && i < 10 && r[i] <= top; i++) if (k < 3 || r[i] % 88200 == 0) alsa_has.e[alsa_has.n++] = (eta_cap_entry){ (uint8_t)f[k], r[i] };
}

static uint8_t sample(uint64_t i) { return (uint8_t)((uint32_t)i * 2654435761u >> 13); }

/* About a second of music with a DAC `ppm` off: every sample arrives once and in order, and it never runs dry. */
static void play(eta_format f, uint32_t rate, uint32_t buffer_ms, int ppm)
{
    static uint8_t s[1024 * 8];
    ring_t *r = &rx.ring;
    atomic_store(&rx.buffer_us, buffer_ms * 1000);
    assert(!(usb_sink.open)(0, f, rate));
    ring_reset(r, f, rate);
    asks = (uint32_t)(nominal_fb(rate) * (1 + ppm * 1e-6));
    nheard = 0; longest = 0;
    uint64_t pos = 0, t0 = now_ns;
    uint32_t level = (uint32_t)((uint64_t)rate * usb_sink.fill_ms(buffer_ms) / 1000), seed = 1;
    for (int c = 0; c < 2000; c++) {
        while (ring_ahead(r) < (int64_t)(rate / 20)) {
            for (uint32_t i = 0; i < 512 * r->bpf; i++) s[i] = sample(pos * r->bpf + i);
            ring_put(r, pos, s, 512);
            pos += 512;
        }
        int64_t d = c ? usb_sink.delay(0, NULL) : 0;
        assert(d >= 0);
        if (d < level) usb_sink.fill(0, r, (uint32_t)(level - d));
        if (!c) usb_sink.start(0);
        seed = seed * 1103515245 + 12345;
        now_ns += 400000 + seed % 200000 + (c % 500 == 499 ? 2000000 : 0);   /* a look every 0.5 ms, sometimes 2 ms late */
    }
    assert(nheard / r->bpf > (now_ns - t0) / 1000 * rate / 1000000 - rate / 50 && !r->gaps && longest <= u.alt[u.cur].out_max && !usb_lost());
    for (size_t i = 0; i < nheard; i++) assert(heard[i] == sample(i));
    usb_sink.stop(0);
    assert(!qn[0] && !qn[1]);
}

static void stream0(const char *formats)   /* what snd-usb-audio says of the DAC's settings: 1 S16_LE, 2 S32_LE, 3 `formats` */
{
    FILE *f = fopen("asound/card0/stream0", "w");
    assert(f && fprintf(f, "Test DAC : USB Audio\n\nPlayback:\n  Status: Running\n    Interface = 1\n    Altset = 2\n"
        "  Interface 1\n    Altset 1\n    Format: S16_LE\n    Channels: 2\n    Rates: 44100, 48000\n"
        "  Interface 1\n    Altset 2\n    Format: S32_LE\n    Channels: 2\n"
        "  Interface 1\n    Altset 3\n    Format: %s\n    Channels: 2\n    DSD raw: DOP=0, bitrev=0\n", formats) > 0 && !fclose(f));
}

static void native_dsd(void)
{
    static uint8_t s[512 * 8];
    static const char *const names[] = { "SPECIAL DSD_U32_BE", "DSD_U32_LE" };
    for (int le = 0; le < 2; le++) {
        eta_format f = le ? ETA_FMT_DSD_U32_LE : ETA_FMT_DSD_U32_BE;
        PLUG(AS(1, 2, 16, 388), AS(2, 4, 32, 776), RAW(3, 0, 776));
        stream0(names[le]);
        alsa_offers(5 | 8 << le, 768000);
        assert(taken() && offers(f, 88200) && offers(f, 705600) && !offers(le ? ETA_FMT_DSD_U32_BE : ETA_FMT_DSD_U32_LE, 88200));
        for (uint32_t rate = 88200; rate <= 705600; rate *= 2) {   /* DSD64 to DSD512: every byte as it came */
            play(f, rate, 10, 300);
            play(f, rate, 50, -300);
        }
        /* PCM at the same clock rate and back: off, then the other setting, every time */
        play(ETA_FMT_S32_LE, 176400, 20, 0);
        assert(setting == 2);
        steps[0] = 0;
        play(f, 176400, 20, 0);
        assert(setting == 3 && !strcmp(steps, "03"));
        steps[0] = 0;
        play(ETA_FMT_S16_LE, 44100, 20, 0);
        assert(setting == 1 && !strcmp(steps, "0r1"));

        /* what never came is DSD silence */
        assert(!(usb_sink.open)(0, f, 88200));
        ring_reset(&rx.ring, f, 88200);
        memset(s, 0x5a, sizeof s);
        ring_put(&rx.ring, 0, s, 256);
        ring_put(&rx.ring, 512, s, 256);
        nheard = 0;
        usb_sink.fill(0, &rx.ring, 1200);   /* and it runs out at the end */
        usb_sink.start(0);
        now_ns += 100000000;
        usb_sink.delay(0, NULL);
        assert(nheard > 768 * 8);
        for (size_t i = 0; i < nheard; i++) assert(heard[i] == (i / 8 < 256 || (i / 8 >= 512 && i / 8 < 768) ? 0x5a : 0x69));
        usb_sink.stop(0);
    }

    /* not certain, so ALSA keeps the DAC and it isn't touched */
    static const char *const unsure[] = { "S32_LE", "SPECIAL", "S32_LE DSD_U32_BE", "DSD_U32_BE DSD_U32_LE", "DSD_U16_LE",
        "DSD_U32_BE\n  Interface 1\n    Altset 4\n    Format: DSD_U32_BE", "S32_LE\n  Interface 1\n    Altset 4\n    Format: DSD_U32_BE",
        "S32_LE\n  Interface 2\n    Altset 3\n    Format: DSD_U32_BE", "S32_LE\nCapture:\n  Interface 1\n    Altset 3\n    Format: DSD_U32_BE" };
    alsa_offers(5 | 8, 768000);
    for (size_t i = 0; i < sizeof unsure / sizeof unsure[0]; i++) {
        PLUG(AS(1, 2, 16, 388), AS(2, 4, 32, 776), RAW(3, 0, 776));
        stream0(unsure[i]);
        assert(!taken() && !claimed);
    }
    unlink("asound/card0/stream0");
    assert(!taken() && !claimed);
    stream0(names[0]);
    PLUG(AS(1, 2, 16, 388), AS(2, 4, 32, 776), RAW(3, 1, 776));   /* PCM and raw in one setting */
    assert(!taken() && !claimed);
    PLUG(AS(1, 2, 16, 388), AS(2, 4, 32, 776), AS(3, 4, 32, 776));   /* its descriptors say PCM */
    assert(!taken() && !claimed);
    static const uint8_t teac[] = { HEAD_OF(0x44, 0x06), AS(1, 2, 16, 388), AS(2, 4, 32, 776), RAW(3, 0, 776) };
    plug(teac, sizeof teac);                                        /* needs a request of its own */
    assert(!taken() && !claimed);
    PLUG(AS(1, 2, 16, 388), AS(2, 4, 32, 776), RAW(3, 0, 392));   /* packets for less than ALSA offers */
    assert(!taken() && given_back == 2);

    /* a raw setting that ALSA doesn't call DSD: PCM as before (DoP goes as 24 bit PCM), and no DSD */
    PLUG(AS(1, 2, 16, 388), AS(2, 4, 32, 776), RAW(3, 0, 776));
    stream0("SPECIAL");
    alsa_offers(5, 768000);
    assert(taken() && !offers(ETA_FMT_DSD_U32_BE, 88200) && (usb_sink.open)(0, ETA_FMT_DSD_U32_BE, 88200) == ETA_ERR_UNSUPPORTED_FORMAT);
    play(ETA_FMT_S32_LE, 176400, 20, 0);
    unlink("asound/card0/stream0");
}

static void whole_dac(void)
{
    char dir[] = "/tmp/usb_outXXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir("asound", 0700) && !mkdir("asound/card0", 0700) && !mkdir("usb", 0700) && !mkdir("usb/001", 0700));
    assert(!symlink("card0", "asound/E2"));
    FILE *f = fopen("asound/card0/usbbus", "w"); assert(f && fputs("001/003\n", f) > 0 && !fclose(f));
    f = fopen("asound/card0/id", "w"); assert(f && fputs("E2\n", f) > 0 && !fclose(f));
    rx.ndev = 1;
    snprintf(rx.alsa_config, sizeof rx.alsa_config, "hw:0");
    ranges[0] = 1; ranges[1] = 0; range(0, 44100, 768000, 0); answer = 14;
    heard = malloc(16u << 20);
    assert(heard && !ring_alloc(&rx.ring));

    /* packets for the rate and one frame more are enough, up to the top rate */
    PLUG(AS(1, 2, 16, 388), AS(2, 3, 24, 582), AS(3, 4, 32, 776));
    alsa_offers(7, 768000);
    assert(taken() && claimed == 2 && !strcmp(rx.dev[0], "hw:CARD=E2,DEV=0") && !strcmp(rx.alsa_config, rx.dev[0]));
    static const uint32_t rates[] = { 44100, 192000, 705600, 768000 }, buffers[] = { 10, 20, 50 };
    for (int i = 0; i < 4; i++) for (int k = 0; k < 3; k++) for (int b = 0; b < 3; b++) for (int ppm = -300; ppm <= 300; ppm += 300)
        play(fmt(k), rates[i], buffers[b], ppm);
    assert(!alsa_opened && !usb_bad());
    usb_sink.close(0);
    assert(!u.direct && given_back == 2);
    assert(taken());   /* and again: nothing was wrong with it */

    /* 24 bits in 4 bytes, which ALSA calls S32_LE; of two such settings the one with more bits */
    PLUG(AS(1, 4, 24, 200), AS(2, 2, 16, 100));
    alsa_offers(5, 192000);
    assert(taken());
    play(ETA_FMT_S32_LE, 192000, 20, 300);
    PLUG(AS(1, 4, 24, 200), AS(2, 4, 32, 200));
    alsa_offers(4, 192000);
    assert(taken() && u.alt[2].alt == 2);

    /* left to ALSA: formats only it offers, packets too small, a MIDI interface, a selector on no input */
    PLUG(AS(1, 4, 32, 776));
    alsa_offers(4 | 8, 768000);
    assert(!taken() && !claimed);
    PLUG(AS(1, 4, 32, 768));
    alsa_offers(4, 768000);
    assert(!taken());
    PLUG(AS(1, 4, 32, 200), 9, 4, 2, 0, 0, 1, 3, 0x20, 0);
    alsa_offers(4, 192000);
    assert(!taken() && !claimed);
    PLUG(AS(1, 4, 32, 200));
    pin = 2;
    assert(!taken());
    pin = 1;
    assert(taken());

    /* taken, but it takes no transfers: ALSA has it from then on, until another output is chosen */
    no_transfers = true;
    assert(!(usb_sink.open)(0, ETA_FMT_S32_LE, 48000));
    ring_reset(&rx.ring, ETA_FMT_S32_LE, 48000);
    assert(!usb_lost());
    usb_sink.fill(0, &rx.ring, 576);
    usb_sink.start(0);
    assert(usb_lost());
    no_transfers = false;
    given_back = alsa_opened = 0;
    assert(!taken() && !usb_lost() && given_back == 2 && !(usb_sink.open)(0, ETA_FMT_S32_LE, 48000) && alsa_opened == 1);
    assert(!taken());
    snprintf(rx.dev[0], sizeof rx.dev[0], "hw:7");
    assert(!taken());
    snprintf(rx.dev[0], sizeof rx.dev[0], "hw:0");
    assert(taken());

    /* the same when its clock doesn't take a rate */
    stuck_clock = true;
    given_back = 0;
    assert((usb_sink.open)(0, ETA_FMT_S32_LE, 96000) == ETA_ERR_NO_DAC && given_back == 2 && !taken());

    /* unplugged is not a failure: taken again when it is back */
    PLUG(AS(1, 4, 32, 200));
    assert(taken() && !(usb_sink.open)(0, ETA_FMT_S32_LE, 48000));
    usb_sink.fill(0, &rx.ring, 576);
    usb_sink.start(0);
    unplugged = true;
    usb_sink.delay(0, NULL);
    assert(usb_lost() && !u.refused[0]);
    eta_caps none = { 0 }, was = alsa_has;
    alsa_has = none;
    assert(!taken());
    alsa_has = was;
    unplugged = false;
    assert(taken());
    native_dsd();
    usb_sink.close(0);
    free(heard);
    unlink("asound/E2"); unlink("asound/card0/usbbus"); unlink("asound/card0/id"); unlink("usb/001/003");
    rmdir("asound/card0"); rmdir("asound"); rmdir("usb/001"); rmdir("usb"); rmdir(dir);
}

int main(void)
{
    assert(parse(dac, sizeof dac));
    assert(u.ac_if == 0 && u.as_if == 1 && u.clock == 41);
    assert(u.alt[0].alt == 1 && u.alt[1].alt == 2 && u.alt[2].alt == 3);
    assert(u.alt[2].ep_out == 1 && u.alt[2].ep_fb == 0x81 && u.alt[2].out_max == 784 && u.alt[2].out_shift == 0 && u.alt[2].fb_max == 4 && u.alt[2].fb_shift == 3);

    static const uint8_t two[] = { 8, 0x24, 0x0a, 41, 3, 7, 0, 0,   8, 0x24, 0x0a, 42, 3, 7, 0, 0,   9, 0x24, 0x0b, 40, 2, 41, 42, 0, 0,
                                   17, 0x24, 2, 1, 1, 1, 0, 40, 2, 3, 0, 0, 0, 0, 0, 0, 0 };
    assert(find_clock(two, sizeof two, 1) == 41);   /* two clocks: the one its selector is on */
    pin = 2;
    assert(find_clock(two, sizeof two, 1) == 42);
    pin = 3;
    assert(!find_clock(two, sizeof two, 1));
    pin = 1;

    /* rates: two single ones and a range; what a packet can't hold is left out */
    ranges[0] = 3; range(0, 44100, 44100, 0); range(1, 48000, 48000, 0); range(2, 96000, 768000, 96000);
    answer = 2 + 12 * 3;
    read_caps();
    assert(offers(ETA_FMT_S16_LE, 44100) && offers(ETA_FMT_S32_LE, 48000) && offers(ETA_FMT_S24_3LE, 192000));
    assert(!offers(ETA_FMT_S16_LE, 88200) && offers(ETA_FMT_S32_LE, 384000) && offers(ETA_FMT_S32_LE, 768000) && !offers(ETA_FMT_S32_LE, 705600));
    ranges[0] = ranges[1] = 255;   /* "65535 of them", but three came */
    read_caps();
    assert(offers(ETA_FMT_S16_LE, 48000));
    for (answer = -1; answer < 14; answer++) { read_caps(); assert(!u.caps.n); }
    answer = sizeof ranges;        /* more than fits */
    read_caps();

    /* feedback: near the rate counts, anything else is left out */
    uint8_t buf[16] = { 0 };
    struct usbdevfs_urb *b = calloc(1, sizeof *b + 4 * sizeof(struct usbdevfs_iso_packet_desc));
    xfer x = { .u = b, .buf = buf };
    b->number_of_packets = 4;
    for (int i = 0; i < 4; i++) b->iso_frame_desc[i] = (struct usbdevfs_iso_packet_desc){ .length = 4, .actual_length = 4 };
    u.nominal = u.fb = nominal_fb(48000);
    u.cur = 0;
    take_fb(&x);                              /* zeros */
    assert(u.fb == u.nominal && !u.odd_fb);
    eta_put32(buf, 0xffffffff); eta_put32(buf + 4, u.nominal + 10); eta_put32(buf + 8, u.nominal + 20); eta_put32(buf + 12, u.nominal + 5000);
    b->iso_frame_desc[3].status = 1;          /* failed: not counted */
    take_fb(&x);
    assert(u.fb == u.nominal + 15);
    for (int i = 0; i < 4; i++) { eta_put32(buf + 4 * i, 2 * u.nominal); b->iso_frame_desc[i].status = 0; }
    take_fb(&x);                              /* only odd ones: as before, and said once */
    assert(u.fb == u.nominal + 15 && u.odd_fb && !usb_lost() && !u.odd_fb);
    u.alt[0].out_max = 6 * 4;                 /* never more than a packet holds */
    eta_put32(buf, u.nominal + 100);
    take_fb(&x);
    assert(u.fb == u.nominal);
    free(b);

    /* cut short anywhere, then damaged at random (the same way every time) */
    for (size_t n = 0; n < sizeof dac; n++) parse(dac, n);
    uint32_t r = 1;
    int still = 0;
    for (int i = 0; i < 300000; i++) {
        uint8_t m[sizeof dac];
        memcpy(m, dac, sizeof m);
        for (int k = 0; k <= i % 4; k++) {
            r = r * 1664525u + 1013904223u;
            m[(r >> 8) % sizeof m] = (uint8_t)(r >> 24);
        }
        pin = (int)(r >> 16 & 7);
        still += parse(m, sizeof m);
    }
    assert(still > 0 && still < 300000);
    pin = 1;
    u.cur = -1;
    whole_dac();
    printf("usb_out: ok (%d of 300000 damaged ones still usable)\n", still);
    return 0;
}
