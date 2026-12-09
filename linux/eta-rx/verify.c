/* Design item 25: --verify. SPDX-License-Identifier: MIT
 * Every frame after the sync preamble is checked as it arrives, before it
 * enters the ring. Frames that never arrive count as missing: a stream with
 * gaps is not bit-perfect even if every frame that did arrive matched. */
#include "rx.h"
#include <string.h>

void verify_reset(verify_t *v) { memset(v, 0, sizeof *v); }

void verify_packet(verify_t *v, eta_format f, uint64_t pos, const uint8_t *s, uint32_t n)
{
    if (!v->synced) {
        int64_t off = eta_ts_sync(&v->st, f, s, n, &v->ts);
        if (off < 0) return;
        v->synced = true;
        v->sig_pos0 = v->next = pos + (uint64_t)off;
    }
    uint64_t end = pos + n, from = pos;
    if (end <= v->next) return;                    /* duplicate, or still inside the preamble */
    if (from > v->next) v->missing += from - v->next;
    if (from < v->next) from = v->next;
    uint16_t bpf = eta_bytes_per_frame(f);
    uint32_t cnt = (uint32_t)(end - from);
    v->mismatches += eta_ts_check(&v->ts, f, v->ts.start + (from - v->sig_pos0), s + (from - pos) * bpf, cnt,
                                  v->have_first ? NULL : &v->first);
    if (v->mismatches && !v->have_first) v->have_first = true;
    v->checked += cnt;
    v->next = end;
}
