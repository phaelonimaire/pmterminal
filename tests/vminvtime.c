/* vminvtime -- do non-canonical reads follow VMIN and VTIME?
 * (review round 1: Correctness 8; new-parts round 1: Evidence 2)
 *
 * Raw mode, ECHO off. A feeder child types bytes into the master on a
 * schedule (times from QSV_MS_COUNT); at 3000 ms it always types a rescue
 * byte "R", so a read that wrongly blocks ends instead of hanging the test.
 *   A  VMIN=0 VTIME=0, nothing typed       -> 0 at once (a poll)
 *   B  VMIN=0 VTIME=5, nothing typed       -> 0 after ~500 ms
 *   C  VMIN=0 VTIME=3, "x" at 600 ms       -> 0 after ~300 ms (a late byte
 *                                             does not extend the timer)
 *   D  VMIN=3 VTIME=0, "ab" at 100, "c" at 600 -> "abc", not before 600 ms
 *   E  VMIN=5 VTIME=3, "ab" at 100, then nothing
 *                                          -> "ab" ~300 ms after the last byte
 *   F  VMIN=5 VTIME=3, "a" "b" "c" "d" at 100/300/500/700, then nothing
 *                                          -> "abcd" ~300 ms after "d": the
 *                                             inter-byte timer restarts on
 *                                             each byte (a timer from the
 *                                             first byte would end at ~400)
 * Before the fix VMIN/VTIME were ignored: A and B blocked until the rescue
 * byte, C returned "x" at 600 ms, D returned "ab", E and F returned at once.
 *
 * The feeder is killed and reaped after every case; reads are bounded by
 * the rescue byte.
 */
#define INCL_DOSMISC
#define INCL_DOSPROCESS
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <pty.h>

static ULONG ms_now(void)
{
    ULONG ul = 0;
    DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &ul, sizeof ul);
    return ul;
}

static pid_t feeder = -1;
static void reap(void)
{
    if (feeder > 0) { kill(feeder, SIGKILL); waitpid(feeder, NULL, 0); feeder = -1; }
}

struct step { int ms; const char *text; };

static int fails;

static void run(int m, int s, const char *name, int vmin, int vtime,
                const struct step *sched, int cSteps,
                const char *want, int msLo, int msHi)
{
    struct termios t;
    char b[64];
    ULONG t0, dt;
    int n, ok;

    tcgetattr(s, &t);
    t.c_lflag &= ~(ICANON | ECHO | ISIG);
    t.c_cc[VMIN] = vmin; t.c_cc[VTIME] = vtime;
    tcsetattr(s, TCSANOW, &t);

    t0 = ms_now();
    feeder = fork();
    if (feeder == 0) {
        int i;
        close(s);
        for (i = 0; i <= cSteps; i++) {
            int at = i < cSteps ? sched[i].ms : 3000;
            const char *text = i < cSteps ? sched[i].text : "R";
            while ((int)(ms_now() - t0) < at) DosSleep(5);
            write(m, text, strlen(text));
        }
        _exit(0);
    }
    if (feeder < 0) { printf("fork failed\n"); fails++; return; }
    t0 = ms_now();
    n = read(s, b, sizeof b - 1);
    dt = ms_now() - t0;
    b[n > 0 ? n : 0] = 0;
    reap();
    for (;;) {                                  /* drain what is left */
        fd_set r; struct timeval tv; char junk[64];
        FD_ZERO(&r); FD_SET(s, &r); tv.tv_sec = 0; tv.tv_usec = 100000;
        if (select(s + 1, &r, NULL, NULL, &tv) <= 0) break;
        t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 0; tcsetattr(s, TCSANOW, &t);
        if (read(s, junk, sizeof junk) <= 0) break;
    }
    ok = n == (int)strlen(want) && !strcmp(b, want) && (int)dt >= msLo && (int)dt <= msHi;
    printf("%-30s read %d \"%s\" after %4lu ms (want \"%s\", %d..%d ms)  %s\n",
           name, n, b, dt, want, msLo, msHi, ok ? "ok" : "WRONG");
    if (!ok) fails++;
}

int main(void)
{
    static const struct step c[] = { { 600, "x" } };
    static const struct step d[] = { { 100, "ab" }, { 600, "c" } };
    static const struct step e[] = { { 100, "ab" } };
    static const struct step f[] = { { 100, "a" }, { 300, "b" }, { 500, "c" }, { 700, "d" } };
    int m, s;

    setvbuf(stdout, NULL, _IONBF, 0);       /* forked children must not repeat it */
    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    atexit(reap);
    run(m, s, "A VMIN=0 VTIME=0, nothing",     0, 0,  NULL, 0, "",    0,   100);
    run(m, s, "B VMIN=0 VTIME=5, nothing",     0, 5,  NULL, 0, "",    480, 700);
    run(m, s, "C VMIN=0 VTIME=3, x at 600",    0, 3,  c,    1, "",    280, 500);
    run(m, s, "D VMIN=3 VTIME=0, ab, c at 600", 3, 0, d,    2, "abc", 450, 1000);
    run(m, s, "E VMIN=5 VTIME=3, ab at 100",   5, 3,  e,    1, "ab",  330, 800);
    run(m, s, "F VMIN=5 VTIME=3, a..d 100..700", 5, 3, f,   4, "abcd", 930, 1300);
    printf("RESULT: %s\n", fails ? "FAIL (VMIN/VTIME not honoured)" : "PASS");
    close(m); close(s);
    return fails != 0;
}
