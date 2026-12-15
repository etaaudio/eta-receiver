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
    r->base = r->hi = 0;
    r->gaps = 0;
    r->in_gap = false;
}

int ring_put(ring_t *r, uint64_t pos, const uint8_t *s, uint32_t frames)
{
    uint64_t end = pos + frames;
    if (end <= r->base) return frames ? RING_LATE : RING_OK;   /* a zero-frame packet at base is on time */
    if (end > r->base + r->cap) return RING_FAR;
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

uint32_t ring_take(ring_t *r, uint8_t *dst, uint32_t frames)
{
    for (uint32_t k = 0; k < frames; k++, r->base++) {
        uint32_t i = (uint32_t)(r->base % r->cap);
        uint8_t *d = dst ? dst + (size_t)k * r->bpf : NULL;
        if (r->have[i]) {
            if (d) memcpy(d, r->buf + (size_t)i * r->bpf, r->bpf);
            r->have[i] = 0;
            r->in_gap = false;
        } else {
            if (d) eta_silence(r->f, d, 1);
            if (!r->in_gap) r->gaps++;
            r->in_gap = true;
        }
    }
    if (r->hi < r->base) r->hi = r->base;
    return frames;
}

/* The previous frame is still in its slot (the ring holds 600 ms; puts reach at most 200 ms ahead). */
void ring_repeat(ring_t *r)
{
    r->base--;
    r->have[r->base % r->cap] = 1;
}

int64_t ring_ahead(const ring_t *r) { return (int64_t)(r->hi - r->base); }
