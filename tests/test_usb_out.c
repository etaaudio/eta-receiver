/* What usb_out.c reads from a DAC, which may say anything: its descriptors, its clock's rates and its
 * feedback. Whole, cut short and damaged. No DAC and no USB needed. SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdarg.h>
#include <sys/ioctl.h>
static int fake_ioctl(int fd, unsigned long req, ...);
#define ioctl fake_ioctl
#include "../linux/eta-rx/usb_out.c"
#undef ioctl

struct rx rx;
const sink_ops alsa_sink;
uint64_t rx_mono(void) { return 0; }
int alsa_outputs(rx_output *o, int max) { (void)o; (void)max; return 0; }
uint32_t ring_take_dac(ring_t *r, int d, uint8_t *dst, uint32_t n) { (void)r; (void)d; (void)dst; (void)n; return 0; }

static uint8_t ranges[2 + 12 * 40];   /* the clock's answer to "which rates?" */
static int answer;                    /* how many bytes of it come back */
static int fake_ioctl(int fd, unsigned long req, ...)
{
    (void)fd;
    va_list ap;
    va_start(ap, req);
    struct usbdevfs_ctrltransfer *c = va_arg(ap, struct usbdevfs_ctrltransfer *);
    va_end(ap);
    if (req != USBDEVFS_CONTROL || c->bRequest != 2) return -1;
    int n = answer < c->wLength ? answer : c->wLength;
    if (n > 0) memcpy(c->data, ranges, (size_t)n);
    return n;
}

#define AS(alt, sub, bits, max) \
    9, 4, 1, alt, 2, 1, 2, 0x20, 0,   16, 0x24, 1, 1, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,   6, 0x24, 2, 1, sub, bits, \
    7, 5, 0x01, 5, (max) & 255, (max) >> 8, 1,   8, 0x25, 1, 0, 0, 0, 0, 0,   7, 5, 0x81, 0x11, 4, 0, 4
static const uint8_t dac[] = {
    18, 1, 0, 2, 0xef, 2, 1, 64, 1, 2, 3, 4, 0, 1, 1, 2, 3, 1,
    9, 2, 0, 0, 2, 1, 0, 0x80, 50,
    9, 4, 0, 0, 0, 1, 1, 0x20, 0,                                                  /* control interface */
    9, 0x24, 1, 0, 2, 8, 0, 0, 0,
    8, 0x24, 0x0a, 41, 3, 7, 0, 0,                                                 /* clock source 41 */
    8, 0x24, 0x0b, 40, 1, 41, 0, 0,                                                /* selector 40, its input 41 */
    17, 0x24, 2, 1, 1, 1, 0, 40, 2, 3, 0, 0, 0, 0, 0, 0, 0,                        /* input terminal 1, clock 40 */
    9, 4, 1, 0, 0, 1, 2, 0x20, 0,                                                  /* streaming interface, off */
    AS(1, 2, 16, 392), AS(2, 3, 24, 588), AS(3, 4, 32, 784),
};

static void range(int i, uint32_t lo, uint32_t hi, uint32_t step)
{
    eta_put32(ranges + 2 + 12 * i, lo); eta_put32(ranges + 6 + 12 * i, hi); eta_put32(ranges + 10 + 12 * i, step);
}

static bool offers(eta_format f, uint32_t rate)
{
    for (int i = 0; i < (int)u.caps.n; i++) if (u.caps.e[i].format == f && u.caps.e[i].rate == rate) return true;
    return false;
}

static bool parse(const uint8_t *b, size_t n)   /* from a block of exactly n bytes: AddressSanitizer sees a read past it */
{
    uint8_t *m = malloc(n ? n : 1);
    memcpy(m, b, n);
    bool ok = find_alts(m, n);
    free(m);
    for (int k = 0; k < 3; k++)   /* whatever it said: only what the rest of the file can play */
        assert(!u.alt[k].alt || (u.alt[k].subslot == k + 2 && u.alt[k].ch == 2 && u.alt[k].ep_out && u.alt[k].ep_fb && u.alt[k].out_max &&
                                 u.alt[k].out_max <= 1024 && u.alt[k].out_shift <= 3 && u.alt[k].fb_shift <= 5 && u.alt[k].fb_max >= 3));
    return ok;
}

int main(void)
{
    assert(parse(dac, sizeof dac));
    assert(u.ac_if == 0 && u.as_if == 1 && u.clock == 41);
    assert(u.alt[0].alt == 1 && u.alt[1].alt == 2 && u.alt[2].alt == 3);
    assert(u.alt[2].ep_out == 1 && u.alt[2].ep_fb == 0x81 && u.alt[2].out_max == 784 && u.alt[2].out_shift == 0 && u.alt[2].fb_max == 4 && u.alt[2].fb_shift == 3);

    /* rates: two single ones and a range; what a packet can't hold is left out */
    ranges[0] = 3; range(0, 44100, 44100, 0); range(1, 48000, 48000, 0); range(2, 96000, 768000, 96000);
    answer = 2 + 12 * 3;
    read_caps();
    assert(offers(ETA_FMT_S16_LE, 44100) && offers(ETA_FMT_S32_LE, 48000) && offers(ETA_FMT_S24_3LE, 192000));
    assert(!offers(ETA_FMT_S16_LE, 88200) && offers(ETA_FMT_S32_LE, 384000) && !offers(ETA_FMT_S32_LE, 768000));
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
    take_fb(&x);                              /* zeros */
    assert(u.fb == u.nominal);
    eta_put32(buf, 0xffffffff); eta_put32(buf + 4, u.nominal + 10); eta_put32(buf + 8, u.nominal + 20); eta_put32(buf + 12, u.nominal + 5000);
    b->iso_frame_desc[3].status = 1;          /* failed: not counted */
    take_fb(&x);
    assert(u.fb == u.nominal + 15);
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
        still += parse(m, sizeof m);
    }
    assert(still > 0 && still < 300000);
    printf("usb_out: ok (%d of 300000 damaged ones still usable)\n", still);
    return 0;
}
