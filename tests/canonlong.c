/* canonlong -- can a canonical line that fills the line buffer still be
 * ended with Enter? (review round 1: Evidence 3 / Correctness 3)
 *
 * Canonical mode, ECHO off. Type 20000 'x' (more than the line buffer
 * holds; the excess is discarded, as termios says), then Enter. The slave
 * must read ONE line: the 'x's that were kept, then '\n'. Before the fix
 * the Enter was never accepted: the master write stalled and returned
 * EAGAIN, and the slave read nothing.
 *
 * Every read is behind a bounded select(); no child process.
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <pty.h>

static char big[20000];
static char got[40000];

int main(void)
{
    int m, s, n, i, k = 0, xs = 0, ok;
    int wrote = 0, cr;
    struct termios t;

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    tcgetattr(s, &t);
    t.c_lflag |= ICANON; t.c_lflag &= ~ECHO;
    tcsetattr(s, TCSANOW, &t);
    fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);

    memset(big, 'x', sizeof big);
    while (wrote < (int)sizeof big) {
        n = write(m, big + wrote, sizeof big - wrote);
        if (n <= 0) break;
        wrote += n;
    }
    printf("typed %d of %d 'x'\n", wrote, (int)sizeof big);
    cr = write(m, "\r", 1);
    printf("Enter: write returned %d (errno %d)\n", cr, cr < 0 ? errno : 0);

    /* one read with a buffer larger than the line: a canonical read returns
       the whole line, and nothing else is queued */
    {
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(s, &r); tv.tv_sec = 2; tv.tv_usec = 0;
        if (select(s + 1, &r, NULL, NULL, &tv) > 0)
            k = read(s, got, sizeof got);
    }
    for (i = 0; i < k; i++)
        if (got[i] == 'x') xs++;
    printf("first read: %d bytes, %d 'x', last byte %s\n", k, xs,
           k > 0 ? (got[k - 1] == '\n' ? "'\\n'" : "not NL") : "-");
    ok = cr == 1 && k > 1 && got[k - 1] == '\n' && xs == k - 1 && xs >= 4095;
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL (a full line cannot be ended with Enter)");
    close(m); close(s);
    return !ok;
}
