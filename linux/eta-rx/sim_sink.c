/* Design item 23: --no-alsa. SPDX-License-Identifier: MIT
 * Pretend DACs that behave like ALSA: frames written queue up and are
 * "played" at nominal rate x (1 + sim_ppm/1e6) on CLOCK_MONOTONIC_RAW.
 * One per sim_ppm value (revision 1.10: several DACs on one receiver). */
#include "rx.h"
#include <time.h>

static const uint32_t pcm_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000, 1411200 };
static const uint32_t dsd_rates[] = { 88200, 176400, 352800, 705600, 1411200 };

static struct {
    uint32_t rate;
    uint64_t written, played_base, t0;
    bool running;
} sim[RX_MAX_DACS];
static uint8_t scratch[(RX_MAX_RATE / 1000 * ETA_ALSA_FILL_MS + 1024) * RX_MAX_BPF];   /* poll thread only */

static uint64_t raw_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void caps(eta_caps *c)
{
    c->n = 0;
    for (size_t i = 0; i < sizeof pcm_rates / sizeof pcm_rates[0]; i++) {
        c->e[c->n++] = (eta_cap_entry){ ETA_FMT_S16_LE, pcm_rates[i] };
        c->e[c->n++] = (eta_cap_entry){ ETA_FMT_S24_3LE, pcm_rates[i] };   /* beyond item 23: lets CI test 24-bit */
        c->e[c->n++] = (eta_cap_entry){ ETA_FMT_S24_LE, pcm_rates[i] };
        c->e[c->n++] = (eta_cap_entry){ ETA_FMT_S32_LE, pcm_rates[i] };
    }
    for (size_t i = 0; i < sizeof dsd_rates / sizeof dsd_rates[0]; i++)
        c->e[c->n++] = (eta_cap_entry){ ETA_FMT_DSD_U32_BE, dsd_rates[i] };
}

static int open_(int d, eta_format f, uint32_t rate) { (void)f; sim[d].rate = rate; return 0; }

static void reset(int d) { sim[d].written = sim[d].played_base = 0; sim[d].running = false; }

/* Frames played (fractional) at CLOCK_MONOTONIC_RAW raw. */
static double played_at(int d, uint64_t raw)
{
    if (!sim[d].running) return (double)sim[d].played_base;
    return (double)sim[d].played_base + (double)(raw - sim[d].t0) * 1e-9 * sim[d].rate * (1.0 + rx.sim_ppm[d] / 1e6);
}

double sim_played(int d, uint64_t *raw, uint64_t *written)
{
    *raw = raw_ns();
    *written = sim[d].written;
    return played_at(d, *raw);
}

static int64_t delay(int d, uint64_t *at)
{
    uint64_t p = (uint64_t)played_at(d, raw_ns());
    if (at) *at = rx_mono();
    if (p > sim[d].written) {   /* ran dry: an underrun, as ALSA would report */
        sim[d].played_base = sim[d].written;
        sim[d].running = false;
        return -1;
    }
    return (int64_t)(sim[d].written - p);
}

static void fill(int d, ring_t *r, uint32_t frames)
{
    while (frames) {
        uint32_t n = frames < sizeof scratch / RX_MAX_BPF ? frames : (uint32_t)(sizeof scratch / RX_MAX_BPF);
        ring_take_dac(r, d, scratch, n);
        sim[d].written += n;
        frames -= n;
    }
}

static void start(int d) { sim[d].t0 = raw_ns(); sim[d].running = true; }
static void stop(int d) { sim[d].played_base = (uint64_t)played_at(d, raw_ns()); sim[d].running = false; }

static void close_(int d) { (void)d; }
const sink_ops sim_sink = { "simulated", caps, open_, reset, delay, fill, start, stop, close_, NULL };
