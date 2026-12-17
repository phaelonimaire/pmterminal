/* getpassredir -- is a password echoed when stdin is NOT the pty but
 * stdout is (`cmd | ssh host`)? (review round 1: Correctness 5)
 *
 * The child has stdin = /dev/null and stdout/stderr = the pty slave, and
 * calls getpass(). getpass() reads its keys from the first pty slave on
 * fd 0-2 (here fd 1), so ECHO must be off on THAT tty while it reads.
 * The parent waits for the prompt, types a random password and Enter.
 *   - the child reports a transform of what getpass() returned, through a
 *     pipe (proof that getpass read the typed password);
 *   - the password must not appear in what the master reads (no echo);
 *   - positive control afterwards: typed text IS echoed again.
 * Before the fix ECHO was left on (only fd 0 was checked) and the password
 * came back on the master.
 *
 * Bounded select() on every read; the child is killed on every exit path.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <pty.h>

static pid_t child = -1;
static void reap(void)
{
    if (child > 0) { kill(child, SIGKILL); waitpid(child, NULL, 0); child = -1; }
}

/* append what the master has (up to ms of quiet) to acc; return when
   `want` is seen or the time is up */
static int collect(int m, char *acc, int cb, int *k, const char *want, int ms)
{
    for (;;) {
        fd_set r; struct timeval tv; int n;
        if (want && strstr(acc, want)) return 1;
        FD_ZERO(&r); FD_SET(m, &r); tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
        if (select(m + 1, &r, NULL, NULL, &tv) <= 0) return want ? 0 : 1;
        n = read(m, acc + *k, cb - 1 - *k);
        if (n <= 0) return 0;
        *k += n; acc[*k] = 0;
    }
}

int main(void)
{
    int m, s, p[2], k = 0, okread, okecho, okctl, n;
    char acc[8192] = "", pw[32], ctl[32], want[64], res[64] = "";
    unsigned long nonce;

    setvbuf(stdout, NULL, _IONBF, 0);       /* the forked child must not repeat it */
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    nonce = 100000ul + (unsigned long)rand() % 800000ul;
    snprintf(pw, sizeof pw, "PW%lu", nonce);
    snprintf(ctl, sizeof ctl, "CTL%lu", nonce + 7);
    snprintf(want, sizeof want, "LEN%d-SUM%lu", (int)strlen(pw), nonce * 3 + 1);

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }
    /* a socketpair, not pipe(): select() does not report data on a kLIBC pipe */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) { printf("socketpair failed\n"); return 2; }
    child = fork();
    if (child < 0) { printf("fork failed\n"); return 2; }
    if (child == 0) {
        int nul = open("/dev/null", O_RDONLY);
        char *got; unsigned long v = 0;
        close(m); close(p[0]);
        dup2(nul, 0); dup2(s, 1); dup2(s, 2);
        if (s > 2) close(s);
        got = getpass("Password:");
        if (got && !strncmp(got, "PW", 2)) v = strtoul(got + 2, NULL, 10);
        {
            char line[64];
            int  cb = snprintf(line, sizeof line, "LEN%d-SUM%lu\n", got ? (int)strlen(got) : -1, v * 3 + 1);
            write(p[1], line, cb);
        }
        close(p[1]);
        _exit(0);
    }
    close(p[1]);
    atexit(reap);

    if (!collect(m, acc, sizeof acc, &k, "Password:", 5000)) {
        printf("no prompt from the child: \"%s\"\nRESULT: FAIL (setup)\n", acc);
        return 1;
    }
    write(m, pw, strlen(pw));
    write(m, "\r", 1);
    {   /* the child's report */
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(p[0], &r); tv.tv_sec = 5; tv.tv_usec = 0;
        if (select(p[0] + 1, &r, NULL, NULL, &tv) > 0 && (n = read(p[0], res, sizeof res - 1)) > 0)
            res[n] = 0;
    }
    collect(m, acc, sizeof acc, &k, NULL, 500);
    okread = !strncmp(res, want, strlen(want));
    okecho = strstr(acc, pw) == NULL;

    write(m, ctl, strlen(ctl));           /* echo should be back on */
    collect(m, acc, sizeof acc, &k, ctl, 1500);
    okctl = strstr(acc, ctl) != NULL;

    printf("getpass returned the typed password: %s (child: %.*s)\n", okread ? "yes" : "NO",
           (int)strcspn(res, "\n"), res);
    printf("password echoed on the terminal:     %s\n", okecho ? "no" : "YES");
    printf("control, echo on afterwards:         %s\n", okctl ? "yes" : "NO");
    if (!(okread && okecho && okctl)) {
        char *c;
        printf("master saw: \"");
        for (c = acc; *c; c++) printf(*c == '\r' ? "\\r" : *c == '\n' ? "\\n" : "%c", *c);
        printf("\"\n");
    }
    printf("RESULT: %s\n", okread && okecho && okctl ? "PASS"
           : !okread ? "FAIL (getpass did not read the password)"
           : !okecho ? "FAIL (password echoed)" : "FAIL (control: echo not restored)");
    close(m); close(s);
    reap();
    return !(okread && okecho && okctl);
}
