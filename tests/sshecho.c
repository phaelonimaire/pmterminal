/* Drive the REAL ssh binary through a pty and see whether the password echoes.
 *
 * Every synthetic model of this passed, so stop modelling: run the actual
 * /usr/bin/ssh.exe with a pty slave as its 0/1/2, wait for its password
 * prompt, type a (wrong) password, and check whether those bytes come back on
 * the master. The password is deliberately wrong -- this asks about echo, not
 * about authentication.
 *
 * Bounded reads and a hard kill on every exit path: a leaked ssh on a pty
 * spins and starves the VM.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <pty.h>
#include <errno.h>

#define PW "Zq7wrongpw"

static pid_t g_child = -1;

/* Diagnostics go to $TMP (or the current directory), never a fixed drive. */
static FILE *tmplog(const char *name, const char *mode)
{
    char p[260]; const char *t = getenv("TMP");
    snprintf(p, sizeof p, "%s%s%s", t ? t : ".", "/", name);
    return fopen(p, mode);
}

static void reap(void) { if (g_child > 0) kill(g_child, SIGKILL); }

/* read from m for up to ms, appending; return bytes added */
static int slurp(int m, char *buf, int cap, int *len, int ms)
{
    fd_set r; struct timeval tv; int n, before = *len;
    FD_ZERO(&r); FD_SET(m, &r);
    tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
    if (select(m + 1, &r, NULL, NULL, &tv) <= 0) return 0;
    n = read(m, buf + *len, cap - 1 - *len);
    if (n > 0) { *len += n; buf[*len] = 0; }
    return *len - before;
}

int main(int argc, char **argv)
{
    const char *target = argc > 1 ? argv[1] : "root@127.0.0.1";
    int m, s, len = 0, i, saw_prompt = 0, echoed = 0;
    char buf[8192];
    struct termios t;

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    buf[0] = 0;

    g_child = fork();
    if (g_child == 0) {
        dup2(s, 0); dup2(s, 1); dup2(s, 2);
        if (m > 2) close(m);
        if (s > 2) close(s);
        if (getenv("SELFTEST")) {         /* positive control: same binary,
                                           * output we know it produces */
            const char *ur = getenv("UNIXROOT");
            char p1[256];
            execl("/usr/bin/ssh.exe", "ssh", "-V", (char *)0);
            { FILE *f = tmplog("execfail.log","a");
              if (f) { fprintf(f,"execl(/usr/bin/ssh.exe) errno=%d\n", errno); fclose(f);} }
            if (ur) { snprintf(p1,sizeof p1,"%s/usr/bin/ssh.exe", ur);
                      execl(p1, "ssh", "-V", (char *)0);
                      { FILE *f=tmplog("execfail.log","a");
                        if (f){fprintf(f,"execl(%s) errno=%d\n",p1,errno); fclose(f);} } }
            execlp("ssh", "ssh", "-V", (char *)0);
            { FILE *f=tmplog("execfail.log","a");
              if (f){fprintf(f,"execlp(ssh) errno=%d\n", errno); fclose(f);} }
            _exit(127);
        }
        {   /* kLIBC exec* does NOT apply the UNIXROOT rewrite to the program
             * path -- "/usr/bin/ssh.exe" gives ENOENT here while open() on the
             * same string works. Measured. */
            const char *ur = getenv("UNIXROOT");
            static char sshpath[256];
            snprintf(sshpath, sizeof sshpath, "%s/usr/bin/ssh.exe", ur ? ur : "");
            execl(sshpath, "ssh",
              "-o", "StrictHostKeyChecking=no",
              "-o", "UserKnownHostsFile=/dev/null",
              "-o", "NumberOfPasswordPrompts=1",
              "-o", "PreferredAuthentications=password",
              target, "true", (char *)0);
        }
        _exit(127);
    }
    atexit(reap);
    close(s);

    /* wait up to ~25s for a password prompt */
    for (i = 0; i < 100; i++) {
        slurp(m, buf, sizeof buf, &len, 250);
        if (strstr(buf, "assword") || strstr(buf, "assphrase")) { saw_prompt = 1; break; }
    }
    if (!saw_prompt) {
        int st = 0; pid_t w = waitpid(g_child, &st, WNOHANG);
        printf("no password prompt in %d bytes -- cannot judge echo\n", len);
        printf("child: waitpid=%d exited=%d status=%d\n",
               (int)w, w > 0, w > 0 ? (int)WEXITSTATUS(st) : -1);
        printf("--- what ssh said ---\n%.*s\n", len > 1200 ? 1200 : len, buf);
        reap(); return 2;
    }
    printf("password prompt seen after %d bytes\n", len);
    /* The pty's termios is SHARED between the ends, so asking the master tells
     * us what ssh did to it. This is the discriminator: ECHO still set means
     * ssh never cleared it; ECHO clear but bytes coming back means the line
     * discipline is ignoring it. */
    if (tcgetattr(m, &t) == 0)
        printf("at the prompt: ECHO=%d ICANON=%d (ECHO 0 = ssh cleared it)\n",
               (t.c_lflag & ECHO) != 0, (t.c_lflag & ICANON) != 0);
    else
        printf("at the prompt: tcgetattr(master) failed\n");

    len = 0; buf[0] = 0;                        /* only look at what comes AFTER */
    write(m, PW, strlen(PW));
    for (i = 0; i < 12; i++) slurp(m, buf, sizeof buf, &len, 250);
    write(m, "\r", 1);
    for (i = 0; i < 12; i++) slurp(m, buf, sizeof buf, &len, 250);

    echoed = strstr(buf, PW) != NULL;
    printf("bytes returned after typing the password: %d\n", len);
    printf("--- them ---\n%.*s\n------------\n", len > 600 ? 600 : len, buf);
    printf("password echoed back: %s\n", echoed ? "YES  <-- VISIBLE" : "no");
    printf("RESULT: %s\n", echoed ? "FAIL (reproduces the report)" : "PASS");

    reap();
    { int st; waitpid(g_child, &st, WNOHANG); }
    close(m);
    return echoed;
}
