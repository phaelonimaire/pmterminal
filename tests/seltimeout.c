/* seltimeout -- does select() on a pty honour its timeout?
 * (review round 1: Correctness 10)
 *
 * select() on an idle slave (nothing queued) with timeouts of 200, 500 and
 * 1000 ms. Elapsed time is measured with QSV_MS_COUNT (IBM: measure elapsed
 * time with it, not by counting sleeps). Each select() must return 0 after
 * no less than its timeout and no more than 100 ms past it. Before the fix
 * the pty counted nominal 40 ms slices, and each slice sleeps longer than
 * that (waits round up to the clock tick), so the timeout ran long.
 *
 * No child process; nothing blocks without a bound.
 */
#define INCL_DOSMISC
#include <os2.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/time.h>
#include <pty.h>

static ULONG ms_now(void)
{
    ULONG ul = 0;
    DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &ul, sizeof ul);
    return ul;
}

int main(void)
{
    static const int aMs[] = { 200, 500, 1000 };
    int m, s, i, rc, fails = 0;

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    for (i = 0; i < 3; i++) {
        fd_set r; struct timeval tv; ULONG t0, dt; int ok;
        FD_ZERO(&r); FD_SET(s, &r);
        tv.tv_sec = aMs[i] / 1000; tv.tv_usec = (aMs[i] % 1000) * 1000;
        t0 = ms_now();
        rc = select(s + 1, &r, NULL, NULL, &tv);
        dt = ms_now() - t0;
        ok = rc == 0 && (int)dt >= aMs[i] && (int)dt <= aMs[i] + 100;
        printf("timeout %4d ms: select=%d after %4lu ms  %s\n", aMs[i], rc, dt, ok ? "ok" : "WRONG");
        if (!ok) fails++;
    }
    printf("RESULT: %s\n", fails ? "FAIL (select timeout not honoured)" : "PASS");
    close(m); close(s);
    return fails != 0;
}
