// SPDX-License-Identifier: GPL-2.0-or-later
//
// fakechip_test: the library against a stand-in chip on a pty, no hardware: what
// it says of its locks, a socket's writes back to back
// (arlink_socket_write_all), and a read that times out. The chip answers the
// hello and the heartbeat, and takes a socket's writes by its own count of the
// bytes, as many deep as it is told to.
//
//   make -C lib test        (on the build machine, not cross-compiled)
#define _GNU_SOURCE
#include "arlink.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define LINK_HELLO     0xff000000u
#define LINK_HEARTBEAT 0xff000002u

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int chip;                         // the pty's master: the chip's end
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

// The chip's side of one socket. A write it takes is answered at once (-262)
// and again, with its bytes, when it leaves the queue - here once nothing more
// has come for 30 ms, so that whatever was sent without waiting is seen first.
static int depth = 1;                    // writes it queues
static uint64_t taken;                   // its count of the socket's bytes
static struct { uint32_t reqid, len; } queue[8];
static int queued, most_queued, writes, refused_full, refused_count;
static uint8_t got[1 << 16];             // what it took, in order

static void chip_reply(uint32_t reqid, uint32_t msgid, int32_t sta, const void *p, uint32_t n) {
    uint8_t f[64];
    f[0] = 0xAA;
    f[1] = n; f[2] = n >> 8; f[3] = n >> 16; f[4] = n >> 24;
    f[5] = reqid >> 24; f[6] = reqid >> 16; f[7] = reqid >> 8; f[8] = reqid;
    f[9] = msgid >> 24; f[10] = msgid >> 16; f[11] = msgid >> 8; f[12] = msgid;
    const uint32_t u = (uint32_t)sta;
    f[13] = u >> 24; f[14] = u >> 16; f[15] = u >> 8; f[16] = u;
    uint8_t x = 0xFF;
    for (int i = 0; i < 17; i++) x ^= f[i];
    f[17] = x;
    if (n) memcpy(f + 18, p, n);
    f[18 + n] = 0xBB;
    if (write(chip, f, 19 + n) != (ssize_t)(19 + n)) perror("chip write");
}

static void chip_send(uint32_t reqid, const void *p, uint32_t n) { chip_reply(reqid, 0, 0, p, n); }

// Under m: a write, its header the count the library has of the socket's bytes.
static void chip_write(uint32_t reqid, uint32_t msgid, const uint8_t *p, uint32_t n) {
    uint64_t at = 0;
    for (int i = 0; i < 8; i++) at |= (uint64_t)p[i] << (8 * i);
    uint8_t r[16] = { 0 };
    memcpy(r, p, 8);
    writes++;
    int32_t sta = -262;
    uint32_t count = n - 8;
    if (at != taken) { sta = -264; count = (uint32_t)taken; refused_count++; }
    else if (queued >= depth) { sta = -263; refused_full++; }
    r[8] = count; r[9] = count >> 8; r[10] = count >> 16; r[11] = count >> 24;
    if (sta == -262) {
        if (taken + n - 8 <= sizeof got) memcpy(got + taken, p + 8, n - 8);
        taken += n - 8;
        queue[queued].reqid = reqid;
        queue[queued++].len = n - 8;
        if (queued > most_queued) most_queued = queued;
    }
    chip_reply(reqid, msgid, sta, r, sizeof r);
}

// The frames as the library frames them (../docs/protocol.md).
static void *chip_thread(void *arg) {
    (void)arg;
    static uint8_t acc[1 << 16];
    size_t have = 0;
    for (;;) {
        pthread_mutex_lock(&m);
        const int waiting = queued;
        pthread_mutex_unlock(&m);
        struct pollfd pf = { .fd = chip, .events = POLLIN };
        if (waiting && poll(&pf, 1, 30) == 0) {
            pthread_mutex_lock(&m);              // (msgid 0: the chip does not always echo it)
            for (int i = 0; i < queued; i++) chip_reply(queue[i].reqid, 0, (int32_t)queue[i].len, NULL, 0);
            queued = 0;
            pthread_mutex_unlock(&m);
        }
        ssize_t r = read(chip, acc + have, sizeof acc - have);
        if (r <= 0) return NULL;
        have += r;
        size_t o = 0;
        while (have - o >= 19) {
            const uint8_t *f = acc + o;
            if (f[0] != 0xAA) { o++; continue; }
            uint32_t n = f[1] | f[2] << 8 | f[3] << 16 | (uint32_t)f[4] << 24;
            if (n > sizeof acc - 19) { o++; continue; }
            if (have - o < 19 + (size_t)n) break;
            uint32_t reqid = (uint32_t)f[5] << 24 | f[6] << 16 | f[7] << 8 | f[8];
            uint32_t msgid = (uint32_t)f[9] << 24 | f[10] << 16 | f[11] << 8 | f[12];
            static const uint8_t hello[8];
            pthread_mutex_lock(&m);
            if (reqid == LINK_HELLO) chip_send(LINK_HELLO, hello, sizeof hello);
            else if (reqid == LINK_HEARTBEAT) chip_send(LINK_HEARTBEAT, NULL, 0);
            else if (reqid >> 16 == 0x0401 && n >= 8) chip_write(reqid, msgid, f + 18, n);
            else if (reqid >> 24 == 4) chip_reply(reqid, msgid, 0, NULL, 0);   // open, close
            pthread_mutex_unlock(&m);
            o += 19 + n;
        }
        memmove(acc, acc + o, have - o);
        have -= o;
    }
}

// A buffer of four writes and a bit, to a chip that queues `deep` of them:
// the bytes the chip took, and what it saw.
static void writes_back_to_back(int deep) {
    static uint8_t buf[43000];
    for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(i * 31 + (i >> 8) + deep);
    pthread_mutex_lock(&m);
    depth = deep;
    taken = 0;
    queued = most_queued = writes = refused_full = refused_count = 0;
    memset(got, 0, sizeof got);
    pthread_mutex_unlock(&m);
    bb_dev_list_t *list = NULL;
    bb_host_t *host = NULL;
    CHECK(bb_host_connect(&host, NULL, 0) == 0 && bb_dev_getlist(host, &list) > 0);
    bb_sock_opt_t opt = { 5, 2048 };
    int fd = bb_socket_open(bb_dev_open(list[0]), 0, 3, 0x23, &opt);
    bb_dev_freelist(list);
    CHECK(fd >= 0);

    // As a caller sends a slice: what was not taken, again from there.
    uint32_t off = 0;
    int calls = 0;
    while (off < sizeof buf && calls++ < 10) {
        int w = arlink_socket_write_all(fd, buf + off, sizeof buf - off, 2000);
        CHECK(w > 0);
        if (w <= 0) break;
        off += (uint32_t)w;
    }
    pthread_mutex_lock(&m);
    CHECK(off == sizeof buf && taken == sizeof buf && !memcmp(got, buf, sizeof buf));   // all, once, in order
    if (deep >= 5) {
        CHECK(calls == 1 && writes == 5 && most_queued == 5);   // none waited for a reply
        CHECK(refused_full == 0 && refused_count == 0);
    } else {
        CHECK(refused_full + refused_count > 0 && most_queued == deep);   // refused, and nothing lost
    }
    pthread_mutex_unlock(&m);
    CHECK(bb_socket_close(fd) == 0);
}

int main(void) {
    chip = posix_openpt(O_RDWR | O_NOCTTY);
    if (chip < 0 || grantpt(chip) || unlockpt(chip)) { perror("pty"); return 2; }
    const char *dev = ptsname(chip);
    int slave = open(dev, O_RDWR | O_NOCTTY);   // kept open: raw, and the master never sees a hangup
    struct termios t;
    if (slave < 0 || tcgetattr(slave, &t)) { perror(dev); return 2; }
    cfmakeraw(&t);
    tcsetattr(slave, TCSANOW, &t);
    setenv("ARLINK_DEV", dev, 1);
    pthread_t th;
    pthread_create(&th, NULL, chip_thread, NULL);

    // The locks: what the library got is said at the connect, and it is what
    // was asked for.
    bb_host_t *host = NULL;
    char said[2048] = "";
    FILE *log = tmpfile();
    const int err = dup(2);
    dup2(fileno(log), 2);
    const int connected = bb_host_connect(&host, "127.0.0.1", 50000);
    dup2(err, 2);
    close(err);
    rewind(log);
    said[fread(said, 1, sizeof said - 1, log)] = 0;
    fclose(log);
    CHECK(connected == 0);
    CHECK(strstr(said, "the tx and state locks inherit priority") && !strstr(said, "PLAIN"));

    // A read with nothing to come ends at its time.
    bb_dev_list_t *list = NULL;
    CHECK(bb_dev_getlist(host, &list) > 0);
    bb_sock_opt_t opt = { 5, 2048 };
    const int quiet = bb_socket_open(bb_dev_open(list[0]), 0, 3, 0x23, &opt);
    bb_dev_freelist(list);
    CHECK(quiet >= 0);
    uint8_t byte;
    const double t0 = now_s();
    bb_socket_read(quiet, &byte, 1, 150);
    CHECK(now_s() - t0 > 0.14 && now_s() - t0 < 1.0);
    CHECK(bb_socket_close(quiet) == 0);

    // Writes back to back: a chip that queues five (Open8030 on an air unit's
    // video port), and one that queues one (stock).
    writes_back_to_back(5);
    writes_back_to_back(1);

    CHECK(bb_host_disconnect(host) == 0);

    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("fakechip_test: ok\n");
    return 0;
}
