/* Design item 24: the status socket (docs/status-socket.md). SPDX-License-Identifier: MIT
 * One command line in, one JSON line out, then close. Served from the helper
 * thread's loop, so it is non-blocking on accept and time-limited on read. */
#include "rx.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static int lfd = -1;

static int addr(const char *path, struct sockaddr_un *a)
{
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a->sun_path) return -ENAMETOOLONG;
    strcpy(a->sun_path, path);
    return 0;
}

int status_open(const char *path)
{
    struct sockaddr_un a;
    if (addr(path, &a)) return -1;
    lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) return -1;
    unlink(path);   /* a stale socket from a previous run */
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) || listen(lfd, 8)) {
        perror(path);
        close(lfd);
        lfd = -1;
        return -1;
    }
    struct group *g = getgrnam("eta");   /* readable by group eta (design item 24) */
    if (g && chown(path, (uid_t)-1, g->gr_gid) && errno != EINVAL) perror("chown status socket");   /* EINVAL: group not mapped in a test namespace */
    chmod(path, 0660);
    return 0;
}

void status_serve(int (*handle)(const char *cmd, char *out, size_t cap))
{
    if (lfd < 0) return;
    int fd;
    while ((fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC)) >= 0) {
        struct timeval tv = { 0, 100000 };   /* a slow client can't stall the helper for long */
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        char cmd[128] = { 0 }, out[4096];
        size_t n = 0;
        ssize_t r;
        while (n < sizeof cmd - 1 && !memchr(cmd, '\n', n) && (r = read(fd, cmd + n, sizeof cmd - 1 - n)) > 0) n += (size_t)r;
        cmd[strcspn(cmd, "\r\n")] = 0;
        int len = handle(cmd, out, sizeof out);   /* the helper owns the commands */
        if (len < 0) len = snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"reply too large\"}\n");
        if (write(fd, out, (size_t)len) < 0) {}   /* client gone: nothing to do */
        close(fd);
    }
}

/* ponytail: --status prints the JSON line as is; eta-tui is the human view. */
int status_query(const char *path, const char *cmd)
{
    struct sockaddr_un a;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || addr(path, &a) || connect(fd, (struct sockaddr *)&a, sizeof a)) {
        fprintf(stderr, "eta-rx: can't reach %s: %s (is eta-rx running?)\n", path, strerror(errno));
        return 1;
    }
    char buf[4096];
    ssize_t r;
    if (write(fd, cmd, strlen(cmd)) < 0 || write(fd, "\n", 1) < 0) { perror("status"); return 1; }
    while ((r = read(fd, buf, sizeof buf)) > 0) fwrite(buf, 1, (size_t)r, stdout);
    close(fd);
    return 0;
}
