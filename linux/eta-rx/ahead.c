/* Songs sent ahead (SPEC 10.4): the whole song is stored in memory, by position, and plays on without a network.
 * The helper thread finds out how much memory there is and gives it back; the polling thread stores and plays.
 * Lyte OS follows the same rules (rx/eta.c there). SPDX-License-Identifier: MIT */
#include "rx.h"
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define KEEP_FREE (100ull << 20)   /* for the rest of the system */
#define PIECE     (64u << 20)      /* given back at a time */

const char *ahead_meminfo = "/proc/meminfo";
static uint8_t *mem;               /* addresses for all memory there is; pages come as they are written */
static uint64_t size;
static _Atomic uint64_t used;      /* bytes written since it was given back, from the start */
static _Atomic bool tight;         /* memory is short */

static eta_ahead song;             /* the polling thread's, as is all below */
static struct {
    eta_format f;
    uint32_t bpf, rate;
    int top;                       /* a sample's highest byte; -1: DSD */
    uint64_t cap, now, last, waits;   /* frames; the time, the newest packet, since when it waits */
    uint64_t sound, quiet;         /* frames queued since the last silence, and that silence */
    bool playing, in_gap, ending, dop;
    uint32_t fade;                 /* frames of the end still to come */
    verify_t *v;
} s;

/* ---- the helper thread ---- */

/* After mlockall, which would otherwise fill all of it with pages: hence PROT_NONE first. */
void ahead_alloc(void)
{
    size = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
    if (size > SIZE_MAX / 4) size = SIZE_MAX / 4 + 1;
    void *m = mmap(NULL, (size_t)size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) return;
    if (mlock2(m, (size_t)size, MLOCK_ONFAULT)) munlock(m, (size_t)size);   /* no right to lock: it may be swapped out */
    if (mprotect(m, (size_t)size, PROT_READ | PROT_WRITE)) { munmap(m, (size_t)size); return; }
    madvise(m, (size_t)size, MADV_NOHUGEPAGE);   /* clearing 2 MB at once would hold up the polling thread */
    mem = m;
}

static uint64_t mem_free(void)
{
    char line[128];
    unsigned long long kb = 0;
    FILE *f = fopen(ahead_meminfo, "r");
    while (f && fgets(line, sizeof line, f) && sscanf(line, "MemAvailable: %llu", &kb) != 1) {}
    if (f) fclose(f);
    return kb << 10;
}

uint64_t ahead_free(void) { return mem_free() + atomic_load(&used); }

uint64_t ahead_room(void)   /* bytes a song may take */
{
    uint64_t n = mem ? ahead_free() : 0;
    n = n > KEEP_FREE ? n - KEEP_FREE : 0;
    return n < size ? n : size;
}

void ahead_mind(bool playing)   /* every now and then */
{
    uint64_t n = atomic_load(&used);
    if (playing) { atomic_store(&tight, mem_free() < KEEP_FREE); return; }
    if (!n) return;
    uint64_t k = n % PIECE ? n % PIECE : PIECE;   /* `at` stays on a page's edge */
    uint8_t *at = mem + (n - k);
    munlock(at, (size_t)k);   /* locked pages can't be given back */
    madvise(at, (size_t)k, MADV_DONTNEED);
    if (mlock2(at, (size_t)k, MLOCK_ONFAULT)) munlock(at, (size_t)k);
    atomic_store(&used, n - k);
}

/* ---- the polling thread ---- */

static uint8_t *frame(uint64_t pos) { return mem + pos % s.cap * s.bpf; }
static uint64_t run(void) { return eta_ahead_arrived_to(&song) - song.base; }   /* frames there without a hole */
static bool ready(void) { return run() >= s.rate / 2 || (run() && s.now - s.last >= 500000000ull); }

static void take(ring_t *r, uint8_t *o, uint32_t n);

void ahead_open(ring_t *r, eta_format f, uint32_t rate, uint32_t cap, verify_t *v, uint64_t now)
{
    memset(&s, 0, sizeof s);
    s.f = f;
    s.bpf = eta_bytes_per_frame(f);
    s.top = f == ETA_FMT_S32_LE ? 3 : f == ETA_FMT_S24_3LE || f == ETA_FMT_S24_LE ? 2 : f == ETA_FMT_S16_LE ? 1 : -1;
    s.rate = rate;
    s.cap = cap;
    s.now = s.last = s.waits = now;
    s.v = v;
    eta_ahead_reset(&song);
    r->song = take;
}

int ahead_put(uint64_t pos, const uint8_t *b, uint32_t frames, uint64_t now)
{
    uint64_t end = pos + frames, u = atomic_load_explicit(&used, memory_order_relaxed);
    s.last = now;
    if (end < pos || end > song.base + s.cap) return RING_FAR;
    if (end <= song.base) return frames ? RING_LATE : RING_OK;
    /* memory is short: nothing new far ahead. Near, always: else it could never go on */
    if (atomic_load_explicit(&tight, memory_order_relaxed) && pos > song.base + 10ull * s.rate &&
        (pos >= s.cap || end * s.bpf > u) && u < s.cap * s.bpf) return RING_OK;
    if (eta_ahead_add(&song, pos, end) <= 0) return RING_OK;
    if (pos < song.base) { b += (song.base - pos) * s.bpf; pos = song.base; }
    while (pos < end) {
        uint64_t i = pos % s.cap, k = s.cap - i < end - pos ? s.cap - i : end - pos;
        memcpy(mem + i * s.bpf, b, (size_t)(k * s.bpf));
        if ((i + k) * s.bpf > u) atomic_store_explicit(&used, u = (i + k) * s.bpf, memory_order_relaxed);
        b += k * s.bpf;
        pos += k;
    }
    return RING_OK;
}

static bool dop(void)   /* DSD inside PCM: the top bytes alternate */
{
    if (s.top < 2 || song.base < 2) return false;
    uint8_t a = frame(song.base - 2)[s.top], b = frame(song.base - 1)[s.top];
    return (a == 0x05 && b == 0xfa) || (a == 0xfa && b == 0x05);
}

/* The end: 5 ms that fade out, or are DSD's silence. Then the queue runs out. */
void ahead_end(bool running)
{
    if (s.ending) return;
    s.ending = true;
    s.fade = running && s.playing ? s.rate / 200 : 0;
    s.dop = dop();
}
uint32_t ahead_fading(void) { return s.fade; }

static void fade_out(uint8_t *o, uint32_t n)
{
    uint32_t w = s.bpf / 2, all = s.rate / 200;
    eta_silence(s.f, o, n);
    for (; n && s.fade; n--, s.fade--, o += s.bpf) {
        if (s.top < 0) continue;
        if (s.dop) {
            uint8_t was = frame(song.base - 1)[s.top], mark = (all - s.fade) % 2 ? was : was ^ 0xff;
            for (uint32_t c = 0; c < 2; c++) {
                uint8_t *x = o + c * w + s.top;
                x[0] = mark;
                x[-1] = x[-2] = 0x69;
            }
            continue;
        }
        if (!run()) { s.fade = 0; return; }
        const uint8_t *in = frame(song.base);
        for (uint32_t c = 0; c < 2; c++) {
            uint32_t v = 0;
            for (int i = 0; i <= s.top; i++) v |= (uint32_t)in[c * w + (uint32_t)i] << (8 * (3 - s.top + i));
            v = (uint32_t)(int32_t)((int64_t)(int32_t)v * s.fade / all);
            for (int i = 0; i <= s.top; i++) o[c * w + (uint32_t)i] = (uint8_t)(v >> (8 * (3 - s.top + i)));
            if (s.f == ETA_FMT_S24_LE) o[c * w + 3] = (uint8_t)((int32_t)v >> 31);
        }
        eta_ahead_pass(&song, song.base + 1);
        s.sound++;
    }
}

/* What the DAC gets next (ring_take_dac): the song, or silence while it waits for more of it. */
static void take(ring_t *r, uint8_t *o, uint32_t n)
{
    if (s.ending) { fade_out(o, n); return; }
    if (!s.playing) {
        if (!ready()) { eta_silence(s.f, o, n); s.quiet += n; return; }
        s.playing = true;
        s.sound = 0;
        if (song.base) r->gaps++;   /* it had to wait */
    }
    while (n) {
        uint64_t got = run(), hole = !got && song.n ? song.hole[0].to - song.base : 0, k = got ? got : hole;
        if (!got && (!hole || hole > s.rate / 10)) {   /* nothing, or too much is missing: stand still here */
            s.playing = false;
            s.waits = s.now;
            s.quiet = n;
            eta_silence(s.f, o, n);
            return;
        }
        if (k > n) k = n;
        if (got) {
            if (k > s.cap - song.base % s.cap) k = s.cap - song.base % s.cap;
            memcpy(o, frame(song.base), (size_t)(k * s.bpf));
            if (s.v) verify_packet(s.v, s.f, song.base, frame(song.base), (uint32_t)k);
        } else {
            eta_silence(s.f, o, (uint32_t)k);
            if (!s.in_gap) r->gaps++;
        }
        s.in_gap = !got;
        eta_ahead_pass(&song, song.base + k);
        s.sound += k;
        o += k * s.bpf;
        n -= (uint32_t)k;
    }
}

/* How many of the `want` frames the DAC has room for to give it now, with `queued` of `fill` there; 0 before the start. */
uint32_t ahead_want(uint32_t want, bool running, bool low, uint64_t now)
{
    s.now = now;
    if (!s.playing && now - s.waits > 2000000000ull && song.n && !run()) {   /* nobody fills the hole: play what is behind it */
        eta_ahead_pass(&song, song.hole[0].to);
        s.waits = now;
    }
    if (!running) return ready() ? want : 0;
    return s.playing && !low && run() < want ? (uint32_t)run() : want;   /* wait for the rest as long as the queue lasts */
}

void ahead_dry(void)   /* the DAC ran out: all it had has been played */
{
    s.playing = false;
    s.waits = s.now;
    s.sound = s.quiet = 0;
}

/* For STATUS. What the DAC plays now: while music plays, its queue ends with `sound` frames of it, after `quiet` silent ones. */
void ahead_snap(rx_snap *o, int64_t delay)
{
    uint64_t left = delay > 0 ? (uint64_t)delay : 0, at = song.base;
    if (s.playing && left > s.sound) { left -= s.sound; at -= s.sound; }
    else if (s.playing) { at -= left; left = 0; }
    left = left > s.quiet ? left - s.quiet : 0;
    at = at > left ? at - left : 0;
    o->committed = at + (uint64_t)(delay > 0 ? delay : 0);
    o->ring_level = (int64_t)(song.hi - song.base);
    o->arrived_to = eta_ahead_arrived_to(&song);
    o->song_base = song.base;
    o->last_audio_ns = s.playing || run() || song.n ? s.now : s.last > s.waits ? s.last : s.waits;   /* T_IDLE counts from when nothing is left */
    o->holes = song.n < ETA_NACK_MAX ? song.n : ETA_NACK_MAX;
    memcpy(o->hole, song.hole, (size_t)o->holes * sizeof *o->hole);
}
