/* A new version for the system this runs on, from a paired sender (SPEC 7.5): checks the header, stores the pieces in a file and lets the
 * system's own command install it. That command trusts nothing from here: it checks the file itself. Helper thread only.
 * SPDX-License-Identifier: MIT */
#include "rx.h"
#include "eta_update.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define S 1000000000ull
#define SPARE (100ull << 20)   /* memory left for the rest of the system: the file may be in memory */

extern char **environ;
static struct {
    char system[ETA_UPD_NAME], board[ETA_UPD_NAME], version[ETA_UPD_VER], says[ETA_UPD_NAME + ETA_UPD_VER], trial[136];
    uint8_t key[1][ETA_UPD_KEY];
    const char *path, *command;
    int state;                      /* 0: nothing; else ETA_UPD_RECEIVING, WRITING or WRITTEN */
    uint8_t header[ETA_UPD_HDR], owner[ETA_DEVID_LEN];
    uint8_t bad[ETA_UPD_HDR], why;  /* refused for good: asked again, the same answer; why = 0: none */
    uint8_t failed;                 /* why this header's file wasn't installed */
    uint32_t length, got;
    uint64_t began, last, looked;   /* the first begin; the newest piece, or the state's start; the last signature checked */
    int fd;
    pid_t pid, group;               /* the command, until it is reaped; its process group, until all of it is gone */
    bool ending;                    /* it took too long: told to end */
} u = { .fd = -1 };

static bool hex_key(const char *s)
{
    for (int i = 0; i < ETA_UPD_KEY; i++) {
        unsigned v;
        char two[3] = { s[2 * i], s[2 * i] ? s[2 * i + 1] : 0, 0 };
        if (strspn(two, "0123456789abcdef") != 2 || sscanf(two, "%x", &v) != 1) return false;
        u.key[0][i] = (uint8_t)v;
    }
    return !s[2 * ETA_UPD_KEY];
}

/* system: "ode-os rpi4 2.5.0", or "": this system takes no updates */
bool update_init(const char *system, const char *key, const char *path, const char *command)
{
    char name[ETA_UPD_NAME], version[ETA_UPD_VER], extra;
    u.says[0] = 0;
    if (!*system) return false;
    if (sscanf(system, "%15s %15s %31s %c", name, u.board, version, &extra) != 3 || !hex_key(key) || !*path || !*command ||
        (snprintf(u.says, sizeof u.says, "%s %s", name, version), eta_system_parse((const uint8_t *)u.says, strlen(u.says), u.system, u.version))) {
        fprintf(stderr, "eta-rx: no updates over the network: update_system, update_key, update_file or update_command isn't right\n");
        u.says[0] = 0;
        return false;
    }
    u.path = path;
    u.command = command;
    snprintf(u.trial, sizeof u.trial, "%s.trial", path);
    unlink(path);   /* what an earlier run left */
    return true;
}

const char *update_says(void) { return u.says; }
/* Signed: the helper reads `now` before it handles a piece, which may stamp a later time. */
static bool over(uint64_t now, uint64_t since, uint64_t s) { return (int64_t)(now - since) > (int64_t)(s * S); }
static bool trial(void) { return !access(u.trial, F_OK); }

static void drop(void)
{
    if (u.fd >= 0) close(u.fd);
    u.fd = -1;
    u.state = 0;
    u.got = 0;
    unlink(u.path);
}

/* Nothing of an earlier command is left that may still write. EPERM: something is, with other rights (sudo). */
static bool gone(void)
{
    if (u.pid && waitpid(u.pid, NULL, WNOHANG) == u.pid) u.pid = 0;
    if (!u.pid && u.group && kill(-u.group, 0) && errno == ESRCH) u.group = 0;
    return !u.group;
}

/* Gives up what stopped coming, and sees whether the command is done. True: an update is under way, so no music. */
bool update_busy(uint64_t now)
{
    if (u.state == ETA_UPD_RECEIVING && (over(now, u.last, 10) || over(now, u.began, 600))) {
        fprintf(stderr, "eta-rx: the update stopped coming: given up\n");
        drop();
    }
    int st;
    if (u.state == ETA_UPD_WRITING && u.pid && waitpid(u.pid, &st, WNOHANG) == u.pid) {
        u.pid = 0;
        int e = WIFEXITED(st) ? WEXITSTATUS(st) : ETA_UPD_EWRITE;
        if (e) fprintf(stderr, "eta-rx: the update was not installed (%d)\n", e);
        else fprintf(stderr, "eta-rx: the update is installed; the system restarts\n");
        if (e) {
            drop();
            u.failed = e > ETA_UPD_EHEADER && e <= ETA_UPD_EWRITE ? (uint8_t)e : ETA_UPD_EWRITE;   /* 1 is any program's plain "failed" */
        } else {
            u.state = ETA_UPD_WRITTEN;
            u.last = now;
        }
        if (e && u.ending) kill(-u.group, SIGKILL);   /* what it started and left behind */
        else u.group = 0;
    } else if (u.state == ETA_UPD_WRITING && over(now, u.last, 900)) {
        if (!u.ending) {   /* SIGTERM first: sudo passes that on, SIGKILL would end only sudo */
            fprintf(stderr, "eta-rx: the update isn't installed after 15 minutes: ending it\n");
            u.ending = true;
            kill(-u.group, SIGTERM);
        } else if (over(now, u.last, 910)) {
            fprintf(stderr, "eta-rx: the update was not installed: given up\n");
            kill(-u.group, SIGKILL);
            drop();
            u.failed = ETA_UPD_EWRITE;
        }
    }
    if (u.state == ETA_UPD_WRITTEN && over(now, u.last, 120)) drop();   /* it didn't restart after all */
    return u.state != 0;
}

static uint8_t begin(const uint8_t *h, const uint8_t *who, bool playing, uint64_t now)   /* 0, or why not */
{
    eta_update w;
    if (trial()) return ETA_UPD_ETRIAL;
    if (playing || u.state > ETA_UPD_RECEIVING || (u.state && memcmp(u.owner, who, sizeof u.owner)) || !gone()) return ETA_UPD_EBUSY;
    if (u.state && !memcmp(u.header, h, ETA_UPD_HDR)) { u.last = now; return 0; }   /* goes on where it is */
    if (u.why && !memcmp(u.bad, h, ETA_UPD_HDR)) return u.why;
    if (eta_update_parse(h, ETA_UPD_HDR, &w)) return ETA_UPD_EHEADER;
    if (u.looked && now - u.looked < S) return ETA_UPD_EBUSY;
    u.looked = now;
    int e = eta_update_verify(h, ETA_UPD_HDR, (const uint8_t (*)[ETA_UPD_KEY])u.key, 1, &w);
    if (!e) e = eta_update_allowed(&w, u.system, u.board, u.version, 0);
    if (e) {
        memcpy(u.bad, h, ETA_UPD_HDR);
        return u.why = (uint8_t)-e;
    }
    drop();
    uint64_t room = ahead_free();
    if (room < w.length + SPARE) {   /* for now only: other programs may let go of some */
        fprintf(stderr, "eta-rx: no memory for the update: %llu MB free, %llu MB needed\n", (unsigned long long)room >> 20, (w.length + SPARE) >> 20);
        return ETA_UPD_ESIZE;
    }
    u.fd = open(u.path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (u.fd < 0 || write(u.fd, h, ETA_UPD_HDR) != ETA_UPD_HDR) {
        fprintf(stderr, "eta-rx: %s: %s\n", u.path, strerror(errno));
        drop();
        return ETA_UPD_EWRITE;
    }
    memcpy(u.header, h, ETA_UPD_HDR);
    memcpy(u.owner, who, sizeof u.owner);
    u.length = w.length;
    u.failed = 0;
    u.began = u.last = now;
    u.state = ETA_UPD_RECEIVING;
    fprintf(stderr, "eta-rx: receiving %s %s, %u bytes\n", w.system, w.version, w.length);
    return 0;
}

static void install(uint64_t now)
{
    char *argv[] = { "sh", "-c", (char *)(uintptr_t)u.command, NULL };
    int e = close(u.fd) ? errno : 0;
    u.fd = -1;
    posix_spawnattr_t own;
    if (!e) e = posix_spawnattr_init(&own);
    if (!e) {
        posix_spawnattr_setflags(&own, POSIX_SPAWN_SETPGROUP);   /* a process group of its own, to end all of it */
        e = posix_spawn(&u.pid, "/bin/sh", NULL, &own, argv, environ);
        posix_spawnattr_destroy(&own);
    }
    if (e) {
        fprintf(stderr, "eta-rx: can't install the update: %s\n", strerror(e));
        u.pid = 0;
        drop();
        u.failed = ETA_UPD_EWRITE;
        return;
    }
    u.group = u.pid;
    u.ending = false;
    u.last = now;
    u.state = ETA_UPD_WRITING;
}

static const uint8_t *field(const eta_tlv_index *t, uint8_t tag, size_t n) { return t->v[tag] && t->n[tag] == n ? t->v[tag] : NULL; }

/* One UPDATE from the paired sender `who`: the answer in is (state, reason) and *place. False: no answer. */
bool update_message(const uint8_t who[ETA_DEVID_LEN], bool playing, const uint8_t *b, size_t n, uint64_t now, uint8_t is[2], uint32_t *place)
{
    eta_tlv_index t;
    if (!u.says[0] || eta_tlv_index_build(b, n, &t) < 0 || !field(&t, ETA_TAG_UPDATE_STEP, 1)) return false;
    update_busy(now);
    const uint8_t *h = field(&t, ETA_TAG_UPDATE_HEADER, ETA_UPD_HDR);
    uint8_t step = *field(&t, ETA_TAG_UPDATE_STEP, 1), why = 0;
    bool same = h && !memcmp(h, u.header, ETA_UPD_HDR), mine = u.state && !memcmp(u.owner, who, sizeof u.owner);
    if (step == ETA_UPD_KEEP) {   /* the system decides that itself, once it is up: said here when it has */
        const uint8_t *v = field(&t, ETA_TAG_SYSTEM, strlen(u.says));
        why = v && !memcmp(v, u.says, strlen(u.says)) ? 0 : ETA_UPD_ENOTBEGUN;
        is[0] = why ? ETA_UPD_REFUSED : trial() ? ETA_UPD_WRITING : ETA_UPD_KEPT;
        is[1] = why;
        return true;
    }
    if (step == ETA_UPD_BEGIN) {
        if (!h) return false;
        if (!same || u.state < ETA_UPD_WRITING) why = begin(h, who, playing, now);
    } else if (step == ETA_UPD_PIECE) {
        const uint8_t *at = field(&t, ETA_TAG_UPDATE_PLACE, 4);
        uint8_t d[ETA_UPD_PIECE_MAX];
        int k = eta_tlv_join(b, n, ETA_TAG_UPDATE_DATA, d, sizeof d);
        if (!at || !k) return false;
        if (!mine || u.state != ETA_UPD_RECEIVING) why = ETA_UPD_ENOTBEGUN;
        else if (k > 0 && eta_get32(at) == u.got && (uint32_t)k <= u.length - u.got) {   /* else only say what is wanted */
            if (write(u.fd, d, (size_t)k) != k) {
                fprintf(stderr, "eta-rx: %s: %s\n", u.path, strerror(errno));
                drop();
                why = ETA_UPD_EWRITE;
            } else {
                u.got += (uint32_t)k;
                u.last = now;
            }
        }
    } else if (step == ETA_UPD_END) {
        if (!h) return false;
        if (same && !u.state && u.failed) why = u.failed;
        else if (!same || !mine) why = ETA_UPD_ENOTBEGUN;
        else if (u.state == ETA_UPD_RECEIVING && u.got == u.length) { install(now); why = u.failed; }
    } else return false;
    is[0] = why ? ETA_UPD_REFUSED : (uint8_t)u.state;
    is[1] = why;
    *place = u.got;
    return true;
}
