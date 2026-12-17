/* tcsaflush -- does tcsetattr(TCSAFLUSH) discard input that has arrived but
 * not been read? (review round 1: Correctness 7)
 *
 * Control: type "KEEP\n" ahead, tcsetattr(TCSANOW): the slave reads "KEEP\n".
 * Test:    type "TYPEAHEAD\n" and a half line "PART" ahead,
 *          tcsetattr(TCSAFLUSH), type "AFTER\n": the slave must read only
 *          "AFTER\n". Before the fix it read the type-ahead (in getpass(),
 *          type-ahead became part of the password).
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
    if (select(s + 1, &r, NULL, NULL, &tv) <= 0) { b[0] = 0; return -2; }
    n = read(s, b, cb - 1);
    b[n > 0 ? n : 0] = 0;
    return n;
}

int main(void)
{
    int m, s, okc, okt;
    char b[256];
    struct termios t;

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    tcgetattr(s, &t);
    t.c_lflag |= ICANON; t.c_lflag &= ~ECHO;
    tcsetattr(s, TCSANOW, &t);

    write(m, "KEEP\r", 5);
    tcsetattr(s, TCSANOW, &t);
    rd(s, b, sizeof b);
    okc = !strcmp(b, "KEEP\n");
    printf("control  TCSANOW:   read \"%.*s\" -> %s\n", (int)strcspn(b, "\n"), b, okc ? "kept" : "LOST");

    write(m, "TYPEAHEAD\rPART", 14);
    tcsetattr(s, TCSAFLUSH, &t);
    write(m, "AFTER\r", 6);
    rd(s, b, sizeof b);
    okt = !strcmp(b, "AFTER\n");
    printf("test     TCSAFLUSH: read \"%.*s\" -> %s\n", (int)strcspn(b, "\n"), b,
           okt ? "type-ahead discarded" : "TYPE-AHEAD KEPT");
    printf("RESULT: %s\n", okc && okt ? "PASS" : okc ? "FAIL (TCSAFLUSH did not discard input)"
                                                     : "FAIL (control: TCSANOW lost input)");
    close(m); close(s);
    return !(okc && okt);
}
