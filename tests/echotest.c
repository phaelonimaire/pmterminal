/* Does the pty line discipline honour termios ECHO?
 *
 * Both halves matter, so both are tested: with ECHO ON the bytes MUST come
 * back (positive control -- without it, "nothing came back" could just mean
 * the harness is broken), and with ECHO OFF they must NOT. ssh's
 * readpassphrase() uses TCSAFLUSH, so that action is tested separately from
 * TCSANOW.
 *
 * Bounded select() everywhere and a hard exit: a leaked pty child spins at
 * 100% CPU and starves the VM.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>

#include <pty.h>          /* LIBC Next */

/* Drain the master for up to 400ms; return how many bytes arrived. */
static int drain(int m, char *buf, int cap)
{
    int got = 0;
    for (;;) {
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(m, &r);
        tv.tv_sec = 0; tv.tv_usec = 400000;
        if (select(m + 1, &r, NULL, NULL, &tv) <= 0) break;
        {   int n = read(m, buf + got, cap - 1 - got);
            if (n <= 0) break;
            got += n;
            if (got >= cap - 1) break;
        }
    }
    buf[got] = 0;
    return got;
}

static void show(const char *label, const char *b, int n)
{
    int i;
    printf("  %-22s %2d bytes: \"", label, n);
    for (i = 0; i < n; i++)
        if (b[i] == '\r') printf("\\r");
        else if (b[i] == '\n') printf("\\n");
        else if (b[i] < 32)   printf("\\x%02x", (unsigned char)b[i]);
        else                  putchar(b[i]);
    printf("\"\n");
}

int main(void)
{
    int m, s, n, fail = 0;
    struct termios t;
    char buf[512];

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) {
        printf("openpty failed\n"); return 2;
    }

    /* ---- positive control: ECHO ON, bytes must come back ---- */
    if (tcgetattr(s, &t) != 0) { printf("tcgetattr failed\n"); return 2; }
    t.c_lflag |= ECHO;
    if (tcsetattr(s, TCSANOW, &t) != 0) { printf("tcsetattr(ON) failed\n"); return 2; }
    write(m, "abc\r", 4);
    n = drain(m, buf, sizeof buf);
    show("ECHO ON  (control)", buf, n);
    if (n == 0) { printf("  -> HARNESS BROKEN: no echo even with ECHO on\n"); fail = 1; }

    {   char sink[256]; int k;                       /* keep the ring clear */
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(s, &r); tv.tv_sec = 0; tv.tv_usec = 200000;
        if (select(s + 1, &r, NULL, NULL, &tv) > 0) { k = read(s, sink, sizeof sink); (void)k; }
    }

    /* ---- the real test: ECHO OFF via TCSANOW ---- */
    t.c_lflag &= ~ECHO;
    if (tcsetattr(s, TCSANOW, &t) != 0) { printf("tcsetattr(OFF) failed\n"); return 2; }
    if (tcgetattr(s, &t) == 0)
        printf("  readback c_lflag & ECHO = %d (want 0)\n", (int)((t.c_lflag & ECHO) != 0));
    write(m, "secret1\r", 8);
    n = drain(m, buf, sizeof buf);
    show("ECHO OFF (TCSANOW)", buf, n);
    if (n != 0) { printf("  -> FAIL: password would be visible\n"); fail = 1; }

    {   char sink[256]; int k;
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(s, &r); tv.tv_sec = 0; tv.tv_usec = 200000;
        if (select(s + 1, &r, NULL, NULL, &tv) > 0) { k = read(s, sink, sizeof sink); (void)k; }
    }

    /* ---- what ssh actually uses: TCSAFLUSH ---- */
    tcgetattr(s, &t);
    t.c_lflag &= ~ECHO;
    if (tcsetattr(s, TCSAFLUSH, &t) != 0) printf("  tcsetattr(TCSAFLUSH) FAILED\n");
    write(m, "secret2\r", 8);
    n = drain(m, buf, sizeof buf);
    show("ECHO OFF (TCSAFLUSH)", buf, n);
    if (n != 0) { printf("  -> FAIL: password would be visible\n"); fail = 1; }

    close(m); close(s);
    printf("%s\n", fail ? "RESULT: FAIL" : "RESULT: PASS");
    return fail;
}
