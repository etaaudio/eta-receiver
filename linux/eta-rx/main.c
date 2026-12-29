/* eta-rx: the receiver (design item 17). SPDX-License-Identifier: MIT */
#include "rx.h"
#include "eta_conf.h"
#include <errno.h>
#include <getopt.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

struct rx rx = { .cfg_mu = PTHREAD_MUTEX_INITIALIZER, .snap_mu = PTHREAD_MUTEX_INITIALIZER };

uint64_t rx_mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static volatile int stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

enum { K_IFACE, K_NAME, K_ALSA, K_MODE, K_POLL_CPU, K_IRQ_CPU, K_FAIR, K_SIM_PPM, K_STATE_DIR, K_DNSSD, K_BUFFER, K_REMOTE, K_LABEL, K_DACLAT, K_QUIET, K_HOG, K_USB, K_PAIRALL, K_COLLECT, K_UPSYS, K_UPKEY, K_UPFILE, K_UPCMD, K_N };
static eta_conf_kv conf[K_N] = {
    [K_IFACE] = { "interface", "", NULL },       [K_NAME] = { "name", "", NULL },
    [K_ALSA] = { "alsa_device", "", "hw:0" },    [K_MODE] = { "mode", "", "busy" },
    [K_POLL_CPU] = { "poll_cpu", "", "3" },      [K_IRQ_CPU] = { "irq_cpu", "", "2" },   /* irq_cpu: read by eta-tune */
    [K_FAIR] = { "fair_server_ns", "", "" },     [K_SIM_PPM] = { "sim_ppm", "", "0" },
    [K_STATE_DIR] = { "state_dir", "", "/var/lib/eta-rx" },
    [K_DNSSD] = { "dnssd", "", "on" },   /* SPEC 2.6 announcement: on or off */
    [K_BUFFER] = { "buffer_ms", "", "50" },   /* SPEC 1.4: the buffer level, 10..500 ms */
    [K_REMOTE] = { "remote_control", "", "on" },   /* SPEC 7.4: paired senders may change buffer and device */
    [K_DACLAT] = { "dac_latency_us", "", "0" },    /* SPEC 10.3: the DAC's latency past the driver, for group sync */
    [K_LABEL] = { "dac_label", "", "" },
    [K_PAIRALL] = { "pair_all", "", "on" },   /* revision 1.12: every sender that says HELLO pairs, not only the first */
    [K_HOG] = { "hog", "", "off" },   /* on: keep the DAC open between streams, so no other player can take it */
    [K_USB] = { "usb_direct", "", "off" },   /* experimental, with hog: drive a USB DAC without ALSA (usb_out.c) */
    [K_COLLECT] = { "net_collect", "", "off" },   /* busy mode: the polling thread empties the network adapter itself (net.c) */
    [K_UPSYS] = { "update_system", "", "" },   /* SPEC 7.5: these four are for the system ETA is part of (update.c) */
    [K_UPKEY] = { "update_key", "", "" },     [K_UPFILE] = { "update_file", "", "" },     [K_UPCMD] = { "update_command", "", "" },
    [K_QUIET] = { "dac_quiet_start", "", "on" },   /* revision 1.10: follower DACs start on 100 ms of silence */   /* the DAC's name for senders, e.g. the DAC behind an S/PDIF output */
};

static bool read_line(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = fgets(buf, (int)cap, f) != NULL;
    fclose(f);
    buf[strcspn(buf, "\n")] = 0;
    return ok;
}

/* Is cpu in a list like "2-3,5"? */
static bool in_cpulist(const char *list, int cpu)
{
    for (const char *p = list; *p;) {
        char *e;
        long a = strtol(p, &e, 10), b = a;
        if (e == p) break;
        if (*e == '-') b = strtol(e + 1, &e, 10);
        if (cpu >= a && cpu <= b) return true;
        p = *e == ',' ? e + 1 : e;
    }
    return false;
}

/* Busy mode needs the real-time setup (design: Receiver, real-time setup). Logs every failed
 * check; the first one's short name goes in rx.busy_reason (status socket). */
#define FAIL(why) do { if (ok) snprintf(rx.busy_reason, sizeof rx.busy_reason, "%s", why); ok = false; } while (0)
static bool busy_checks(int cpu)
{
    bool ok = true;
    char buf[256];
    struct utsname u;
    uname(&u);
    if (!strstr(u.version, "PREEMPT_RT")) { fprintf(stderr, "eta-rx: kernel is not PREEMPT_RT (uname -v: %s)\n", u.version); FAIL("not PREEMPT_RT"); }
    if (!read_line("/proc/sys/kernel/sched_rt_runtime_us", buf, sizeof buf) || strcmp(buf, "-1")) {
        fprintf(stderr, "eta-rx: real-time throttling is on (kernel.sched_rt_runtime_us must be -1; eta-tune sets it)\n");
        FAIL("rt throttling on");
    }
    if (!read_line("/sys/devices/system/cpu/isolated", buf, sizeof buf) || !in_cpulist(buf, cpu)) {
        fprintf(stderr, "eta-rx: poll_cpu %d is not isolated (add isolcpus=%d nohz_full=%d rcu_nocbs=%d to the boot line)\n", cpu, cpu, cpu, cpu);
        FAIL("poll_cpu not isolated");
    }
    /* The core's own kernel threads still need turns there, with nohz_full too; the polling thread
     * at 80 would starve them and RCU would stall the system. eta-tune raises them above 80 and
     * writes "cpu<N>" here. */
    int k = -1;
    if (!read_line("/run/eta-rx/kthreads", buf, sizeof buf) || sscanf(buf, "cpu%d", &k) != 1 || k != cpu) {
        fprintf(stderr, "eta-rx: poll_cpu %d's kernel threads weren't raised above the polling thread (eta-tune does it)\n", cpu);
        FAIL("kernel threads");
    }
    int maj = 0, min = 0;
    sscanf(u.release, "%d.%d", &maj, &min);
    if (maj > 6 || (maj == 6 && min >= 12)) {
        /* debugfs is root-only: eta-tune (root, ExecStartPre) writes "cpu<N> <runtime>" here. */
        static const char path[] = "/run/eta-rx/fair_server";
        int n = -1;
        char rt[64];
        if (!read_line(path, buf, sizeof buf) || sscanf(buf, "cpu%d %63s", &n, rt) != 2) {
            fprintf(stderr, "eta-rx: can't read %s (eta-tune writes it on kernel 6.12+)\n", path);
            FAIL("fair server");
        } else if (n != cpu) {
            fprintf(stderr, "eta-rx: %s is for cpu%d, poll_cpu is %d (run eta-tune)\n", path, n, cpu);
            FAIL("fair server");
        } else if (conf[K_FAIR].value[0] && strcmp(rt, conf[K_FAIR].value)) {
            fprintf(stderr, "eta-rx: fair server runtime is %s, config wants %s (run eta-tune)\n", rt, conf[K_FAIR].value);
            FAIL("fair server");
        }
    }
    return ok;
}
#undef FAIL

static void usage(void)
{
    fprintf(stderr,
        "usage: eta-rx [--config <path>] [--no-alsa] [--verify] [--seconds <n>] [--status-socket <path>] [--foreground]\n"
        "       eta-rx --status | --unpair [--config <path>]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    static const struct option o[] = {
        { "config", 1, 0, 'c' }, { "status", 0, 0, 's' }, { "unpair", 0, 0, 'u' }, { "verify", 0, 0, 'v' },
        { "no-alsa", 0, 0, 'n' }, { "foreground", 0, 0, 'f' }, { "seconds", 1, 0, 'S' }, { "status-socket", 1, 0, 'k' },
        { 0, 0, 0, 0 },
    };
    const char *config = "/etc/eta-rx.conf", *sock = "/run/eta-rx/eta-rx.sock";
    bool status = false, unpair = false, no_alsa = false;
    double seconds = 0;
    int c;
    while ((c = getopt_long(argc, argv, "", o, NULL)) != -1) {
        switch (c) {
        case 'c': config = optarg; break;
        case 's': status = true; break;
        case 'u': unpair = true; break;
        case 'v': rx.verify = true; break;
        case 'n': no_alsa = true; break;
        case 'f': break;   /* always runs in the foreground; systemd supervises it */
        case 'S': seconds = strtod(optarg, NULL); break;
        case 'k': sock = optarg; break;
        default: usage();
        }
    }
    if (optind != argc) usage();
    if (status) return status_query(sock, "status");

    int r = eta_conf_load(config, conf, K_N);
    if (r) {
        fprintf(stderr, "eta-rx: config %s: %s\n", config, r == -EINVAL ? "invalid" : strerror(-r));
        return 1;
    }
    if (unpair) {
        char path[512];
        snprintf(path, sizeof path, "%s/peer", conf[K_STATE_DIR].value);
        if (unlink(path) && errno != ENOENT) { perror(path); return 1; }
        printf("eta-rx: pairing cleared; the next sender to say HELLO pairs\n");
        return 0;
    }
    if (!conf[K_IFACE].value[0]) { fprintf(stderr, "eta-rx: set interface = <name> in %s\n", config); return 1; }
    if (!conf[K_NAME].value[0] && gethostname(conf[K_NAME].value, sizeof conf[K_NAME].value - 1)) strcpy(conf[K_NAME].value, "eta-rx");
    const char *mv = conf[K_MODE].value;
    if (!strcmp(mv, "busy")) rx.mode = MODE_BUSY;
    else if (!strcmp(mv, "sleep")) rx.mode = MODE_SLEEP;
    else if (!strcmp(mv, "auto")) rx.mode = MODE_AUTO;
    else { fprintf(stderr, "eta-rx: mode must be busy, sleep or auto\n"); return 1; }
    int cpu = atoi(conf[K_POLL_CPU].value);
    rx.busy = rx.mode != MODE_SLEEP && busy_checks(cpu);
    if (rx.mode == MODE_BUSY && !rx.busy) {
        fprintf(stderr, "eta-rx: refusing busy mode. For development, set mode = sleep in the config.\n");
        return 1;
    }
    if (rx.mode == MODE_AUTO && !rx.busy) fprintf(stderr, "eta-rx: busy mode unavailable (%s); running sleep mode\n", rx.busy_reason);
    int nsim = 0;   /* one simulated DAC per sim_ppm value (revision 1.10) */
    for (char *q = conf[K_SIM_PPM].value, *e; nsim < RX_MAX_DACS; q = e) {
        rx.sim_ppm[nsim] = strtod(q, &e);
        if (e == q) break;
        nsim++;
    }
    if (strcmp(conf[K_QUIET].value, "on") && strcmp(conf[K_QUIET].value, "off")) {
        fprintf(stderr, "eta-rx: dac_quiet_start must be on or off\n");
        return 2;
    }
    rx.dac_quiet_start = !strcmp(conf[K_QUIET].value, "on");
    if (strcmp(conf[K_HOG].value, "on") && strcmp(conf[K_HOG].value, "off")) {
        fprintf(stderr, "eta-rx: hog must be on or off\n");
        return 2;
    }
    rx.hog = !strcmp(conf[K_HOG].value, "on");
    if (strcmp(conf[K_USB].value, "on") && strcmp(conf[K_USB].value, "off")) {
        fprintf(stderr, "eta-rx: usb_direct must be on or off\n");
        return 2;
    }
    net_collect_later = !strcmp(conf[K_COLLECT].value, "later");
    bool collects = net_collect_later || !strcmp(conf[K_COLLECT].value, "on");
    if (!collects && strcmp(conf[K_COLLECT].value, "off")) {
        fprintf(stderr, "eta-rx: net_collect must be on, off or later\n");
        return 2;
    }
    bool usb_direct = !strcmp(conf[K_USB].value, "on");
    if (usb_direct && !rx.hog) fprintf(stderr, "eta-rx: usb_direct needs hog = on (the DAC is ETA's alone then); playing through ALSA\n");
    long dl = strtol(conf[K_DACLAT].value, NULL, 10);
    if (dl < -100000 || dl > 100000) {
        fprintf(stderr, "eta-rx: dac_latency_us must be -100000..100000\n");
        return 1;
    }
    rx.dac_latency_ns = (int32_t)dl * 1000;
    for (int d = 0; d < RX_MAX_DACS; d++) rx.lat_ns[d] = rx.dac_latency_ns;   /* `latency` overrides (helper.c) */
    if ((rx.ndev = rx_parse_devs(conf[K_ALSA].value, rx.dev, RX_MAX_DACS)) < 1) {
        fprintf(stderr, "eta-rx: alsa_device: 1 to %d device ids, space-separated (the first leads)\n", RX_MAX_DACS);
        return 1;
    }
    snprintf(rx.alsa_config, sizeof rx.alsa_config, "%s", rx.dev[0]);
    if (no_alsa) {
        rx.ndev = nsim ? nsim : 1;
        for (int d = 0; d < rx.ndev; d++) snprintf(rx.dev[d], sizeof rx.dev[d], "sim%d", d + 1);
    }
    rx.dac_label = conf[K_LABEL].value;
    rx.ifname = conf[K_IFACE].value;
    rx.dnssd = strcmp(conf[K_DNSSD].value, "off") != 0;
    rx.remote_control = strcmp(conf[K_REMOTE].value, "off") != 0;
    if (strcmp(conf[K_PAIRALL].value, "on") && strcmp(conf[K_PAIRALL].value, "off")) {   /* a mistyped "off" must not mean on */
        fprintf(stderr, "eta-rx: pair_all must be on or off\n");
        return 2;
    }
    rx.pair_all = !strcmp(conf[K_PAIRALL].value, "on");
    fprintf(stderr, "eta-rx: %s\n", rx.pair_all ? "pairs every sender that asks (pair_all = off: only the first)" : "pairs only the first sender by itself");
    uint32_t bus = eta_buffer_parse(conf[K_BUFFER].value);
    if (!bus) {   /* up to 0.4.8 "50ms", "20.5" and "50 # cable" meant 50, 20 and 50: an update must not stop the receiver */
        long old = strtol(conf[K_BUFFER].value, NULL, 10);
        if (old >= ETA_BUFFER_MIN_MS && old <= ETA_BUFFER_MAX_MS) {
            bus = (uint32_t)old * 1000;
            fprintf(stderr, "eta-rx: buffer_ms: read \"%s\" as %ld\n", conf[K_BUFFER].value, old);
        }
    }
    if (!bus) {
        fprintf(stderr, "eta-rx: buffer_ms must be %d..%d, or 1 to 10 in busy mode\n", ETA_BUFFER_MIN_MS, ETA_BUFFER_MAX_MS);
        return 1;
    }
    atomic_store(&rx.buffer_us, bus);   /* a `buffer` command's saved choice overrides it (helper.c) */
    rx.sink = no_alsa ? &sim_sink : usb_direct && rx.hog ? &usb_sink : &alsa_sink;

    /* Allocate everything, then lock it in memory: the polling thread never faults. */
    if (ring_alloc(&rx.ring)) { fprintf(stderr, "eta-rx: out of memory\n"); return 1; }
    if (net_open(&rx.net, rx.ifname)) return 1;
    if (mlockall(MCL_CURRENT | MCL_FUTURE)) fprintf(stderr, "eta-rx: warning: mlockall: %s\n", strerror(errno));
    ahead_alloc();

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    pthread_attr_t at;
    pthread_attr_init(&at);
    cpu_set_t all;
    sched_getaffinity(0, sizeof all, &all);
    if (rx.busy) {   /* polling thread: SCHED_FIFO 80 on the isolated core; the helper stays off it */
        struct sched_param sp = { .sched_priority = 80 };
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&at, SCHED_FIFO);
        pthread_attr_setschedparam(&at, &sp);
        pthread_attr_setaffinity_np(&at, sizeof set, &set);
        cpu_set_t rest;
        sched_getaffinity(0, sizeof rest, &rest);
        CPU_CLR(cpu, &rest);
        sched_setaffinity(0, sizeof rest, &rest);
    }
    setenv("AVAHI_COMPAT_NOWARN", "1", 0);   /* Avahi's dns_sd.h layer (dnssd.c) otherwise warns on every start */
    pthread_t poll;
    if ((r = pthread_create(&poll, &at, poll_main, NULL)) && rx.busy && rx.mode == MODE_AUTO) {
        /* e.g. no CAP_SYS_NICE: auto falls back to sleep mode on every core */
        fprintf(stderr, "eta-rx: busy mode unavailable (SCHED_FIFO: %s); running sleep mode\n", strerror(r));
        snprintf(rx.busy_reason, sizeof rx.busy_reason, "SCHED_FIFO");
        rx.busy = false;
        sched_setaffinity(0, sizeof all, &all);
        r = pthread_create(&poll, NULL, poll_main, NULL);
    }
    if (r) {
        fprintf(stderr, "eta-rx: polling thread: %s%s\n", strerror(r), r == EPERM ? " (needs CAP_SYS_NICE)" : "");
        return 1;
    }
    pthread_t collect;
    if (collects && !(collects = rx.busy && rx.net.udp_fd >= 0 && !pthread_create(&collect, NULL, net_collect_main, (void *)rx.ifname)))
        fprintf(stderr, "eta-rx: net_collect needs busy mode and UDP; the network keeps its interrupts\n");
    net_drop_admin();
    if (rx.remote_control) update_init(conf[K_UPSYS].value, conf[K_UPKEY].value, conf[K_UPFILE].value, conf[K_UPCMD].value);
    int code = helper_run(conf[K_NAME].value, conf[K_STATE_DIR].value, seconds, sock, &stop);
    atomic_store(&rx.quit, true);
    pthread_join(poll, NULL);
    if (collects) pthread_join(collect, NULL);
    if (rx.sink == &usb_sink) rx.sink->close(0);   /* the DAC goes back to snd-usb-audio */
    unlink(sock);
    return code;
}
