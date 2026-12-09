/* DNS-SD announcement (SPEC 2.6). SPDX-License-Identifier: MIT
 *
 * _eta._udp, instance name = our NAME, port 47111, TXT txtvers/id/v/udp/raw,
 * on the configured interface, through the mDNSResponder dns_sd.h API. On Linux
 * that library is Avahi's compatibility layer (libdns_sd.so.1: Debian/Raspberry
 * Pi OS libavahi-compat-libdnssd1, Arch avahi, Gentoo avahi[mdnsresponder-compat]),
 * since avahi-daemon owns port 5353. It is loaded at run time, so one binary runs
 * on every distribution: without it the receiver works and says once that it
 * isn't announcing. Helper thread only. */
#include "rx.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

/* The few dns_sd.h declarations used (a stable C ABI since 2002), so no headers are needed to build. */
typedef struct DNSServiceRef_t *DNSServiceRef;
typedef uint32_t DNSServiceFlags;
typedef int32_t DNSServiceErrorType;
typedef union { char data[16]; char *align; } TXTRecordRef;
typedef void (*DNSServiceRegisterReply)(DNSServiceRef, DNSServiceFlags, DNSServiceErrorType, const char *, const char *,
                                        const char *, void *);
static struct {
    DNSServiceErrorType (*reg)(DNSServiceRef *, DNSServiceFlags, uint32_t, const char *, const char *, const char *,
                               const char *, uint16_t, uint16_t, const void *, DNSServiceRegisterReply, void *);
    int (*sockfd)(DNSServiceRef);
    DNSServiceErrorType (*process)(DNSServiceRef);
    void (*dealloc)(DNSServiceRef);
    void (*txt_create)(TXTRecordRef *, uint16_t, void *);
    DNSServiceErrorType (*txt_set)(TXTRecordRef *, const char *, uint8_t, const void *);
    uint16_t (*txt_len)(const TXTRecordRef *);
    const void *(*txt_bytes)(const TXTRecordRef *);
    void (*txt_free)(TXTRecordRef *);
} L;
#define DNSServiceRegister L.reg
#define DNSServiceRefSockFD L.sockfd
#define DNSServiceProcessResult L.process
#define DNSServiceRefDeallocate L.dealloc
#define TXTRecordCreate L.txt_create
#define TXTRecordSetValue L.txt_set
#define TXTRecordGetLength L.txt_len
#define TXTRecordGetBytesPtr L.txt_bytes
#define TXTRecordDeallocate L.txt_free
#define DNSSD_API

/* 1 loaded, -1 not available (said once). */
static int load(void)
{
    static int state;
    if (state) return state;
    void *h = dlopen("libdns_sd.so.1", RTLD_NOW);
    if (!h) h = dlopen("libdns_sd.so", RTLD_NOW);
    const char *const names[] = { "DNSServiceRegister", "DNSServiceRefSockFD", "DNSServiceProcessResult", "DNSServiceRefDeallocate",
                                  "TXTRecordCreate", "TXTRecordSetValue", "TXTRecordGetLength", "TXTRecordGetBytesPtr", "TXTRecordDeallocate" };
    void **slots = (void **)&L;
    for (size_t i = 0; h && i < sizeof names / sizeof names[0]; i++)
        if (!(slots[i] = dlsym(h, names[i]))) h = NULL;
    if (!h) {
        fprintf(stderr, "eta-rx: no DNS-SD library (libdns_sd.so.1 from Avahi's compat package): not announcing on the network\n");
        return state = -1;
    }
    return state = 1;
}

#define RETRY_NS 10000000000ull   /* after an error: try again in 10 s (avahi-daemon restarting, say) */

static DNSServiceRef ref;
static struct { char name[64], ifname[IF_NAMESIZE]; uint8_t id[ETA_DEVID_LEN]; bool udp, raw, set; } want;
static uint64_t retry_at;
static DNSServiceErrorType last_err, cb_err;

static void drop(DNSServiceErrorType err, const char *what)
{
    if (ref) DNSServiceRefDeallocate(ref);
    ref = NULL;
    retry_at = rx_mono() + RETRY_NS;
    if (err != last_err) fprintf(stderr, "eta-rx: DNS-SD: %s failed (error %d)%s; retrying every 10 s\n", what, (int)err,
                                 err == -65563 /* kDNSServiceErr_ServiceNotRunning: missing from Avahi's dns_sd.h */ ? ": is avahi-daemon running?" : "");
    last_err = err;
}

static void DNSSD_API on_reg(DNSServiceRef r, DNSServiceFlags flags, DNSServiceErrorType err, const char *name,
                             const char *type, const char *domain, void *ctx)
{
    (void)r; (void)flags; (void)type; (void)ctx;
    if (err) { cb_err = err; return; }   /* dropped by dnssd_poll, not from inside the callback */
    last_err = 0;
    fprintf(stderr, "eta-rx: DNS-SD: announcing \"%s\" as _eta._udp.%s on %s\n", name, domain, want.ifname);
}

void dnssd_announce(const char *name, const char *ifname, const uint8_t id[ETA_DEVID_LEN], bool udp, bool raw)
{
    if (load() < 0) return;
    char nm[64];
    size_t l = strlen(name);
    if (l > 63) for (l = 63; l && ((unsigned char)name[l] & 0xc0) == 0x80; l--) {}   /* a DNS label: 63 bytes, whole UTF-8 characters */
    memcpy(nm, name, l);
    nm[l] = 0;
    bool same = want.set && !strcmp(want.name, nm) && !strcmp(want.ifname, ifname) && !memcmp(want.id, id, ETA_DEVID_LEN) &&
                want.udp == udp && want.raw == raw;
    if (same && (ref || rx_mono() < retry_at)) return;
    if (ref) DNSServiceRefDeallocate(ref);   /* something changed: register afresh */
    ref = NULL;
    snprintf(want.name, sizeof want.name, "%s", nm);
    snprintf(want.ifname, sizeof want.ifname, "%s", ifname);
    memcpy(want.id, id, ETA_DEVID_LEN);
    want.udp = udp;
    want.raw = raw;
    want.set = true;

    char hex[2 * ETA_DEVID_LEN + 1], buf[256];
    eta_devid_hex(id, hex);
    TXTRecordRef txt;
    TXTRecordCreate(&txt, sizeof buf, buf);
    TXTRecordSetValue(&txt, "txtvers", 1, "1");
    TXTRecordSetValue(&txt, "id", (uint8_t)strlen(hex), hex);
    TXTRecordSetValue(&txt, "v", 1, "1");
    TXTRecordSetValue(&txt, "udp", 1, udp ? "1" : "0");
    TXTRecordSetValue(&txt, "raw", 1, raw ? "1" : "0");
    DNSServiceErrorType err = DNSServiceRegister(&ref, 0, if_nametoindex(ifname), nm, "_eta._udp", NULL, NULL,
                                                 htons(ETA_UDP_PORT), TXTRecordGetLength(&txt), TXTRecordGetBytesPtr(&txt),
                                                 on_reg, NULL);
    TXTRecordDeallocate(&txt);
    if (err) { ref = NULL; drop(err, "register"); }
}

void dnssd_poll(void)
{
    if (!ref) return;
    struct pollfd p = { .fd = DNSServiceRefSockFD(ref), .events = POLLIN };
    if (p.fd < 0) return;
    if (poll(&p, 1, 0) > 0) {
        cb_err = 0;
        DNSServiceErrorType err = DNSServiceProcessResult(ref);   /* calls on_reg */
        if (err) drop(err, "daemon connection");
        else if (cb_err) drop(cb_err, "registration");
    }
}

void dnssd_stop(void)
{
    if (ref) DNSServiceRefDeallocate(ref);   /* withdraws the announcement */
    ref = NULL;
}

