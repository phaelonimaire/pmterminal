/* ptyhost -- runs as the program of pmterminal's hosted full-screen session.
 *
 *   ptyhost <pty-name> <program> [args...]
 *
 * 1. Registers vhsub.dll as the session's VIO and KBD subsystem, so every
 *    full-screen VIO program the shell later starts paints through it.
 * 2. Attaches to the terminal's pty by name (openpts: a session started with
 *    DosStartSession inherits no kLIBC descriptors) and makes it 0/1/2.
 * 3. Publishes the pty's size and the raw-keys request count in shared memory
 *    (the vhsub host contract), and switches the pty between the shell's
 *    termios and raw while a VIO program is reading keys.
 * 4. Runs the program and exits with it, recording that in the block so the
 *    terminal can close the window: ptyhost is a SESSION child of the
 *    terminal, not a kLIBC child, so the terminal cannot waitpid() it.
 *
 * The block \SHAREMEM\PMTVIO\<id> (USHORTs), created by the terminal:
 *   [0] rows  [1] cols            terminal -> vhsub (geometry at program start)
 *   [2] raw-keys request count    vhsub -> ptyhost (guarded by the mutex)
 *   [3] 1 = ptyhost holds the slave
 *   [4] ptyhost state: 1 running, 2 the program exited, 0x10+n failed (n below)
 *   [5] VioRegister rc  [7] KbdRegister rc
 *   [6] full-screen depth          vhsub (alternate-screen nesting)
 *   [8] 1 = ptyhost has the pty in raw mode now (vhsub waits for 0 at exit)
 *
 * kLIBC (gcc), because it needs the pty. Log: $PMTVIO_HOSTLOG if set.
 */
#define INCL_DOS
#define INCL_DOSERRORS
#define INCL_VIO
#define INCL_KBD
#include <os2.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <process.h>
#include <termios.h>
#include <sys/ioctl.h>
#ifndef TIOCGWINSZ          /* LIBC Next 0.1.14 headers predate the pty; the
                             * definitions below match the patched libc's */
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
#define TIOCGWINSZ  _IOR('t', 104, struct winsize)
#define TIOCSWINSZ  _IOW('t', 103, struct winsize)
#endif
#include <sys/wait.h>
#include <signal.h>

#define VMASK (VR_VIOGETCURPOS|VR_VIOGETCURTYPE|VR_VIOGETMODE|VR_VIOSETCURPOS| \
  VR_VIOSETCURTYPE|VR_VIOSETMODE|VR_VIOREADCHARSTR|VR_VIOREADCELLSTR|VR_VIOWRTNCHAR| \
  VR_VIOWRTNATTR|VR_VIOWRTNCELL|VR_VIOWRTTTY|VR_VIOWRTCHARSTR|VR_VIOWRTCHARSTRATT| \
  VR_VIOWRTCELLSTR|VR_VIOSCROLLUP|VR_VIOSCROLLDN|VR_VIOSCROLLLF|VR_VIOSCROLLRT| \
  VR_VIOSCRLOCK|VR_VIOSCRUNLOCK)
#define KMASK (KR_KBDCHARIN|KR_KBDPEEK|KR_KBDFLUSHBUFFER|KR_KBDGETSTATUS|KR_KBDSETSTATUS)

static FILE *lg;
static void L(const char *fmt, ...)
{
    va_list a;
    if (!lg) return;
    va_start(a, fmt); vfprintf(lg, fmt, a); va_end(a); fflush(lg);
}

/* openpts is a LIBC Next extension (ordinal 2041); resolve it at run time so
 * this builds against any LIBC Next headers. */
typedef int (*PFN_OPENPTS)(const char *, int);

/* The terminal signals US on resize (it started us; the shell is our child). */
static volatile pid_t g_child = -1;
static void on_winch(int sig) { (void)sig; if (g_child > 0) kill(g_child, SIGWINCH); }

/* Put the shell's settings back -- unless the program changed the terminal
 * after we made it raw, in which case what is there now is the program's and
 * it has already restored (or will restore) its own. */
static void host_restore(const struct termios *saved, const struct termios *raw)
{
    struct termios now;
    if (tcgetattr(0, &now) == 0
        && (now.c_lflag != raw->c_lflag || now.c_iflag != raw->c_iflag)) {
        L("raw off: terminal changed by the program, left alone\n");
        return;
    }
    tcsetattr(0, TCSANOW, saved);
}

int main(int argc, char **argv)
{
    HMODULE hm; PFN_OPENPTS openpts_ = 0; char err[64], nm[80];
    int fd, i; pid_t child; APIRET rc;
    volatile USHORT *blk = 0; PVOID pv;
    struct termios saved, raw; int israw = 0;
    VIOMODEINFO mi;

    if (getenv("PMTVIO_HOSTLOG")) lg = fopen(getenv("PMTVIO_HOSTLOG"), "w");
    if (argc < 3) { L("usage\n"); return 2; }   /* no block yet: the terminal times out */
    {   PPIB pib; PTIB tib; DosGetInfoBlocks(&tib, &pib);
        L("ptyhost pid %d ultype %lu pty %s prog %s\n", getpid(), pib->pib_ultype, argv[1], argv[2]); }

    /* the host contract, created by the terminal (see the top of this file) */
    if (getenv("PMTVIO_ID")) {
        snprintf(nm, sizeof nm, "\\SHAREMEM\\PMTVIO\\%s", getenv("PMTVIO_ID"));
        rc = DosGetNamedSharedMem(&pv, (PSZ)nm, PAG_READ | PAG_WRITE);
        L("shared block %s rc %lu\n", nm, rc);
        if (!rc) blk = pv;
    }
#define FAIL(n) do { if (blk) blk[4] = 0x10 + (n); return (n); } while (0)

    rc = VioRegister((PSZ)"VHSUB", (PSZ)"VioRouter", VMASK, 0);  L("VioRegister %lu\n", rc);
    if (blk) blk[5] = (USHORT)rc;
    rc = KbdRegister((PSZ)"VHSUB", (PSZ)"KbdRouter", KMASK);     L("KbdRegister %lu\n", rc);
    if (blk) blk[7] = (USHORT)rc;
    /* Self-test: the router answers GetMode with the pty's size; the base
     * subsystem answers with the full-screen session's own mode. */
    memset(&mi, 0, sizeof mi); mi.cb = sizeof mi;
    rc = VioGetMode(&mi, 0);
    L("self-test VioGetMode %lu -> %ux%u (pty %ux%u) router %s\n", rc, mi.col, mi.row,
      blk ? blk[1] : 0, blk ? blk[0] : 0,
      blk && blk[5] ? "NOT REGISTERED" :
      blk && mi.row == blk[0] && mi.col == blk[1] ? "LIVE" : "BYPASSED");

    if (DosLoadModule(err, sizeof err, (PSZ)"LIBCN0", &hm) == 0)
        DosQueryProcAddr(hm, 2041, NULL, (PFN *)&openpts_);
    if (!openpts_) { L("no openpts in LIBCN0\n"); FAIL(3); }
    fd = openpts_(argv[1], O_RDWR);
    L("openpts(%s) = %d\n", argv[1], fd);
    if (fd < 0) FAIL(4);
    dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
    if (fd > 2) close(fd);
    /* Tell the terminal we hold the slave: it must keep its own copy open until
     * now, or the pty sees no slave holder in between and reports EOF. */
    if (blk) blk[3] = 1;
    setpgid(0, 0);

    child = spawnvp(P_NOWAIT, argv[2], (char * const *)&argv[2]);
    L("spawn %s -> %d\n", argv[2], (int)child);
    if (child < 0) FAIL(5);
    g_child = child;
    if (blk) blk[4] = 1;
    signal(SIGWINCH, on_winch);

    for (;;) {
        int st; USHORT want;
        want = blk ? blk[2] : 0;
        /* israw: 0 = cooked, 1 = we made it raw, 2 = a program asked for raw
         * keys but had already set the terminal up itself (a curses program
         * such as nano also calls Kbd* and so reaches vhsub). In case 2 the
         * terminal is the program's: we neither change nor restore it, or we
         * would put the program's raw settings back over its own restore. */
        if (want && !israw) {
            tcgetattr(0, &saved);
            if (!(saved.c_lflag & ICANON)) {
                israw = 2;
                L("raw on (%u): already non-canonical, left alone\n", want);
            } else {
                raw = saved;
                raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
                raw.c_iflag &= ~(ICRNL | INLCR | IGNCR | IXON);
                raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0;
                tcsetattr(0, TCSANOW, &raw); israw = 1;
                if (blk) blk[8] = 1;
                L("raw on (%u)\n", want);
            }
        } else if (!want && israw) {
            if (israw == 1) host_restore(&saved, &raw);
            israw = 0;
            if (blk) blk[8] = 0;
            L("raw off\n");
        }
        if (waitpid(child, &st, WNOHANG) == child) { L("child exit %d\n", st); break; }
        usleep(30000);
    }
    if (israw == 1) host_restore(&saved, &raw);
    L("KbdDeRegister %u VioDeRegister %u\n", KbdDeRegister(), VioDeRegister());
    if (blk) blk[4] = 2;                /* last: the terminal may close at once */
    return 0;
}
