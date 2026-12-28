/* Design item 20, plus the UDP binding (SPEC 2.5). SPDX-License-Identifier: MIT
 * Raw Ethernet arrives in a TPACKET_V2 ring the polling thread reads without
 * system calls. UDP arrives on an ordinary socket: reading it costs a syscall
 * per check, so the UDP path is not held to the raw path's timing goal. */
#include "rx.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <linux/if_packet.h>
#include <linux/net_tstamp.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int udp_open(net_t *n, const char *ifname);

#define FRAME_SIZE 16384
#define BLOCK_SIZE 65536
#define BLOCK_NR   128
#define FRAME_NR   (BLOCK_SIZE / FRAME_SIZE * BLOCK_NR)

static int fail(net_t *n, const char *what)
{
    int e = errno;
    fprintf(stderr, "eta-rx: %s: %s%s\n", what, strerror(e), e == EPERM ? " (needs CAP_NET_RAW)" : "");
    if (n->fd >= 0) close(n->fd);
    return -e;
}

int net_open(net_t *n, const char *ifname)
{
    struct ifreq ifr = { 0 };
    if (strlen(ifname) >= sizeof ifr.ifr_name) return -ENAMETOOLONG;
    strcpy(ifr.ifr_name, ifname);
    /* Datagram socket: the kernel strips the Ethernet header and gives the
     * source address in sockaddr_ll, and builds the header when we send. */
    n->fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, htons(ETA_ETHERTYPE));
    if (n->fd < 0) return fail(n, "raw socket");
    if (ioctl(n->fd, SIOCGIFINDEX, &ifr) < 0) return fail(n, ifname);
    n->ifindex = ifr.ifr_ifindex;
    if (ioctl(n->fd, SIOCGIFMTU, &ifr) < 0) return fail(n, ifname);
    n->mtu = (uint32_t)ifr.ifr_mtu;

    int v = TPACKET_V2, one = 1, ts = SOF_TIMESTAMPING_RAW_HARDWARE;
    if (setsockopt(n->fd, SOL_PACKET, PACKET_VERSION, &v, sizeof v)) return fail(n, "TPACKET_V2");
    setsockopt(n->fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof one);   /* best effort; also filtered below */
    setsockopt(n->fd, SOL_PACKET, PACKET_TIMESTAMP, &ts, sizeof ts);           /* falls back to software stamps */
    struct tpacket_req req = { .tp_block_size = BLOCK_SIZE, .tp_block_nr = BLOCK_NR,
                               .tp_frame_size = FRAME_SIZE, .tp_frame_nr = FRAME_NR };
    if (setsockopt(n->fd, SOL_PACKET, PACKET_RX_RING, &req, sizeof req)) return fail(n, "packet ring");
    n->map_len = (size_t)BLOCK_SIZE * BLOCK_NR;
    n->map = mmap(NULL, n->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, n->fd, 0);
    if (n->map == MAP_FAILED) return fail(n, "mmap packet ring");
    n->next = 0;
    struct sockaddr_ll sll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETA_ETHERTYPE), .sll_ifindex = n->ifindex };
    if (bind(n->fd, (struct sockaddr *)&sll, sizeof sll)) return fail(n, "bind");
    n->udp_fd = udp_open(n, ifname);
    return 0;
}

/* UDP [::]:47111 on this interface (SPEC 2.5). Best effort: without it the
 * receiver still works on raw Ethernet. */
static int udp_open(net_t *n, const char *ifname)
{
    int fd = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), one = 1, zero = 0, hops = 1;
    unsigned idx = (unsigned)n->ifindex;
    struct sockaddr_in6 me = { .sin6_family = AF_INET6, .sin6_port = htons(ETA_UDP_PORT), .sin6_addr = IN6ADDR_ANY_INIT };
    struct ipv6_mreq all = { .ipv6mr_interface = idx };
    all.ipv6mr_multiaddr.s6_addr[0] = 0xff; all.ipv6mr_multiaddr.s6_addr[1] = 0x02; all.ipv6mr_multiaddr.s6_addr[15] = 0x01;
    if (fd < 0) goto fail;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifname, (socklen_t)strlen(ifname)))
        fprintf(stderr, "eta-rx: UDP: not bound to %s (%s); accepting link-local packets for its scope only\n", ifname, strerror(errno));
    if (bind(fd, (struct sockaddr *)&me, sizeof me)) goto fail;
    setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &all, sizeof all);   /* ff02::1: HELLO (hosts are members anyway) */
    setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &idx, sizeof idx);
    setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof hops);
    setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &zero, sizeof zero);
    setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, &one, sizeof one);       /* SPEC 2.5 */
    setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one);        /* software arrival stamps */
    return fd;
fail:
    fprintf(stderr, "eta-rx: warning: no UDP binding on port %d (%s); raw Ethernet only\n", ETA_UDP_PORT, strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}

/* After each read the adapter's interrupts wait this long for the next one: far more than the polling thread takes, and
 * the most that other traffic is delayed if it stops. eta-tune gives user eta these two files. */
static bool irqs_wait(const char *ifname, bool on)
{
    static const char *const f[2][2] = { { "gro_flush_timeout", "2000000" }, { "napi_defer_hard_irqs", "1" } };   /* ns; times */
    for (int i = 0; i < 2; i++) {
        char path[128];
        snprintf(path, sizeof path, "/sys/class/net/%s/%s", ifname, f[i][0]);
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        const char *v = on ? f[i][1] : "0";
        bool ok = fd >= 0 && write(fd, v, strlen(v)) == (ssize_t)strlen(v);
        int e = errno;
        if (fd >= 0) close(fd);
        errno = e;
        if (!ok) return false;
    }
    return true;
}

/* net_collect: the polling thread empties the network adapter itself, so its interrupts can stay off. Every read of the
 * UDP socket does it, for the raw ring's packets too: one adapter queue feeds both. Linux tells the socket which queue
 * with the first UDP packet it gets; a sender on raw Ethernet never sends one, so this asks for one: a DNS-SD question
 * that Macs, printers and routers answer to the asking port. Only then do the interrupts wait: with a thread that
 * doesn't collect, waiting makes the sound break up. Linux's Documentation/networking/napi.rst.
 * A thread of its own: it alone keeps CAP_NET_ADMIN, until it is done.
 * ponytail: an adapter taken down and up again while this runs may get a new queue number: restart eta-rx then. */
bool net_collect_later;   /* net_collect = later */
void *net_collect_main(void *ifname)
{
    bool later = net_collect_later;
#ifndef SO_PREFER_BUSY_POLL
#define SO_PREFER_BUSY_POLL 69
#define SO_BUSY_POLL_BUDGET 70
#endif
    static const char q[] = "\0\0\0\0\0\1\0\0\0\0\0\0\x09_services\x07_dns-sd\x04_udp\x05local\0\0\x0c\0\1";   /* type PTR, class IN */
    net_t *n = &rx.net;
    struct sockaddr_in6 all = { .sin6_family = AF_INET6, .sin6_port = htons(5353), .sin6_scope_id = (uint32_t)n->ifindex };
    all.sin6_addr.s6_addr[0] = 0xff; all.sin6_addr.s6_addr[1] = 0x02; all.sin6_addr.s6_addr[15] = 0xfb;
    int on = 1, off = 0, us = 50, budget = 64;
    unsigned id = 0;
    socklen_t l = sizeof id;
    char path[128];
    snprintf(path, sizeof path, "/sys/class/net/%s/gro_flush_timeout", (char *)ifname);   /* the second of the two to be given */
    irqs_wait(ifname, false);   /* restarted after a crash, without eta-tune: they may still wait. Not ours yet: nothing to undo */
    if (later) fprintf(stderr, "eta-rx: net_collect: later, once %s is user eta's\n", path);
    while (later && access(path, W_OK)) {
        if (atomic_load(&rx.quit)) return NULL;
        nanosleep(&(struct timespec){ .tv_nsec = 100000000 }, NULL);
    }
    if (setsockopt(n->udp_fd, SOL_SOCKET, SO_PREFER_BUSY_POLL, &on, sizeof on) || setsockopt(n->udp_fd, SOL_SOCKET, SO_BUSY_POLL, &us, sizeof us) ||
        setsockopt(n->udp_fd, SOL_SOCKET, SO_BUSY_POLL_BUDGET, &budget, sizeof budget)) goto fail;
    for (unsigned i = 0, next = 0, gap = 10; !atomic_load(&rx.quit); i++) {   /* every 0.1 s; asks after 0, 1, 3, 7... s, then each minute */
        if (getsockopt(n->udp_fd, SOL_SOCKET, SO_INCOMING_NAPI_ID, &id, &l)) goto fail;
        if (id) {
            if (!irqs_wait(ifname, true)) goto fail;
            atomic_store(&rx.collect, true);
            fprintf(stderr, "eta-rx: net_collect: the polling thread collects the packets; %s's interrupts wait\n", (char *)ifname);
            return NULL;
        }
        if (i == next) {
            if (sendto(n->udp_fd, q, sizeof q - 1, MSG_DONTWAIT, (struct sockaddr *)&all, sizeof all) < 0) {}   /* asked again later */
            next += gap;
            gap = gap < 300 ? gap * 2 : 600;
        }
        nanosleep(&(struct timespec){ .tv_nsec = 100000000 }, NULL);
    }
    return NULL;
fail:
    fprintf(stderr, "eta-rx: net_collect: %s%s; the network keeps its interrupts\n", strerror(errno),
            errno == EPERM || errno == EACCES ? " (needs CAP_NET_ADMIN, and eta-tune run first)" : errno == ENOPROTOOPT ? " (this kernel has no busy polling)" : "");
    irqs_wait(ifname, false);
    setsockopt(n->udp_fd, SOL_SOCKET, SO_PREFER_BUSY_POLL, &off, sizeof off);
    setsockopt(n->udp_fd, SOL_SOCKET, SO_BUSY_POLL, &off, sizeof off);
    return NULL;
}

/* Only net_collect needs CAP_NET_ADMIN. Every thread but that one drops its own: the polling thread before it reads a packet. */
void net_drop_admin(void)
{
    struct __user_cap_header_struct h = { .version = _LINUX_CAPABILITY_VERSION_3 };
    struct __user_cap_data_struct d[2];
    if (syscall(SYS_capget, &h, d)) return;
    d[0].effective &= ~(1u << CAP_NET_ADMIN);
    d[0].permitted &= ~(1u << CAP_NET_ADMIN);
    d[0].inheritable &= ~(1u << CAP_NET_ADMIN);
    if (syscall(SYS_capset, &h, d)) fprintf(stderr, "eta-rx: warning: CAP_NET_ADMIN kept: %s\n", strerror(errno));
}

static struct tpacket2_hdr *slot(net_t *n) { return (struct tpacket2_hdr *)(n->map + (size_t)n->next * FRAME_SIZE); }

/* One UDP datagram, if waiting. The data stays valid until the next call. */
static int udp_next(net_t *n, net_pkt *p)
{
    static uint8_t buf[ETA_MAX_PACKET + 64];
    if (n->udp_fd < 0) return 0;
    for (;;) {
        struct sockaddr_in6 from;
        char ctl[64];
        struct iovec iov = { buf, sizeof buf };
        struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1,
                            .msg_control = ctl, .msg_controllen = sizeof ctl };
        ssize_t r = recvmsg(n->udp_fd, &m, MSG_DONTWAIT);
        if (r < 0) return 0;   /* EAGAIN, or nothing usable */
        const uint8_t *a = from.sin6_addr.s6_addr;
        if (from.sin6_family != AF_INET6 || a[0] != 0xfe || (a[1] & 0xc0) != 0x80) continue;   /* link-local only */
        memset(p, 0, sizeof *p);
        p->data = buf;
        p->len = (uint32_t)r;
        p->src.udp = true;
        p->src.in6 = from;
        if (!p->src.in6.sin6_scope_id) p->src.in6.sin6_scope_id = (uint32_t)n->ifindex;
        p->ts_ns = rx_mono();
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS) {
                struct timespec t;
                memcpy(&t, CMSG_DATA(c), sizeof t);
                p->ts_ns = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
            }
        return 1;
    }
}

int net_next(net_t *n, net_pkt *p)
{
    for (;;) {
        struct tpacket2_hdr *h = slot(n);
        uint32_t st = __atomic_load_n(&h->tp_status, __ATOMIC_ACQUIRE);
        if (!(st & TP_STATUS_USER)) return udp_next(n, p);   /* raw ring empty: then UDP */
        const struct sockaddr_ll *sll = (const void *)((uint8_t *)h + TPACKET_ALIGN(sizeof *h));
        p->slot = h;
        if (sll->sll_pkttype == PACKET_OUTGOING) { net_release(n, p); continue; }
        p->data = (uint8_t *)h + h->tp_net;
        p->len = h->tp_snaplen;
        memset(&p->src, 0, sizeof p->src);
        memcpy(p->src.mac, sll->sll_addr, 6);
        p->ts_ns = (uint64_t)h->tp_sec * 1000000000ull + h->tp_nsec;
        p->hw = st & TP_STATUS_TS_RAW_HARDWARE;
        return 1;
    }
}

void net_release(net_t *n, net_pkt *p)
{
    if (!p->slot) return;   /* UDP: nothing to hand back */
    __atomic_store_n(&((struct tpacket2_hdr *)p->slot)->tp_status, TP_STATUS_KERNEL, __ATOMIC_RELEASE);
    n->next = (n->next + 1) % FRAME_NR;
}

void net_wait(net_t *n, uint64_t until_ns)
{
    uint64_t now = rx_mono();
    if (now >= until_ns || (__atomic_load_n(&slot(n)->tp_status, __ATOMIC_ACQUIRE) & TP_STATUS_USER)) return;
    uint64_t d = until_ns - now;
    struct timespec t = { (time_t)(d / 1000000000ull), (long)(d % 1000000000ull) };
    struct pollfd pfd[2] = { { .fd = n->fd, .events = POLLIN }, { .fd = n->udp_fd, .events = POLLIN } };
    if (ppoll(pfd, n->udp_fd >= 0 ? 2 : 1, &t, NULL) <= 0) return;
    for (int i = 0, e; i < 2; i++)   /* the port went down: until that is read, every wait ends at once and this thread takes a whole core */
        if (pfd[i].revents & POLLERR) getsockopt(pfd[i].fd, SOL_SOCKET, SO_ERROR, &e, &(socklen_t){ sizeof e });
}

int net_send(net_t *n, const rx_addr *dst, const uint8_t *buf, size_t len)
{
    struct sockaddr_ll sll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETA_ETHERTYPE),
                               .sll_ifindex = n->ifindex, .sll_halen = 6 };
    const struct sockaddr *to = (const struct sockaddr *)&sll;
    socklen_t tl = sizeof sll;
    int fd = n->fd;
    if (dst->udp) {
        if (n->udp_fd < 0 || !dst->in6.sin6_port) return 0;   /* port not learned yet (after a restart): wait for its next packet */
        fd = n->udp_fd;
        to = (const struct sockaddr *)&dst->in6;
        tl = sizeof dst->in6;
    } else {
        memcpy(sll.sll_addr, dst->mac, 6);
    }
    for (;;) {
        if (sendto(fd, buf, len, 0, to, tl) == (ssize_t)len) return 0;
        if (errno != EINTR) return -errno;
    }
}

uint32_t net_max_packet(const net_t *n, const rx_addr *peer)
{
    uint32_t m = n->mtu - (peer && peer->udp ? ETA_UDP_HEADERS : 0);
    return m < ETA_MAX_PACKET ? m : ETA_MAX_PACKET;
}
