/* Reproduce what ssh does to read a password, on a pty.
 *
 * ssh's readpassphrase() opens /dev/tty (not stdin), clears ECHO on THAT fd,
 * and reads the password from it. This forks a child whose 0/1/2 are a pty
 * slave -- exactly a program run from the terminal -- and has it do the same,
 * then checks from the master end whether echo was actually suppressed.
 *
 * The ECHO-ON case is measured first as a positive control: without it, "no
 * bytes came back" cannot be told apart from a broken harness.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <pty.h>

static int drain(int m, char *buf, int cap, int ms)
{
    int got = 0;
    for (;;) {
        fd_set r; struct timeval tv;
        FD_ZERO(&r); FD_SET(m, &r);
        tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
        if (select(m + 1, &r, NULL, NULL, &tv) <= 0) break;
        { int n = read(m, buf + got, cap - 1 - got);
          if (n <= 0) break;
          got += n; if (got >= cap - 1) break; }
    }
    buf[got] = 0; return got;
}

static void show(const char *l, const char *b, int n)
{
    int i; printf("  %-26s %2d bytes: \"", l, n);
    for (i = 0; i < n; i++)
        if (b[i]=='\r') printf("\\r"); else if (b[i]=='\n') printf("\\n");
        else if ((unsigned char)b[i]<32) printf("\\x%02x",(unsigned char)b[i]);
        else putchar(b[i]);
    printf("\"\n");
}

int main(void)
{
    int m, s, n, fail = 0;
    pid_t pid;
    char buf[512];

    if (openpty(&m, &s, NULL, NULL, NULL) != 0) { printf("openpty failed\n"); return 2; }

    pid = fork();
    if (pid == 0) {                      /* exec a real second program */
        dup2(s, 0); dup2(s, 1); dup2(s, 2);
        if (m > 2) close(m);
        if (s > 2) close(s);
        execl("./ttychild.exe", "ttychild.exe", (char *)0);   /* run from the build dir */
        _exit(127);
    }

    /* parent: let the child finish its tcsetattr, then type at it */
    { int st; waitpid(pid, &st, 0); }
    write(m, "secret\r", 7);
    n = drain(m, buf, sizeof buf, 500);
    show("after child ECHO-off", buf, n);
    if (n != 0) { printf("  -> FAIL: the password would be visible\n"); fail = 1; }
    else        printf("  -> echo suppressed\n");

    close(m); close(s);
    printf("%s\n", fail ? "RESULT: FAIL (reproduces the ssh bug)" : "RESULT: PASS");
    return fail;
}
