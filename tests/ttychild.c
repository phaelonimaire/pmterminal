/* The "ssh" half: a SEPARATE program, reached by exec, whose 0/1/2 are a pty
 * slave -- which is how bash starts ssh. The fork-only version of this test
 * passed, so exec is the variable being isolated: an exec'd process re-inits
 * libc from scratch, and the /dev/tty hook requires the pty's shared-memory
 * mapping to be present on one of fd 0/1/2. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/ioctl.h>

/* Diagnostics go to $TMP (or the current directory), never a fixed drive. */
static FILE *tmplog(const char *name, const char *mode)
{
    char p[260]; const char *t = getenv("TMP");
    snprintf(p, sizeof p, "%s%s%s", t ? t : ".", "/", name);
    return fopen(p, mode);
}

int main(void)
{
    FILE *log = tmplog("ttychild.log", "w");
    struct termios t;
    int tty, ht = -1;
    if (!log) return 3;                       /* never fprintf(NULL) again */

    if (tcgetattr(0, &t) == 0)
        fprintf(log, "stdin: isatty=%d ECHO=%d\n", isatty(0), (t.c_lflag & ECHO) != 0);
    else
        fprintf(log, "stdin: tcgetattr FAILED (isatty=%d)\n", isatty(0));

    tty = open("/dev/tty", O_RDWR);
    fprintf(log, "open(/dev/tty) = %d%s\n", tty, tty < 0 ? "  <-- fell back" : "");
    if (tty >= 0) {
        if (ioctl(tty, FGETHTYPE, &ht) == 0) fprintf(log, "  FGETHTYPE = %d\n", ht);
        fprintf(log, "  isatty = %d\n", isatty(tty));
        if (tcgetattr(tty, &t) == 0) {
            t.c_lflag &= ~ECHO;
            fprintf(log, "  tcsetattr(TCSAFLUSH, ECHO off) = %d\n",
                    tcsetattr(tty, TCSAFLUSH, &t));
            if (tcgetattr(tty, &t) == 0)
                fprintf(log, "  readback ECHO = %d\n", (t.c_lflag & ECHO) != 0);
        } else fprintf(log, "  tcgetattr FAILED\n");
    }
    /* what the pty will actually act on */
    if (tcgetattr(0, &t) == 0)
        fprintf(log, "stdin ECHO after = %d (0 means the password is hidden)\n",
                (t.c_lflag & ECHO) != 0);
    fclose(log);
    return 0;
}
