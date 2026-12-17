/* onlcr -- do the c_oflag bits a program compiles agree with the ones the
 * pty acts on? (review round 1: Correctness 1)
 *
 * <termio.h> defines OLCUC 0x0002 and ONLCR 0x0004. A program that includes
 * it (as this one does, first) must get NL -> CR NL from OPOST|ONLCR, and
 * must NOT get it from OPOST|OLCUC. Before the fix the pty took 0x0002 to
 * mean ONLCR, so both checks failed.
 *
 * The slave writes "a\nb"; the master's bytes are compared. Bounded
 * select() on every read; no child process.
 */
#include <termio.h>
#include <termios.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/time.h>
#include <pty.h>

static int out_of(int m, int s, tcflag_t oflag, char *buf, int cb)
{
    struct termios t;
    int k = 0, n;
    tcgetattr(s, &t);
    t.c_oflag = oflag;
    tcsetattr(s, TCSANOW, &t);
    write(s, "a\nb", 3);
    for (;;) {
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(m, &r); tv.tv_sec = 0; tv.tv_usec = 300000;
        if (select(m + 1, &r, NULL, NULL, &tv) <= 0) break;
        n = read(m, buf + k, cb - 1 - k);
        if (n <= 0) break;
        k += n;
    }
    buf[k] = 0;
    return k;
}

static void show(const char *what, const char *b)
{
    printf("%-14s:", what);
    for (; *b; b++) printf(*b == '\r' ? " CR" : *b == '\n' ? " NL" : " %c", *b);
    printf("\n");
}

int main(void)
{
    int m, s, ok1, ok2;
    char b1[64], b2[64];

    printf("this program's ONLCR=%#x OLCUC=%#x\n", (unsigned)ONLCR, (unsigned)OLCUC);
    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    out_of(m, s, OPOST | ONLCR, b1, sizeof b1);
    out_of(m, s, OPOST | OLCUC, b2, sizeof b2);
    show("OPOST|ONLCR", b1);
    show("OPOST|OLCUC", b2);
    ok1 = !strcmp(b1, "a\r\nb");
    ok2 = !strcmp(b2, "a\nb") || !strcmp(b2, "A\nB");   /* OLCUC itself is not implemented */
    printf("ONLCR maps NL to CR NL: %s\n", ok1 ? "yes" : "NO");
    printf("OLCUC leaves NL alone:  %s\n", ok2 ? "yes" : "NO");
    printf("RESULT: %s\n", ok1 && ok2 ? "PASS" : "FAIL (c_oflag values disagree with <termio.h>)");
    close(m); close(s);
    return !(ok1 && ok2);
}
