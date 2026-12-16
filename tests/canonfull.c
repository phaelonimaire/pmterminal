/* canonfull -- does turning ICANON off lose a partial line when the input
 * ring is (nearly) full? (A large paste into bash hits exactly this.)
 *
 * Canonical mode, no reader: queue complete lines until the ring has < 40
 * bytes free, then type a 40-byte partial line (no NL: it sits in canon_buf),
 * then switch ICANON off and read EVERYTHING from the slave. The last bytes
 * read must be the whole partial line. Bounded select() on every read.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <pty.h>

static char all[40000];

int main(void)
{
    int m, s, i, k = 0, n, lines = 0;
    struct termios t;
    const char *part = "PARTIAL-LINE-0123456789-ABCDEFGHIJKLMNO";   /* 39 bytes */
    char b[4096];

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    tcgetattr(s, &t);
    t.c_lflag |= ICANON; t.c_lflag &= ~ECHO;
    tcsetattr(s, TCSANOW, &t);
    fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);

    for (i = 0; i < 2725; i++) {               /* 2725 * 6 = 16350 of 16383 */
        char l[8]; snprintf(l, sizeof l, "L%04d\n", i);
        if (write(m, l, 6) != 6) break;
        lines++;
    }
    printf("queued %d complete lines (%d bytes)\n", lines, lines * 6);
    n = write(m, part, strlen(part));
    printf("partial write: %d of %d\n", n, (int)strlen(part));

    t.c_lflag &= ~ICANON; t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
    tcsetattr(s, TCSANOW, &t);

    for (;;) {
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(s, &r); tv.tv_sec = 0; tv.tv_usec = 500000;
        if (select(s + 1, &r, NULL, NULL, &tv) <= 0) break;
        n = read(s, b, sizeof b);
        if (n <= 0) break;
        if (k + n < (int)sizeof all) { memcpy(all + k, b, n); k += n; }
    }
    all[k] = 0;
    printf("read %d bytes total; expected %d\n", k, lines * 6 + (int)strlen(part));
    printf("tail: \"%s\"\n", k > 45 ? all + k - 45 : all);
    i = k >= (int)strlen(part) && !strcmp(all + k - strlen(part), part)
        && k == lines * 6 + (int)strlen(part);
    printf("RESULT: %s\n", i ? "PASS" : "FAIL (partial line lost or truncated)");
    close(m); close(s);
    return !i;
}
