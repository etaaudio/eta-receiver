/* Updates from a sender (update.c, SPEC 7.5) with a pretend clock: what is taken, what is refused, and what the system's command says.
 * SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "../linux/eta-rx/rx.h"
#include "eta_update.h"
#include "monocypher-ed25519.h"
#include "sha-256.h"
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define S 1000000000ull
static uint64_t now = 100 * S, memory = 1ull << 30;
uint64_t ahead_free(void) { return memory; }
static bool deaf;   /* a command stuck in a card that doesn't answer: SIGKILL does nothing yet */
int kill(pid_t p, int sig) { return deaf && sig ? 0 : (int)syscall(SYS_kill, p, sig); }

static uint8_t secret[64], public[32], sys[3000], is[2];
static const uint8_t me[16] = { 1 }, other[16] = { 2 };
static uint32_t place;

static void header(uint8_t h[ETA_UPD_HDR], const char *system, const char *board, const char *version)
{
    eta_update w = { .length = sizeof sys };
    strcpy(w.system, system); strcpy(w.board, board); strcpy(w.version, version);
    memcpy(w.key_id, public, 8);
    calc_sha_256(w.sha256, sys, sizeof sys);
    assert(!eta_update_write(h, &w));
    crypto_ed25519_sign(h + ETA_UPD_SIGNED, secret, h, ETA_UPD_SIGNED);
}

/* asks once: the reason when refused, else 100 + the state */
static int ask(const uint8_t *who, bool playing, uint8_t step, const uint8_t *h, uint32_t at, uint32_t n)
{
    uint8_t b[1500], p[4];
    eta_ctrl_begin(b, sizeof b, ETA_T_UPDATE, 1);
    eta_ctrl_add_tlv(b, sizeof b, ETA_TAG_UPDATE_STEP, &step, 1);
    if (h) eta_ctrl_add_tlv(b, sizeof b, ETA_TAG_UPDATE_HEADER, h, ETA_UPD_HDR);
    if (n) {
        eta_put32(p, at);
        eta_ctrl_add_tlv(b, sizeof b, ETA_TAG_UPDATE_PLACE, p, 4);
        for (uint32_t i = 0; i < n; i += 255) eta_ctrl_add_tlv(b, sizeof b, ETA_TAG_UPDATE_DATA, sys + at + i, (uint8_t)(n - i < 255 ? n - i : 255));
    }
    size_t len = eta_ctrl_finish(b);
    if (!update_message(who, playing, b, len, now, is, &place)) return -1;
    return is[0] == ETA_UPD_REFUSED ? is[1] : 100 + is[0];
}
static int keep(const char *v)
{
    uint8_t b[200], step = ETA_UPD_KEEP;
    eta_ctrl_begin(b, sizeof b, ETA_T_UPDATE, 1);
    eta_ctrl_add_tlv(b, sizeof b, ETA_TAG_UPDATE_STEP, &step, 1);
    eta_ctrl_add_tlv(b, sizeof b, ETA_TAG_SYSTEM, v, (uint8_t)strlen(v));
    size_t len = eta_ctrl_finish(b);
    assert(update_message(me, false, b, len, now, is, &place));
    return is[0] == ETA_UPD_REFUSED ? is[1] : 100 + is[0];
}
static int begin(const uint8_t *h) { now += 2 * S; return ask(me, false, ETA_UPD_BEGIN, h, 0, 0); }
static void all(const uint8_t *h)
{
    assert(begin(h) == 101 && place == 0);
    for (uint32_t at = 0; at < sizeof sys; at += 1000) { assert(ask(me, false, ETA_UPD_PIECE, NULL, at, 1000) == 101); assert(place == at + 1000); }
}
static int end(const uint8_t *h)   /* as the sender: asks until it is written or refused */
{
    int r;
    while ((r = ask(me, false, ETA_UPD_END, h, 0, 0)) == 100 + ETA_UPD_WRITING) { assert(update_busy(now)); usleep(1000); }
    return r;
}

int main(void)
{
    char dir[] = "/tmp/update-rx-XXXXXX", path[64], trial[80], cmd[256], hex[65];
    alarm(60);   /* a command that is never given up would keep this waiting for ever */
    assert(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/new", dir);
    snprintf(trial, sizeof trial, "%s.trial", path);
    snprintf(cmd, sizeof cmd, "cp %s %s/installed; exit $(cat %s/exit)", path, dir, dir);
    uint8_t seed[32] = { 7 }, h[ETA_UPD_HDR], x[ETA_UPD_HDR];
    crypto_ed25519_key_pair(secret, public, seed);
    for (int i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", public[i]);
    for (size_t i = 0; i < sizeof sys; i++) sys[i] = (uint8_t)(i * 31 >> 3);
    header(h, "ode-os", "rpi4", "2.5.0");

    assert(!update_init("", "", "", "") && ask(me, false, ETA_UPD_BEGIN, h, 0, 0) == -1);   /* a system without updates doesn't answer */
    assert(!update_init("ode-os rpi4", hex, path, cmd) && !update_init("ode-os rpi4 dev", hex, path, cmd));
    assert(!update_init("ode-os rpi4 2.4.0", "12", path, cmd) && !update_init("ode-os rpi4 2.4.0", hex, "", cmd));
    assert(update_init("ode-os rpi4 2.4.0-beta.1", hex, path, cmd) && !strcmp(update_says(), "ode-os 2.4.0-beta.1"));

    header(x, "beta-os", "rpi4", "2.5.0"); assert(begin(x) == ETA_UPD_ESYSTEM);
    header(x, "ode-os", "rpi5", "2.5.0"); assert(begin(x) == ETA_UPD_EBOARD);
    header(x, "ode-os", "rpi4", "2.3.9"); assert(begin(x) == ETA_UPD_EOLDER);
    header(x, "ode-os", "rpi4", "2.4.0-beta.1"); assert(begin(x) == ETA_UPD_EOLDER);
    memcpy(x, h, sizeof x); x[80] ^= 1; assert(begin(x) == ETA_UPD_ESIGNATURE);
    assert(ask(me, false, ETA_UPD_BEGIN, x, 0, 0) == ETA_UPD_ESIGNATURE);   /* the same again: known, not checked */
    assert(ask(me, false, ETA_UPD_BEGIN, h, 0, 0) == ETA_UPD_EBUSY);        /* one signature a second */
    now += 2 * S;
    assert(ask(me, true, ETA_UPD_BEGIN, h, 0, 0) == ETA_UPD_EBUSY);         /* music plays */
    memory = 50 << 20; assert(begin(h) == ETA_UPD_ESIZE); memory = 1ull << 30;
    assert(access(path, F_OK) && !update_busy(now));                        /* nothing was stored for any of them */
    assert(ask(me, false, ETA_UPD_PIECE, NULL, 0, 100) == ETA_UPD_ENOTBEGUN && ask(me, false, ETA_UPD_END, h, 0, 0) == ETA_UPD_ENOTBEGUN);

    assert(begin(h) == 101 && update_busy(now));
    assert(ask(me, false, ETA_UPD_PIECE, NULL, 0, 1275) == 101 && place == 1275);
    assert(ask(me, false, ETA_UPD_PIECE, NULL, 0, 1275) == 101 && place == 1275);      /* twice */
    assert(ask(me, false, ETA_UPD_PIECE, NULL, 2000, 500) == 101 && place == 1275);    /* early */
    assert(ask(other, false, ETA_UPD_PIECE, NULL, 1275, 100) == ETA_UPD_ENOTBEGUN);
    now += 2 * S; assert(ask(other, false, ETA_UPD_BEGIN, h, 0, 0) == ETA_UPD_EBUSY);
    assert(ask(me, false, ETA_UPD_BEGIN, h, 0, 0) == 101 && place == 1275);            /* goes on */
    assert(ask(me, false, ETA_UPD_END, h, 0, 0) == 101 && place == 1275);              /* too soon */
    assert(update_busy(now - 1000));                                                   /* a time read just before */
    now += 11 * S; assert(!update_busy(now) && access(path, F_OK));                    /* given up, and the file is gone */

    static const struct { const char *exit; int is; } ends[] = { { "8", ETA_UPD_EDATA }, { "1", ETA_UPD_EWRITE }, { "77", ETA_UPD_EWRITE }, { "0", 100 + ETA_UPD_WRITTEN } };
    char f[80];
    for (int i = 0; i < 4; i++) {
        snprintf(f, sizeof f, "%s/exit", dir);
        FILE *o = fopen(f, "w"); fputs(ends[i].exit, o); fclose(o);
        all(h);
        assert(end(h) == ends[i].is);
        if (i < 3) assert(!update_busy(now) && access(path, F_OK) && ask(me, false, ETA_UPD_END, h, 0, 0) == ends[i].is);
    }
    assert(update_busy(now) && end(h) == 100 + ETA_UPD_WRITTEN);
    uint8_t got[ETA_UPD_HDR + sizeof sys + 1];
    snprintf(f, sizeof f, "%s/installed", dir);
    FILE *in = fopen(f, "r");
    assert(in && fread(got, 1, sizeof got, in) == ETA_UPD_HDR + sizeof sys && !memcmp(got, h, ETA_UPD_HDR) && !memcmp(got + ETA_UPD_HDR, sys, sizeof sys));
    fclose(in);
    now += 121 * S; assert(!update_busy(now));   /* it never restarted */

    /* The command hangs, and what it started with it: after 15 minutes all of it is ended, and the next update can come. */
    char hangs[400];
    snprintf(f, sizeof f, "%s/child", dir);
    for (int how = 0; how < 4; how++) {   /* SIGTERM ends it; only its start, not what it started; nothing of it; not even SIGKILL, yet */
        static const char *const first[] = { "sleep 600", "(trap '' TERM; exec sleep 600)", "trap '' TERM; sleep 600", "trap '' TERM; sleep 600" };
        snprintf(hangs, sizeof hangs, "%s & echo $! >%s.new; mv %s.new %s; wait", first[how], f, f, f);
        assert(update_init("ode-os rpi4 2.4.0", hex, path, hangs));
        all(h);
        assert(ask(me, false, ETA_UPD_END, h, 0, 0) == 100 + ETA_UPD_WRITING);
        while (access(f, F_OK)) usleep(1000);
        int child = 0;
        in = fopen(f, "r");
        assert(in && fscanf(in, "%d", &child) == 1);
        fclose(in);
        unlink(f);
        now += 899 * S;
        assert(update_busy(now) && !kill(child, 0));
        now += 2 * S;
        deaf = how == 3;
        if (how < 2) assert(end(h) == ETA_UPD_EWRITE);
        else {
            assert(update_busy(now));
            usleep(50000);
            now += 11 * S;
        }
        assert(!update_busy(now) && ask(me, false, ETA_UPD_END, h, 0, 0) == ETA_UPD_EWRITE && access(path, F_OK));   /* music may play */
        if (deaf) {
            assert(begin(h) == ETA_UPD_EBUSY && !kill(child, 0));   /* but nothing else writes beside it */
            deaf = false;
            assert(!kill(-getpgid(child), SIGKILL));
        }
        for (int i = 0; begin(h) != 101; i++) { assert(i < 5000); usleep(1000); }
        assert(kill(child, 0));
        update_busy(now += 11 * S);
    }

    /* It ends at that very moment: what it says counts. */
    snprintf(hangs, sizeof hangs, "touch %s", f);
    assert(update_init("ode-os rpi4 2.4.0", hex, path, hangs));
    all(h);
    assert(ask(me, false, ETA_UPD_END, h, 0, 0) == 100 + ETA_UPD_WRITING);
    while (access(f, F_OK)) usleep(1000);
    usleep(100000);
    now += 901 * S;
    assert(end(h) == 100 + ETA_UPD_WRITTEN);
    now += 121 * S; assert(!update_busy(now));

    assert(update_init("ode-os rpi4 2.5.0", hex, path, cmd));   /* the new version, tried once */
    fclose(fopen(trial, "w"));
    assert(keep("ode-os 2.5.0") == 100 + ETA_UPD_WRITING && keep("ode-os 2.4.0") == ETA_UPD_ENOTBEGUN);
    header(x, "ode-os", "rpi4", "2.6.0"); assert(begin(x) == ETA_UPD_ETRIAL);
    unlink(trial);
    assert(keep("ode-os 2.5.0") == 100 + ETA_UPD_KEPT && begin(x) == 101);
    update_busy(now += 11 * S);
    snprintf(cmd, sizeof cmd, "rm -r %s", dir);
    assert(!system(cmd));
    puts("updates: ok");
    return 0;
}
