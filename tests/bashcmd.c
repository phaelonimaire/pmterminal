/* bashcmd -- an INTERACTIVE bash on a pty must run a command and compute.
 *
 *   bashcmd            sends  echo R$((A*B))X  for two random A, B and
 *                      passes only if "R<product>X" comes back
 *   PT_CMD='...' bashcmd   runs that command instead and just prints the
 *                      output (no verdict)
 *
 * A pty echoes, so the command line itself always comes back; the product
 * appears only if bash read the line and evaluated it.
 *
 * Harness rules: no bare read() on the master (bounded select() only), and the
 * child is ended on every exit path (see reap). Exit status 0 = PASS, 1 = FAIL,
 * 2 = could not start, 3 = the child would not die. */
#define INCL_DOSPROCESS
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <pty.h>
#include <termios.h>
#include <process.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <signal.h>

static int gPid = -1;

/* End the child for good, on every exit path (normal end, failure, timeout,
 * atexit, and SIGINT/SIGTERM/SIGHUP/SIGPIPE/SIGBREAK to the harness).
 * DosKillProcess(DKP_PROCESSTREE) ends what bash started (less, cat, cmd.exe):
 * kLIBC delivers it as SIGTERM, which they obey. An INTERACTIVE bash ignores
 * SIGTERM and survived that alone, so bash itself also gets SIGKILL, which
 * kLIBC queues to a LIBC process as a signal it cannot catch or ignore. Then
 * wait (bounded) and say so if it is still there. */
static int gLeft;
static void reap(void)
{
    int st, i;
    if (gPid <= 0) return;
    DosKillProcess(DKP_PROCESSTREE, (PID)gPid);
    kill(gPid, SIGKILL);
    for (i = 0; i < 40 && waitpid(gPid, &st, WNOHANG) == 0; i++) DosSleep(50);
    if (i == 40) {
        fprintf(stderr, "WARNING: child pid %d still running after SIGKILL\n", gPid);
        gLeft = 1;
    }
    gPid = -1;
}
static void onsig(int sig) { reap(); _exit(128 + sig); }
static void guard(void)
{
    atexit(reap);
    signal(SIGINT, onsig); signal(SIGTERM, onsig); signal(SIGHUP, onsig);
    signal(SIGPIPE, onsig); signal(SIGBREAK, onsig);
}

int main(void)
{
    int m, s, o0, o1, o2, i, n, got = 0, pass;
    char name[64], buf[4096], cmd[256], want[64];
    const char *c = getenv("PT_CMD");
    struct winsize ws;
    unsigned a, b;

    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    a = 1000 + rand() % 9000; b = 1000 + rand() % 9000;
    if (c) snprintf(cmd, sizeof cmd, "%s\n", c);
    else   snprintf(cmd, sizeof cmd, "echo R$((%u*%u))X\n", a, b);
    snprintf(want, sizeof want, "R%luX", (unsigned long)a * b);

    memset(&ws, 0, sizeof ws); ws.ws_col = 80; ws.ws_row = 25;
    putenv("TERM=xterm"); putenv("PS1=bc$ ");
    /* bash needs the patched readline (see patches/), which the pmterminal
     * installer puts in C:/ptylib; without it, burst input loses characters. */
    if (!getenv("BEGINLIBPATH")) putenv("BEGINLIBPATH=C:/ptylib");
    if (openpty(&m, &s, name, NULL, &ws) != 0) { puts("openpty failed"); return 2; }
    fcntl(m, F_SETFD, FD_CLOEXEC);
    o0 = dup(0); o1 = dup(1); o2 = dup(2);
    /* the saved handles must not reach the child: a child holding the
     * harness's stdout keeps a reader of it (`| grep`) waiting */
    fcntl(o0, F_SETFD, FD_CLOEXEC); fcntl(o1, F_SETFD, FD_CLOEXEC); fcntl(o2, F_SETFD, FD_CLOEXEC);
    dup2(s, 0); dup2(s, 1); dup2(s, 2);
    gPid = spawnlp(P_NOWAIT, "bash", "bash", "-i", (char *)0);
    dup2(o0, 0); dup2(o1, 1); dup2(o2, 2); close(o0); close(o1); close(o2); close(s);
    if (gPid < 0) { puts("spawn bash failed"); return 2; }
    guard();

    DosSleep(1500);                         /* let bash print its prompt */
    write(m, cmd, strlen(cmd));
    for (i = 0; i < 16; i++) {              /* bounded: 16 x 500 ms */
        fd_set rf; struct timeval tv;
        FD_ZERO(&rf); FD_SET(m, &rf); tv.tv_sec = 0; tv.tv_usec = 500000;
        if (select(m + 1, &rf, NULL, NULL, &tv) > 0 && FD_ISSET(m, &rf)) {
            n = read(m, buf + got, sizeof buf - 1 - got);
            if (n <= 0) break;
            got += n; buf[got] = 0;
            if (!c && strstr(buf, want)) break;
            if (got >= (int)sizeof buf - 1) break;
        }
    }
    buf[got] = 0;
    reap();
    if (c) { printf("%s\n", buf); return gLeft ? 3 : 0; }
    pass = strstr(buf, want) != NULL;
    printf("%s: expected %s from bash -i on %s\n", pass ? "PASS" : "FAIL", want, name);
    if (!pass) printf("output was:\n%s\n", buf);
    return gLeft ? 3 : pass ? 0 : 1;
}
