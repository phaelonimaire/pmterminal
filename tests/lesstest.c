/* lesstest: does less read keys on a pty?  bash -i on a pty runs less (file stdin,
 * then pipe stdin); the harness sends 'G' (less must draw line 300 -- the
 * script never prints 300 itself; the file is written by seq at runtime) and
 * (and three Down arrows, ESC O B: xterm kcud1, keypad mode -- what pmterminal sends after less sends smkx, which must bring line 27 in),
 * then 'q' (less draws "(END)" only after G reaches the end); bash must then compute L$((3*9)) -> L27.  Pty echo cannot produce
 * 27 or a fresh "300" line.  Bounded select(), hard-kill on every exit path. */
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

static int gPid = -1, gM = -1;
static char acc[65536]; static int accn;

static void reap(void)
{
    int st;
    if (gPid <= 0) return;
    DosKillProcess(DKP_PROCESSTREE, (PID)gPid);   /* the child and all it started */
    { int i; for (i = 0; i < 20 && waitpid(gPid, &st, WNOHANG) == 0; i++) DosSleep(50); }
    gPid = -1;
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

int main(int argc, char **argv)
{
    int s, o0, o1, o2;
    struct winsize ws; memset(&ws, 0, sizeof ws); ws.ws_col = 80; ws.ws_row = 25;
    putenv("TERM=xterm"); putenv("PS1=nx$ "); putenv("LESS="); putenv("LESSHISTFILE=-");
    putenv("HOME=/@unixroot/root"); putenv("PATH=/@unixroot/usr/bin;C:/os2;C:/mptn/bin;C:/tcpip/bin");
    if (argc > 1) putenv("OS2_PTYSEL_DBG=1");
    if (openpty(&gM, &s, NULL, NULL, &ws) != 0) { puts("openpty fail"); return 2; }
    fcntl(gM, F_SETFD, FD_CLOEXEC);
    o0 = dup(0); o1 = dup(1); o2 = dup(2); dup2(s, 0); dup2(s, 1); dup2(s, 2);
    gPid = spawnl(P_NOWAIT, "/@unixroot/usr/bin/bash.exe", "bash", "--norc", "-i", (char*)0);
    dup2(o0, 0); dup2(o1, 1); dup2(o2, 2); close(o0); close(o1); close(o2); close(s);
    if (gPid < 0) { puts("spawn failed"); return 2; }
    if (await("nx$ ", 0, 8000) < 0) { puts("no prompt"); reap(); return 2; }

    {   /* LT97_LF=1: write the file with LF line ends (seq on a bash > is CRLF) */
        const char *mk = getenv("LT97_LF") ? "seq 1 300 | tr -d '\\015' > /tmp/lt97.txt; echo S$((2*3))\r"
                                           : "seq 1 300 > /tmp/lt97.txt; echo S$((2*3))\r";
        step("control: echo",           mk,                                           "S6");
    }
    step("less FILE: first page",       "less /tmp/lt97.txt; echo L$((3*9))\r",       "24");
    step("less FILE: 3x Down -> 27",    "\033OB\033OB\033OB",                         "27");
    step("less FILE: G -> line 300",    "G",                                          "(END)");
    step("less FILE: q -> shell",       "q",                                          "L27");
    step("seq|less: first page",        "seq 1 300 | less; echo P$((4*9))\r",         "24");
    step("seq|less: 3x Down -> 27",     "\033OB\033OB\033OB",                         "27");
    step("seq|less: G -> line 300",     "G",                                          "(END)");
    step("seq|less: q -> shell",        "q",                                          "P36");

    reap();
    printf("RESULT: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
