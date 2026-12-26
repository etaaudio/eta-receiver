/* Sends ETA's test signal ahead (SPEC 10.4) to the receiver on one network port, as a sender of songs does. The DAC at the other end judges it.
 * send_ahead <port> <seconds of sound> [gone from] [gone for] [lost packets in 1,000]: seconds in which nothing goes out or comes in.
 * FILL=<seconds>: sends 100 times as fast for that long, to fill the receiver's memory, then closes the stream.
 * Ends well when all arrived, the song ended by itself and the receiver has its memory back. SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "eta_ahead.h"
#include "eta_testsignal.h"
#include "eta_timeline.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { RATE = 48000, BPF = 4, PER = 357, CYCLE = 4000, PORT = 47111 };   /* 1,452 bytes at most */
static int s, loss;
static struct sockaddr_in6 to;
static uint8_t m[1500];
static double from_, for_, began;
static double sec(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static bool gone(void) { double t = sec() - began; return began > 0 && for_ > 0 && t > from_ && t < from_ + for_; }
#define PUT(tag, p, n) eta_ctrl_add_tlv(m, sizeof m, (tag), (p), (uint8_t)(n))
static void out(size_t n) { if (!gone() && (!loss || rand() % 1000 >= loss)) sendto(s, m, n, 0, (struct sockaddr *)&to, sizeof to); }
static void hello(void)
{
    uint8_t v = 1;
    eta_ctrl_begin(m, sizeof m, ETA_T_HELLO, 77);
    PUT(ETA_TAG_VERSIONS, &v, 1); PUT(ETA_TAG_NAME, "ahead", 5); PUT(ETA_TAG_DEVICE_ID, "eta-ahead-test-0", 16);
    out((size_t)eta_ctrl_finish(m));
}
static ssize_t in(uint8_t *b, size_t cap, eta_tlv_index *t)
{
    struct sockaddr_in6 a;
    for (;;) {
        socklen_t l = sizeof a;
        ssize_t n = recvfrom(s, b, cap, 0, (struct sockaddr *)&a, &l);
        if (n <= 0) return 0;
        if (gone() || (loss && rand() % 1000 < loss) || eta_validate(b, (size_t)n, 0) < 0 || b[3] == ETA_T_HELLO || b[3] == ETA_T_AUDIO || eta_tlv_index_build(b, (size_t)n, t)) continue;
        if (b[3] == ETA_T_CAPS) to = a;
        return n;
    }
}
static void nap(double t) { if (t > 0) nanosleep(&(struct timespec){ (time_t)t, (long)((t - (double)(time_t)t) * 1e9) }, NULL); }

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    double fill = getenv("FILL") ? atof(getenv("FILL")) : 0;
    uint32_t idx = if_nametoindex(argv[1]);
    uint64_t end = (uint64_t)(atof(argv[2]) * RATE), memory = 0, sent = 0;
    if (argc > 4) { from_ = atof(argv[3]); for_ = atof(argv[4]); }
    if (argc > 5) loss = atoi(argv[5]);
    s = socket(AF_INET6, SOCK_DGRAM, 0);
    to = (struct sockaddr_in6){ .sin6_family = AF_INET6, .sin6_port = htons(PORT), .sin6_scope_id = idx };
    inet_pton(AF_INET6, "ff02::1", &to.sin6_addr);
    setsockopt(s, IPPROTO_IPV6, IPV6_MULTICAST_IF, &idx, sizeof idx);
    fcntl(s, F_SETFL, O_NONBLOCK);
    static uint8_t b[2048];
    eta_tlv_index t;
    for (int i = 0; i < 40 && !memory; i++) {
        hello(); nap(.1);
        while (in(b, sizeof b, &t)) if (b[3] == ETA_T_CAPS && t.v[ETA_TAG_AHEAD_BYTES]) memory = eta_get64(t.v[ETA_TAG_AHEAD_BYTES]);
    }
    if (!memory) { puts("FAILED: no receiver that stores songs"); return 1; }
    uint16_t gen = (uint16_t)getpid();
    uint8_t g[2], ra[4], mp[2], cy[2], ah[4], f = ETA_FMT_S16_LE, ppc = (uint8_t)eta_packets_per_cycle(RATE, BPF, 1452 - ETA_AUDIO_HDR, CYCLE);
    uint32_t grant = 0;
    for (int i = 0; i < 40 && !grant; i++) {
        eta_put16(g, gen); eta_put32(ra, RATE); eta_put16(mp, 1452); eta_put16(cy, CYCLE); eta_put32(ah, UINT32_MAX);
        eta_ctrl_begin(m, sizeof m, ETA_T_OPEN, 77);
        PUT(ETA_TAG_GENERATION, g, 2); PUT(ETA_TAG_FORMAT, &f, 1); PUT(ETA_TAG_RATE, ra, 4); PUT(ETA_TAG_MAX_PACKET, mp, 2);
        PUT(ETA_TAG_PACKETS_PER_CYCLE, &ppc, 1); PUT(ETA_TAG_CYCLE_US, cy, 2); PUT(ETA_TAG_AHEAD_FRAMES, ah, 4);
        out((size_t)eta_ctrl_finish(m)); nap(.1);
        while (in(b, sizeof b, &t)) if (b[3] == ETA_T_OPEN_OK && t.v[ETA_TAG_AHEAD_FRAMES]) grant = eta_get32(t.v[ETA_TAG_AHEAD_FRAMES]);
    }
    if (!grant) { puts("FAILED: it takes no songs ahead"); return 1; }
    printf("receiver: %.0f MB for songs, %.0f s of this one\n", (double)memory / 1048576, (double)grant / RATE);
    static eta_ahead_tx tx;
    eta_ts ts = { 7, 0, 16 };
    began = sec();
#define NOW ((uint64_t)((sec() - began + 1) * 1e9))
    eta_ahead_tx_reset(&tx, grant, (64 << 20) / BPF, NOW);
    tx.end = end;
    uint32_t seq = 0, gaps = 0, lists = 0;
    double due = 0, last = sec(), all = 0, hi = last;
    bool over = false;
    uint64_t played = 0, after = 0, stored = 0;
    while (sec() - began < (double)end / RATE + for_ + 6 && !(over && after + (30 << 20) + memory / 100 > memory)) {
        double now = sec();
        due += (now - last) * (fill > 0 ? 100 : 4) * RATE;   /* four times playing speed */
        if (due > RATE / (fill > 0 ? 1. : 5.)) due = RATE / (fill > 0 ? 1. : 5.);
        if (fill > 0 && now - began > fill && !over) {
            if (!stored) { stored = tx.arrived - tx.played; printf("stored %.0f of %.0f s\n", (double)stored / RATE, (double)grant / RATE); }
            eta_ctrl_begin(m, sizeof m, ETA_T_CLOSE, 77); PUT(ETA_TAG_GENERATION, g, 2); out((size_t)eta_ctrl_finish(m));
            due = 0;
        }
        last = now;
        while (!over && due >= PER) {
            uint64_t pos;
            uint32_t n = eta_ahead_tx_next(&tx, PER, NOW, &pos);
            if (!n) { due = 0; break; }
            eta_audio_hdr h = { gen, (uint16_t)n, seq++, 0, pos };
            eta_audio_hdr_write(m, &h);
            eta_ts_fill(&ts, ETA_FMT_S16_LE, pos, n, m + ETA_AUDIO_HDR);
            out(ETA_AUDIO_HDR + n * BPF);
            due -= n; sent += n;
        }
        ssize_t n;
        while ((n = in(b, sizeof b, &t))) {
            bool ours = t.v[ETA_TAG_GENERATION] && eta_get16(t.v[ETA_TAG_GENERATION]) == gen;
            if (b[3] == ETA_T_CAPS && t.v[ETA_TAG_AHEAD_BYTES]) after = eta_get64(t.v[ETA_TAG_AHEAD_BYTES]);
            if (b[3] == ETA_T_ERROR) { printf("FAILED: the receiver says %.*s\n", t.v[ETA_TAG_ERROR_TEXT] ? t.v[ETA_TAG_ERROR_TEXT][-1] : 0, (const char *)t.v[ETA_TAG_ERROR_TEXT]); return 1; }
            if (b[3] == ETA_T_NACK && ours) { uint8_t v[1200]; int k = eta_tlv_join(b, (size_t)n, ETA_TAG_MISSING, v, sizeof v); if (k > 0) eta_ahead_tx_nack(&tx, v, k, NOW); lists++; }
            if (b[3] != ETA_T_STATUS || !ours) continue;
            played = eta_get64(t.v[ETA_TAG_PLAYED_POS]);
            if (t.v[ETA_TAG_COUNTERS]) gaps = eta_get32(t.v[ETA_TAG_COUNTERS]);
            if (!t.v[ETA_TAG_ARRIVED_TO]) { over = true; continue; }
            eta_ahead_tx_status(&tx, played, eta_get64(t.v[ETA_TAG_ARRIVED_TO]), NOW);
            if (tx.arrived == end && !all) all = sec() - began;
        }
        if (now - hi > .25) { hi = now; hello(); }
        nap(.004);
    }
    if (fill > 0) {
        bool ok = over && stored > grant / 10 * 9 && after + (30 << 20) + memory / 100 > memory;
        printf("%s: %u lists of holes, %u gaps, ended %d, memory %.0f of %.0f MB back\n", ok ? "ok memory filled" : "FAILED", lists, gaps, over, (double)after / 1048576, (double)memory / 1048576);
        return !ok;
    }
    bool ok = all > 0 && over && played == end && after + (30 << 20) + memory / 100 > memory;
    printf("%s: all arrived after %.1f s, %.1f %% sent twice, %u lists of holes, %u gaps, played %.2f of %.2f s, ended %d, memory %.0f of %.0f MB back\n", ok ? "ok song sent ahead" : "FAILED",
           all, 100. * (double)(sent - end) / (double)end, lists, gaps, (double)played / RATE, (double)end / RATE, over, (double)after / 1048576, (double)memory / 1048576);
    return !ok;
}
