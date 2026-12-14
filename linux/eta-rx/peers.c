/* Peer addresses and the paired-sender table (SPEC 11, 11.1). SPDX-License-Identifier: MIT
 *
 * A paired sender is known by its DEVICE_ID when its HELLO carried one, else
 * by its address (revision 1.2). Either way the table keeps its last address
 * and binding: where to send, and the only place its other messages are
 * accepted from. No threads, no I/O: helper.c owns the table, and
 * tests/test_rx_peers.c tests it on any POSIX system. */
#include "rx.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- addresses ---- */

bool rx_addr_same(const rx_addr *a, const rx_addr *b)
{
    if (a->udp != b->udp) return false;
    if (!a->udp) return !memcmp(a->mac, b->mac, 6);
    return !memcmp(&a->in6.sin6_addr, &b->in6.sin6_addr, 16) && a->in6.sin6_scope_id == b->in6.sin6_scope_id;
}

const char *rx_addr_id(const rx_addr *a, char *out, size_t cap)
{
    if (!a->udp) {
        snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x", a->mac[0], a->mac[1], a->mac[2], a->mac[3], a->mac[4], a->mac[5]);
        return out;
    }
    char ip[INET6_ADDRSTRLEN] = "?", ifn[IF_NAMESIZE] = "";
    inet_ntop(AF_INET6, &a->in6.sin6_addr, ip, sizeof ip);
    if (!if_indextoname(a->in6.sin6_scope_id, ifn)) snprintf(ifn, sizeof ifn, "%u", a->in6.sin6_scope_id);
    snprintf(out, cap, "udp:[%s%%%s]", ip, ifn);
    return out;
}

int rx_addr_parse(const char *id, rx_addr *a)
{
    memset(a, 0, sizeof *a);
    if (strncmp(id, "udp:[", 5)) {
        return sscanf(id, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx", &a->mac[0], &a->mac[1], &a->mac[2], &a->mac[3], &a->mac[4],
                      &a->mac[5]) == 6 ? 0 : -1;
    }
    char ip[INET6_ADDRSTRLEN + IF_NAMESIZE + 2];
    const char *end = strchr(id, ']');
    if (!end || (size_t)(end - id - 5) >= sizeof ip) return -1;
    memcpy(ip, id + 5, (size_t)(end - id - 5));
    ip[end - id - 5] = 0;
    char *pct = strchr(ip, '%');
    if (!pct) return -1;
    *pct++ = 0;
    a->udp = true;
    a->in6.sin6_family = AF_INET6;
    if (inet_pton(AF_INET6, ip, &a->in6.sin6_addr) != 1) return -1;
    char *e;
    unsigned long sc = strtoul(pct, &e, 10);
    a->in6.sin6_scope_id = *e ? if_nametoindex(pct) : (uint32_t)sc;
    return a->in6.sin6_scope_id ? 0 : -1;
}

/* ---- DEVICE_ID ---- */

int rx_devid_parse(const char *hex, uint8_t id[ETA_DEVID_LEN])
{
    if (strlen(hex) != 2 * ETA_DEVID_LEN) return -1;
    for (int i = 0; i < ETA_DEVID_LEN; i++) {
        unsigned v;
        if (!strchr("0123456789abcdefABCDEF", hex[2 * i]) || !strchr("0123456789abcdefABCDEF", hex[2 * i + 1]) ||
            sscanf(hex + 2 * i, "%2x", &v) != 1) return -1;
        id[i] = (uint8_t)v;
    }
    return 0;
}

const char *rx_peer_id(const rx_addr *a, bool has_id, const uint8_t *id, char *out, size_t cap)
{
    if (!has_id) return rx_addr_id(a, out, cap);
    char hex[2 * ETA_DEVID_LEN + 1];
    eta_devid_hex(id, hex);
    snprintf(out, cap, "%s", hex);
    return out;
}

bool rx_peer_is(const rx_addr *a, bool has_id, const uint8_t *id, const char *text)
{
    uint8_t want[ETA_DEVID_LEN];
    rx_addr w;
    if (!rx_devid_parse(text, want)) return has_id && !memcmp(id, want, ETA_DEVID_LEN);
    return !rx_addr_parse(text, &w) && rx_addr_same(a, &w);
}

/* ---- the table ---- */

int rx_peers_by_addr(const rx_peers *t, const rx_addr *a)
{
    for (int i = 0; i < t->n; i++) if (rx_addr_same(&t->p[i].a, a)) return i;
    return -1;
}

int rx_peers_by_text(const rx_peers *t, const char *text)
{
    for (int i = 0; i < t->n; i++) if (rx_peer_is(&t->p[i].a, t->p[i].has_id, t->p[i].id, text)) return i;
    return -1;
}

/* SPEC 11.1: a DEVICE_ID that matches a paired peer is that peer from anywhere.
 * A HELLO with an ID no peer has may still be a peer paired without one (an old
 * pairing file, or paired before it sent IDs): matched by address. A peer
 * stored with an ID is never matched by address to a different ID. */
int rx_peers_match_hello(const rx_peers *t, const rx_addr *src, const uint8_t *id)
{
    if (!id) return rx_peers_by_addr(t, src);
    for (int i = 0; i < t->n; i++) if (t->p[i].has_id && !memcmp(t->p[i].id, id, ETA_DEVID_LEN)) return i;
    for (int i = 0; i < t->n; i++) if (!t->p[i].has_id && rx_addr_same(&t->p[i].a, src)) return i;
    return -1;
}

unsigned rx_peers_heard(rx_peers *t, int i, const rx_addr *src, const uint8_t *id)
{
    rx_peer *p = &t->p[i];
    unsigned r = 0;
    if (id && !p->has_id) {   /* learn its ID: from now on it can move */
        p->has_id = true;
        memcpy(p->id, id, ETA_DEVID_LEN);
        r |= RX_PEER_SAVE;
    }
    if (!rx_addr_same(&p->a, src)) r |= RX_PEER_MOVED | RX_PEER_SAVE;   /* only matched by ID can differ */
    p->a = *src;   /* also takes a new UDP source port */
    return r;
}

int rx_peers_by_host(const rx_peers *t, const uint8_t *host)
{
    for (int i = 0; host && i < t->n; i++) if (t->p[i].has_host && !memcmp(t->p[i].host, host, ETA_DEVID_LEN)) return i;
    return -1;
}

int rx_peers_add(rx_peers *t, const rx_addr *a, const uint8_t *id)
{
    if (t->n == RX_MAX_PEERS) return -1;
    rx_peer *p = &t->p[t->n];
    memset(p, 0, sizeof *p);
    p->a = *a;
    if (id) {
        p->has_id = true;
        memcpy(p->id, id, ETA_DEVID_LEN);
    }
    return t->n++;
}

void rx_peers_del(rx_peers *t, int i)
{
    memmove(&t->p[i], &t->p[i + 1], (size_t)(t->n - i - 1) * sizeof t->p[0]);
    t->n--;
}

/* Pairing file: one paired sender per line, "mac aa:bb:cc:dd:ee:ff" or
 * "udp <link-local address>%<interface>" (SPEC 2.5), then " id <32 hex>" if
 * it sent a DEVICE_ID (SPEC 11.1; the address is then its last one), then " host <32 hex>"
 * if it sent a HOST_ID (revision 1.8). Older
 * receivers wrote lines without the id, or one sender as 6 raw bytes (a MAC)
 * or a single "udp" line; all still load. */
size_t rx_peers_format(const rx_peers *t, char *b, size_t cap)
{
    size_t n = 0;
    char id[96], hex[2 * ETA_DEVID_LEN + 1];
    for (int i = 0; i < t->n && n < cap; i++) {
        const rx_peer *p = &t->p[i];
        rx_addr_id(&p->a, id, sizeof id);
        int k = p->a.udp ? snprintf(b + n, cap - n, "udp %.*s", (int)(strlen(id) - 6), id + 5)   /* "udp:[addr%if]" */
                         : snprintf(b + n, cap - n, "mac %s", id);
        if (k > 0) n += (size_t)k;
        if (p->has_id && n < cap) {
            eta_devid_hex(p->id, hex);
            k = snprintf(b + n, cap - n, " id %s", hex);
            if (k > 0) n += (size_t)k;
        }
        if (p->has_host && n < cap) {
            eta_devid_hex(p->host, hex);
            k = snprintf(b + n, cap - n, " host %s", hex);
            if (k > 0) n += (size_t)k;
        }
        if (n < cap) {
            k = snprintf(b + n, cap - n, "\n");
            if (k > 0) n += (size_t)k;
        }
    }
    return n < cap ? n : cap;
}

void rx_peers_parse(rx_peers *t, const char *data, size_t len)
{
    char b[RX_PEERS_FILE_MAX + 1];
    if (len > RX_PEERS_FILE_MAX) len = RX_PEERS_FILE_MAX;
    memcpy(b, data, len);
    b[len] = 0;
    t->n = 0;
    if (len == 6) {   /* a text line is never 6 bytes */
        memset(&t->p[0], 0, sizeof t->p[0]);
        memcpy(t->p[0].a.mac, b, 6);   /* old format: one raw MAC */
        t->n = 1;
        return;
    }
    char *save = NULL;
    for (char *line = strtok_r(b, "\n", &save); line && t->n < RX_MAX_PEERS; line = strtok_r(NULL, "\n", &save)) {
        char id[128], *rest = strchr(line, ' ');
        rest = rest ? strchr(rest + 1, ' ') : NULL;   /* after "<binding> <address>" */
        if (rest) *rest++ = 0;
        if (!strncmp(line, "udp ", 4)) snprintf(id, sizeof id, "udp:[%.100s]", line + 4);
        else if (!strncmp(line, "mac ", 4)) snprintf(id, sizeof id, "%.100s", line + 4);
        else continue;
        rx_peer *p = &t->p[t->n];
        memset(p, 0, sizeof *p);
        if (rx_addr_parse(id, &p->a)) continue;
        char *hs = rest ? strstr(rest, " host ") : NULL;   /* "id <hex> host <hex>" */
        if (hs) *hs = 0;
        if (rest && !strncmp(rest, "id ", 3) && !rx_devid_parse(rest + 3, p->id)) p->has_id = true;
        if (hs && !rx_devid_parse(hs + 6, p->host)) p->has_host = true;
        t->n++;
    }
}
