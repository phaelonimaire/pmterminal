/* pipetest -- interactive bash on a pty runs N pipelines
 * `seq 1 300 | tr -d x | wc -l` and the harness counts how many printed
 * exactly 300 (the count only wc can produce; nothing is echoed back as
 * "R<i>=300" because the command line prints R$i=, computed by bash).
 *
 *   pipetest [N]      (default 30)   prints: GOOD=g BAD=b ERRLINES=e
 *   pipetest -r [N]   redirect mode: each iteration does a BUILTIN redirect
 *                    (`echo x > file`) and then runs an EXTERNAL printf that
 *                    must print R<i>=42 to the pty (fd 1 inherited).
 *
 * Bounded: the read loop ends at the sentinel D<N*7> (computed by bash) or
 * after 240 s; bash is killed on every exit path. */
#define INCL_DOSPROCESS
#define INCL_DOSMISC
#include <os2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <process.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <pty.h>

static pid_t gPid = -1;
static void reap(void)
{
    int st;
    if (gPid <= 0) return;
    kill(gPid, SIGKILL);
    DosKillProcess(DKP_PROCESSTREE, (PID)gPid);
    waitpid(gPid, &st, WNOHANG);
    gPid = -1;
}

static char out[1 << 20];

int main(int argc, char **argv)
{
    int m, s, o0, o1, o2, n, len = 0, good = 0, bad = 0, errl = 0, done = 0;
    int redir = argc > 1 && !strcmp(argv[1], "-r");
    int N = argc > 1 + redir ? atoi(argv[1 + redir]) : 30;
    int want = redir ? 42 : 300;
    char name[64], cmd[512], sent[32], *p;
    ULONG t0, t;
    struct winsize ws;
    memset(&ws, 0, sizeof ws); ws.ws_col = 200; ws.ws_row = 50;
    putenv("TERM=dumb"); putenv("PS1=bc$ ");
    putenv("HOME=/@unixroot/root"); putenv("PATH=/@unixroot/usr/bin;C:/os2");
    if (openpty(&m, &s, name, NULL, &ws) != 0) { puts("openpty fail"); return 1; }
    fcntl(m, F_SETFD, FD_CLOEXEC);
    o0 = dup(0); o1 = dup(1); o2 = dup(2);
    dup2(s, 0); dup2(s, 1); dup2(s, 2);
    gPid = spawnl(P_NOWAIT, "/@unixroot/usr/bin/bash.exe", "bash", "--norc", "-i", (char *)0);
    dup2(o0, 0); dup2(o1, 1); dup2(o2, 2); close(o0); close(o1); close(o2); close(s);
    if (gPid < 0) { puts("spawn failed"); return 1; }
    DosSleep(1500);
    if (redir)
        snprintf(cmd, sizeof cmd,
                 "for i in $(seq 1 %d); do echo x > /tmp/f102; /@unixroot/usr/bin/printf 'R%%s=%%s\\n' $i $((6*7)); done; echo D$((%d*7))\n",
                 N, N);
    else
        snprintf(cmd, sizeof cmd,
                 "for i in $(seq 1 %d); do echo R$i=$(seq 1 300 | tr -d x | wc -l); done; echo D$((%d*7))\n",
                 N, N);
    write(m, cmd, strlen(cmd));
    snprintf(sent, sizeof sent, "D%d", N * 7);
    DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &t0, sizeof t0);
    for (;;) {
        fd_set rf; struct timeval tv;
        DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &t, sizeof t);
        if (t - t0 > 240000) break;
        FD_ZERO(&rf); FD_SET(m, &rf); tv.tv_sec = 0; tv.tv_usec = 500000;
        if (select(m + 1, &rf, NULL, NULL, &tv) > 0 && FD_ISSET(m, &rf)) {
            n = read(m, out + len, sizeof out - 1 - len);
            if (n <= 0) break;
            len += n; out[len] = 0;
            /* the sentinel at line start, not the echoed command (which has $(( ) */
            if ((p = strstr(out, sent)) && p > out && (p[-1] == '\n' || p[-1] == '\r')) { done = 1; break; }
        }
    }
    reap();
    for (p = out; (p = strstr(p, "\nR")) != NULL; p++) {
        char *eq = strchr(p, '=');
        if (!eq || eq - p > 8) continue;
        if (atoi(eq + 1) == want && strspn(eq + 1, "0123456789") == (want == 42 ? 2u : 3u)) good++; else bad++;
    }
    for (p = out; (p = strstr(p, "error")) != NULL; p++) errl++;
    for (p = out; (p = strstr(p, "Bad file")) != NULL; p++) errl++;
    printf("GOOD=%d/%d BAD=%d ERRLINES=%d DONE=%d\n", good, N, bad, errl, done);
    if (!good) printf("raw(%d): %.800s\n", len, out);
    if (bad || errl) {                     /* show the error lines */
        for (p = strtok(out, "\r\n"); p; p = strtok(NULL, "\r\n"))
            if (strstr(p, "error") || strstr(p, "Bad file") || (p[0] == 'R' && atoi(strchr(p, '=') ? strchr(p, '=') + 1 : "0") != want && strchr(p, '=') && strlen(p) < 16))
                printf("  | %s\n", p);
    }
    printf("RESULT: %s\n", good == N && !bad && !errl ? "PASS" : "FAIL");
    return good == N && !bad && !errl ? 0 : 1;
}
