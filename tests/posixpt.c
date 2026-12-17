/* posixpt.c -- the POSIX pty-opening sequence on LIBC Next:
 *   posix_openpt() -> grantpt() -> unlockpt() -> ptsname() -> open(slave)
 * plus the locked-slave, error and hang-up cases, and openpty() as a control.
 *
 * Data is checked with a transform only this program computes (the slave reads
 * a nonce and writes nonce*3+1), so pty echo cannot fake a PASS. Every read is
 * bounded by select(); no child processes. Prints one line per check and
 * "ALL PASS" or "FAILED n". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/select.h>
#include <sys/time.h>
#include <pty.h>

static int nfail;
#define CHECK(c, ...) do { int ok_ = (c); printf("%s: ", ok_ ? "PASS" : "FAIL"); \
                           printf(__VA_ARGS__); printf("\n"); if (!ok_) nfail++; } while (0)

/* 1 if fd becomes readable within ms, 0 on timeout. */
static int readable(int fd, int ms)
{
    fd_set r; struct timeval tv;
    FD_ZERO(&r); FD_SET(fd, &r);
    tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
    return select(fd + 1, &r, NULL, NULL, &tv) > 0;
}

/* Read from fd into buf until it contains want (or ms elapse); returns bytes. */
static int read_until(int fd, char *buf, int cb, const char *want, int ms)
{
    int n = 0, slice;
    buf[0] = 0;
    for (slice = 0; slice < ms / 50 && n < cb - 1; slice++) {
        if (!readable(fd, 50)) continue;
        int r = read(fd, buf + n, cb - 1 - n);
        if (r <= 0) break;
        n += r; buf[n] = 0;
        if (want && strstr(buf, want)) break;
    }
    return n;
}

int main(void)
{
    char buf[512], line[64], want[64], *name;
    unsigned nonce;
    int m, s, fd, r;

    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    nonce = 10000u + (unsigned)rand() % 80000u;

    /* -- argument checking -- */
    errno = 0; r = posix_openpt(O_RDONLY);
    CHECK(r == -1 && errno == EINVAL, "posix_openpt(O_RDONLY) -> %d errno %d (want -1 EINVAL)", r, errno);
    errno = 0; r = posix_openpt(O_RDWR | O_APPEND);
    CHECK(r == -1 && errno == EINVAL, "posix_openpt(O_RDWR|O_APPEND) -> %d errno %d (want -1 EINVAL)", r, errno);

    /* -- open the master -- */
    errno = 0; m = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(m >= 0, "posix_openpt(O_RDWR|O_NOCTTY) -> %d errno %d", m, errno);
    if (m < 0) { printf("FAILED %d\n", nfail); return 1; }
    CHECK(isatty(m), "isatty(master)");

    name = ptsname(m);
    CHECK(name && !strncmp(name, "/dev/pty/", 9), "ptsname(master) = %s", name ? name : "(null)");
    if (!name) { printf("FAILED %d\n", nfail); return 1; }
    strcpy(line, name);

    /* -- the slave is locked until unlockpt() -- */
    errno = 0; fd = open(line, O_RDWR);
    CHECK(fd == -1 && errno == EIO, "open(slave) before unlockpt -> %d errno %d (want -1 EIO)", fd, errno);
    if (fd >= 0) close(fd);

    /* -- before any slave: master is not hung up (no EOF, not readable) -- */
    CHECK(!readable(m, 300), "master not readable before a slave exists (no false hang-up)");

    CHECK(grantpt(m) == 0, "grantpt(master)");
    CHECK(unlockpt(m) == 0, "unlockpt(master)");

    /* -- open the slave by name, as portable code does -- */
    errno = 0; s = open(line, O_RDWR | O_NOCTTY);
    CHECK(s >= 0, "open(\"%s\") -> %d errno %d", line, s, errno);
    if (s < 0) { printf("FAILED %d\n", nfail); return 1; }
    CHECK(isatty(s), "isatty(slave)");

    /* -- data both ways, with a transform only this program makes -- */
    snprintf(want, sizeof want, "N%u\n", nonce);
    r = write(m, want, strlen(want));
    CHECK(r == (int)strlen(want), "master write %d bytes", r);
    r = read_until(s, buf, sizeof buf, "\n", 3000);
    CHECK(r > 0 && !strcmp(buf, want), "slave read the line: \"%.*s\"", r > 0 ? r - 1 : 0, buf);
    {
        unsigned got = 0;
        sscanf(buf, "N%u", &got);
        snprintf(line, sizeof line, "R%u\n", got * 3u + 1u);
        write(s, line, strlen(line));
        snprintf(want, sizeof want, "R%u", nonce * 3u + 1u);
        r = read_until(m, buf, sizeof buf, want, 3000);
        CHECK(strstr(buf, want) != NULL, "master read the slave's answer %s", want);
    }

    /* -- error cases -- */
    errno = 0; r = grantpt(9999);
    CHECK(r == -1 && errno == EBADF, "grantpt(9999) -> %d errno %d (want EBADF)", r, errno);
    errno = 0; r = unlockpt(9999);
    CHECK(r == -1 && errno == EBADF, "unlockpt(9999) -> %d errno %d (want EBADF)", r, errno);
    errno = 0; r = grantpt(s);
    CHECK(r == -1 && errno == EINVAL, "grantpt(slave) -> %d errno %d (want EINVAL)", r, errno);
    errno = 0; r = unlockpt(s);
    CHECK(r == -1 && errno == EINVAL, "unlockpt(slave) -> %d errno %d (want EINVAL)", r, errno);
    errno = 0; name = ptsname(s);
    CHECK(!name && errno == EINVAL, "ptsname(slave) -> %s errno %d (want NULL EINVAL)", name ? name : "NULL", errno);
    fd = open("posixpt.tmp", O_RDWR | O_CREAT | O_TRUNC, 0600);
    errno = 0; r = grantpt(fd);
    CHECK(fd >= 0 && r == -1 && errno == EINVAL, "grantpt(regular file) -> %d errno %d (want EINVAL)", r, errno);
    if (fd >= 0) { close(fd); unlink("posixpt.tmp"); }
    errno = 0; fd = open("/dev/pty/0badf00d", O_RDWR);
    CHECK(fd == -1 && errno == ENOENT, "open(nonexistent pty) -> %d errno %d (want ENOENT)", fd, errno);

    /* -- hang-up: slave closed -> master reads EOF -- */
    close(s);
    r = readable(m, 2000) ? (int)read(m, buf, sizeof buf) : -2;
    while (r > 0) r = readable(m, 500) ? (int)read(m, buf, sizeof buf) : -2;  /* drain leftovers */
    CHECK(r == 0, "master read after the slave closed -> %d (want 0 = EOF)", r);
    close(m);

    /* -- control: openpty() slave is usable at once (not locked) -- */
    {
        int am = -1, as = -1; char nm[64];
        r = openpty(&am, &as, nm, NULL, NULL);
        CHECK(r == 0, "openpty -> %d (%s)", r, r == 0 ? nm : strerror(errno));
        if (r == 0) {
            fd = open(nm, O_RDWR);
            CHECK(fd >= 0, "open(openpty name %s) -> %d errno %d", nm, fd, errno);
            if (fd >= 0) close(fd);
            close(as); close(am);
        }
    }

    if (nfail) printf("FAILED %d\n", nfail); else printf("ALL PASS\n");
    return nfail ? 1 : 0;
}
