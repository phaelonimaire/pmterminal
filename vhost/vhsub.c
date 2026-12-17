/* vhsub.c -- pmterminal's replacement VIO (and KBD) subsystem.
 *
 * WHAT IT IS FOR. A full-screen VIO program (tedit, ...) paints through Vio*
 * calls and reads keys through Kbd* calls; it writes no byte stream, so on a
 * pty there is nothing to render. This DLL is registered (VioRegister /
 * KbdRegister) in the session that hosts pmterminal's shell, so every VIO call
 * any process of that session makes arrives here. It OWNS those calls -- it
 * keeps the screen in its own per-process cell buffer and answers the reads
 * from it -- and it writes what changed to the calling process's OWN stdout as
 * ANSI. That stdout is the pty (via the shell's relay), so a VIO program's
 * output reaches the terminal by exactly the path every other program's output
 * takes: one path, one renderer.
 *
 * Calls arrive through vhentry.asm on a private flat stack: vh_vio(p) gets a
 * flat pointer to the 16-bit stack as it was after the thunk pushed DS and ES.
 *
 * OpenWatcom, no C runtime (built -s; the thunk's stack has no runtime frame).
 */
#define INCL_DOSFILEMGR
#define INCL_DOSPROCESS
#define INCL_DOSMISC
#define INCL_DOSMEMMGR
#define INCL_DOSSEMAPHORES
#define INCL_DOSERRORS
#define INCL_DOSNLS
#define INCL_VIO
#define INCL_KBD
#include <os2.h>
#include "cptab.h"           /* generated: tools/gen-cptab.py */

/* ---------------------------------------------------------------- frames -- */
#pragma pack(2)
typedef struct {                  /* the VIO router's frame (measured)          */
    USHORT es_reg, ds_reg;        /* pushed by the entry code (vhentry.asm)     */
    ULONG  ret_router;            /* far return into the router                 */
    USHORT caller_ds, near_addr, index;
    ULONG  caller_ret;            /* far return into the application            */
    USHORT hvio;                  /* the API's parameters start here, LAST first */
} VIOFRAME;

typedef struct { HVIO h; USHORT *_Seg16 pcol; USHORT *_Seg16 prow; }            P_GETCURPOS;
typedef struct { HVIO h; USHORT col, row; }                                     P_SETCURPOS;
typedef struct { HVIO h; VIOCURSORINFO *_Seg16 pci; }                           P_CURTYPE;
typedef struct { HVIO h; VIOMODEINFO *_Seg16 pmi; }                             P_MODE;
typedef struct { HVIO h; USHORT col, row; USHORT *_Seg16 pcb; UCHAR *_Seg16 p; } P_READ;
typedef struct { HVIO h; USHORT col, row, n; UCHAR *_Seg16 p; }                  P_WRTN;   /* NChar/NAttr/NCell, CharStr, CellStr */
typedef struct { HVIO h; UCHAR *_Seg16 pattr; USHORT col, row, n; UCHAR *_Seg16 p; } P_WRTATT;
typedef struct { HVIO h; USHORT n; UCHAR *_Seg16 p; }                            P_TTY;
typedef struct { HVIO h; UCHAR *_Seg16 pcell; USHORT lines, right, bot, left, top; } P_SCROLL;
typedef struct { HVIO h; UCHAR *_Seg16 pnot; USHORT fwait; }                     P_SCRLOCK;
#pragma pack()

/* Router function codes (the index in the frame). This is NOT the bit order of
 * the VR_* registration mask in bsesub.h. Measured by tracing for WrtTTY 17,
 * WrtCharStrAtt 15, SetCurPos 6, GetMode 5, SetCurType 7 and ScrollUp 18; the
 * rest follow the same sequence and are confirmed by this DLL's own trace. */
enum { I_GETCURPOS = 3, I_GETCURTYPE, I_GETMODE, I_SETCURPOS, I_SETCURTYPE,
       I_SETMODE, I_READCHARSTR, I_READCELLSTR, I_WRTNCHAR, I_WRTNATTR,
       I_WRTNCELL, I_WRTCHARSTR, I_WRTCHARSTRATT, I_WRTCELLSTR, I_WRTTTY,
       I_SCROLLUP, I_SCROLLDN, I_SCROLLLF, I_SCROLLRT,
       I_SCRLOCK = 25, I_SCRUNLOCK = 26 };

/* --------------------------------------------------------------- tracing -- */
static int  g_trace = -1;
static char g_tname[300];

static int fmt_u(char *b, ULONG v)
{
    char t[12]; int i = 0, n = 0;
    if (!v) t[i++] = '0';
    while (v) { t[i++] = (char)('0' + v % 10); v /= 10; }
    while (i) b[n++] = t[--i];
    return n;
}
static int fmt_x(char *b, ULONG v, int digits)
{
    int i;
    for (i = digits - 1; i >= 0; i--) b[digits - 1 - i] = "0123456789abcdef"[(v >> (i * 4)) & 15];
    return digits;
}
static ULONG my_pid(void)
{
    PPIB pib = 0; PTIB tib = 0;
    DosGetInfoBlocks(&tib, &pib);
    return pib ? pib->pib_ulpid : 0;
}
static void trace(const char *s, int n)
{
    HFILE h; ULONG a, w, pos;
    if (g_trace < 0) {
        PSZ v = 0, t = 0; int i = 0, k;
        g_trace = DosScanEnv((PSZ)"PMTVIO_LOG", &v) == 0;
        /* vh<pid>.log in %TMP%, else in the current directory */
        if (DosScanEnv((PSZ)"TMP", &t) == 0 && t && *t) {
            for (k = 0; t[k] && i < 280; k++) g_tname[i++] = t[k];
            if (g_tname[i-1] != '\\' && g_tname[i-1] != '/') g_tname[i++] = '\\';
        }
        g_tname[i++] = 'V'; g_tname[i++] = 'H';
        i += fmt_u(g_tname + i, my_pid());
        g_tname[i++] = '.'; g_tname[i++] = 'L'; g_tname[i++] = 'O'; g_tname[i++] = 'G'; g_tname[i] = 0;
    }
    if (!g_trace) return;
    if (DosOpen((PSZ)g_tname, &h, &a, 0, FILE_NORMAL,
                OPEN_ACTION_OPEN_IF_EXISTS | OPEN_ACTION_CREATE_IF_NEW,
                OPEN_ACCESS_WRITEONLY | OPEN_SHARE_DENYNONE, 0)) return;
    DosSetFilePtr(h, 0, FILE_END, &pos);
    DosWrite(h, (PVOID)s, n, &w);
    DosClose(h);
}
static void trace_call(const char *fam, USHORT idx, const USHORT *w, int nw)
{
    char b[300]; int n = 0, i;
    for (i = 0; fam[i]; i++) b[n++] = fam[i];
    b[n++] = ' '; n += fmt_u(b + n, idx); b[n++] = ':';
    for (i = 0; i < nw && n < 280; i++) { b[n++] = ' '; n += fmt_x(b + n, w[i], 4); }
    b[n++] = '\r'; b[n++] = '\n';
    trace(b, n);
}

/* ------------------------------------------------------------- geometry -- */
#define MAXR 100
#define MAXC 250
static USHORT g_rows, g_cols;

static USHORT env_num(const char *name, USHORT dflt)
{
    PSZ v = 0; ULONG n = 0;
    if (DosScanEnv((PSZ)name, &v) || !v) return dflt;
    while (*v >= '0' && *v <= '9') n = n * 10 + (*v++ - '0');
    return n ? (USHORT)n : dflt;
}

/* Geometry at the moment the program starts using VIO: the host publishes the
 * pty's current size in shared memory (PMTVIO_ID names it); without a host,
 * PMTVIO_ROWS/PMTVIO_COLS, then 25x80. Latched once -- a VIO program reads its
 * geometry once and never reflows, which is the agreed scope. */
static void geom_init(void)
{
    PSZ id = 0;
    if (g_rows) return;
    g_rows = env_num("PMTVIO_ROWS", 25);
    g_cols = env_num("PMTVIO_COLS", 80);
    if (DosScanEnv((PSZ)"PMTVIO_ID", &id) == 0 && id) {
        char nm[64]; int i = 0, k; PVOID pv = 0;
        const char *pre = "\\SHAREMEM\\PMTVIO\\";
        for (k = 0; pre[k]; k++) nm[i++] = pre[k];
        for (k = 0; id[k] && i < 60; k++) nm[i++] = id[k];
        nm[i] = 0;
        if (DosGetNamedSharedMem(&pv, (PSZ)nm, PAG_READ) == 0) {
            volatile USHORT *sz = (volatile USHORT *)pv;    /* [0]=rows [1]=cols */
            if (sz[0] && sz[1]) { g_rows = sz[0]; g_cols = sz[1]; }
            DosFreeMem(pv);
        }
    }
    if (g_rows > MAXR) g_rows = MAXR;
    if (g_cols > MAXC) g_cols = MAXC;
}

/* ----------------------------------------------------------- the screen -- */
static UCHAR  g_cell[MAXR * MAXC * 2];
static USHORT g_cr, g_cc;                 /* cursor */
static VIOCURSORINFO g_ci = { 14, 15, 1, 0 };
static int    g_inited;

/* The code page the program's cell bytes are in: the process code page
 * (DosQueryCp, first ULONG = the calling process's -- IBM cp1 "DosQueryCp
 * Parameter - arCP"). A session started by the terminal inherits it
 * (STARTDATA InheritOpt). Unknown code pages fall back to 850. */
static const USHORT *g_cpu;
static ULONG g_cp;
static void cp_init(void)
{
    ULONG cps[4], cb = 0, i;
    g_cp = 0;
    if (DosQueryCp(sizeof cps, cps, &cb) == 0 && cb >= sizeof(ULONG)) g_cp = cps[0];
    for (i = 0; i < sizeof cptab / sizeof cptab[0]; i++)
        if (cptab[i].cp == g_cp) { g_cpu = cptab[i].u; return; }
    for (i = 0; i < sizeof cptab / sizeof cptab[0]; i++)
        if (cptab[i].cp == 850) { g_cpu = cptab[i].u; return; }
}

static void screen_init(void)
{
    ULONG i;
    if (g_inited) return;
    geom_init();
    cp_init();
    for (i = 0; i < (ULONG)MAXR * MAXC; i++) { g_cell[2*i] = ' '; g_cell[2*i+1] = 0x07; }
    g_inited = 1;
}
#define CELL(r,c) (&g_cell[((ULONG)(r) * MAXC + (c)) * 2])

/* --------------------------------------------------------------- output -- */
static char  ob[16384];
static ULONG on;
static int   g_lastattr = -1, g_er = -1, g_ec = -1;   /* what the terminal has */

static void flush(void)
{
    ULONG w, off = 0;
    while (off < on) {
        if (DosWrite(1, ob + off, on - off, &w) || !w) break;
        off += w;
    }
    on = 0;
}
static int   g_mute;                  /* 1: keep the shadow, emit nothing */
static void ob_c(char c) { if (g_mute) return; if (on >= sizeof ob - 8) flush(); ob[on++] = c; }
static void ob_s(const char *s) { while (*s) ob_c(*s++); }
static void ob_n(ULONG v) { char t[12]; int n = fmt_u(t, v), i; for (i = 0; i < n; i++) ob_c(t[i]); }
static void ob_cup(USHORT r, USHORT c)
{
    if (g_er == r && g_ec == c) return;
    ob_c(0x1b); ob_c('['); ob_n(r + 1); ob_c(';'); ob_n(c + 1); ob_c('H');
    g_er = r; g_ec = c;
}
static void ob_attr(UCHAR a)
{
    static const char map[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };   /* CGA -> ANSI */
    if (g_lastattr == a) return;
    ob_c(0x1b); ob_s("[0;");
    ob_n((a & 0x08) ? 90 + map[a & 7] : 30 + map[a & 7]);
    ob_c(';');
    ob_n((a & 0x80) ? 100 + map[(a >> 4) & 7] : 40 + map[(a >> 4) & 7]);
    ob_c('m');
    g_lastattr = a;
}
static const USHORT cp437_low[32] = {
    0x0020, 0x263A, 0x263B, 0x2665, 0x2666, 0x2663, 0x2660, 0x2022,
    0x25D8, 0x25CB, 0x25D9, 0x2642, 0x2640, 0x266A, 0x266B, 0x263C,
    0x25BA, 0x25C4, 0x2195, 0x203C, 0x00B6, 0x00A7, 0x25AC, 0x21A8,
    0x2191, 0x2193, 0x2192, 0x2190, 0x221F, 0x2194, 0x25B2, 0x25BC };
static void ob_glyph(UCHAR ch)
{
    USHORT u;
    if (ch >= 0x20 && ch < 0x7f) { ob_c((char)ch); return; }
    u = ch < 0x20 ? cp437_low[ch] : ch == 0x7f ? 0x2302 : g_cpu[ch - 0x80];
    if (u < 0x80)       ob_c((char)u);
    else if (u < 0x800) { ob_c((char)(0xC0 | (u >> 6))); ob_c((char)(0x80 | (u & 0x3F))); }
    else { ob_c((char)(0xE0 | (u >> 12))); ob_c((char)(0x80 | ((u >> 6) & 0x3F))); ob_c((char)(0x80 | (u & 0x3F))); }
}
/* Send n cells of the shadow, starting at (r,c) and running on to later rows. */
static void paint(USHORT r, USHORT c, ULONG n)
{
    while (n-- && r < g_rows) {
        UCHAR *p = CELL(r, c);
        ob_cup(r, c);
        ob_attr(p[1]);
        ob_glyph(p[0]);
        g_ec++;
        if (++c >= g_cols) { c = 0; r++; g_er = g_ec = -1; }   /* let the next cup decide */
    }
}
static void paint_rect(USHORT t, USHORT l, USHORT b, USHORT rr)
{
    USHORT r;
    if (b >= g_rows) b = g_rows - 1;
    if (rr >= g_cols) rr = g_cols - 1;
    for (r = t; r <= b; r++) paint(r, l, rr - l + 1);
}
/* Two output modes, so that the shell's screen comes back after a full-screen
 * program.
 *
 * STREAM (the start): VioWrtTTY text -- the way a command-line tool prints --
 * goes out as a byte stream at the terminal's own cursor, on the shell's
 * screen, and stays there afterwards, exactly as if it had used DosWrite.
 * Calls that ADDRESS the screen (positioned writes, scrolls, VioSetCurPos) are
 * applied to the shadow but not sent (g_pending): a stream program has no
 * idea where on the terminal it is, so "row 0" would overwrite the shell's
 * screen. CMD.EXE does exactly that at startup -- ScrollUp row 0, then
 * WrtCharStrAtt its "OS/2  Ctrl+Esc = Window List" banner at (0,0), then
 * SetCurPos(1,0) (traced) -- and then prints everything else
 * with DosWrite. The one positioned call that does have a stream meaning is a
 * whole-screen clear (`cls`), which is sent as CSI H CSI 2J.
 *
 * FULL-SCREEN: the first KBD read (KbdCharIn/KbdPeek) by a process that has
 * addressed the screen switches the terminal to its alternate screen (xterm
 * CSI ?1049h) and paints the whole shadow; from then on every call is painted
 * with absolute cursor moves. When the process ends, its exit-list routine
 * switches back (CSI ?1049l): the shell's screen and scrollback reappear as
 * they were, as after vim or less. The shared depth in the host block ([6])
 * makes a VIO program started FROM a VIO program leave the alternate screen
 * only when the outermost one ends. */
static int g_full, g_pending, g_shown = -1;
static void enter_full(void);

/* After every call: put the terminal's cursor where the program's is. */
static void finish(void)
{
    int vis = (short)g_ci.attr != -1;
    if (g_full) {
        ob_cup(g_cr, g_cc);
        if (vis != g_shown) { ob_s(vis ? "\x1b[?25h" : "\x1b[?25l"); g_shown = vis; }
        /* the program's own DosWrite output (CMD prints that way) must not
         * inherit the last cell's colours */
        if (g_lastattr != -1) { ob_s("\x1b[0m"); g_lastattr = -1; }
    }
    flush();
}
/* Clamp a (row,col) + count to the screen; returns the usable count. */
static ULONG clampn(USHORT r, USHORT c, ULONG n)
{
    ULONG left;
    if (r >= g_rows || c >= g_cols) return 0;
    left = (ULONG)(g_rows - r) * g_cols - c;
    return n < left ? n : left;
}
static void advance(USHORT *r, USHORT *c)
{
    if (++*c >= g_cols) { *c = 0; ++*r; }
}

static void scroll(USHORT idx, P_SCROLL *p)
{
    USHORT t = p->top, l = p->left, b = p->bot, rr = p->right, n = p->lines, r, c;
    UCHAR fc = ' ', fa = 0x07;
    if (p->pcell) { fc = p->pcell[0]; fa = p->pcell[1]; }
    if (b >= g_rows) b = g_rows - 1;
    if (rr >= g_cols) rr = g_cols - 1;
    if (t > b || l > rr) return;
    for (r = t; r <= b; r++)
        for (c = l; c <= rr; c++) {
            int sr = r, sc = c;
            if (idx == I_SCROLLUP) sr = r + n; else if (idx == I_SCROLLDN) sr = r - n;
            else if (idx == I_SCROLLLF) sc = c + n; else sc = c - n;
            /* walk in the direction that never reads an already-moved cell */
            (void)sr; (void)sc;
        }
    if (idx == I_SCROLLUP)
        for (r = t; r <= b; r++) for (c = l; c <= rr; c++) {
            UCHAR *d = CELL(r, c);
            if ((ULONG)r + n <= b) { UCHAR *s = CELL(r + n, c); d[0] = s[0]; d[1] = s[1]; }
            else { d[0] = fc; d[1] = fa; }
        }
    else if (idx == I_SCROLLDN)
        for (r = b + 1; r-- > t; ) for (c = l; c <= rr; c++) {
            UCHAR *d = CELL(r, c);
            if (r >= t + n && n <= b - t) { UCHAR *s = CELL(r - n, c); d[0] = s[0]; d[1] = s[1]; }
            else { d[0] = fc; d[1] = fa; }
        }
    else if (idx == I_SCROLLLF)
        for (r = t; r <= b; r++) for (c = l; c <= rr; c++) {
            UCHAR *d = CELL(r, c);
            if ((ULONG)c + n <= rr) { UCHAR *s = CELL(r, c + n); d[0] = s[0]; d[1] = s[1]; }
            else { d[0] = fc; d[1] = fa; }
        }
    else
        for (r = t; r <= b; r++) for (c = rr + 1; c-- > l; ) {
            UCHAR *d = CELL(r, c);
            if (c >= l + n && n <= rr - l) { UCHAR *s = CELL(r, c - n); d[0] = s[0]; d[1] = s[1]; }
            else { d[0] = fc; d[1] = fa; }
        }
    paint_rect(t, l, b, rr);
}

static void tty(UCHAR *p, USHORT n)
{
    USHORT i;
    for (i = 0; i < n; i++) {
        UCHAR ch = p[i];
        if (ch == '\r') g_cc = 0;
        else if (ch == '\n') g_cr++;
        else if (ch == '\b') { if (g_cc) g_cc--; }
        else if (ch == 7) { ob_c(7); }
        else if (ch == '\t') { g_cc = (USHORT)((g_cc + 8) & ~7); if (g_cc >= g_cols) { g_cc = 0; g_cr++; } }
        else {
            UCHAR *d = CELL(g_cr, g_cc);
            d[0] = ch;
            paint(g_cr, g_cc, 1);
            advance(&g_cr, &g_cc);
        }
        if (g_cr >= g_rows) {
            P_SCROLL s; s.pcell = 0; s.lines = 1; s.top = 0; s.left = 0;
            s.bot = g_rows - 1; s.right = g_cols - 1;
            scroll(I_SCROLLUP, &s);
            g_cr = g_rows - 1;
        }
    }
}

/* VioWrtTTY in STREAM mode: bytes at the terminal's cursor. ESC passes
 * through (VIO's WrtTTY honours ANSI sequences; so does the terminal), the
 * usual controls keep their meaning, everything else is a glyph. */
static void stream_tty(UCHAR *p, USHORT n)
{
    USHORT i;
    for (i = 0; i < n; i++) {
        UCHAR ch = p[i];
        if (ch == 0x1b || ch == '\r' || ch == '\n' || ch == '\b' || ch == '\t' || ch == 7)
            ob_c((char)ch);
        else
            ob_glyph(ch);
    }
}

/* ------------------------------------------------------------ VIO entry -- */
ULONG __cdecl vh_vio(VIOFRAME *f)
{
    void  *pp = &f->hvio;
    ULONG  rc = 0, n, i;
    USHORT r, c;

    screen_init();
    trace_call("vio", f->index, &f->hvio, 8);

    switch (f->index) {                     /* these address the screen */
    case I_SCROLLUP: case I_SCROLLDN:
        if (!g_full) {                      /* `cls` has a stream meaning */
            P_SCROLL *p = (P_SCROLL *)pp;
            if (p->top == 0 && p->left == 0 && p->bot >= g_rows - 1 &&
                p->right >= g_cols - 1 && p->lines >= g_rows) {
                g_mute = 1; scroll(f->index, p); g_mute = 0;
                g_cr = g_cc = 0;
                ob_s("\x1b[0m\x1b[H\x1b[2J");
                flush();
                return 0;
            }
        }
        /* fall through */
    case I_SETCURPOS: case I_WRTNCHAR: case I_WRTNATTR: case I_WRTNCELL:
    case I_WRTCHARSTR: case I_WRTCHARSTRATT: case I_WRTCELLSTR:
    case I_SCROLLLF: case I_SCROLLRT:
        if (!g_full) { g_pending = 1; g_mute = 1; }
    }

    switch (f->index) {
    case I_GETMODE: {
        VIOMODEINFO *mi = ((P_MODE *)pp)->pmi;
        USHORT cb = mi->cb;
        VIOMODEINFO m;
        UCHAR *s = (UCHAR *)&m, *d = (UCHAR *)mi;
        m.cb = cb; m.fbType = 1; m.color = COLORS_16;
        m.col = g_cols; m.row = g_rows; m.hres = g_cols * 8; m.vres = g_rows * 16;
        m.fmt_ID = 0; m.attrib = 1; m.buf_addr = 0xB8000UL;
        m.buf_length = m.full_length = m.partial_length = (ULONG)g_rows * g_cols * 2;
        m.ext_data_addr = 0;
        if (cb > sizeof m) cb = sizeof m;
        for (i = 2; i < cb; i++) d[i] = s[i];      /* cb itself is the caller's */
        return 0;
    }
    case I_SETMODE:     return 0;                   /* the grid is the terminal's */
    case I_GETCURPOS: {
        P_GETCURPOS *p = pp;
        *p->prow = g_cr; *p->pcol = g_cc;
        return 0;
    }
    case I_SETCURPOS: {
        P_SETCURPOS *p = pp;
        if (p->row >= g_rows || p->col >= g_cols) { g_mute = 0; return ERROR_VIO_ROW; }
        g_cr = p->row; g_cc = p->col;
        break;
    }
    case I_GETCURTYPE: *((P_CURTYPE *)pp)->pci = g_ci; return 0;
    case I_SETCURTYPE: g_ci = *((P_CURTYPE *)pp)->pci; break;
    case I_READCELLSTR:
    case I_READCHARSTR: {
        P_READ *p = pp;
        int cells = f->index == I_READCELLSTR;
        USHORT want = *p->pcb, got = 0;
        r = p->row; c = p->col;
        while (got < want && r < g_rows) {
            UCHAR *s = CELL(r, c);
            p->p[got++] = s[0];
            if (cells && got < want) p->p[got++] = s[1];
            advance(&r, &c);
        }
        *p->pcb = got;
        return 0;
    }
    case I_WRTCHARSTR: case I_WRTCELLSTR: {
        P_WRTN *p = pp;
        int cells = f->index == I_WRTCELLSTR;
        n = clampn(p->row, p->col, cells ? p->n / 2 : p->n);
        r = p->row; c = p->col;
        for (i = 0; i < n; i++) {
            UCHAR *d = CELL(r, c);
            if (cells) { d[0] = p->p[2*i]; d[1] = p->p[2*i+1]; } else d[0] = p->p[i];
            advance(&r, &c);
        }
        paint(p->row, p->col, n);
        break;
    }
    case I_WRTCHARSTRATT: {
        P_WRTATT *p = pp;
        UCHAR a = p->pattr[0];
        n = clampn(p->row, p->col, p->n);
        r = p->row; c = p->col;
        for (i = 0; i < n; i++) { UCHAR *d = CELL(r, c); d[0] = p->p[i]; d[1] = a; advance(&r, &c); }
        paint(p->row, p->col, n);
        break;
    }
    case I_WRTNCHAR: case I_WRTNATTR: case I_WRTNCELL: {
        P_WRTN *p = pp;
        n = clampn(p->row, p->col, p->n);
        r = p->row; c = p->col;
        for (i = 0; i < n; i++) {
            UCHAR *d = CELL(r, c);
            if (f->index == I_WRTNCHAR) d[0] = p->p[0];
            else if (f->index == I_WRTNATTR) d[1] = p->p[0];
            else { d[0] = p->p[0]; d[1] = p->p[1]; }
            advance(&r, &c);
        }
        paint(p->row, p->col, n);
        break;
    }
    case I_WRTTTY: { P_TTY *p = pp; if (g_full) tty(p->p, p->n); else stream_tty(p->p, p->n); break; }
    case I_SCROLLUP: case I_SCROLLDN: case I_SCROLLLF: case I_SCROLLRT:
        scroll(f->index, (P_SCROLL *)pp);
        break;
    case I_SCRLOCK:   { P_SCRLOCK *p = pp; if (p->pnot) *p->pnot = 0; return 0; }
    case I_SCRUNLOCK: return 0;
    default:          g_mute = 0; return (ULONG)-1;   /* not ours: base subsystem */
    }
    g_mute = 0;
    finish();
    return rc;
}

/* ------------------------------------------------------- host contract -- */
/* The host (ptyhost) publishes, per pty, a small shared block named by
 * PMTVIO_ID: [0] rows, [1] cols (the pty's size, kept current), [2] the number
 * of processes that currently want RAW keys. A VIO program reads keys one at a
 * time, but the pty is in canonical mode while a shell runs a command -- keys
 * would arrive only at Enter, echoed. So the first KBD read of a process
 * increments [2] and its exit decrements it; the host switches the pty to raw
 * while [2] > 0 and restores the shell's settings when it drops to 0. */
static volatile USHORT *g_host;          /* mapped block, or 0 without a host */
static HMTX  g_hostmtx;
static int   g_hostdone, g_wantraw;

static void host_open(void)
{
    PSZ id = 0; char nm[80]; int i = 0, k; PVOID pv = 0;
    const char *pre = "\\SHAREMEM\\PMTVIO\\";
    if (g_hostdone) return;
    g_hostdone = 1;
    if (DosScanEnv((PSZ)"PMTVIO_ID", &id) || !id) return;
    for (k = 0; pre[k]; k++) nm[i++] = pre[k];
    for (k = 0; id[k] && i < 70; k++) nm[i++] = id[k];
    nm[i] = 0;
    if (DosGetNamedSharedMem(&pv, (PSZ)nm, PAG_READ | PAG_WRITE)) return;
    i = 0; pre = "\\SEM32\\PMTVIO\\";
    for (k = 0; pre[k]; k++) nm[i++] = pre[k];
    for (k = 0; id[k] && i < 70; k++) nm[i++] = id[k];
    nm[i] = 0;
    if (DosOpenMutexSem((PSZ)nm, &g_hostmtx)) { DosFreeMem(pv); return; }
    g_host = (volatile USHORT *)pv;
}
static void host_raw(int delta)
{
    if (!g_host) return;
    DosRequestMutexSem(g_hostmtx, 2000);
    if (delta > 0 || g_host[2]) g_host[2] = (USHORT)(g_host[2] + delta);
    DosReleaseMutexSem(g_hostmtx);
}
/* [6]: how many processes of this session are in FULL-SCREEN mode. Returns
 * the count before the change (or -1 without a host). */
static int host_full(int delta)
{
    int was;
    if (!g_host) return -1;
    DosRequestMutexSem(g_hostmtx, 2000);
    was = g_host[6];
    if (delta > 0 || was) g_host[6] = (USHORT)(was + delta);
    DosReleaseMutexSem(g_hostmtx);
    return was;
}
/* The last raw-wanting process must not finish exiting before the host
 * has put the shell's termios back. The shell is notified of our exit only
 * after this exit list returns; had we left while the pty was still raw, bash
 * could save that state as its own and re-apply it before every command
 * (prompt and typing then stop echoing). The host polls every 30 ms and
 * reports what it has applied in [8]; wait for it, bounded. Only while the
 * host still runs ([4] == 1) -- otherwise nobody would ever clear [8]. */
static void host_wait_cooked(void)
{
    int i;
    if (!g_host) return;
    for (i = 0; i < 100 && g_host[2] == 0 && g_host[8] && g_host[4] == 1; i++)
        DosSleep(10);
}
static VOID APIENTRY on_exit(ULONG why)
{
    (void)why;
    if (g_wantraw) { g_wantraw = 0; host_raw(-1); host_wait_cooked(); }
    if (g_full) {
        g_full = 0;
        ob_s("\x1b[0m");
        if (host_full(-1) <= 1) ob_s("\x1b[?1049l");   /* outermost: back to the shell */
        g_shown = -1;
    }
    if (g_shown == 0) ob_s("\x1b[?25h");               /* never leave the cursor hidden */
    flush();
    DosExitList(EXLST_EXIT, 0);
}
static int g_exithook;
static void exit_hook(void)
{
    if (g_exithook) return;
    g_exithook = 1;
    host_open();
    DosExitList(EXLST_ADD | 0x0000A000, (PFNEXITLIST)on_exit);
}
static void enter_full(void)
{
    if (g_full) return;
    exit_hook();
    g_full = 1;
    if (host_full(+1) <= 0) ob_s("\x1b[?1049h");       /* outermost: alternate screen */
    ob_s("\x1b[0m\x1b[H\x1b[2J");
    g_er = g_ec = -1; g_lastattr = -1;
    paint_rect(0, 0, g_rows - 1, g_cols - 1);           /* what the shadow already holds */
}

/* ------------------------------------------------------------- key input -- */
/* A reader thread moves bytes from handle 0 into a ring; KbdCharIn/KbdPeek
 * decode them. Handle 0 is whatever the shell gave the program -- for a program
 * a kLIBC shell started, the pipe its relay thread feeds from the pty. */
static UCHAR  kq[4096];
static volatile ULONG kq_h, kq_t;
static HEV    kq_ev;
static int    kq_started, kq_eof;

static void APIENTRY kq_reader(ULONG a)
{
    UCHAR b[256]; ULONG got, i;
    (void)a;
    for (;;) {
        if (DosRead(0, b, sizeof b, &got) || !got) { kq_eof = 1; DosPostEventSem(kq_ev); return; }
        for (i = 0; i < got; i++) {
            ULONG nt = (kq_t + 1) % sizeof kq;
            if (nt == kq_h) break;                        /* full: drop */
            kq[kq_t] = b[i]; kq_t = nt;
        }
        DosPostEventSem(kq_ev);
    }
}
static void kq_start(void)
{
    TID tid;
    if (kq_started) return;
    kq_started = 1;
    exit_hook();
    if (!g_wantraw) { g_wantraw = 1; host_raw(+1); }
    DosCreateEventSem(0, &kq_ev, 0, FALSE);
    DosCreateThread(&tid, kq_reader, 0, CREATE_READY | STACK_COMMITTED, 16384);
}
static ULONG kq_count(void) { return (kq_t + sizeof kq - kq_h) % sizeof kq; }
static UCHAR kq_at(ULONG i) { return kq[(kq_h + i) % sizeof kq]; }

/* Wait up to ms for the queue to hold more than n bytes. */
static int kq_wait_more(ULONG n, ULONG ms)
{
    ULONG posts;
    while (kq_count() <= n) {
        if (kq_eof) return 0;
        DosResetEventSem(kq_ev, &posts);
        if (kq_count() > n) break;
        if (DosWaitEventSem(kq_ev, ms) == ERROR_TIMEOUT) return kq_count() > n;
    }
    return 1;
}

static const UCHAR ascii_scan[128] = {        /* US layout, for apps that look at chScan */
 0,0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x0E,0x0F,0x24,0x25,0x26,0x1C,0x31,0x18,
 0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C,0x01,0x2B,0x1B,0x07,0x0C,
 0x39,0x02,0x28,0x04,0x05,0x06,0x08,0x28,0x0A,0x0B,0x09,0x0D,0x33,0x0C,0x34,0x35,
 0x0B,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x27,0x27,0x33,0x0D,0x34,0x35,
 0x03,0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,
 0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C,0x1A,0x2B,0x1B,0x07,0x0C,
 0x29,0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,
 0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C,0x1A,0x2B,0x1B,0x29,0x0E };

/* Decode one key from the head of the queue. Returns the bytes it spans (0 =
 * incomplete, wait for more). xterm-style sequences, as pmterminal sends them:
 *   CSI A..D H F          cursor keys, Home, End       CSI 1;m A  with modifiers
 *   CSI n ~               Ins Del PgUp PgDn F5..F12    CSI n;m ~  with modifiers
 *   SS3 P..S / CSI P..S   F1..F4                       CSI 1;m P  with modifiers
 *   CSI Z                 Shift+Tab
 * xterm's modifier parameter m is 1 + (Shift 1 | Alt 2 | Ctrl 4). The scan codes
 * for modified keys are the OS/2 KbdCharIn extended codes as emx's
 * <sys/kbdscan.h> lists them (K_CTRL_RIGHT 0x74, K_SHIFT_F1 0x54, ...); the
 * modifier state also goes to fsState (KBDSTF_* in bsesub.h). */
static UCHAR mod_scan(UCHAR scan, int shift, int ctrl, int alt)
{
    static const UCHAR nav[10]  = {0x47,0x48,0x49,0x4B,0x4D,0x4F,0x50,0x51,0x52,0x53};
    static const UCHAR ctl[10]  = {0x77,0x8D,0x84,0x73,0x74,0x75,0x91,0x76,0x92,0x93};
    static const UCHAR alts[10] = {0x97,0x98,0x99,0x9B,0x9D,0x9F,0xA0,0xA1,0xA2,0xA3};
    int i;
    if (scan >= 0x3B && scan <= 0x44)                     /* F1..F10 */
        return (UCHAR)(alt ? scan + 0x2D : ctrl ? scan + 0x23 : shift ? scan + 0x19 : scan);
    if (scan == 0x85 || scan == 0x86)                     /* F11, F12 */
        return (UCHAR)(alt ? scan + 6 : ctrl ? scan + 4 : shift ? scan + 2 : scan);
    for (i = 0; i < 10; i++)
        if (nav[i] == scan)
            return alt ? alts[i] : ctrl ? ctl[i] : scan;  /* Shift: same scan + state */
    return scan;
}
static int is_fkey_scan(UCHAR scan)
{
    return (scan >= 0x3B && scan <= 0x44) || (scan >= 0x54 && scan <= 0x71)
        || (scan >= 0x85 && scan <= 0x8C);
}

static ULONG decode(KBDKEYINFO *k, int final)
{
    ULONG n = kq_count(), i, np = 0, p[2] = {0, 0};
    UCHAR c0, c1, fin = 0;
    int mod, shift, ctrl, alt;
    static const struct { UCHAR fin; UCHAR scan; } csi[] = {
        {'A',0x48},{'B',0x50},{'C',0x4D},{'D',0x4B},{'H',0x47},{'F',0x4F} };
    static const struct { UCHAR num; UCHAR scan; } tilde[] = {
        {1,0x47},{2,0x52},{3,0x53},{4,0x4F},{5,0x49},{6,0x51},{7,0x47},{8,0x4F},
        {11,0x3B},{12,0x3C},{13,0x3D},{14,0x3E},{15,0x3F},{17,0x40},{18,0x41},
        {19,0x42},{20,0x43},{21,0x44},{23,0x85},{24,0x86} };
    k->chChar = 0; k->chScan = 0; k->fbStatus = KBDTRF_FINAL_CHAR_IN;
    k->bNlsShift = 0; k->fsState = 0; k->time = 0;
    if (!n) return 0;
    c0 = kq_at(0);
    if (c0 != 0x1b) {
        k->chChar = c0 == '\n' ? '\r' : c0;
        k->chScan = c0 < 128 ? ascii_scan[c0] : 0;
        return 1;
    }
    if (n < 2) { if (!final) return 0; k->chChar = 0x1b; k->chScan = 0x01; return 1; }
    c1 = kq_at(1);
    if (c1 != '[' && c1 != 'O') { k->chChar = 0x1b; k->chScan = 0x01; return 1; }  /* Alt-x: ESC first */
    for (i = 2; i < n; i++) {
        UCHAR c = kq_at(i);
        if (c >= '0' && c <= '9') { if (np < 2) p[np] = p[np] * 10 + (c - '0'); continue; }
        if (c == ';') { np++; continue; }
        fin = c; break;
    }
    if (!fin) { if (!final) return 0; k->chChar = 0x1b; k->chScan = 0x01; return 1; }
    mod = (np >= 1 && p[1] >= 2) ? (int)p[1] - 1 : 0;
    shift = mod & 1; alt = mod & 2; ctrl = mod & 4;
    k->chChar = 0xE0; k->fbStatus |= 0x02;               /* bit 1: extended key code */
    if (fin == '~') {
        for (n = 0; n < sizeof tilde / sizeof tilde[0]; n++)
            if (tilde[n].num == p[0]) { k->chScan = tilde[n].scan; break; }
    } else if (fin >= 'P' && fin <= 'S') {               /* SS3 P..S, or CSI 1;m P..S */
        k->chScan = (UCHAR)(0x3B + (fin - 'P'));
    } else if (fin == 'Z' && c1 == '[') {                /* Shift+Tab */
        k->chScan = 0x0F; shift = 1;
    } else {
        for (n = 0; n < sizeof csi / sizeof csi[0]; n++)
            if (csi[n].fin == fin) { k->chScan = csi[n].scan; break; }
    }
    if (k->chScan) k->chScan = mod_scan(k->chScan, shift, ctrl, alt);
    if (shift) k->fsState |= KBDSTF_LEFTSHIFT;
    if (ctrl)  k->fsState |= KBDSTF_CONTROL;
    if (alt)   k->fsState |= KBDSTF_ALT;
    if (is_fkey_scan(k->chScan) || k->chScan == 0x0F || alt) k->chChar = 0;
    return i + 1;
}

static KBDINFO g_ki = { sizeof(KBDINFO), KEYBOARD_ECHO_ON | KEYBOARD_ASCII_MODE, 0x0D, 0, 0 };

#pragma pack(2)
typedef struct { HKBD h; USHORT fwait; KBDKEYINFO *_Seg16 pk; } P_CHARIN;
typedef struct { HKBD h; KBDKEYINFO *_Seg16 pk; }               P_PEEK;
typedef struct { HKBD h; KBDINFO *_Seg16 pi; }                  P_STATUS;
#pragma pack()

/* ------------------------------------------------------------ KBD entry -- */
/* Frame measured with a probe: identical in shape
 * to the VIO frame, KbdCharIn included (it arrives by its dedicated path with
 * index 0). Index = the KR_* bit number: 0 CharIn, 1 Peek, 2 FlushBuffer,
 * 3 GetStatus, 4 SetStatus. */
ULONG __cdecl vh_kbd(VIOFRAME *f)
{
    void *pp = &f->hvio;
    KBDKEYINFO k;
    ULONG used;
    trace_call("kbd", f->index, &f->hvio, 6);
    switch (f->index) {
    case 0: case 1: {                                   /* CharIn, Peek */
        KBDKEYINFO *_Seg16 out = f->index == 0 ? ((P_CHARIN *)pp)->pk : ((P_PEEK *)pp)->pk;
        int wait = f->index == 0 && ((P_CHARIN *)pp)->fwait == IO_WAIT;
        if (g_pending && !g_full) { enter_full(); finish(); }   /* an interactive screen */
        kq_start();
        for (;;) {
            used = decode(&k, 0);
            if (!used && kq_count() && !kq_wait_more(kq_count(), 60))
                used = decode(&k, 1);                   /* a lone ESC is ESC */
            if (used || !wait) break;
            if (!kq_wait_more(0, SEM_INDEFINITE_WAIT)) return ERROR_KBD_DETACHED;
        }
        if (!used) {                                    /* nothing: status 0 */
            k.chChar = k.chScan = k.fbStatus = 0;
            *out = k;
            return 0;
        }
        *out = k;
        if (f->index == 0) kq_h = (kq_h + used) % sizeof kq;
        return 0;
    }
    case 2: kq_h = kq_t; return 0;                      /* FlushBuffer */
    case 3: {                                           /* GetStatus */
        KBDINFO *_Seg16 pi = ((P_STATUS *)pp)->pi;
        *pi = g_ki;
        return 0;
    }
    case 4: {                                           /* SetStatus: keep, nothing to do */
        KBDINFO *_Seg16 pi = ((P_STATUS *)pp)->pi;
        if (pi->fsMask & (KEYBOARD_ECHO_ON | KEYBOARD_ECHO_OFF | KEYBOARD_BINARY_MODE | KEYBOARD_ASCII_MODE))
            g_ki.fsMask = pi->fsMask;
        return 0;
    }
    default: return (ULONG)-1;
    }
}
