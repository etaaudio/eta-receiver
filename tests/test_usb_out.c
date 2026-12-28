/* usb_out.c against a pretend DAC (eta-usb/tests/pretend_dac.h): which ones are taken, that every sample arrives, and that
 * ALSA gets a DAC that fails. What a DAC says, whole or damaged, is tested in eta-usb. SPDX-License-Identifier: MIT */
#include "../eta-usb/tests/pretend_dac.h"
#include <sys/stat.h>
#define ioctl fake_ioctl
#define ASOUND "asound"   /* in a new empty folder */
#define USBDEV "usb"
#define nanosleep fake_sleep
#include "../eta-usb/usb_dac.c"
#include "../linux/eta-rx/usb_out.c"
#undef ioctl
#undef nanosleep

struct rx rx;
uint64_t rx_mono(void) { return now_ns; }
int alsa_outputs(rx_output *o, int max) { (void)o; (void)max; return 0; }

static eta_caps alsa_has;             /* what ALSA offers for the DAC */
static int alsa_opened;
static void a_caps(eta_caps *c) { *c = alsa_has; snprintf(rx.dac_name, sizeof rx.dac_name, "Test DAC"); }
static int a_open(int d, eta_format f, uint32_t rate) { (void)d; (void)f; (void)rate; alsa_opened++; return 0; }
static void a_close(int d) { (void)d; }
const sink_ops alsa_sink = { .name = "alsa", .caps = a_caps, .open = a_open, .close = a_close };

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
    asks = (uint32_t)((uint32_t)(((uint64_t)rate << 16) / 8000) * (1 + ppm * 1e-6));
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
    assert(nheard / r->bpf > (now_ns - t0) / 1000 * rate / 1000000 - rate / 50 && !r->gaps && longest <= u.d.a->out_max && !usb_lost());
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
        assert(taken() && listed((eta_cap_entry){ (uint8_t)f, 88200 }) && listed((eta_cap_entry){ (uint8_t)f, 705600 }) && !bytes(le ? ETA_FMT_DSD_U32_BE : ETA_FMT_DSD_U32_LE));
        for (uint32_t rate = 88200; rate <= 705600; rate *= 2) {   /* DSD64 to DSD512: every byte as it came */
            play(f, rate, 10, 300);
            play(f, rate, 50, -300);
        }
        /* PCM at the same clock rate and back: off, then the other setting, every time */
        play(ETA_FMT_S32_LE, 176400, 20, 0);
        assert(alt_now == 2);
        play(f, 176400, 20, 0);
        assert(alt_now == 3);
        play(ETA_FMT_S16_LE, 44100, 20, 0);
        assert(alt_now == 1);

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
    assert(!taken() && !claimed);

    /* a raw setting that ALSA doesn't call DSD: PCM as before (DoP goes as 24 bit PCM), and no DSD */
    PLUG(AS(1, 2, 16, 388), AS(2, 4, 32, 776), RAW(3, 0, 776));
    stream0("SPECIAL");
    alsa_offers(5, 768000);
    assert(taken() && !bytes(ETA_FMT_DSD_U32_BE) && (usb_sink.open)(0, ETA_FMT_DSD_U32_BE, 88200) == ETA_ERR_UNSUPPORTED_FORMAT);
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
    rx.busy = true;
    snprintf(rx.alsa_config, sizeof rx.alsa_config, "hw:0");
    ranges[0] = 1; ranges[1] = 0; range(0, 44100, 768000, 0); answer = 14;
    heard = malloc(16u << 20);
    assert(heard && !ring_alloc(&rx.ring));

    /* packets for the rate and one frame more are enough, up to the top rate */
    PLUG(AS(1, 2, 16, 388), AS(2, 3, 24, 582), AS(3, 4, 32, 776));
    alsa_offers(7, 768000);
    rx.busy = false;   /* only in busy mode */
    assert(!taken() && !claimed);
    rx.busy = true;
    assert(taken() && claimed == 2 && !strcmp(rx.dev[0], "hw:CARD=E2,DEV=0") && !strcmp(rx.alsa_config, rx.dev[0]));
    static const uint32_t rates[] = { 44100, 192000, 705600, 768000 }, buffers[] = { 10, 20, 50 };
    for (int i = 0; i < 4; i++) for (int k = 0; k < 3; k++) for (int b = 0; b < 3; b++) for (int ppm = -300; ppm <= 300; ppm += 300)
        play(fmts[k], rates[i], buffers[b], ppm);
    /* it asks for one and a half times the rate: played as before, and said once */
    assert(!(usb_sink.open)(0, ETA_FMT_S32_LE, 48000));
    ring_reset(&rx.ring, ETA_FMT_S32_LE, 48000);
    asks = 72000 * 65536ull / 8000;
    usb_sink.fill(0, &rx.ring, 576);
    usb_sink.start(0);
    now_ns += 40000000;
    usb_sink.delay(0, NULL);
    assert(u.odd_fb && u.d.fb == 48000 * 65536ull / 8000 && !usb_lost() && !u.odd_fb);
    usb_sink.stop(0);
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
    assert(taken() && u.d.set[2].alt == 2);

    /* left to ALSA and never touched: formats only it offers, packets too small, a MIDI interface */
    PLUG(AS(1, 4, 32, 776));
    alsa_offers(4 | 8, 768000);
    assert(!taken() && !claimed);
    PLUG(AS(1, 4, 32, 768));
    alsa_offers(4, 768000);
    assert(!taken() && !claimed);
    PLUG(AS(1, 4, 32, 200), 9, 4, 2, 0, 0, 1, 3, 0x20, 0);
    alsa_offers(4, 192000);
    assert(!taken() && !claimed);
    /* what only its clock tells, once it is taken: refused for good, not taken again every second */
    PLUG(AS(1, 4, 32, 200));
    pin = 2;
    assert(!taken() && given_back == 2 && claimed == 2);
    pin = 1;
    assert(!taken() && claimed == 2);
    PLUG(AS(1, 4, 32, 200));
    answer = 0;
    assert(!taken() && !taken() && claimed == 2);
    answer = 14;
    PLUG(AS(1, 4, 32, 200));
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

    /* unplugged before the first song: the helper sees that itself */
    PLUG(AS(1, 4, 32, 200));
    assert(taken() && !usb_lost());
    unplugged = true;
    assert(usb_lost());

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
    /* plugged in, but not ours to open yet: asked again twice before ALSA gets it (root may open anything) */
    if (geteuid()) {
        eta_caps c;
        assert(!chmod("usb/001/003", 0));
        usb_sink.caps(&c); assert(!c.n && !u.direct);
        assert(!chmod("usb/001/003", 0600));
        assert(taken() && !u.denied);
        usb_sink.close(0);
        assert(!chmod("usb/001/003", 0));
        usb_sink.caps(&c); assert(!c.n);
        usb_sink.caps(&c); assert(!c.n);
        usb_sink.caps(&c); assert(c.n == alsa_has.n && !u.direct && !u.denied);
        assert(!chmod("usb/001/003", 0600));
        /* not allowed once, and by the next try the card is another one, not on USB: ALSA gets it, not "no DAC" for ever */
        assert(!chmod("usb/001/003", 0));
        usb_sink.caps(&c); assert(!c.n);
        assert(!rename("asound/card0/usbbus", "asound/card0/other"));
        usb_sink.caps(&c); assert(c.n == alsa_has.n && !u.direct);
        assert(!rename("asound/card0/other", "asound/card0/usbbus") && !chmod("usb/001/003", 0600));
    }
    free(heard);
    unlink("asound/E2"); unlink("asound/card0/usbbus"); unlink("asound/card0/id"); unlink("usb/001/003");
    rmdir("asound/card0"); rmdir("asound"); rmdir("usb/001"); rmdir("usb"); rmdir(dir);
}

int main(void)
{
    whole_dac();
    printf("usb_out: ok\n");
    return 0;
}
