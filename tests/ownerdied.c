/* ownerdied -- after a process dies holding a pty's mutex, is the pty
 * locked again? (review round 1: Correctness 6; new-parts round 1:
 * Evidence 1, Correctness 1-3)
 *
 * IBM (Control Program Guide): when a process ends owning a mutex, waiting
 * and later requests get ERROR_SEM_OWNER_DIED; measured (know fact #152),
 * such a request does not take ownership and every later one returns at
 * once, so the old mutex excludes nothing. IBM also documents that an open
 * of such a mutex returns ERROR_SEM_OWNER_DIED with the handle opened
 * (cp3.txt:3781); on the kernel these tests ran on, the open returned 0 (the
 * setup lines print it) and only the request returned ERROR_SEM_OWNER_DIED.
 *
 * Case 1 (the process that recovers first):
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
 * Case a (a second live process migrates): as case 1, but child B is forked
 * BEFORE the death, so its fd is still on generation 0 and it reaches .m1
 * through DosCreateMutexSem's ERROR_DUPLICATE_NAME and an open. B's write
 * must wait while the parent holds .m1; the slave reads "AB".
 *
 * Case b (opens before anyone recovers): after the death and before any
 * lock, dup() of the slave, open() of the slave by name and fork() must
 * each succeed (one fresh pty per operation), and a write through the new
 * fd (the forked child's, for fork) must reach the slave.
 * Before: all three passed too: on this kernel the open of the owner-died
 * mutex returned 0, so the old DLL's "only 0 is success" check never saw
 * ERROR_SEM_OWNER_DIED. The case guards the documented 105 return.
 *
 * Case c (two threads on one fd): two threads of the parent are blocked
 * writing to the master when the owner dies. Afterwards generation 2 must
 * not exist (one death moves the fd one generation), the parent must be
 * able to take generation 1 by name, and the slave reads both bytes.
 * Before: the second thread could move the fd on to generation 2 while the
 * first still owned generation 1. This depends on the first thread
 * finishing its move before the second wakes, so on the old DLL it shows
 * only if the scheduler orders them that way.
 *
 * Case d (a second death): child D is forked before the first death (its
 * fd stays on generation 0); the parent recovers to .m1; child C then dies
 * owning .m1. The parent creates and holds .m2; D's write must wait for it
 * and complete once it is released; the slave reads "AD".
 * Before: also passed, because the open of .m1 returned 0. D's path was: its
 * request on .m returned ERROR_SEM_OWNER_DIED; it moved to .m1 (the open
 * returned 0, so the dead .m1 was installed), the request on .m1 returned
 * ERROR_SEM_OWNER_DIED, and it moved again to .m2, where it waited. On a
 * kernel whose open returns ERROR_SEM_OWNER_DIED, the old DLL stopped at
 * .m1 and wrote with no lock.
 *
 * Children are killed and reaped on every exit path; every wait is bounded.
 */
#define INCL_DOSSEMAPHORES
#define INCL_DOSPROCESS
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

#define NKIDS 4
static pid_t kids[NKIDS] = { -1, -1, -1, -1 };
static void reap(void)
{
    int i;
    for (i = 0; i < NKIDS; i++)
        if (kids[i] > 0) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); kids[i] = -1; }
}

static int wait_fd(int fd, int ms)
{
    fd_set r; struct timeval tv;
    FD_ZERO(&r); FD_SET(fd, &r); tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
    return select(fd + 1, &r, NULL, NULL, &tv) > 0;
}

/* openpty with a raw slave; *pid = the pty's id */
static int raw_pty(int *pm, int *ps, char *name, unsigned *pid)
{
    struct termios t;
    if (openpty(pm, ps, name, NULL, NULL) != 0) { printf("openpty failed\n"); return -1; }
    tcgetattr(*ps, &t);
    t.c_lflag &= ~(ICANON | ECHO | ISIG); t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
    tcsetattr(*ps, TCSANOW, &t);
    *pid = 0;
    sscanf(name, "/dev/pty/%x", pid);
    return 0;
}

static void mtx_name(char *psz, size_t cb, unsigned id, unsigned gen)
{
    if (gen)
        snprintf(psz, cb, "\\SEM32\\LIBCPTY\\%08x.m%x", id, gen);
    else
        snprintf(psz, cb, "\\SEM32\\LIBCPTY\\%08x.m", id);
}

/* A child opens mutex szMtx by name, takes it, tells the parent, holds it
 * for msHold and exits owning it. Returns when the child holds it; the
 * caller waits for the death with owner_dead(). Slot k of kids[]. */
static int owner_start(int k, const char *szMtx, int msHold, int *pm, int *ps)
{
    int sp[2];
    char c;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp)) { printf("socketpair failed\n"); return -1; }
    kids[k] = fork();
    if (kids[k] == 0) {
        HMTX h = NULLHANDLE;
        close(sp[0]);
        if (pm) close(*pm);
        if (ps) close(*ps);
        if (DosOpenMutexSem((PSZ)szMtx, &h) || DosRequestMutexSem(h, 5000))
            _exit(3);
        write(sp[1], "h", 1);
        if (msHold) DosSleep(msHold);
        _exit(0);                       /* ends while owning it */
    }
    close(sp[1]);
    if (kids[k] < 0 || !wait_fd(sp[0], 10000) || read(sp[0], &c, 1) != 1)
        { close(sp[0]); printf("owner child did not take %s\n", szMtx); return -1; }
    close(sp[0]);
    return 0;
}

/* Waits for owner child k to end; 1 if it ended normally and a request on
 * szMtx now returns ERROR_SEM_OWNER_DIED. */
static int owner_dead(int k, const char *szMtx)
{
    int st = -1;
    HMTX h = NULLHANDLE;
    ULONG rc, rcOpen;
    waitpid(kids[k], &st, 0); kids[k] = -1;
    rc = rcOpen = DosOpenMutexSem((PSZ)szMtx, &h);
    if (!rc || (rc == ERROR_SEM_OWNER_DIED && h)) rc = DosRequestMutexSem(h, 0);
    if (h) DosCloseMutexSem(h);
    printf("  setup: a child took %s and died owning it; open rc=%lu, request now rc=%lu (%s)\n",
           szMtx, rcOpen, rc, WIFEXITED(st) && WEXITSTATUS(st) == 0 && rc == ERROR_SEM_OWNER_DIED
           ? "owner died, as expected" : "UNEXPECTED");
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 && rc == ERROR_SEM_OWNER_DIED;
}

/* A child that writes text to fd m when told (go[1] <- 'g'), then reports
 * on done[0]. Slot k. */
static int writer_start(int k, int m, const char *text, int go[2], int done[2])
{
    /* socketpairs, not pipe(): select() does not report data on a kLIBC pipe */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, go) || socketpair(AF_UNIX, SOCK_STREAM, 0, done))
        { printf("socketpair failed\n"); return -1; }
    kids[k] = fork();
    if (kids[k] == 0) {
        char c;
        close(go[1]); close(done[0]);
        if (!wait_fd(go[0], 15000) || read(go[0], &c, 1) != 1) _exit(4);
        write(m, text, strlen(text));
        write(done[1], "d", 1);
        _exit(0);
    }
    close(go[0]); close(done[1]);
    if (kids[k] < 0) { printf("fork failed\n"); return -1; }
    return 0;
}

/* Hold hHeld, tell the writer to go: its write must wait, then complete
 * once released. */
static int writer_excluded(HMTX hHeld, int go[2], int done[2], const char *what)
{
    int okBlock, okDone;
    write(go[1], "g", 1);
    okBlock = !wait_fd(done[0], 800);            /* must still be waiting */
    printf("  %s's write while the mutex is held: %s\n", what, okBlock ? "waits" : "DID NOT WAIT");
    DosReleaseMutexSem(hHeld);
    okDone = wait_fd(done[0], 5000);
    printf("  %s's write after release:           %s\n", what, okDone ? "completes" : "STUCK");
    close(go[1]); close(done[0]);
    return okBlock && okDone;
}

static int slave_reads(int s, const char *want1, const char *want2)
{
    char buf[16];
    int k = 0, n, ok;
    while (k < (int)sizeof buf - 1 && wait_fd(s, 500) && (n = read(s, buf + k, sizeof buf - 1 - k)) > 0)
        k += n;
    buf[k] = 0;
    ok = !strcmp(buf, want1) || (want2 && !strcmp(buf, want2));
    printf("  slave read \"%s\" (%s)\n", buf, ok ? "ok" : "WRONG");
    return ok;
}

/* Case 1 (bEarly=0) and case a (bEarly=1). */
static int case_recover(int bEarly)
{
    int m, s, go[2], done[2], okNew, okEx, okData;
    char name[64], szOld[80], szNew[80];
    unsigned id;
    HMTX hNew = NULLHANDLE;
    ULONG rcNewOpen, rcNewReq = 999;

    printf("case %s: %s\n", bEarly ? "a" : "1", bEarly
           ? "a second live process, still on generation 0, migrates (DUPLICATE_NAME -> open)"
           : "the process that recovers first");
    if (raw_pty(&m, &s, name, &id)) return 0;
    mtx_name(szOld, sizeof szOld, id, 0);
    mtx_name(szNew, sizeof szNew, id, 1);

    if (bEarly && writer_start(1, m, "B", go, done)) { reap(); return 0; }
    if (owner_start(0, szOld, 0, &m, &s) || !owner_dead(0, szOld))
        { reap(); printf("  case FAIL (setup)\n"); close(m); close(s); return 0; }

    fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
    write(m, "A", 1);
    if (!bEarly && writer_start(1, m, "B", go, done)) { reap(); return 0; }

    rcNewOpen = DosOpenMutexSem((PSZ)szNew, &hNew);
    okNew = rcNewOpen == NO_ERROR;
    if (okNew) rcNewReq = DosRequestMutexSem(hNew, 2000);
    okNew = okNew && rcNewReq == NO_ERROR;
    printf("  replacement %s: open rc=%lu, request rc=%lu (%s)\n", szNew, rcNewOpen, rcNewReq,
           okNew ? "live" : "MISSING");
    okEx = writer_excluded(hNew, go, done, "child B");
    reap();
    okData = slave_reads(s, "AB", NULL);
    if (hNew) DosCloseMutexSem(hNew);
    close(m); close(s);
    printf("  case %s: %s\n", bEarly ? "a" : "1", okNew && okEx && okData ? "PASS"
           : !okNew ? "FAIL (no live mutex after the owner died: the pty runs unlocked)"
           : !okEx ? "FAIL (the new mutex does not exclude pty writers)"
           : "FAIL (pty stuck or data lost after recovery)");
    return okNew && okEx && okData;
}

/* Case b: op 0 = dup, 1 = open by name, 2 = fork, before any recovery. */
static int case_window(int op)
{
    static const char *ops[] = { "dup(slave)", "open(slave name)", "fork()" };
    int m, s, fd = -1, ok, okData, st = -1;
    char name[64], szOld[80];
    unsigned id;

    printf("case b: %s after the death, before anyone recovers\n", ops[op]);
    if (raw_pty(&m, &s, name, &id)) return 0;
    mtx_name(szOld, sizeof szOld, id, 0);
    if (owner_start(0, szOld, 0, &m, &s) || !owner_dead(0, szOld))
        { reap(); printf("  case FAIL (setup)\n"); close(m); close(s); return 0; }

    if (op == 0)
        fd = dup(s);
    else if (op == 1)
        fd = open(name, O_RDWR);
    else {
        kids[1] = fork();
        if (kids[1] == 0) {
            write(m, "F", 1);
            _exit(0);
        }
        fd = kids[1] > 0 ? s : -1;      /* fork: the child's write is read on s */
        if (kids[1] > 0) {
            int i;                       /* bounded wait for the child */
            for (i = 0; i < 100 && waitpid(kids[1], &st, WNOHANG) == 0; i++)
                DosSleep(50);
            if (i < 100) kids[1] = -1;
        }
        reap();
    }
    ok = fd >= 0 && (op != 2 || (WIFEXITED(st) && WEXITSTATUS(st) == 0));
    printf("  %s: %s\n", ops[op], ok ? "succeeded" : "FAILED");
    if (op != 2 && fd >= 0)
        write(m, "F", 1);               /* read back through the new fd */
    okData = ok && slave_reads(fd, "F", NULL);
    if (op != 2 && fd >= 0) close(fd);
    close(m); close(s);
    printf("  case b %s: %s\n", ops[op], ok && okData ? "PASS"
           : !ok ? "FAIL (the operation failed after the owner died)"
           : "FAIL (data lost)");
    return ok && okData;
}

/* Case c: two threads of this process blocked on one fd when the owner dies. */
struct thr { int fd; const char *text; volatile int done; };
static void thr_write(void *pv)
{
    struct thr *t = pv;
    write(t->fd, t->text, 1);
    t->done = 1;
}

static int case_threads(void)
{
    int m, s, i, okThreads, okNo2, okG1, okData;
    char name[64], szOld[80], szG1[80], szG2[80];
    unsigned id;
    struct thr t1, t2;
    HMTX h = NULLHANDLE;
    ULONG rc2, rc1;

    printf("case c: two threads writing to one fd when the owner dies\n");
    if (raw_pty(&m, &s, name, &id)) return 0;
    mtx_name(szOld, sizeof szOld, id, 0);
    mtx_name(szG1, sizeof szG1, id, 1);
    mtx_name(szG2, sizeof szG2, id, 2);
    if (owner_start(0, szOld, 1000, &m, &s))
        { reap(); printf("  case FAIL (setup)\n"); close(m); close(s); return 0; }
    t1.fd = t2.fd = m; t1.text = "1"; t2.text = "2"; t1.done = t2.done = 0;
    if (_beginthread(thr_write, NULL, 0x10000, &t1) == -1 || _beginthread(thr_write, NULL, 0x10000, &t2) == -1)
        { printf("  _beginthread failed\n"); reap(); close(m); close(s); return 0; }
    if (!owner_dead(0, szOld))          /* both threads are blocked when it ends */
        { reap(); printf("  case FAIL (setup)\n"); close(m); close(s); return 0; }
    for (i = 0; i < 100 && !(t1.done && t2.done); i++)
        DosSleep(50);
    okThreads = t1.done && t2.done;
    printf("  both writes returned: %s\n", okThreads ? "yes" : "NO (a thread is stuck)");

    rc2 = DosOpenMutexSem((PSZ)szG2, &h);
    if (!rc2) { DosCloseMutexSem(h); h = NULLHANDLE; }
    okNo2 = rc2 == ERROR_SEM_NOT_FOUND;
    printf("  %s after one death: open rc=%lu (%s)\n", szG2, rc2,
           okNo2 ? "absent, as it should be" : "EXISTS: the fd moved two generations");
    rc1 = DosOpenMutexSem((PSZ)szG1, &h);
    if (!rc1) rc1 = DosRequestMutexSem(h, 2000);
    okG1 = rc1 == NO_ERROR;
    printf("  %s: open+request rc=%lu (%s)\n", szG1, rc1,
           okG1 ? "free and live" : rc1 == ERROR_TIMEOUT ? "STILL OWNED" : "NOT LIVE");
    if (okG1) DosReleaseMutexSem(h);
    if (h) DosCloseMutexSem(h);
    okData = slave_reads(s, "12", "21");
    if (okThreads) { close(m); close(s); }  /* a stuck thread still uses m */
    printf("  case c: %s\n", okThreads && okNo2 && okG1 && okData ? "PASS"
           : !okNo2 || !okG1 ? "FAIL (a second thread replaced the mutex the first one held)"
           : "FAIL (stuck or data lost)");
    return okThreads && okNo2 && okG1 && okData;
}

/* Case d: generation 1 dies while a process is still on generation 0. */
static int case_second_death(void)
{
    int m, s, go[2], done[2], okEx, okData;
    char name[64], szOld[80], szG1[80], szG2[80];
    unsigned id;
    HMTX h2 = NULLHANDLE;
    ULONG rc;

    printf("case d: a second death (generation 1 dies; child D is still on generation 0)\n");
    if (raw_pty(&m, &s, name, &id)) return 0;
    mtx_name(szOld, sizeof szOld, id, 0);
    mtx_name(szG1, sizeof szG1, id, 1);
    mtx_name(szG2, sizeof szG2, id, 2);
    if (writer_start(1, m, "D", go, done)) { reap(); return 0; }
    if (owner_start(0, szOld, 0, &m, &s) || !owner_dead(0, szOld))
        { reap(); printf("  case FAIL (setup)\n"); close(m); close(s); return 0; }
    fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
    write(m, "A", 1);                   /* the parent recovers to .m1 */
    if (owner_start(2, szG1, 0, &m, &s) || !owner_dead(2, szG1))
        { reap(); printf("  case FAIL (setup: second death)\n"); close(m); close(s); return 0; }
    rc = DosCreateMutexSem((PSZ)szG2, &h2, 0, TRUE);
    printf("  parent creates and holds %s: rc=%lu\n", szG2, rc);
    if (rc) { reap(); printf("  case FAIL (setup)\n"); close(m); close(s); return 0; }
    okEx = writer_excluded(h2, go, done, "child D");
    reap();
    okData = slave_reads(s, "AD", NULL);
    DosCloseMutexSem(h2);
    close(m); close(s);
    printf("  case d: %s\n", okEx && okData ? "PASS"
           : !okEx ? "FAIL (D did not wait for generation 2: it wrote with no lock)"
           : "FAIL (pty stuck or data lost)");
    return okEx && okData;
}

int main(void)
{
    int ok1, okA, okB0, okB1, okB2, okC, okD, ok;

    setvbuf(stdout, NULL, _IONBF, 0);       /* forked children must not repeat it */
    atexit(reap);
    ok1  = case_recover(0);
    okA  = case_recover(1);
    okB0 = case_window(0);
    okB1 = case_window(1);
    okB2 = case_window(2);
    okC  = case_threads();
    okD  = case_second_death();
    ok = ok1 && okA && okB0 && okB1 && okB2 && okC && okD;
    printf("cases: 1 %s, a %s, b dup %s, b open %s, b fork %s, c %s, d %s\n",
           ok1 ? "pass" : "FAIL", okA ? "pass" : "FAIL", okB0 ? "pass" : "FAIL",
           okB1 ? "pass" : "FAIL", okB2 ? "pass" : "FAIL", okC ? "pass" : "FAIL",
           okD ? "pass" : "FAIL");
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL (see the failing cases above)");
    return !ok;
}
