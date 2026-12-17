/* vdisable -- is a control character set to _POSIX_VDISABLE really off?
 * (review round 1: Correctness 11)
 *
 * This process leads its own process group and makes it the pty's
 * foreground group, so an ISIG signal from the pty reaches only itself
 * (a counting SIGINT handler).
 *   control: VINTR = ^C, type ^C       -> one SIGINT
 *   test:    VINTR = _POSIX_VDISABLE, type the byte 0xFF -> no SIGINT, and
 *            the slave reads the 0xFF as data (raw mode)
 *   test:    VERASE = _POSIX_VDISABLE (canonical), type "ab" 0xFF "\n"
 *            -> the line is "ab" 0xFF "\n", nothing erased
 * Before the fix a typed 0xFF matched the disabled entry.
 *
 * Bounded select() before every read; no child process.
 */
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <pty.h>

static volatile int cInt;
static void onint(int sig) { (void)sig; cInt++; }

static int rd(int s, unsigned char *b, int cb)
{
    fd_set r; struct timeval tv;
    FD_ZERO(&r); FD_SET(s, &r); tv.tv_sec = 1; tv.tv_usec = 0;
    if (select(s + 1, &r, NULL, NULL, &tv) <= 0) return -2;
    return read(s, b, cb);
}

static void settle(void) { usleep(300000); }

int main(void)
{
    int m, s, n, c0, c1, okc, ok1, ok2;
    unsigned char b[64];
    struct termios t;

    signal(SIGINT, onint);
    setpgid(0, 0);
    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    tcsetpgrp(s, getpgrp());
    tcgetattr(s, &t);
    t.c_lflag |= ISIG; t.c_lflag &= ~(ECHO | ICANON);
    t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
    t.c_cc[VINTR] = 0x03;
    tcsetattr(s, TCSANOW, &t);

    c0 = cInt; write(m, "\003", 1); settle();
    okc = cInt == c0 + 1;
    printf("control: VINTR=^C, typed ^C       -> %d SIGINT (%s)\n", cInt - c0, okc ? "ok" : "WRONG");

    t.c_cc[VINTR] = _POSIX_VDISABLE;
    tcsetattr(s, TCSAFLUSH, &t);
    c1 = cInt; write(m, "\377", 1); settle();
    n = rd(s, b, sizeof b);
    ok1 = cInt == c1 && n == 1 && b[0] == 0xff;
    printf("test:    VINTR disabled, typed 0xFF -> %d SIGINT, read %d byte(s)%s (%s)\n",
           cInt - c1, n, n == 1 && b[0] == 0xff ? " = 0xFF" : "", ok1 ? "ok" : "WRONG");

    t.c_lflag |= ICANON;
    t.c_cc[VINTR] = 0x03;
    t.c_cc[VERASE] = _POSIX_VDISABLE;
    tcsetattr(s, TCSAFLUSH, &t);
    write(m, "ab\377\r", 4);
    n = rd(s, b, sizeof b);
    ok2 = n == 4 && !memcmp(b, "ab\377\n", 4);
    printf("test:    VERASE disabled, \"ab\" 0xFF NL -> read %d byte(s) (%s)\n", n, ok2 ? "ok" : "WRONG");

    printf("RESULT: %s\n", okc && ok1 && ok2 ? "PASS"
           : !okc ? "FAIL (control: ^C did not signal)" : "FAIL (a disabled control character is live)");
    close(m); close(s);
    return !(okc && ok1 && ok2);
}
