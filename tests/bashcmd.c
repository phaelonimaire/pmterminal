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
 * child tree is killed on every exit path. Exit status 0 = PASS. */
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

static int gPid = -1;

static void reap(void)
{
    int st, i;
    if (gPid <= 0) return;
    DosKillProcess(DKP_PROCESSTREE, (PID)gPid);   /* bash and all it started */
    for (i = 0; i < 20 && waitpid(gPid, &st, WNOHANG) == 0; i++) DosSleep(50);
    gPid = -1;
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
    dup2(s, 0); dup2(s, 1); dup2(s, 2);
    gPid = spawnlp(P_NOWAIT, "bash", "bash", "-i", (char *)0);
    dup2(o0, 0); dup2(o1, 1); dup2(o2, 2); close(o0); close(o1); close(o2); close(s);
    if (gPid < 0) { puts("spawn bash failed"); return 2; }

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
    if (c) { printf("%s\n", buf); return 0; }
    pass = strstr(buf, want) != NULL;
    printf("%s: expected %s from bash -i on %s\n", pass ? "PASS" : "FAIL", want, name);
    if (!pass) printf("output was:\n%s\n", buf);
    return pass ? 0 : 1;
}
