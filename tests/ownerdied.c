/* ownerdied -- after a process dies holding a pty's mutex, is the pty
 * locked again? (review round 1: Correctness 6)
 *
 * IBM (Control Program Guide): when a process ends owning a mutex, waiting
 * and later requests get ERROR_SEM_OWNER_DIED; measured (know fact #152),
 * such a request does not take ownership and every later one returns at
 * once, so the old mutex excludes nothing.
 *
 *  1. child A opens the pty's mutex by name, takes it, and exits owning it;
 *     setup check: a request on that mutex now returns ERROR_SEM_OWNER_DIED.
 *  2. the parent writes "A" to the master (the pty must recover here).
 *  3. the replacement mutex (generation 1, "<id>.m1") must exist; the
 *     parent takes it, then tells child B (forked earlier) to write "B" to
 *     the master: that write must WAIT while the parent holds the mutex,
 *     and complete once it is released.
 *  4. the slave reads "AB".
 * Before the fix there was no replacement: the pty ran with no locking.
 *
 * Children are killed and reaped on every exit path; every wait is bounded.
 */
#define INCL_DOSSEMAPHORES
#define INCL_DOSERRORS
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <termios.h>
#include <pty.h>

static pid_t kids[2] = { -1, -1 };
static void reap(void)
{
    int i;
    for (i = 0; i < 2; i++)
        if (kids[i] > 0) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); kids[i] = -1; }
}

static int wait_fd(int fd, int ms)
{
    fd_set r; struct timeval tv;
    FD_ZERO(&r); FD_SET(fd, &r); tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
    return select(fd + 1, &r, NULL, NULL, &tv) > 0;
}

int main(void)
{
    int m, s, go[2], done[2], st = -1, okSetup, okNew, okBlock, okDone, okData, k = 0, n;
    char name[64], szOld[80], szNew[80], buf[16];
    unsigned id = 0;
    HMTX hOld = NULLHANDLE, hNew = NULLHANDLE;
    ULONG rcOld, rcNewOpen, rcNewReq = 999;

    setvbuf(stdout, NULL, _IONBF, 0);       /* forked children must not repeat it */
    if (openpty(&m, &s, name, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    {   /* raw slave: "A" and "B" are readable without a newline */
        struct termios t;
        tcgetattr(s, &t);
        t.c_lflag &= ~(ICANON | ECHO | ISIG); t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
        tcsetattr(s, TCSANOW, &t);
    }
    sscanf(name, "/dev/pty/%x", &id);
    snprintf(szOld, sizeof szOld, "\\SEM32\\LIBCPTY\\%08x.m", id);
    snprintf(szNew, sizeof szNew, "\\SEM32\\LIBCPTY\\%08x.m1", id);
    atexit(reap);

    /* 1. child A dies owning the mutex */
    kids[0] = fork();
    if (kids[0] == 0) {
        HMTX h = NULLHANDLE;
        close(m); close(s);
        if (DosOpenMutexSem((PSZ)szOld, &h) || DosRequestMutexSem(h, 5000))
            _exit(3);
        _exit(0);                       /* ends while owning it */
    }
    waitpid(kids[0], &st, 0); kids[0] = -1;
    rcOld = DosOpenMutexSem((PSZ)szOld, &hOld);
    if (!rcOld) rcOld = DosRequestMutexSem(hOld, 0);
    okSetup = WIFEXITED(st) && WEXITSTATUS(st) == 0 && rcOld == ERROR_SEM_OWNER_DIED;
    printf("setup: child A took %s and died owning it; request now rc=%lu (%s)\n",
           szOld, rcOld, okSetup ? "owner died, as expected" : "UNEXPECTED");
    if (!okSetup) { printf("RESULT: FAIL (setup)\n"); return 1; }

    /* 2. the pty is used after the death */
    fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
    write(m, "A", 1);

    /* child B: re-attaches now (fork), writes "B" when told */
    /* socketpairs, not pipe(): select() does not report data on a kLIBC pipe */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, go) || socketpair(AF_UNIX, SOCK_STREAM, 0, done))
        { printf("socketpair failed\n"); return 2; }
    kids[1] = fork();
    if (kids[1] == 0) {
        char c;
        close(go[1]); close(done[0]);
        if (!wait_fd(go[0], 10000) || read(go[0], &c, 1) != 1) _exit(4);
        write(m, "B", 1);
        write(done[1], "d", 1);
        _exit(0);
    }
    close(go[0]); close(done[1]);

    /* 3. the replacement mutex: exists, and excludes */
    rcNewOpen = DosOpenMutexSem((PSZ)szNew, &hNew);
    okNew = rcNewOpen == NO_ERROR;
    if (okNew) rcNewReq = DosRequestMutexSem(hNew, 2000);
    okNew = okNew && rcNewReq == NO_ERROR;
    printf("replacement %s: open rc=%lu, request rc=%lu (%s)\n", szNew, rcNewOpen, rcNewReq,
           okNew ? "live" : "MISSING");
    write(go[1], "g", 1);
    okBlock = !wait_fd(done[0], 800);            /* must still be waiting */
    printf("child B's write while the mutex is held: %s\n", okBlock ? "waits" : "DID NOT WAIT");
    if (okNew) DosReleaseMutexSem(hNew);
    okDone = wait_fd(done[0], 5000);
    printf("child B's write after release:           %s\n", okDone ? "completes" : "STUCK");
    reap();

    /* 4. data intact */
    while (k < (int)sizeof buf - 1 && wait_fd(s, 500) && (n = read(s, buf + k, sizeof buf - 1 - k)) > 0)
        k += n;
    buf[k] = 0;
    okData = !strcmp(buf, "AB");
    printf("slave read \"%s\" (%s)\n", buf, okData ? "ok" : "WRONG");

    printf("RESULT: %s\n", okNew && okBlock && okDone && okData ? "PASS"
           : !okNew ? "FAIL (no live mutex after the owner died: the pty runs unlocked)"
           : !okBlock ? "FAIL (the new mutex does not exclude pty writers)"
           : "FAIL (pty stuck or data lost after recovery)");
    close(m); close(s);
    return !(okNew && okBlock && okDone && okData);
}
