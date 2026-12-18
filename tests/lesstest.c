/* lesstest: does less read keys on a pty?  bash -i on a pty runs less (file stdin,
 * then pipe stdin). The harness sends keys the way pmterminal does:
 *  - one key per write, each answered before the next is sent (pmterminal writes
 *    each keystroke as it is pressed; a burst of three arrow sequences in one
 *    write is something it never sends, and stock less happens to scroll on it);
 *  - an arrow encoded as libvterm encodes it: ESC O B while the program has set
 *    DECCKM (ESC [ ? 1 h, which less's smkx sends), ESC [ B otherwise.
 * Down x3 must bring lines 25, 26 and 27 in, one per key; 'G' must reach "(END)"
 * (line 300; the file is written by seq at runtime); 'q' must return to bash,
 * which must then compute L$((3*9)) -> L27. Pty echo cannot produce a fresh
 * line 25..27, "(END)" or 27. Stock less 668 (whose kLIBC build expects arrows
 * as 0xE0+scan code) fails the Down steps; less with patches/less-pty-keys.patch
 * passes. Bounded select(); the child is ended on every exit path (reap). */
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

/* DECCKM as the program last set it: 1 after ESC[?1h, 0 after ESC[?1l. */
static int ckm(void)
{
    int on = -1, off = -1, i;
    for (i = 0; i + 4 < accn; i++)
        if (!memcmp(acc + i, "\033[?1h", 5)) on = i;
        else if (!memcmp(acc + i, "\033[?1l", 5)) off = i;
    return on > off;
}

/* Press Down three times, as pmterminal sends it, waiting for less to answer
 * each key (its prompt, ":" + erase-line) before the next; line first..first+2
 * must each arrive in answer to its own key. */
static void down3(const char *label, int first)
{
    int k, ok = 1, from0;
    (void)await("\001", accn, 400);       /* let the previous screen finish */
    from0 = accn;
    for (k = 0; k < 3; k++) {
        int from = accn; char want[16];
        const char *key = ckm() ? "\033OB" : "\033[B";
        write(gM, key, 3);
        (void)await(":\033[K", from, 3000);
        snprintf(want, sizeof want, "%d\r\n", first + k);
        if (!strstr(acc + from, want)) { ok = 0; break; }
    }
    printf("  %-28s %s  (%s)\n", label, ok ? "PASS" : "FAIL",
           ok ? "one line per key" : "a key did not move less one line");
    if (!ok) {
        int i; printf("      %s, got: \"", ckm() ? "ESC O B" : "ESC [ B");
        for (i = from0; i < accn; i++)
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
    putenv("HOME=/@unixroot/root");
    /* The less under test is the first one on the caller's PATH (to test another
     * build: PATH=<its dir>;$PATH ./lesstest.exe). Say which one that is. */
    if (!getenv("PATH")) putenv("PATH=/@unixroot/usr/bin;C:/os2");
    {
        char path[2048], f[600], *d;
        snprintf(path, sizeof path, "%s", getenv("PATH"));
        for (d = strtok(path, ";"); d; d = strtok(NULL, ";")) {
            snprintf(f, sizeof f, "%s/less.exe", d);
            if (access(f, X_OK) == 0) break;
        }
        printf("less under test: %s\n", d ? f : "(none on PATH)");
    }
    if (argc > 1) putenv("OS2_PTYSEL_DBG=1");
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

    {   /* LT97_LF=1: write the file with LF line ends (seq on a bash > is CRLF) */
        const char *mk = getenv("LT97_LF") ? "seq 1 300 | tr -d '\\015' > /tmp/lt97.txt; echo S$((2*3))\r"
                                           : "seq 1 300 > /tmp/lt97.txt; echo S$((2*3))\r";
        step("control: echo",           mk,                                           "S6");
    }
    step("less FILE: first page",       "less /tmp/lt97.txt; echo L$((3*9))\r",       "24");
    down3("less FILE: Down x3 -> 25..27", 25);
    step("less FILE: G -> line 300",    "G",                                          "(END)");
    step("less FILE: q -> shell",       "q",                                          "L27");
    step("seq|less: first page",        "seq 1 300 | less; echo P$((4*9))\r",         "24");
    down3("seq|less: Down x3 -> 25..27", 25);
    step("seq|less: G -> line 300",     "G",                                          "(END)");
    step("seq|less: q -> shell",        "q",                                          "P36");

    reap();
    printf("RESULT: %s (%d failed)\n", fails ? "FAIL" : "PASS", fails);
    return gLeft ? 3 : fails != 0;
}
