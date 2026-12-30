/* alsa_out.c without a sound card: a pretend ALSA, whose card can be unplugged while it plays. As in the kernel
 * (snd_pcm_dev_disconnect) and alsa-lib, an unplugged one keeps its last position and only its state changes.
 * SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include "../linux/eta-rx/alsa_out.c"

static _Atomic int card = 1, card2 = 1;   /* 0: unplugged; another number: plugged in again. card2: the second DAC's, in test_open.c */
static _Atomic int opened, closed, started;   /* started: the leader DAC */
struct _snd_pcm { int card, dev; bool running; uint64_t t0, looked; snd_pcm_uframes_t written, last, frames; uint32_t rate, width; uint8_t *mem; snd_pcm_channel_area_t ar[2]; };
struct _snd_pcm_hw_params { unsigned rate; };
struct _snd_pcm_sw_params { int x; };
struct _snd_pcm_info { int x; };
enum { FRAMES = 8192 };
/* test_open.c: also S16 and 96 kHz (not card 2), a buffer of 40 ms as asked for, and cards that take their time to open, or refuse. They
 * play no more than 5 ms between two looks: a busy machine doesn't run them dry. Card 11 is card 1 plugged in again. */
static bool wide;
static _Atomic bool refuses, dry;             /* dry: runs dry at the next look */
static _Atomic bool plays_on[RX_MAX_DACS];   /* started, and not stopped since */
enum { FIRST = 0xee };                        /* the first byte of a stream, in test_open.c */
static _Atomic bool from_first;              /* the leader was given that */
static _Atomic uint8_t heard[RX_MAX_DACS];   /* the first byte of what each was given last, but for silence */

static int plugged(int dev) { return dev ? card2 : card; }
static bool there(snd_pcm_t *h) { return h->card == plugged(h->dev); }
static snd_pcm_uframes_t queued(snd_pcm_t *h)
{
    if (there(h)) {
        uint64_t t = rx_mono(), n;
        if (wide && t - h->looked > 5000000) h->t0 += t - h->looked - 5000000;
        h->looked = t;
        n = h->running ? (t - h->t0) * h->rate / 1000000000ull : 0;
        h->last = n < h->written ? h->written - (snd_pcm_uframes_t)n : 0;
    }
    return h->last;
}
snd_pcm_state_t snd_pcm_state(snd_pcm_t *h) { return !there(h) ? SND_PCM_STATE_DISCONNECTED : h->running ? SND_PCM_STATE_RUNNING : SND_PCM_STATE_PREPARED; }
snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t *h)
{
    snd_pcm_uframes_t q = queued(h);
    if (dry && h->running) { dry = false; return -EPIPE; }
    return h->running && !q ? -EPIPE : (snd_pcm_sframes_t)(h->frames - q);
}
int snd_pcm_open(snd_pcm_t **h, const char *n, snd_pcm_stream_t s, int m)
{
    (void)s; (void)m;
    int dev = atoi(n + 3);   /* "hw:1" */
    if (!plugged(dev)) return -ENODEV;
    *h = calloc(1, sizeof **h);
    (*h)->card = plugged(dev);
    (*h)->dev = dev;
    (*h)->width = 4;
    (*h)->frames = FRAMES;
    if (wide) usleep(3000);
    opened++;
    return 0;
}
int snd_pcm_close(snd_pcm_t *h) { plays_on[h->dev] = false; free(h->mem); free(h); closed++; return 0; }
int snd_pcm_start(snd_pcm_t *h) { if (!there(h)) return -ENODEV; if (!h->dev) started++; h->running = plays_on[h->dev] = true; h->t0 = h->looked = rx_mono(); return 0; }
int snd_pcm_drop(snd_pcm_t *h) { if (!there(h)) return -ENODEV; h->running = plays_on[h->dev] = false; h->written = 0; return 0; }
int snd_pcm_prepare(snd_pcm_t *h) { return there(h) ? 0 : -ENODEV; }
int snd_pcm_mmap_begin(snd_pcm_t *h, const snd_pcm_channel_area_t **ar, snd_pcm_uframes_t *off, snd_pcm_uframes_t *n)
{
    if (!there(h)) return -ENODEV;
    if (*n > h->frames - queued(h)) *n = h->frames - queued(h);
    *ar = h->ar;
    *off = 0;
    return 0;
}
snd_pcm_sframes_t snd_pcm_mmap_commit(snd_pcm_t *h, snd_pcm_uframes_t off, snd_pcm_uframes_t n)
{
    (void)off;
    h->written += n;
    if (n && h->mem[0]) heard[h->dev] = h->mem[0];
    if (n && h->mem[0] == FIRST && !h->dev) from_first = true;
    return (snd_pcm_sframes_t)n;
}
int snd_pcm_htimestamp(snd_pcm_t *h, snd_pcm_uframes_t *av, snd_htimestamp_t *t) { (void)h; (void)av; (void)t; return -1; }
/* 48 kHz S32 only, unless wide; the rest always works */
size_t snd_pcm_hw_params_sizeof(void) { return sizeof(snd_pcm_hw_params_t); }
size_t snd_pcm_sw_params_sizeof(void) { return sizeof(snd_pcm_sw_params_t); }
size_t snd_pcm_info_sizeof(void) { return sizeof(snd_pcm_info_t); }
int snd_pcm_hw_params_any(snd_pcm_t *h, snd_pcm_hw_params_t *p) { (void)p; return there(h) ? 0 : -ENODEV; }
int snd_pcm_hw_params_set_rate_resample(snd_pcm_t *h, snd_pcm_hw_params_t *p, unsigned v) { (void)h; (void)p; (void)v; return 0; }
int snd_pcm_hw_params_set_access(snd_pcm_t *h, snd_pcm_hw_params_t *p, snd_pcm_access_t v) { (void)h; (void)p; (void)v; return 0; }
int snd_pcm_hw_params_set_format(snd_pcm_t *h, snd_pcm_hw_params_t *p, snd_pcm_format_t f) { (void)p; h->width = f == SND_PCM_FORMAT_S16_LE ? 2 : 4; return f == SND_PCM_FORMAT_S32_LE || (wide && h->card != 2 && f == SND_PCM_FORMAT_S16_LE) ? 0 : -EINVAL; }
int snd_pcm_hw_params_set_channels(snd_pcm_t *h, snd_pcm_hw_params_t *p, unsigned v) { (void)h; (void)p; (void)v; return 0; }
int snd_pcm_hw_params_test_rate(snd_pcm_t *h, snd_pcm_hw_params_t *p, unsigned r, int d) { (void)p; (void)d; return r == 48000 || (wide && h->card != 2 && r == 96000) ? 0 : -EINVAL; }
int snd_pcm_hw_params_set_rate(snd_pcm_t *h, snd_pcm_hw_params_t *p, unsigned r, int d) { (void)d; h->rate = p->rate = r; return 0; }
int snd_pcm_hw_params_set_period_time_near(snd_pcm_t *h, snd_pcm_hw_params_t *p, unsigned *v, int *d) { (void)h; (void)p; (void)v; (void)d; return 0; }
int snd_pcm_hw_params_set_buffer_time_near(snd_pcm_t *h, snd_pcm_hw_params_t *p, unsigned *v, int *d) { (void)h; (void)p; (void)v; (void)d; return 0; }
int snd_pcm_hw_params(snd_pcm_t *h, snd_pcm_hw_params_t *p)
{
    (void)p;
    if (refuses) return -EINVAL;
    if (wide) h->frames = h->rate / 25;
    h->mem = calloc(h->frames, h->width * 2);
    for (unsigned i = 0; i < 2; i++) h->ar[i] = (snd_pcm_channel_area_t){ h->mem, i * h->width * 8, h->width * 16 };
    return 0;
}
int snd_pcm_hw_params_get_buffer_size(const snd_pcm_hw_params_t *p, snd_pcm_uframes_t *v) { *v = wide ? p->rate / 25 : FRAMES; return 0; }
int snd_pcm_sw_params_current(snd_pcm_t *h, snd_pcm_sw_params_t *p) { (void)h; (void)p; return 0; }
int snd_pcm_sw_params_get_boundary(const snd_pcm_sw_params_t *p, snd_pcm_uframes_t *v) { (void)p; *v = 1u << 30; return 0; }
int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *h, snd_pcm_sw_params_t *p, snd_pcm_uframes_t v) { (void)h; (void)p; (void)v; return 0; }
int snd_pcm_sw_params_set_tstamp_mode(snd_pcm_t *h, snd_pcm_sw_params_t *p, snd_pcm_tstamp_t v) { (void)h; (void)p; (void)v; return 0; }
int snd_pcm_sw_params_set_tstamp_type(snd_pcm_t *h, snd_pcm_sw_params_t *p, snd_pcm_tstamp_type_t v) { (void)h; (void)p; (void)v; return 0; }
int snd_pcm_sw_params(snd_pcm_t *h, snd_pcm_sw_params_t *p) { (void)h; (void)p; return 0; }
int snd_pcm_info(snd_pcm_t *h, snd_pcm_info_t *i) { (void)h; (void)i; return 0; }
int snd_pcm_info_get_card(const snd_pcm_info_t *i) { (void)i; return 0; }
int snd_card_get_name(int c, char **n) { (void)c; *n = strdup("Test DAC"); return 0; }
/* alsa_outputs: no cards to list, unless wide: those that are there */
static int listing;
int snd_card_next(int *c) { while (++*c < 2) if (wide && plugged(*c)) return 0; *c = -1; return 0; }
int snd_ctl_open(snd_ctl_t **c, const char *n, int m) { (void)c; (void)m; listing = atoi(n + 3); return wide ? 0 : -ENODEV; }
int snd_ctl_close(snd_ctl_t *c) { (void)c; return 0; }
size_t snd_ctl_card_info_sizeof(void) { return 1; }
int snd_ctl_card_info(snd_ctl_t *c, snd_ctl_card_info_t *i) { (void)c; (void)i; return wide ? 0 : -1; }
const char *snd_ctl_card_info_get_id(const snd_ctl_card_info_t *i) { (void)i; return listing ? "Beside" : card % 10 == 2 ? "Second" : "First"; }
const char *snd_ctl_card_info_get_name(const snd_ctl_card_info_t *i) { (void)i; return ""; }
int snd_ctl_pcm_next_device(snd_ctl_t *c, int *d) { (void)c; *d = wide && *d < 0 ? 0 : -1; return 0; }
int snd_ctl_pcm_info(snd_ctl_t *c, snd_pcm_info_t *i) { (void)c; (void)i; return wide ? 0 : -1; }
void snd_pcm_info_set_device(snd_pcm_info_t *i, unsigned v) { (void)i; (void)v; }
void snd_pcm_info_set_subdevice(snd_pcm_info_t *i, unsigned v) { (void)i; (void)v; }
void snd_pcm_info_set_stream(snd_pcm_info_t *i, snd_pcm_stream_t v) { (void)i; (void)v; }

#ifndef PRETEND_ALSA_ONLY
struct rx rx;
static uint64_t now_ns = 1000000000;
uint64_t rx_mono(void) { return now_ns; }
bool usb_held(rx_output *o) { (void)o; return false; }

int main(void)
{
    rx.ndev = 1;
    snprintf(rx.dev[0], sizeof rx.dev[0], "hw:0");
    atomic_store(&rx.buffer_us, 20000);
    assert(!ring_alloc(&rx.ring));
    ring_reset(&rx.ring, ETA_FMT_S32_LE, 48000);
    eta_caps c;
    alsa_sink.caps(&c);
    assert(c.n == 1);

    assert(!alsa_sink.open(0, ETA_FMT_S32_LE, 48000));
    alsa_sink.fill(0, &rx.ring, 960);
    alsa_sink.start(0);
    now_ns += 5000000;
    assert(alsa_sink.delay(0, NULL) == 720 && !alsa_lost(0));
    now_ns += 15000000;
    assert(alsa_sink.delay(0, NULL) == -1 && !alsa_lost(0));        /* ran dry: not unplugged */
    alsa_sink.stop(0);
    alsa_sink.fill(0, &rx.ring, 960);
    alsa_sink.start(0);
    now_ns += 5000000;
    assert(alsa_sink.delay(0, NULL) == 720);
    card = 0;                                                       /* unplugged */
    now_ns += 5000000;
    assert(alsa_sink.delay(0, NULL) == 720 && alsa_lost(0));        /* the position stands still: no underrun to count */
    alsa_sink.caps(&c);
    assert(!c.n && alsa_sink.open(0, ETA_FMT_S32_LE, 48000) == ETA_ERR_NO_DAC && !alsa_lost(0));
    card = 2;                                                       /* back */
    alsa_sink.caps(&c);
    assert(c.n == 1 && !alsa_sink.open(0, ETA_FMT_S32_LE, 48000) && alsa_sink.delay(0, NULL) == 0 && !alsa_lost(0));
    card = 3;                                                       /* out and in again between two looks */
    assert(alsa_sink.delay(0, NULL) == 0 && alsa_lost(0));
    alsa_sink.close(0);
    assert(!alsa_lost(0) && opened == closed);
    puts("ok: an unplugged DAC is noticed, and plays again when it is back");
    return 0;
}
#endif
