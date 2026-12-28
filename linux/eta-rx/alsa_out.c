/* Design item 22: ALSA output. SPDX-License-Identifier: MIT
 *
 * The helper thread probes, opens and reopens the device; the polling thread
 * only calls avail_update, state, mmap_begin/commit and start (plus drop/prepare
 * after an underrun). The handle is published through an atomic pointer, and the
 * polling thread marks itself busy while it uses it, so the helper never closes
 * a handle mid-call. Opened non-blocking: nothing here waits. */
#include "rx.h"
#include <alsa/asoundlib.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>

static const uint32_t pcm_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000, 1411200 };
static const uint32_t dsd_rates[] = { 88200, 176400, 352800, 705600, 1411200 };

static struct {
    _Atomic(snd_pcm_t *) h;
    _Atomic int busy;              /* polling thread is inside a call */
    snd_pcm_uframes_t buffer;
    bool mono;                     /* its timestamps are CLOCK_MONOTONIC */
    atomic_bool gone;              /* unplugged while it was open */
} a[RX_MAX_DACS];               /* revision 1.10: one per DAC in use; [0] leads */

static snd_pcm_format_t alsa_fmt(eta_format f)
{
    switch (f) {
    case ETA_FMT_S16_LE:     return SND_PCM_FORMAT_S16_LE;
    case ETA_FMT_S24_3LE:    return SND_PCM_FORMAT_S24_3LE;
    case ETA_FMT_S24_LE:     return SND_PCM_FORMAT_S24_LE;
    case ETA_FMT_S32_LE:     return SND_PCM_FORMAT_S32_LE;
    case ETA_FMT_DSD_U32_BE: return SND_PCM_FORMAT_DSD_U32_BE;
    case ETA_FMT_DSD_U32_LE: return SND_PCM_FORMAT_DSD_U32_LE;
    default:                 return SND_PCM_FORMAT_UNKNOWN;
    }
}

/* hw params for (f, rate), stereo, mmap interleaved, no resampling. 0 or <0. */
static int base_params(snd_pcm_t *h, snd_pcm_hw_params_t *p, eta_format f, uint32_t rate)
{
    int r;
    if ((r = snd_pcm_hw_params_any(h, p)) < 0) return r;
    if ((r = snd_pcm_hw_params_set_rate_resample(h, p, 0)) < 0) return r;
    if ((r = snd_pcm_hw_params_set_access(h, p, SND_PCM_ACCESS_MMAP_INTERLEAVED)) < 0) return r;
    if ((r = snd_pcm_hw_params_set_format(h, p, alsa_fmt(f))) < 0) return r;
    if ((r = snd_pcm_hw_params_set_channels(h, p, 2)) < 0) return r;
    return snd_pcm_hw_params_test_rate(h, p, rate, 0) < 0 ? -EINVAL : snd_pcm_hw_params_set_rate(h, p, rate, 0);
}

static void caps(eta_caps *c)
{
    static const eta_format pcm[] = { ETA_FMT_S16_LE, ETA_FMT_S24_3LE, ETA_FMT_S24_LE, ETA_FMT_S32_LE };
    static const eta_format dsd[] = { ETA_FMT_DSD_U32_BE, ETA_FMT_DSD_U32_LE };
    snd_pcm_t *h;
    snd_pcm_hw_params_t *p;
    c->n = 0;
    rx.dac_name[0] = 0;
    if (snd_pcm_open(&h, rx.dev[0], SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) return;
    snd_pcm_hw_params_alloca(&p);
    for (size_t i = 0; i < 4; i++)
        for (size_t k = 0; k < sizeof pcm_rates / sizeof pcm_rates[0]; k++)
            if (c->n < ETA_CAPS_MAX && base_params(h, p, pcm[i], pcm_rates[k]) == 0) c->e[c->n++] = (eta_cap_entry){ (uint8_t)pcm[i], pcm_rates[k] };
    for (size_t i = 0; i < 2; i++)
        for (size_t k = 0; k < sizeof dsd_rates / sizeof dsd_rates[0]; k++)
            if (c->n < ETA_CAPS_MAX && base_params(h, p, dsd[i], dsd_rates[k]) == 0) c->e[c->n++] = (eta_cap_entry){ (uint8_t)dsd[i], dsd_rates[k] };
    snd_pcm_info_t *info;
    char *name = NULL;
    snd_pcm_info_alloca(&info);
    if (snd_pcm_info(h, info) == 0 && snd_card_get_name(snd_pcm_info_get_card(info), &name) == 0) {
        snprintf(rx.dac_name, sizeof rx.dac_name, "%s", name);
        free(name);
    }
    /* dac_label names what Linux can't see, such as the DAC on an S/PDIF HAT's output; it
     * belongs to the configured device, so a DAC picked in eta-tui shows its own name. */
    if (rx.dac_name[0] && rx.dac_label && rx.dac_label[0] && !strcmp(rx.dev[0], rx.alsa_config))
        snprintf(rx.dac_name, sizeof rx.dac_name, "%s", rx.dac_label);
    snd_pcm_close(h);
}

/* Helper: take the handle away from the polling thread, wait until it is out, close. */
static void close_(int d)
{
    snd_pcm_t *h = atomic_exchange(&a[d].h, NULL);
    while (atomic_load(&a[d].busy)) sched_yield();
    if (h) snd_pcm_close(h);
    atomic_store(&a[d].gone, false);
}

static int open_(int d, eta_format f, uint32_t rate)
{
    snd_pcm_t *h;
    snd_pcm_hw_params_t *p;
    snd_pcm_sw_params_t *sw;
    unsigned period = 5000, buffer = 40000;   /* µs, nearest allowed */
    unsigned level = atomic_load(&rx.buffer_us);
    if (level < ETA_LOW_LATENCY_MS * 1000) {   /* small buffer: small periods, so less sits in the queue */
        period = level < 3000 ? 250 : 1000;
        buffer = 4 * eta_alsa_fill_us(level);
        if (buffer < 4 * period) buffer = 4 * period;
    }
    snd_pcm_uframes_t boundary;
    close_(d);
    if (d >= rx.ndev || snd_pcm_open(&h, rx.dev[d], SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) < 0) return ETA_ERR_NO_DAC;
    snd_pcm_hw_params_alloca(&p);
    snd_pcm_sw_params_alloca(&sw);
    if (base_params(h, p, f, rate) < 0) { snd_pcm_close(h); return ETA_ERR_UNSUPPORTED_FORMAT; }
    if (snd_pcm_hw_params_set_period_time_near(h, p, &period, NULL) < 0 ||
        snd_pcm_hw_params_set_buffer_time_near(h, p, &buffer, NULL) < 0 || snd_pcm_hw_params(h, p) < 0 ||
        snd_pcm_hw_params_get_buffer_size(p, &a[d].buffer) < 0 || snd_pcm_sw_params_current(h, sw) < 0 ||
        snd_pcm_sw_params_get_boundary(sw, &boundary) < 0 ||
        snd_pcm_sw_params_set_start_threshold(h, sw, boundary) < 0 ||   /* only snd_pcm_start starts it */
        snd_pcm_sw_params_set_tstamp_mode(h, sw, SND_PCM_TSTAMP_ENABLE) < 0) {
        snd_pcm_close(h);
        return ETA_ERR_UNSUPPORTED_FORMAT;
    }
    /* Revision 1.10: follower DACs are held to the leader by their positions at one instant: the
     * hardware pointer's timestamp, on CLOCK_MONOTONIC, says when each position was true. */
    a[d].mono = snd_pcm_sw_params_set_tstamp_type(h, sw, SND_PCM_TSTAMP_TYPE_MONOTONIC) == 0;
    if (snd_pcm_sw_params(h, sw) < 0 || snd_pcm_prepare(h) < 0) {
        snd_pcm_close(h);
        return ETA_ERR_UNSUPPORTED_FORMAT;
    }
    atomic_store(&a[d].h, h);
    return 0;
}

/* Polling thread: the handle, or NULL while the helper reopens. */
static snd_pcm_t *enter(int d)
{
    atomic_store(&a[d].busy, 1);
    snd_pcm_t *h = atomic_load(&a[d].h);
    if (!h) atomic_store(&a[d].busy, 0);
    return h;
}
static void leave(int d) { atomic_store(&a[d].busy, 0); }

static int64_t delay(int d, uint64_t *at)
{
    if (at) *at = rx_mono();
    snd_pcm_t *h = enter(d);
    if (!h) return 0;
    snd_pcm_sframes_t avail = snd_pcm_avail_update(h);
    /* Unplugged, avail_update gives its last value for ever; only the state tells (mmap'd too: no system call). */
    if (snd_pcm_state(h) == SND_PCM_STATE_DISCONNECTED) atomic_store(&a[d].gone, true);
    snd_pcm_uframes_t av;
    snd_htimestamp_t ts;
    /* the queue as of the last hardware pointer update, and when that was (no system call: mmap'd status) */
    if (at && avail >= 0 && a[d].mono && snd_pcm_htimestamp(h, &av, &ts) == 0 && (ts.tv_sec || ts.tv_nsec)) {
        uint64_t t = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        if (t <= *at && *at - t < 20000000ull) { avail = (snd_pcm_sframes_t)av; *at = t; }
    }
    leave(d);
    if (avail < 0 || (snd_pcm_uframes_t)avail > a[d].buffer) return -1;   /* -EPIPE: underrun */
    return (int64_t)(a[d].buffer - (snd_pcm_uframes_t)avail);
}

static void fill(int d, ring_t *r, uint32_t frames)
{
    snd_pcm_t *h = enter(d);
    if (!h) return;
    while (frames) {
        const snd_pcm_channel_area_t *ar;
        snd_pcm_uframes_t off, n = frames;
        if (snd_pcm_mmap_begin(h, &ar, &off, &n) < 0 || !n) break;
        ring_take_dac(r, d, (uint8_t *)ar[0].addr + ar[0].first / 8 + off * ar[0].step / 8, (uint32_t)n);
        if (snd_pcm_mmap_commit(h, off, n) != (snd_pcm_sframes_t)n) break;
        frames -= (uint32_t)n;
    }
    leave(d);
}

static void start(int d)
{
    snd_pcm_t *h = enter(d);
    if (h) { snd_pcm_start(h); leave(d); }
}

static void stop(int d)
{
    snd_pcm_t *h = enter(d);
    if (h) { snd_pcm_drop(h); snd_pcm_prepare(h); leave(d); }
}

bool alsa_lost(int d) { return atomic_load(&a[d].gone); }

int alsa_outputs(rx_output *o, int max)
{
    int card = -1, n = 0;
    while (n < max && snd_card_next(&card) == 0 && card >= 0) {
        char hw[16];
        snd_ctl_t *ctl;
        snprintf(hw, sizeof hw, "hw:%d", card);
        if (snd_ctl_open(&ctl, hw, 0) < 0) continue;
        snd_ctl_card_info_t *ci;
        snd_pcm_info_t *pi;
        snd_ctl_card_info_alloca(&ci);
        snd_pcm_info_alloca(&pi);
        int dev = -1;
        if (snd_ctl_card_info(ctl, ci) == 0) {
            while (snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev >= 0) {   /* first device that can play */
                snd_pcm_info_set_device(pi, (unsigned)dev);
                snd_pcm_info_set_subdevice(pi, 0);
                snd_pcm_info_set_stream(pi, SND_PCM_STREAM_PLAYBACK);
                if (snd_ctl_pcm_info(ctl, pi) == 0) break;
            }
            if (dev >= 0) {
                snprintf(o[n].id, sizeof o[n].id, "hw:CARD=%s,DEV=%d", snd_ctl_card_info_get_id(ci), dev);
                snprintf(o[n].name, sizeof o[n].name, "%s", snd_ctl_card_info_get_name(ci));
                o[n].card = card;
                n++;
            }
        }
        snd_ctl_close(ctl);
    }
    if (n < max && usb_held(&o[n])) n++;
    return n;
}

const sink_ops alsa_sink = { "alsa", caps, open_, stop, delay, fill, start, stop, close_, NULL };
