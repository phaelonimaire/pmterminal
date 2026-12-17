/* ptyleak -- are a pty's named OS/2 objects gone once every end is closed,
 * and does openpty() survive a name that is still taken?
 * (review round 1: Evidence 1, Correctness 12)
 *
 * A pty is four named objects: \SHAREMEM\LIBCPTY\<id> and the semaphores
 * \SEM32\LIBCPTY\<id>.m, .i, .o. Opening one by name succeeds only while
 * some process still holds it.
 *   control: while a pty is open all four can be opened
 *   leak:    after close, none can -- for openpty(); posix_openpt() +
 *            unlockpt() + open(ptsname()); and a forked child that held the
 *            slave and exited
 *   names:   pty H stays open while 4500 more are opened and closed, so
 *            the id counter (4096 values per process) comes back to H's id;
 *            every openpty() must still succeed (before the fix the one
 *            that hit H's name failed)
 *
 * No blocking reads; forked children exit by themselves and are reaped
 * (killed first if still there).
 */
#define INCL_DOSSEMAPHORES
#define INCL_DOSMEMMGR
#define INCL_DOSERRORS
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <pty.h>

/* how many of the pty's four named objects can still be opened */
static int alive(unsigned id)
{
    char sz[80];
    int c = 0;
    PVOID pv; HMTX hm = NULLHANDLE; HEV he = NULLHANDLE;
    snprintf(sz, sizeof sz, "\\SHAREMEM\\LIBCPTY\\%08x", id);
    if (DosGetNamedSharedMem(&pv, (PSZ)sz, PAG_READ) == NO_ERROR) { c++; DosFreeMem(pv); }
    snprintf(sz, sizeof sz, "\\SEM32\\LIBCPTY\\%08x.m", id);
    if (DosOpenMutexSem((PSZ)sz, &hm) == NO_ERROR) { c++; DosCloseMutexSem(hm); }
    snprintf(sz, sizeof sz, "\\SEM32\\LIBCPTY\\%08x.i", id);
    if (DosOpenEventSem((PSZ)sz, &he) == NO_ERROR) { c++; DosCloseEventSem(he); }
    snprintf(sz, sizeof sz, "\\SEM32\\LIBCPTY\\%08x.o", id);
    he = NULLHANDLE;
    if (DosOpenEventSem((PSZ)sz, &he) == NO_ERROR) { c++; DosCloseEventSem(he); }
    return c;
}

static unsigned idof(const char *name)
{
    unsigned id = 0;
    sscanf(name, "/dev/pty/%x", &id);
    return id;
}

int main(void)
{
    int hm, hs, m, s, i, okCtl, leaks = 0, fails = 0, cycles = 0, hits = 0;
    char name[64];
    unsigned idH;

    setvbuf(stdout, NULL, _IONBF, 0);       /* forked children must not repeat it */

    /* control + held pty H */
    if (openpty(&hm, &hs, name, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    idH = idof(name);
    okCtl = alive(idH) == 4;
    printf("control: pty %08x open -> %d of 4 objects found (%s)\n", idH, alive(idH), okCtl ? "ok" : "WRONG");

    /* openpty / close, 4500 times, while H stays open */
    for (i = 0; i < 4500; i++) {
        unsigned id;
        if (openpty(&m, &s, name, NULL, NULL) != 0) { fails++; continue; }
        id = idof(name);
        if (id == idH) hits++;
        close(s); close(m);
        if (alive(id)) leaks++;
        cycles++;
    }
    printf("openpty+close x4500 with H held: %d opened, %d failed, %d reused H's id, %d left objects behind\n",
           cycles, fails, hits, leaks);

    /* posix_openpt path */
    {
        int lk = 0;
        for (i = 0; i < 100; i++) {
            unsigned id;
            m = posix_openpt(O_RDWR | O_NOCTTY);
            if (m < 0 || grantpt(m) || unlockpt(m)) { fails++; if (m >= 0) close(m); continue; }
            id = idof(ptsname(m));
            s = open(ptsname(m), O_RDWR);
            if (s >= 0) close(s); else fails++;
            close(m);
            if (alive(id)) lk++;
        }
        printf("posix_openpt+open(ptsname)+close x100: %d left objects behind\n", lk);
        leaks += lk;
    }

    /* a forked child holds the slave, then exits */
    {
        int lk = 0;
        for (i = 0; i < 20; i++) {
            unsigned id; pid_t pid; int st;
            if (openpty(&m, &s, name, NULL, NULL) != 0) { fails++; continue; }
            id = idof(name);
            pid = fork();
            if (pid == 0) { close(m); usleep(50000); _exit(0); }
            close(s);
            if (pid > 0) {
                int t;
                for (t = 0; t < 100 && waitpid(pid, &st, WNOHANG) == 0; t++) usleep(50000);
                if (t == 100) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
            } else fails++;
            close(m);
            if (alive(id)) lk++;
        }
        printf("openpty+fork(child holds slave, exits)+close x20: %d left objects behind\n", lk);
        leaks += lk;
    }

    close(hs); close(hm);
    printf("held pty H closed: %d of 4 objects left\n", alive(idH));
    if (alive(idH)) leaks++;

    printf("RESULT: %s\n", okCtl && !leaks && !fails ? "PASS"
           : !okCtl ? "FAIL (control: open pty not visible by name)"
           : fails ? "FAIL (openpty failed, e.g. on a name still taken)" : "FAIL (named objects leaked)");
    return !(okCtl && !leaks && !fails);
}
