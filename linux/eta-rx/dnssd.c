/* DNS-SD announcement (SPEC 2.6). SPDX-License-Identifier: MIT
 *
 * _eta._udp, instance name = our NAME, port 47111, TXT txtvers/id/v/udp/raw,
 * on the configured interface. Uses the mDNSResponder dns_sd.h API: native on
 * macOS, and on Linux Avahi's compatibility library (libavahi-compat-libdnssd-dev,
 * -ldns_sd), since avahi-daemon already owns port 5353. linux/Makefile defines
 * ETA_DNSSD when that library is installed; without it the receiver runs as
 * before and says once that it isn't announcing. Helper thread only. */
#include "rx.h"
#include <stdio.h>
#include <string.h>

#ifdef ETA_DNSSD
#include <arpa/inet.h>
#include <dns_sd.h>
#include <net/if.h>
#include <poll.h>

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

#else

void dnssd_announce(const char *name, const char *ifname, const uint8_t id[ETA_DEVID_LEN], bool udp, bool raw)
{
    static bool said;
    (void)name; (void)ifname; (void)id; (void)udp; (void)raw;
    if (!said) fprintf(stderr, "eta-rx: built without DNS-SD (libavahi-compat-libdnssd-dev): not announcing on the network\n");
    said = true;
}
void dnssd_poll(void) {}
void dnssd_stop(void) {}

#endif
