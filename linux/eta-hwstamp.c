/* eta-hwstamp <if>: turn on hardware receive timestamps (design item 29).
 * SPDX-License-Identifier: MIT
 * Saves depending on linuxptp's hwstamp_ctl. Needs CAP_NET_ADMIN (eta-tune runs as root). */
#include <errno.h>
#include <linux/net_tstamp.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 2 || strlen(argv[1]) >= IFNAMSIZ) {
        fprintf(stderr, "usage: eta-hwstamp <interface>\n");
        return 2;
    }
    struct hwtstamp_config cfg = { .tx_type = HWTSTAMP_TX_OFF, .rx_filter = HWTSTAMP_FILTER_ALL };
    struct ifreq ifr = { .ifr_data = (void *)&cfg };
    strcpy(ifr.ifr_name, argv[1]);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || ioctl(fd, SIOCSHWTSTAMP, &ifr) < 0) {
        int e = errno;
        fprintf(stderr, "eta-hwstamp: %s: %s%s\n", argv[1], strerror(e),
                e == EOPNOTSUPP || e == ERANGE ? " (no hardware timestamps; eta-rx uses software ones)" : "");
        return 1;
    }
    /* Some drivers widen the filter (e.g. to PTP-only); report what we got. */
    printf("eta-hwstamp: %s: rx_filter %d%s\n", argv[1], cfg.rx_filter,
           cfg.rx_filter == HWTSTAMP_FILTER_ALL ? " (all packets)" : " (not all packets: arrival spacing may use software stamps)");
    close(fd);
    return cfg.rx_filter == HWTSTAMP_FILTER_ALL ? 0 : 1;
}
