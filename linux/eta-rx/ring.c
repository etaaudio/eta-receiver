/* Design item 21: the receive ring. SPDX-License-Identifier: MIT
 * Samples are placed by wire position (SPEC 4.3); a per-frame flag marks what
 * arrived, so anything missing plays as silence and is counted as a gap. */
#include "rx.h"
#include <stdlib.h>
#include <string.h>

int ring_alloc(ring_t *r)
{
    r->buf = malloc((size_t)RX_RING_FRAMES * RX_MAX_BPF);
    r->have = calloc(RX_RING_FRAMES, 1);
    return r->buf && r->have ? 0 : -1;
}

void ring_reset(ring_t *r, eta_format f, uint32_t rate)
{
    r->f = f;
    r->bpf = eta_bytes_per_frame(f);
    r->cap = (uint32_t)((uint64_t)rate * ETA_RX_RING_MS / 1000);
    if (r->cap > RX_RING_FRAMES) r->cap = RX_RING_FRAMES;
    memset(r->have, 0, r->cap);
    r->base = r->hi = r->tail = 0;
    memset(r->cur, 0, sizeof r->cur);
    memset(r->mute, 0, sizeof r->mute);
    r->live = 0;
    r->gaps = 0;
    r->in_gap = false;
    r->song = NULL;
}

int ring_put(ring_t *r, uint64_t pos, const uint8_t *s, uint32_t frames)
{
    uint64_t end = pos + frames;
    if (end <= r->base) return frames ? RING_LATE : RING_OK;   /* a zero-frame packet at base is on time */
    if (end > r->tail + r->cap) return RING_FAR;   /* a follower DAC may still need the slots behind base */
    if (pos < r->base) {   /* partly played: keep the rest */
        s += (r->base - pos) * r->bpf;
        frames -= (uint32_t)(r->base - pos);
        pos = r->base;
    }
    while (frames) {
        uint32_t i = (uint32_t)(pos % r->cap), n = r->cap - i < frames ? r->cap - i : frames;
        memcpy(r->buf + (size_t)i * r->bpf, s, (size_t)n * r->bpf);
        memset(r->have + i, 1, n);
        s += (size_t)n * r->bpf;
        pos += n;
        frames -= n;
    }
    if (end > r->hi) r->hi = end;
    return RING_OK;
}

/* have[]: 1 = arrived; once every DAC has taken a frame it is freed: 2 if it held audio, else 0.
 * A DAC stepping back (a repeat slip, a follower starting behind) gets the 2s back as audio, so
 * a frame that never arrived (or belongs to an earlier stream) still plays as silence. */
static void retail(ring_t *r)
{
    uint64_t t = r->base;
    for (int d = 1; d < RX_MAX_DACS; d++)
        if (r->live >> d & 1 && r->cur[d] < t) t = r->cur[d];
    uint32_t i = (uint32_t)(r->tail % r->cap);
    for (uint64_t q = r->tail; q < t && q < r->tail + r->cap; q++) {
        r->have[i] = r->have[i] == 1 ? 2 : 0;   /* a 2 here is from the lap before: this frame never arrived */
        if (++i == r->cap) i = 0;
    }
    for (uint64_t q = t; q < r->tail; q++) r->have[q % r->cap] = r->have[q % r->cap] == 2;
    r->tail = t;
}

/* d = 0: the leader DAC, at base (committed_pos), counting gaps. d > 0: a follower DAC at its own cursor. */
uint32_t ring_take_dac(ring_t *r, int d, uint8_t *dst, uint32_t frames)
{
    if (r->song) { r->song(r, dst, frames); return frames; }
    uint64_t *c = d ? &r->cur[d] : &r->base;
    uint32_t k = 0;
    if (d && r->mute[d]) {   /* a follower starting: silence until it knows where it plays */
        k = frames < r->mute[d] ? frames : r->mute[d];
        if (dst) eta_silence(r->f, dst, k);
        r->mute[d] -= k;
    }
    while (k < frames) {   /* a run at a time: frames that arrived, or a gap */
        uint32_t i = (uint32_t)(*c % r->cap), left = frames - k < r->cap - i ? frames - k : r->cap - i, n = 1;
        uint8_t *o = dst ? dst + (size_t)k * r->bpf : NULL;
        bool got = r->have[i] == 1;
        while (n < left && (r->have[i + n] == 1) == got) n++;
        if (o && got) memcpy(o, r->buf + (size_t)i * r->bpf, (size_t)n * r->bpf);
        else if (o) eta_silence(r->f, o, n);
        if (!d && !got && !r->in_gap) r->gaps++;
        if (!d) r->in_gap = !got;
        k += n;
        *c += n;
    }
    if (r->hi < r->base) r->hi = r->base;
    retail(r);
    return frames;
}

uint32_t ring_take(ring_t *r, uint8_t *dst, uint32_t frames) { return ring_take_dac(r, 0, dst, frames); }

/* The previous frames are still in their slots (the ring holds 600 ms; puts reach at most 200 ms ahead). */
void ring_repeat(ring_t *r, uint32_t n)
{
    r->base = r->base > n ? r->base - n : 0;
    retail(r);
}

void ring_seek(ring_t *r, int d, uint64_t pos)
{
    r->cur[d] = pos;
    r->live |= (uint8_t)(1u << d);
    retail(r);
}

void ring_release(ring_t *r, int d)
{
    r->live &= (uint8_t)~(1u << d);
    r->mute[d] = 0;
    retail(r);
}

/* DoP (DSD over PCM): the top byte of every sample alternates 0x05 / 0xFA. Looks at the
 * last two frames taken, which are still in their slots. */
bool ring_dop(const ring_t *r)
{
    int top = r->f == ETA_FMT_S32_LE ? 3 : r->f == ETA_FMT_S24_3LE || r->f == ETA_FMT_S24_LE ? 2 : -1;
    if (top < 0 || r->base < 2) return false;
    uint8_t a = r->buf[(size_t)((r->base - 2) % r->cap) * r->bpf + top];
    uint8_t b = r->buf[(size_t)((r->base - 1) % r->cap) * r->bpf + top];
    return (a == 0x05 && b == 0xFA) || (a == 0xFA && b == 0x05);
}

int64_t ring_ahead(const ring_t *r) { return (int64_t)(r->hi - r->base); }
