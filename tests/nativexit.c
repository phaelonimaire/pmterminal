/* After a NATIVE (non-kLIBC) child exits, does the shell carry on by itself?
 *
 * bash -i on a pty runs "<native cmd>; echo M$((6*7))" and the harness sends
 * NOTHING else: M42 must appear within the deadline. Before the fix, the exec
 * stub's stdin proxy stayed blocked reading the pty, so bash never learned the
 * child had exited and M42 came only after the next keystroke.
 * Then "echo K$((5*5))" must print K25 -- if the first keystroke after the
 * native child is swallowed, bash sees "cho K25" and K25 never appears.
 * Control: a kLIBC child (sleep) in the same position.
 *
 * Output only bash could compute (pty echo shows the expression, not 42/25/6).
 * Bounded select() everywhere; the child is hard-killed on every exit path. */
#define INCL_DOSPROCESS
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pty.h>
#include <termios.h>
#include <process.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <signal.h>

static int gPid = -1, gM = -1;
static char acc[65536]; static int accn;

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

/* Read until `want` appears in output received after `from`, or ms elapse.
 * Returns elapsed ms, or -1 on timeout. */
static int await(const char *want, int from, int ms)
{
    int t = 0;
    while (t < ms) {
        fd_set rf; struct timeval tv; int n;
        FD_ZERO(&rf); FD_SET(gM, &rf); tv.tv_sec = 0; tv.tv_usec = 100000;
        if (select(gM + 1, &rf, NULL, NULL, &tv) > 0 && FD_ISSET(gM, &rf)) {
            n = read(gM, acc + accn, sizeof acc - 1 - accn);
            if (n > 0) { accn += n; acc[accn] = 0; }
        }
        t += 100;
        if (strstr(acc + from, want)) return t;
    }
    return -1;
}

static int fails;
static void step(const char *label, const char *cmdline, const char *want)
{
    int from = accn, t;
    write(gM, cmdline, strlen(cmdline));
    t = await(want, from, 8000);
    printf("  %-28s %s  (%s%s)\n", label, t >= 0 ? "PASS" : "FAIL",
           t >= 0 ? "" : "no ", want);
    if (t >= 0) printf("      after %d ms\n", t);
    else {
        int i; printf("      got: \"");
        for (i = from; i < accn; i++)
            putchar(acc[i] == '\r' ? '|' : acc[i] == '\n' ? '/' : acc[i] < 32 ? '.' : acc[i]);
        printf("\"\n");
        fails++;
    }
}

int main(void)
{
    int s, o0, o1, o2;
    struct winsize ws; memset(&ws, 0, sizeof ws); ws.ws_col = 80; ws.ws_row = 25;
    putenv("TERM=ansi"); putenv("PS1=nx$ ");
    putenv("HOME=/@unixroot/root"); putenv("PATH=/@unixroot/usr/bin;C:/os2;C:/mptn/bin;C:/tcpip/bin");
    if (openpty(&gM, &s, NULL, NULL, &ws) != 0) { puts("openpty fail"); return 2; }
    fcntl(gM, F_SETFD, FD_CLOEXEC);
    o0 = dup(0); o1 = dup(1); o2 = dup(2);
    /* the saved handles must not reach the child: a child holding the
     * harness's stdout keeps a reader of it (`| grep`) waiting */
    fcntl(o0, F_SETFD, FD_CLOEXEC); fcntl(o1, F_SETFD, FD_CLOEXEC); fcntl(o2, F_SETFD, FD_CLOEXEC);
    dup2(s, 0); dup2(s, 1); dup2(s, 2);
    gPid = spawnl(P_NOWAIT, "/@unixroot/usr/bin/bash.exe", "bash", "--norc", "-i", (char*)0);
    dup2(o0, 0); dup2(o1, 1); dup2(o2, 2); close(o0); close(o1); close(o2); close(s);
    if (gPid < 0) { puts("spawn failed"); return 2; }
    guard();
    if (await("nx$ ", 0, 8000) < 0) { puts("no prompt"); reap(); return 2; }

    step("control: kLIBC child",       "sleep 1; echo S$((2*3))\r",          "S6");
    step("CMD.EXE /C EXIT",            "cmd.exe /c exit; echo M$((6*7))\r",  "M42");
    step("next keystroke not lost",    "echo K$((5*5))\r",                   "K25");
    step("CMD.EXE /C VER (output)",    "cmd.exe /c ver; echo V$((7*8))\r",   "V56");
    step("next keystroke not lost",    "echo J$((4*4))\r",                   "J16");

    reap();
    printf("RESULT: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return gLeft ? 3 : fails != 0;
}
