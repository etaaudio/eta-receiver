/* Songs sent ahead: what the DAC is given (linux/eta-rx/ahead.c). SPDX-License-Identifier: MIT */
#include "../linux/eta-rx/rx.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { RATE = 48000 };
#define MS 1000000ull
static ring_t r;
static rx_snap st;
static uint64_t now;
static uint8_t buf[RATE * 8];
uint64_t rx_mono(void) { return now; }
void verify_packet(verify_t *v, eta_format f, uint64_t p, const uint8_t *s, uint32_t n) { (void)v; (void)f; (void)p; (void)s; (void)n; }

static void memory(int mb)
{
    FILE *f = fopen(ahead_meminfo, "w");
    fprintf(f, "MemTotal: 1 kB\nMemFree: 1 kB\nMemAvailable: %d kB\n", mb << 10);
    fclose(f);
}
static uint32_t sample(eta_format f, uint64_t pos)   /* left justified, large, of both signs */
{
    uint32_t v = pos & 64 ? 0x7ffff000u - (uint32_t)(pos % 64) * 65536 : 0x80001000u + (uint32_t)(pos % 64) * 65536;
    return f == ETA_FMT_S16_LE ? v & 0xffff0000u : f == ETA_FMT_S32_LE ? v : v & 0xffffff00u;
}
static uint32_t used_bytes(eta_format f) { return f == ETA_FMT_S16_LE ? 2 : f == ETA_FMT_S32_LE ? 4 : 3; }
static int put(eta_format f, bool dop, uint64_t pos, uint32_t n)
{
    static uint8_t b[RATE * 8];
    uint32_t w = eta_bytes_per_frame(f) / 2u, k = used_bytes(f);
    memset(b, 0, sizeof b);
    for (uint32_t i = 0; i < n * 2; i++) {
        uint32_t v = dop ? ((pos + i / 2) % 2 ? 0xfa123400u : 0x05567800u) : sample(f, pos + i / 2);
        for (uint32_t j = 0; j < k; j++) b[i * w + j] = (uint8_t)(v >> (8 * (4 - k + j)));
        if (f == ETA_FMT_S24_LE) b[i * w + 3] = (uint8_t)((int32_t)v >> 31);
    }
    return ahead_put(pos, b, n, now);
}
static uint32_t got(eta_format f, uint32_t frame, uint32_t ch)
{
    uint32_t w = eta_bytes_per_frame(f) / 2u, k = used_bytes(f), v = 0;
    for (uint32_t j = 0; j < k; j++) v |= (uint32_t)buf[(frame * 2 + ch) * w + j] << (8 * (4 - k + j));
    return v;
}
static void take(uint32_t n) { memset(buf, 0xaa, sizeof buf); ring_take_dac(&r, 0, buf, n); }
static void start(eta_format f, uint32_t cap) { ring_reset(&r, f, RATE); ahead_open(&r, f, RATE, cap, NULL, now); }

static void song(eta_format f, bool dop)
{
    start(f, RATE * 10);
    put(f, dop, 0, 20000);
    assert(ahead_want(960, false, true, now += MS) == 0);         /* under half a second: not yet */
    put(f, dop, 20100, 7900);                                     /* 100 frames are missing */
    assert(ahead_want(960, false, true, now += 500 * MS) == 960); /* nothing more came for half a second: play what there is */
    take(20100);
    if (!dop) for (uint32_t i = 0; i < 20100; i++) for (uint32_t c = 0; c < 2; c++) assert(got(f, i, c) == (i < 20000 ? sample(f, i) : 0));
    assert(r.gaps == 1);
    ahead_snap(&st, 500);
    assert(st.committed == 20100 && st.arrived_to == 28000 && st.holes == 0);
    put(f, dop, 40000, 1000);                                     /* too much is missing: wait at 28000 */
    assert(ahead_want(960, true, false, now += MS) == 960);
    take(7900);
    assert(ahead_want(960, true, false, now += MS) == 0);         /* as long as the DAC has enough */
    assert(ahead_want(960, true, true, now += MS) == 960);
    take(960);
    for (uint32_t i = 0; i < 960; i++) assert(!got(f, i, 0) && !got(f, i, 1));
    ahead_snap(&st, 1000);
    assert(st.committed - 1000 == 28000 - 40 && st.holes == 1 && st.hole[0].from == 28000 && st.hole[0].to == 40000);
    put(f, dop, 28000, 12000);                                    /* the hole is filled */
    now += 500 * MS;
    assert(ahead_want(960, true, true, now) == 960);
    take(960);
    if (!dop) for (uint32_t i = 0; i < 960; i++) assert(got(f, i, 0) == sample(f, 28000 + i));
    ahead_snap(&st, 960);
    assert(st.committed - 960 == 28000 && r.gaps == 2);

    ahead_end(true);
    assert(ahead_fading() == RATE / 200);
    take(RATE / 200 + 100);
    assert(!ahead_fading());
    for (uint32_t i = 0; i < RATE / 200 + 100; i++) for (uint32_t c = 0; c < 2; c++) {
        uint32_t v = got(f, i, c), all = RATE / 200;
        if (i >= all) assert(!v);
        else if (dop) assert((v & 0xffff00) == 0x696900 && v >> 24 == ((28960 + i) % 2 ? 0xfa : 0x05));
        else {
            double want = (double)(int32_t)sample(f, 28960 + i) * (all - i) / all;
            assert((double)(int32_t)v - want < 65536 && want - (double)(int32_t)v < 65536);
            if (f == ETA_FMT_S24_LE) assert(buf[(i * 2 + c) * 4 + 3] == (v >> 31 ? 0xff : 0));
        }
    }
    ahead_snap(&st, 0);
    assert(st.song_base == (dop ? 28960 : 28960 + RATE / 200));
}

int main(void)
{
    char name[] = "/tmp/ahead-XXXXXX";
    assert(mkstemp(name) >= 0 && !ring_alloc(&r));
    ahead_meminfo = name;
    memory(300);
    ahead_alloc();
    assert(ahead_room() == 200ull << 20);                         /* all but 100 MB */
    song(ETA_FMT_S16_LE, false);
    song(ETA_FMT_S24_3LE, false);
    song(ETA_FMT_S24_LE, false);
    song(ETA_FMT_S32_LE, false);
    song(ETA_FMT_S32_LE, true);
    song(ETA_FMT_S24_3LE, true);

    /* DSD: its silence, at the end too */
    start(ETA_FMT_DSD_U32_BE, RATE * 10);
    memset(buf, 0x33, sizeof buf);
    ahead_put(0, buf, RATE, now);
    assert(ahead_want(100, false, true, now) == 100);
    take(100);
    assert(buf[0] == 0x33 && buf[799] == 0x33);
    ahead_end(true);
    take(RATE / 200);
    for (int i = 0; i < RATE / 200 * 8; i++) assert(buf[i] == 0x69);

    /* past the end of the memory it starts over, and nothing goes further than was granted */
    start(ETA_FMT_S32_LE, 30000);
    assert(put(ETA_FMT_S32_LE, false, 0, 30000) == RING_OK && put(ETA_FMT_S32_LE, false, 30000, 1) == RING_FAR);
    assert(ahead_want(20000, false, true, now) == 20000);
    take(20000);
    assert(put(ETA_FMT_S32_LE, false, 30000, 20000) == RING_OK && put(ETA_FMT_S32_LE, false, 100, 100) == RING_LATE);
    take(30000);
    for (uint32_t i = 0; i < 30000; i++) assert(got(ETA_FMT_S32_LE, i, 1) == sample(ETA_FMT_S32_LE, 20000 + i));
    ahead_snap(&st, 0);
    assert(st.committed == 50000 && st.ring_level == 0);
    ahead_want(960, true, true, now); take(960);                  /* nothing left: the time runs from now on */
    uint64_t left = now;
    ahead_want(960, true, true, now += 1000 * MS); ahead_snap(&st, 0);
    assert(st.last_audio_ns == left);

    while (ahead_room() > 200ull << 20) ahead_mind(false);        /* all of it given back */
    memory(50);                                                   /* short: near the play position only */
    start(ETA_FMT_S32_LE, RATE * 100);
    ahead_mind(true);
    put(ETA_FMT_S32_LE, false, RATE * 20ull, 1000);
    ahead_snap(&st, 0);
    assert(st.ring_level == 0);
    put(ETA_FMT_S32_LE, false, RATE * 5ull, 1000);
    ahead_snap(&st, 0);
    assert(st.ring_level == RATE * 5 + 1000);
    unlink(name);
    puts("ok songs sent ahead: stored, waiting, the end, memory");
    return 0;
}
