/* Canonical-mode EOF (#93) and the ICANON-off line hand-over (#94).
 *
 * Reads the SLAVE fd directly and judges read() return values and contents,
 * never the master's echo, so it cannot pass on echo. Every read is behind a
 * bounded select(); a select() that never fires counts as "would block".
 *
 *  T1  VEOF on an empty line -> read() returns 0 (POSIX canonical EOF).
 *  T2  "abc" VEOF            -> read() returns "abc" (3), and NOT a later 0.
 *  T3  "x\n" VEOF            -> first read "x\n", second read 0.
 *  T4  partial line "part" typed in canonical mode, then ICANON turned off,
 *      then "XY" typed -> the raw reader gets "partXY" in that order.
 *      Before the fix it got "XY" and "part" stayed stranded.
 *  T5  VEOF typed in canonical mode, then ICANON off -> the raw reader must
 *      NOT see a 0-byte read (the marker is dropped); it sees "Q".
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>

#include <pty.h>

/* -1 = nothing readable within ms, else read()'s return. */
static int rd(int fd, char *b, int cap, int ms)
{
    fd_set r; struct timeval tv;
    int n;
    FD_ZERO(&r); FD_SET(fd, &r);
    tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
    if (select(fd + 1, &r, NULL, NULL, &tv) <= 0)
        return -1;
    n = read(fd, b, cap - 1);
    if (n >= 0) b[n] = 0;
    return n;
}

static void sink(int fd) { char b[256]; while (rd(fd, b, sizeof b, 150) > 0) ; }

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-4s %s  %s\n", name, ok ? "PASS" : "FAIL", detail);
    if (!ok) fails++;
}

int main(void)
{
    int m, s, n, n2;
    struct termios t;
    char b[256], d[160];

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    tcgetattr(s, &t);
    t.c_lflag |= ICANON; t.c_lflag &= ~ECHO;   /* no echo: keep the master quiet */
    tcsetattr(s, TCSANOW, &t);

    write(m, "\x04", 1);
    n = rd(s, b, sizeof b, 1500);
    snprintf(d, sizeof d, "VEOF on empty line: read=%d (want 0)", n);
    check("T1", n == 0, d);

    write(m, "abc\x04", 4);
    n = rd(s, b, sizeof b, 1500);
    n2 = rd(s, b + 100, 100, 400);
    snprintf(d, sizeof d, "abc^D: read=%d \"%.3s\", then %d (want 3 \"abc\", then -1)", n, n > 0 ? b : "", n2);
    check("T2", n == 3 && !memcmp(b, "abc", 3) && n2 == -1, d);

    write(m, "x\n\x04", 3);
    n = rd(s, b, sizeof b, 1500);
    n2 = rd(s, b + 100, 100, 1500);
    snprintf(d, sizeof d, "x\\n^D: read=%d, then %d (want 2, then 0)", n, n2);
    check("T3", n == 2 && b[0] == 'x' && n2 == 0, d);
    sink(s);

    write(m, "part", 4);
    usleep(200000);
    n = rd(s, b, sizeof b, 300);
    snprintf(d, sizeof d, "canonical, no NL yet: read=%d (want -1: not readable)", n);
    check("T4a", n == -1, d);
    t.c_lflag &= ~ICANON; t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
    tcsetattr(s, TCSANOW, &t);
    write(m, "XY", 2);
    usleep(200000);
    {   char all[64]; int k = 0;
        while ((n = rd(s, b, sizeof b, 400)) > 0 && k + n < (int)sizeof all - 1) {
            memcpy(all + k, b, n); k += n;
        }
        all[k] = 0;
        snprintf(d, sizeof d, "after ICANON off + \"XY\": got \"%s\" (want \"partXY\")", all);
        check("T4", !strcmp(all, "partXY"), d);
    }

    t.c_lflag |= ICANON; tcsetattr(s, TCSANOW, &t);
    write(m, "\x04", 1);
    usleep(100000);
    t.c_lflag &= ~ICANON; tcsetattr(s, TCSANOW, &t);
    write(m, "Q", 1);
    n = rd(s, b, sizeof b, 1500);
    snprintf(d, sizeof d, "^D then ICANON off then Q: read=%d '%c' (want 1 'Q')", n, n > 0 ? b[0] : '-');
    check("T5", n == 1 && b[0] == 'Q', d);

    close(m); close(s);
    printf("RESULT: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
