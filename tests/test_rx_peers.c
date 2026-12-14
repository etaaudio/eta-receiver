/* eta-rx paired-sender table: pairing by DEVICE_ID and moving peers (SPEC 11.1),
 * and the pairing file. SPDX-License-Identifier: MIT
 * Build: see tests/run.sh (linux/eta-rx/peers.c is portable). */
#include "../linux/eta-rx/rx.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static rx_addr A(const char *s)
{
    rx_addr a;
    assert(rx_addr_parse(s, &a) == 0);
    return a;
}

static void old_files(void)
{
    rx_peers t;
    const uint8_t raw[6] = { 0x02, 0, 0, 0, 0, 0x01 };
    rx_peers_parse(&t, (const char *)raw, 6);   /* the first format: one raw MAC */
    assert(t.n == 1 && !t.p[0].has_id && !t.p[0].a.udp && t.p[0].a.mac[5] == 1);
    const char *v12 = "mac 02:00:00:00:00:01\nudp fe80::1%1\nnonsense line\nmac zz\n";   /* revision 1.2: addresses only */
    rx_peers_parse(&t, v12, strlen(v12));
    assert(t.n == 2 && !t.p[0].has_id && !t.p[1].has_id && t.p[1].a.udp && t.p[1].a.in6.sin6_scope_id == 1);
}

static void round_trip(void)
{
    rx_peers t = { .n = 0 }, u;
    uint8_t id[ETA_DEVID_LEN];
    for (int i = 0; i < ETA_DEVID_LEN; i++) id[i] = (uint8_t)(0xa0 + i);
    rx_addr m = A("02:00:00:00:00:01"), w = A("udp:[fe80::2%1]");
    assert(rx_peers_add(&t, &m, id) == 0 && rx_peers_add(&t, &w, NULL) == 1);
    char b[RX_PEERS_FILE_MAX];
    size_t n = rx_peers_format(&t, b, sizeof b);
    assert(n && strstr(b, "mac 02:00:00:00:00:01 id a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\n") && strstr(b, "udp fe80::2%"));
    rx_peers_parse(&u, b, n);
    assert(u.n == 2 && u.p[0].has_id && !memcmp(u.p[0].id, id, ETA_DEVID_LEN) && rx_addr_same(&u.p[0].a, &m));
    assert(!u.p[1].has_id && rx_addr_same(&u.p[1].a, &w));
    char s[96];
    assert(!strcmp(rx_peer_id(&u.p[0].a, true, u.p[0].id, s, sizeof s), "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"));
    assert(!strcmp(rx_peer_id(&u.p[0].a, false, NULL, s, sizeof s), "02:00:00:00:00:01"));
    assert(rx_peers_by_text(&u, "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf") == 0);
    assert(rx_peers_by_text(&u, "A0A1A2A3A4A5A6A7A8A9AAABACADAEAF") == 0);
    assert(rx_peers_by_text(&u, "02:00:00:00:00:01") == 0);   /* by address too */
    assert(rx_peers_by_text(&u, "udp:[fe80::2%1]") == 1);
    assert(rx_peers_by_text(&u, "b0a1a2a3a4a5a6a7a8a9aaabacadaeaf") < 0);
}

static void moving(void)
{
    rx_peers t = { .n = 0 };
    uint8_t id[ETA_DEVID_LEN], other[ETA_DEVID_LEN];
    memset(id, 0x11, sizeof id);
    memset(other, 0x22, sizeof other);
    rx_addr mac = A("02:00:00:00:00:01"), ll = A("udp:[fe80::7%1]"), old = A("02:00:00:00:00:09");
    rx_peers_add(&t, &mac, id);    /* 0: paired by DEVICE_ID, last heard on raw Ethernet */
    rx_peers_add(&t, &old, NULL);  /* 1: a revision 1.2 sender: address only */

    /* The ID-paired sender says HELLO on the UDP binding: same peer, moved. */
    assert(rx_peers_match_hello(&t, &ll, id) == 0);
    ll.in6.sin6_port = 4242;
    unsigned r = rx_peers_heard(&t, 0, &ll, id);
    assert(r == (RX_PEER_MOVED | RX_PEER_SAVE));
    assert(t.p[0].a.udp && t.p[0].a.in6.sin6_port == 4242);
    assert(rx_peers_by_addr(&t, &ll) == 0);     /* its other messages: only at the new address */
    assert(rx_peers_by_addr(&t, &mac) < 0);     /* the old one is a stranger now */
    assert(rx_peers_match_hello(&t, &mac, NULL) < 0);   /* a HELLO there without the ID too */
    assert(rx_peers_heard(&t, 0, &ll, id) == 0);        /* again from where it is: nothing to do */

    /* Another device claiming that address with a different ID is not that peer. */
    assert(rx_peers_match_hello(&t, &ll, other) < 0);

    /* Revision 1.2 peer: matched by address only, never moves. */
    assert(rx_peers_match_hello(&t, &old, NULL) == 1);
    assert(rx_peers_match_hello(&t, &mac, NULL) < 0);
    assert(rx_peers_heard(&t, 1, &old, NULL) == 0);
    /* ...until its HELLO carries a DEVICE_ID: learned (saved), not a move. */
    assert(rx_peers_match_hello(&t, &old, other) == 1);
    assert(rx_peers_heard(&t, 1, &old, other) == RX_PEER_SAVE && t.p[1].has_id);
    assert(rx_peers_match_hello(&t, &mac, other) == 1);   /* from then on it can move */

    for (int i = t.n; i < RX_MAX_PEERS; i++) assert(rx_peers_add(&t, &mac, NULL) == i);
    assert(rx_peers_add(&t, &mac, NULL) < 0);   /* 8 at most */
    rx_peers_del(&t, 0);
    assert(t.n == RX_MAX_PEERS - 1 && t.p[0].has_id && !memcmp(t.p[0].id, other, ETA_DEVID_LEN));
}

/* Revision 1.8: a peer's computer (HOST_ID) is saved with it, and finds it. */
static void hosts(void)
{
    rx_peers t = { 0 }, u;
    rx_addr a = A("udp:[fe80::1%1]"), m = A("02:00:00:00:00:01");
    uint8_t id1[ETA_DEVID_LEN] = { 1 }, id2[ETA_DEVID_LEN] = { 2 }, host[ETA_DEVID_LEN] = { 9, 8, 7 }, other[ETA_DEVID_LEN] = { 5 };
    assert(rx_peers_add(&t, &m, id1) == 0);
    assert(rx_peers_add(&t, &a, id2) == 1);
    t.p[1].has_host = true;
    memcpy(t.p[1].host, host, ETA_DEVID_LEN);
    assert(rx_peers_by_host(&t, host) == 1 && rx_peers_by_host(&t, other) < 0 && rx_peers_by_host(&t, NULL) < 0);
    char b[RX_PEERS_FILE_MAX];
    size_t n = rx_peers_format(&t, b, sizeof b);
    assert(strstr(b, " host 090807"));
    rx_peers_parse(&u, b, n);
    assert(u.n == 2 && !u.p[0].has_host && u.p[1].has_host && u.p[1].has_id);
    assert(!memcmp(u.p[1].host, host, ETA_DEVID_LEN) && !memcmp(u.p[1].id, id2, ETA_DEVID_LEN));
    assert(rx_peers_by_host(&u, host) == 1);
    uint8_t h1[ETA_DEVID_LEN], h2[ETA_DEVID_LEN];
    assert(eta_host_id(h1) == 0 && eta_host_id(h2) == 0 && !memcmp(h1, h2, ETA_DEVID_LEN));   /* the same every time */
}

int main(void)
{
    hosts();
    printf("ok   HOST_ID saved in the pairing file; peers found by computer\n");
    old_files();
    printf("ok   revision 1.2 and older pairing files load\n");
    round_trip();
    printf("ok   pairing file with DEVICE_IDs; peers by id or address\n");
    moving();
    printf("ok   moving by DEVICE_ID; 1.2 peers matched by address and never moved\nall passed\n");
    return 0;
}
