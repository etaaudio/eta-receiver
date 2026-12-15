/* eta-rx's receive ring with follower DAC cursors (revision 1.10, SPEC 10.1). SPDX-License-Identifier: MIT */
#include "../linux/eta-rx/rx.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

uint64_t rx_mono(void) { return 0; }

static ring_t r;

static void put(uint64_t pos, uint32_t n)
{
    int16_t s[2 * 64];
    for (uint32_t k = 0; k < n; k++) s[2 * k] = s[2 * k + 1] = (int16_t)(pos + k);
    assert(ring_put(&r, pos, (const uint8_t *)s, n) == RING_OK);
}

static int16_t take(int d)   /* one frame of DAC d: its position's value, or 0 for silence */
{
    int16_t s[2];
    ring_take_dac(&r, d, (uint8_t *)s, 1);
    return s[0];
}

int main(void)
{
    assert(ring_alloc(&r) == 0);
    memset(r.buf, 0x55, (size_t)RX_RING_FRAMES * RX_MAX_BPF);   /* an earlier stream's audio */
    ring_reset(&r, ETA_FMT_S16_LE, 48000);
    put(10, 64);
    put(74, 6);
    put(90, 30);                                   /* 80..89 never arrive */
    ring_seek(&r, 1, 5);                           /* a follower starting before the stream: silence, never old audio */
    assert(take(1) == 0 && r.tail == 0);
    r.base = 10;                                   /* the leader starts at the first frame */
    for (int i = 10; i < 30; i++) assert(take(0) == i);
    ring_seek(&r, 1, 12);                          /* the follower holds the ring at 12 */
    assert(r.tail == 12 && take(1) == 12 && r.tail == 13);
    r.mute[1] = 2;                                 /* starting on silence: the cursor waits */
    assert(take(1) == 0 && take(1) == 0 && r.cur[1] == 13 && take(1) == 13);
    r.cur[1] = 12;
    ring_release(&r, 1);
    assert(r.tail == 30 && r.mute[1] == 0);
    ring_seek(&r, 1, 20);                          /* starting behind the leader: frames it already took */
    for (int i = 20; i < 30; i++) assert(take(1) == i);
    for (int i = 30; i < 80; i++) assert(take(0) == i);
    assert(take(0) == 0 && r.gaps == 1);           /* 80: a gap, counted for the leader only */
    for (int i = 30; i < 80; i++) assert(take(1) == i);
    assert(take(1) == 0 && r.gaps == 1);
    ring_seek(&r, 1, r.cur[1] - 2);                /* a repeat slip across the gap: still silence */
    assert(take(1) == 79 && take(1) == 0);
    ring_repeat(&r, 2);                            /* the leader's repeat slip too */
    assert(take(0) == 79 && take(0) == 0);
    assert(ring_put(&r, r.tail + r.cap - 1, (const uint8_t *)"\0\0\0\0\0\0\0\0", 2) == RING_FAR);   /* the follower's slots stay */
    printf("ring: ok\n");
    return 0;
}
