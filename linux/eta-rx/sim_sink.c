/* Design item 23: --no-alsa. SPDX-License-Identifier: MIT
 * A pretend DAC that behaves like ALSA: frames written queue up and are
 * "played" at nominal rate x (1 + sim_ppm/1e6) on CLOCK_MONOTONIC_RAW. */
#include "rx.h"
#include <time.h>

static const uint32_t pcm_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000, 1411200 };
static const uint32_t dsd_rates[] = { 88200, 176400, 352800, 705600, 1411200 };

static struct {
    uint32_t rate;
    uint64_t written, played_base, t0;
    bool running;
    uint8_t scratch[(RX_MAX_RATE / 1000 * ETA_ALSA_FILL_MS + 1024) * RX_MAX_BPF];
} sim;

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

static int open_(eta_format f, uint32_t rate) { (void)f; sim.rate = rate; return 0; }

static void reset(void) { sim.written = sim.played_base = 0; sim.running = false; }

static uint64_t played(void)
{
    if (!sim.running) return sim.played_base;
    double d = (double)(raw_ns() - sim.t0) * 1e-9 * sim.rate * (1.0 + rx.sim_ppm / 1e6);
    return sim.played_base + (uint64_t)d;
}

double sim_played(uint64_t *raw, uint64_t *written)
{
    *raw = raw_ns();
    *written = sim.written;
    if (!sim.running) return (double)sim.played_base;
    return (double)sim.played_base + (double)(*raw - sim.t0) * 1e-9 * sim.rate * (1.0 + rx.sim_ppm / 1e6);
}

static int64_t delay(void)
{
    uint64_t p = played();
    if (p > sim.written) {   /* ran dry: an underrun, as ALSA would report */
        sim.played_base = sim.written;
        sim.running = false;
        return -1;
    }
    return (int64_t)(sim.written - p);
}

static void fill(ring_t *r, uint32_t frames)
{
    while (frames) {
        uint32_t n = frames < sizeof sim.scratch / RX_MAX_BPF ? frames : (uint32_t)(sizeof sim.scratch / RX_MAX_BPF);
        ring_take(r, sim.scratch, n);
        sim.written += n;
        frames -= n;
    }
}

static void start(void) { sim.t0 = raw_ns(); sim.running = true; }
static void stop(void) { sim.played_base = played(); sim.running = false; }

static void close_(void) {}
const sink_ops sim_sink = { "simulated", caps, open_, reset, delay, fill, start, stop, close_ };
