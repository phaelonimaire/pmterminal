/* canonline -- does a canonical read return at most one line?
 * (review round 1: Correctness 4)
 *
 * Canonical mode, ECHO off, lines typed ahead of the reader:
 *   1. "one\ntwo\n"       -> read(4096) = "one\n", then "two\n"
 *   2. "abc" ^D "def\n"   -> read(4096) = "abc", then "def\n"   (a line ended
 *                            by VEOF is a line of its own)
 *   3. ^D on an empty line -> read() = 0 (end of file), then "z\n" still reads
 * Before the fix, step 1 read "one\ntwo\n" and step 2 "abcdef\n" in one call.
 *
 * Bounded select() before every read; no child process.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <pty.h>

static int rd(int s, char *b, int cb)
{
    fd_set r; struct timeval tv;
    int n;
    FD_ZERO(&r); FD_SET(s, &r); tv.tv_sec = 1; tv.tv_usec = 0;
    if (select(s + 1, &r, NULL, NULL, &tv) <= 0) return -2;   /* nothing */
    n = read(s, b, cb - 1);
    b[n > 0 ? n : 0] = 0;
    return n;
}

static int fails;
static void expect(const char *what, int n, const char *b, const char *want)
{
    int ok = n == (int)strlen(want) && !strcmp(b, want);
    char shown[64]; int i, j = 0;
    for (i = 0; n > 0 && i < n && j < 60; i++) {
        if (b[i] == '\n') { shown[j++] = '\\'; shown[j++] = 'n'; }
        else shown[j++] = b[i];
    }
    shown[j] = 0;
    printf("%-34s read %3d \"%s\"  %s\n", what, n, shown, ok ? "ok" : "WRONG");
    if (!ok) fails++;
}

int main(void)
{
    int m, s, n;
    char b[4096];
    struct termios t;

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    tcgetattr(s, &t);
    t.c_lflag |= ICANON | ISIG; t.c_lflag &= ~ECHO;
    tcsetattr(s, TCSANOW, &t);

    write(m, "one\rtwo\r", 8);
    n = rd(s, b, sizeof b); expect("1. typed ahead \"one\\ntwo\\n\": first", n, b, "one\n");
    n = rd(s, b, sizeof b); expect("   second", n, b, "two\n");

    write(m, "abc\004def\r", 8);
    n = rd(s, b, sizeof b); expect("2. \"abc\" ^D \"def\\n\": first", n, b, "abc");
    n = rd(s, b, sizeof b); expect("   second", n, b, "def\n");

    write(m, "\004z\r", 3);
    n = rd(s, b, sizeof b); expect("3. ^D on an empty line", n, b, "");
    n = rd(s, b, sizeof b); expect("   then \"z\\n\"", n, b, "z\n");

    printf("RESULT: %s\n", fails ? "FAIL (a canonical read crossed a line end)" : "PASS");
    close(m); close(s);
    return fails != 0;
}
