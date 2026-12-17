/* fkpty -- does forkpty() give the child a terminal and the parent the
 * master? (review round 1: Evidence 2 / Correctness 2)
 *
 * The child checks, and reports in one line on its stdout (the pty):
 * isatty(0/1/2), that it leads its own process group, that the tty's
 * foreground group is that group, then reads a number typed on the
 * terminal and prints n*3+1. The parent types a random n and must see
 * "FK<n*3+1>" -- a value only the child can produce (a pty echoes n, not
 * n*3+1). Before the fix forkpty() was declared but did not exist: this
 * test did not link.
 *
 * Bounded select() on every read; the child is killed on every exit path.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <pty.h>

static pid_t child = -1;
static void reap(void)
{
    if (child > 0) { kill(child, SIGKILL); waitpid(child, NULL, 0); child = -1; }
}

int main(void)
{
    int m = -1, k = 0, ok;
    char name[64] = "", acc[4096] = "", want[64], typed[32], info[64];
    unsigned long n;

    setvbuf(stdout, NULL, _IONBF, 0);       /* the forked child must not repeat it */
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    n = 1000ul + (unsigned long)rand() % 90000ul;
    snprintf(typed, sizeof typed, "%lu\r", n);
    snprintf(want, sizeof want, "FK%lu", n * 3 + 1);
    snprintf(info, sizeof info, "TTY111 LEADER1 FG1");

    child = forkpty(&m, name, NULL, NULL);
    if (child < 0) { printf("forkpty failed\nRESULT: FAIL\n"); return 1; }
    if (child == 0) {
        char line[64]; unsigned long v = 0;
        printf("TTY%d%d%d LEADER%d FG%d\n", isatty(0), isatty(1), isatty(2),
               getpgrp() == getpid(), tcgetpgrp(0) == getpgrp());
        fflush(stdout);
        if (fgets(line, sizeof line, stdin)) v = strtoul(line, NULL, 10);
        printf("FK%lu\n", v * 3 + 1);
        fflush(stdout);
        _exit(0);
    }
    atexit(reap);
    printf("forkpty: child %d, master fd %d, slave name %s\n", (int)child, m, name);

    for (;;) {                              /* the child's report, then type n */
        fd_set r; struct timeval tv; int c;
        if (strstr(acc, "FG") && strchr(strstr(acc, "FG"), '\n')) break;
        FD_ZERO(&r); FD_SET(m, &r); tv.tv_sec = 5; tv.tv_usec = 0;
        if (select(m + 1, &r, NULL, NULL, &tv) <= 0) break;
        if ((c = read(m, acc + k, sizeof acc - 1 - k)) <= 0) break;
        k += c; acc[k] = 0;
    }
    write(m, typed, strlen(typed));
    for (;;) {
        fd_set r; struct timeval tv; int c;
        if (strstr(acc, want)) break;
        FD_ZERO(&r); FD_SET(m, &r); tv.tv_sec = 5; tv.tv_usec = 0;
        if (select(m + 1, &r, NULL, NULL, &tv) <= 0) break;
        if ((c = read(m, acc + k, sizeof acc - 1 - k)) <= 0) break;
        k += c; acc[k] = 0;
    }
    printf("child said: %s", acc);
    ok = strstr(acc, info) != NULL && strstr(acc, want) != NULL;
    printf("\nwant \"%s\" and \"%s\"\nRESULT: %s\n", info, want, ok ? "PASS" : "FAIL");
    close(m);
    reap();
    return !ok;
}
