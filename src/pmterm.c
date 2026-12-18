/*
 * pmterm.c -- pmterminal, a Presentation Manager terminal.
 *
 * VT bytes -> libvterm (xterm-class VT state machine) -> our glyph+RGB CELL
 * model -> GPI paint. libvterm (MIT licence) supplies the alternate screen, OSC
 * window titles, full SGR and application-cursor-aware key encoding, so most
 * terminal features land on a callback instead of hand-rolled parser work.
 *
 * ARCHITECTURE (TermSession / TermView split)
 * -------------------------------------------
 *   TermSession -- ONE per tab. Owns the backend and the model: the pty
 *     (master/slave), the shell child, the reader thread, the libvterm instance
 *     + screen, the cell buffer, geometry/cursor, and the window title. No GPI.
 *   TermView -- the (single, shared) PM window. Owns the on-screen surface: the
 *     client HWND, the frame HWND (for the title bar), and the double-buffer.
 *     Displays exactly ONE session at a time (`cur`); a background session keeps
 *     parsing into its own cells but does not paint.
 *
 * There is one session per view; the `sessions[]`/`sel` list is where tabs
 * would attach.
 *
 * SCROLLBACK: each session owns a ring of lines that
 * libvterm pushed off the top of the PRIMARY screen (sb_pushline), stored as CELLs.
 * `sb_view` says how far back the view is scrolled (0 = live). The view draws the
 * top `sb_view` rows from the ring and the rest from the live screen, hides the
 * cursor while scrolled back, and mirrors the state into the frame's vertical
 * scroll bar (FCF_VERTSCROLL / WM_VSCROLL). Shift+PgUp/PgDn page, Shift+Home/End
 * jump; any keystroke or new output snaps back to the bottom; the alt-screen never
 * scrolls (libvterm only pushes primary-buffer rows, and the chords pass through
 * to the application there). sb_popline hands lines back when the window grows.
 *
 * Build: gcc -Zomf against the pty-enabled LIBC Next, linking libvterm.a; the
 * resources are bound with wrc or rc.
 */
#define INCL_WIN
#define INCL_WINCLIPBOARD        /* WinOpenClipbrd/WinSetClipbrdData   */
#define INCL_WINMENUS            /* MM_INSERTITEM/WinCheckMenuItem*/
#define INCL_WINSTDFONT          /* WinFontDlg / FONTDLG   */
#define INCL_WINSTDBOOK          /* WC_NOTEBOOK / BKM_* */
#define INCL_WINDIALOGS          /* WinLoadDlg/WinProcessDlg/WinDismissDlg  */
#define INCL_WINENTRYFIELDS      /* EM_* entry fields (prefs)               */
#define INCL_WINLISTBOXES        /* LM_* colour listbox                     */
#define INCL_WINBUTTONS          /* BM_* radio/check buttons                */
#define INCL_WINSHELLDATA        /* Prf* (persist scheme/font settings)          */
#define INCL_GPI
#define INCL_GPIBITMAPS          /* GpiCreateBitmap, GpiBitBlt, back-buffer     */
#define INCL_DEV                 /* DevOpenDC (memory device context)           */
#define INCL_DOSPROCESS          /* DosWaitThread, TID (reader-thread join)     */
#define INCL_DOSMEMMGR           /* DosAllocSharedMem (giveable clipboard text) */
#define INCL_DOSSESMGR           /* DosStartSession/STARTDATA (VIO host)     */
#define INCL_DOSERRORS           /* NO_ERROR and the ERROR_* the VIO host tests */
#define INCL_DOSSEMAPHORES       /* VIO host contract mutex                */
#define INCL_DOSMODULEMGR        /* DosLoadModule/DosQueryProcAddr: AMouse; DosQueryModuleName */
#include <os2.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>          /* read/write/close/dup/dup2              */
#include <fcntl.h>           /* FD_CLOEXEC                             */
#include <errno.h>           /* EINTR/EAGAIN in the reader */
#include <termios.h>         /* struct winsize                         */
#include <sys/ioctl.h>       /* ioctl, TIOCSWINSZ                      */
#include <sys/select.h>      /* select, fd_set (bounded reader)        */
#include <sys/time.h>        /* struct timeval                         */
#include <signal.h>          /* kill, SIGWINCH                         */
#include <sys/wait.h>        /* waitpid: the shell exiting closes the window */
#include <process.h>         /* _beginthread, spawnl                   */
#include <pty.h>             /* openpty (LIBC Next)                    */
#include <pwd.h>             /* getpwnam -- the user's login shell      */
#include "vterm.h"
#include "prefres.h"          /* prefs-notebook resource IDs  */
#include "cp850.h"            /* CP850 bytes <-> Unicode            */


/* Reader thread -> window: a chunk of pty output ready to parse. mp1 = a malloc'd
 * RDR_CHUNK (window frees it) carrying the owning session; mp2 = length. */
#define WM_APP_DATA  (WM_USER + 1)
/* Reader thread -> window: the session's shell has exited and its last output
 * has been posted (WM_APP_DATA is ordered before this). mp1 = the session. */
#define WM_APP_CHILDEXIT (WM_USER + 4)
#define INI_APP "pmterminal"     /* OS2.INI application name for all settings */

/* Drains queued master-side output when the pty was full. Runs only while
 * something is actually queued -- started when a write cannot complete, stopped
 * as soon as the queue empties, so an idle terminal keeps no timer. */
/* Posted to fit the frame to the grid once the first WM_SIZE has finished.
 * Resizing the FRAME from inside the CLIENT's own WM_SIZE does not take -- the
 * size change is already in progress and the nested WinSetWindowPos is dropped,
 * which is why the opening window stayed at the pre-font guess. */
#define WM_APP_FIT   (WM_USER + 2)

/* Posted, never called inline: the offer is a MODAL dialog and the shell is still
 * being set up when the gap is noticed. Running a message loop from inside that
 * is asking for trouble. */
#define WM_APP_OFFERRC (WM_USER + 3)

#define IDT_DRAIN      1
#define DRAIN_MS      40
#define WR_BACKLOG_MAX (256 * 1024)   /* refuse rather than grow without bound */

/* ------- cell model ---------------------------------------------------------- */
#define MAXCOLS 240
#define MAXROWS 120
#define CELLW   9
#define CELLH   16
#define MAX_TABS 16              /* sessions a single view can host (tab seam)   */
#define SB_LINES 1000            /* default scrollback lines per session (the     */
                                 /* Preferences dialog can change it)              */
#define IDM_SCHEME_BASE 0x9100   /* menu ids: +i for colour scheme i               */
#define IDM_BOLD_BRIGHT 0x9200   /* the "Bold as bright" toggle item               */
#define IDM_MENUBAR     0x9300   /* "Menu bar" show/hide toggle (in the system menu)*/
#define IDM_TERMINAL    0x9301   /* the action-bar "Terminal" top-level item        */
#define IDM_FONT        0x9302   /* the "Font..." item (opens WinFontDlg)           */
#define IDM_FONT_DEFAULT 0x9303  /* "Default font" -- restore the 9x16 DOS cell     */
#define IDM_COPYSEL     0x9304   /* "Copy on select" toggle              */
#define IDM_FIND        0x9305   /* "Find..." -- scrollback search       */
#define IDM_NEWWIN      0x9306   /* "New window" -- spawn another instance*/
#define IDM_PREFS       0x9307   /* "Preferences..." -- the settings notebook  */
/* Menu structure follows xfce4-terminal's: File / Edit / View / Terminal / Help.
 * Ids 0x9310+ are the commands that menu shape asks for. There are no tabs yet,
 * so xfce's tab items and its Tabs menu are absent. */
#define IDM_FILE        0x9310   /* top-level: File                                 */
#define IDM_EDIT        0x9311   /* top-level: Edit                                 */
#define IDM_VIEW        0x9312   /* top-level: View                                 */
#define IDM_HELP        0x9313   /* top-level: Help                                 */
#define IDM_CLOSEWIN    0x9314   /* File > Close Window                              */
#define IDM_COPY        0x9315   /* Edit > Copy      (was Ctrl+Ins only)             */
#define IDM_PASTE       0x9316   /* Edit > Paste     (was Shift+Ins only)            */
#define IDM_SELECTALL   0x9317   /* Edit > Select All                                */
#define IDM_ZOOM_IN     0x9318   /* View > Zoom In                                   */
#define IDM_ZOOM_OUT    0x9319   /* View > Zoom Out                                  */
#define IDM_ZOOM_RESET  0x931A   /* View > Normal Size                               */
#define IDM_FINDNEXT    0x931B   /* Terminal > Find Next (was F3 only)               */
#define IDM_RESET       0x931C   /* Terminal > Reset                                 */
#define IDM_RESET_CLEAR 0x931D   /* Terminal > Clear Scrollback and Reset            */
#define IDM_ABOUT       0x931E   /* Help > About                                     */
#define IDM_SETTITLE    0x931F   /* Terminal > Set Title...                          */
#define IDM_ENCODING    0x9320   /* Terminal > Character Encoding (submenu)          */
#define IDM_ENC_AUTO    0x9321   /*   ... > Auto-detect                              */
#define IDM_ENC_UTF8    0x9322   /*   ... > UTF-8                                    */
#define IDM_ENC_CP850   0x9323   /*   ... > OS/2 CP850                               */
#define IDM_MKRC        0x9324   /* Terminal > Create ~/.bashrc...                   */

/* How to read the bytes a program sends.
 *
 * ENC_AUTO is the default, and it exists because a single bash session mixes both
 * kinds: bash and ported Unix software send UTF-8, while ping/ifconfig/CMD.EXE and
 * the rest of the OS/2 command-line tools send CP850. A per-session setting cannot
 * be right for both at once, so AUTO decides per sequence -- valid UTF-8 is taken
 * as UTF-8, and a byte that cannot begin or continue one is taken as CP850. The
 * two explicit modes are there for when that guess is wrong, which it can be: a
 * CP850 pair like 0xC3 0xA9 ("|-" then "r") is also a legal UTF-8 e-acute, and
 * nothing in the byte stream says which was meant. */
#define ENC_AUTO   0
#define ENC_UTF8   1
#define ENC_CP850  2

/* GPI code page 1208 is UTF-8: a logical font created with it takes UTF-8 bytes
 * straight from GpiCharStringAt. Whether a given font really honours it is
 * measured, never assumed -- see font_draws_utf8(). */
#define PMT_CP_UTF8  1208

/* One rendered cell. fg/bg each carry EITHER a palette index (0..255) OR a
 * 24-bit RGB literal, self-describing via the COL_* macros -- so 16-colour cells
 * still recolour on a scheme switch while 256/truecolour cells hold absolute RGB
 *. */
/* `ch` is a UNICODE CODEPOINT, not a drawable byte. The model stays encoding-
 * independent and the VIEW decides how to render it (glyph_bytes), so the same
 * cell can go to a UTF-8 font, a CP850 font or the clipboard without any of them
 * having to agree. Widening this from UCHAR was free: the struct already carried
 * UCHAR pad[3], so sizeof(CELL) is still 12 and the scrollback ring costs the
 * same. */
typedef struct { LONG fg, bg; uint32_t ch; } CELL;

/* Forward decls: session and view reference each other. */
typedef struct _TermSession TermSession;
typedef struct _TermView    TermView;

/* One tab: backend (pty + shell) + model (libvterm + cells). No GPI state here. */
struct _TermSession {
    TermView   *view;                /* the view this renders through (shared)    */
    VTerm      *vt;                  /* libvterm instance                         */
    VTermScreen *vts;                /* its high-level screen (cell buffer)       */
    int  ready;                      /* 1 once libvterm is set up                 */
    int  master, slave;              /* pty ends: front-end holds master; shell the slave */
    int  child_pid;                  /* the shell on the slave (hard-killed on close) */
    int  child_gone;                 /* reader reaped the shell              */
    ULONG vio_sid;                   /* the VIO host session (0 = none)       */
    volatile USHORT *vio_blk;        /* host contract block: rows, cols, raw  */
    HMTX  vio_mtx;                   /* guards vio_blk[2]                     */
    TID  reader_tid;                 /* reader thread id (-1 = none)              */
    volatile int stopping;           /* set before teardown: reader must not post after */
    int  rows, cols;
    int  curr, curc, cur_vis;
    int  altscreen;                  /* in alt-screen (scrollback excluded later) */
    int  mouse_mode;                 /* VTERM_PROP_MOUSE_* the app enabled (0=none) */
    int  dirty;                      /* screen changed since last paint (batch flag) */
    char title[128];                 /* OSC 0/2 title, accumulated across fragments */
    int  tlen;
    CELL cell[MAXROWS][MAXCOLS];
    /* Scrollback ring. Owned by the session (malloc'd in session_create, freed in
     * session_close). Lines arrive already converted to CELLs from the libvterm
     * sb_pushline callback. NULL when the allocation failed: then there is no
     * scrollback and the banner says so. */
    CELL *sb;                        /* sb_cap * MAXCOLS cells                     */
    int  *sb_len;                    /* per ring slot: number of valid cells        */
    int   sb_cap;                    /* capacity in lines (SB_LINES)                */
    int   sb_count;                  /* lines held, <= sb_cap                       */
    int   sb_head;                   /* ring index of the OLDEST line               */
    int   sb_view;                   /* view offset: 0 = live, N = N lines back     */
    /* Input encoding. libvterm always runs in UTF-8 mode, so anything the
     * program sends that is NOT UTF-8 is converted here, at the door. enc_pend
     * holds the bytes of a UTF-8 sequence split across two read() chunks -- a
     * sequence does not respect chunk boundaries, and deciding validity needs all
     * of it. */
    int   enc_mode;                  /* ENC_AUTO / ENC_UTF8 / ENC_CP850             */
    UCHAR enc_pend[4];
    int   enc_npend;
    /* Output queued for the pty master. The master is O_NONBLOCK, so a
     * write from the PM thread never sleeps; whatever the pty will not take now
     * waits here and is drained on a timer. EVERYTHING bound for the master goes
     * through this queue, in order -- see session_write(). */
    char *wr_buf;
    int   wr_len, wr_cap;
    int   wr_err;                    /* errno of a fatal write; 0 = none, reported once */
    int   wr_lost;                   /* bytes dropped to the backlog cap             */
    char  shell_path[CCHMAXPATH];    /* the shell actually chosen, for the advisory   */
};

/* The window and its drawing surface. Displays one session at a time. */
struct _TermView {
    HWND hwnd;                       /* client window (paint target)              */
    HWND hwndFrame;                  /* frame window (title bar)                   */
    /* Off-screen back-buffer (double buffering). The frontmost session's cells
     * are rendered ONCE per content change into hpsMem's bitmap; WM_PAINT only
     * GpiBitBlt's it to the screen -- fast, flicker-free, no per-paint GPI churn.
     * Font + colour table are set up ONCE, in view_make_backbuffer. */
    HDC     hdcMem;
    HPS     hpsMem;
    HBITMAP hbm;
    LONG    bmcx, bmcy;              /* current back-buffer pel dimensions        */
    TermSession *sessions[MAX_TABS]; /* hosted sessions (one today: [0])        */
    int          nsess;
    int          sel;               /* index of the frontmost session            */
    TermSession *cur;               /* == sessions[sel], the one that paints      */
    /* Selection & clipboard. Coordinates are DISPLAY-grid cells
     * (row 0 = top visible row, col 0 = left), the same space view_render draws
     * and session_display_row reads, so a selection covers scrollback and live
     * rows uniformly. It is cleared when the grid's meaning changes (scroll, new
     * output); anchoring to recycled scrollback lines is not attempted. */
    int sel_on;                     /* a selection exists (highlight + copy)      */
    int sel_drag;                   /* left button down, tracking a drag          */
    int mouse_app_drag;             /* left button down, reporting to the app*/
    int sel_ar, sel_ac;             /* anchor cell (drag start)                   */
    int sel_cr, sel_cc;             /* current end cell                           */
    /* Colour scheme. `palette` = the active 16 RGBs (installed
     * as the GPI logical colour table); `scheme` indexes schemes[]; bold_bright
     * toggles the bold-as-bright brightening. Per-view so tabs/windows can differ. */
    LONG palette[16];
    int  scheme;
    int  bold_bright;
    PFNWP old_frame_proc;           /* frame subclass chain                          */
    HWND  menubar;                  /* the action-bar menu (FID_MENU), toggleable    */
    HWND  menu_file, menu_edit, menu_view, menu_help;  /* the other four pull-downs  */
    HWND  settings_menu;            /* the "Terminal" pull-down (scheme/bold items)  */
    HWND  menu_enc;                 /* Terminal > Character Encoding sub-menu  */
    int   fitted;                   /* the frame has been fitted to the grid once    */
    int   enc_default;              /* ENC_* a NEW session starts in; persisted      */
    HWND  sysmenu_drop;             /* system-menu drop-down (holds the "Menu bar" toggle) */
    int   menubar_visible;
    int   copy_on_sel;              /* auto-copy the selection on button-up */
    int   wheel_keys;               /* same-tick Up/Down pair = a wheel notch */
    int   bell_on;                  /* audible bell enabled (default 1)     */
    int   scheme_custom;            /* palette edited -> persist RGBs, not a name */
    int   sb_lines;                 /* scrollback ring size (read at create) */
    /* Scrollback search. A match reuses the selection highlight. */
    int   find_active;             /* search bar shown; keys drive it, not bash    */
    char  find_term[128];
    int   find_len;
    int   find_have;               /* a match is currently located/highlighted     */
    int   find_lastL, find_lastC;  /* last match: absolute line + column (F3 cont.) */
    /* Font. `font_fa`/`font_pts` are the logical-font request; the
     * cell size is DERIVED from the realised font's metrics (cellw/cellh/cbaseline),
     * except the default which forces a 9x16 box (font_box{cx,cy} > 0). Per-view. */
    FATTRS font_fa;                 /* logical-font request, PINNED to a physical    */
                                    /* font via GpiQueryFonts (lMatch) -- see        */
                                    /* font_resolve(); never a bare name (would let  */
                                    /* a fixed face silently fall back to Courier).  */
    LONG   font_pts;                /* point size (FIXED), for outline sizing        */
    int    font_outline;            /* 1 = scalable (size via char box); 0 = image   */
    int    font_needs_resolve;      /* a persisted face loaded; resolve on 1st realize*/
    int    font_boxcx, font_boxcy;  /* forced char box (0 = derive cell from metrics)*/
    int    font_utf8;               /* the realised font ACCEPTED code page 1208 --  */
                                    /* measured by drawing, not by a return code;    */
                                    /* see font_draws_utf8(). 0 -> CP850 fold. */
    int    cellw, cellh, cbaseline; /* cell pels + baseline descender                */
    LONG   dev_fontresx, dev_fontresy; /* SCREEN device font resolution (pels/inch),   */
                                       /* from DevQueryCaps -- the pt->pel factor for  */
                                       /* outline fonts. NOT FONTMETRICS.sYDeviceRes,  */
                                       /* which for an outline font is notional-units- */
                                       /* per-Em (~1000), not a device resolution.     */
    char   font_family[FACESIZE];   /* the family (for the dialog seed + persistence)*/
};

/* Reader-thread -> window payload: which session, and the bytes (inline). */
typedef struct { TermSession *s; int n; } RDR_CHUNK;   /* n data bytes follow the struct */

/* A CELL colour is self-describing: top byte 0xFF tags a 24-bit RGB literal;
 * otherwise the low byte is a palette index 0..255 (0..15 = scheme slots,
 * 16..255 = the xterm-256 cube/greys). 0..255 never collide with 0xFF-tagged RGB. */
#define COL_INDEX(i)  ((LONG)((i) & 0xFF))
#define COL_RGB(rgb)  ((LONG)(0xFF000000UL | ((ULONG)(rgb) & 0xFFFFFFUL)))
#define COL_IS_RGB(c) (((ULONG)(c) & 0xFF000000UL) == 0xFF000000UL)
#define COL_IDX(c)    ((int)((ULONG)(c) & 0xFFUL))
#define COL_RGBVAL(c) ((LONG)((ULONG)(c) & 0xFFFFFFUL))

/* Built-in 16-colour schemes. Index N is ANSI colour N, so a
 * scheme is just the 16 RGBs the GPI logical colour table maps our attr nibble
 * through -- switching one repaints without touching the cell model. The DEFAULT
 * is the MS-DOS / VGA text palette (what an OS/2 user expects); Tango (xfce4-
 * terminal default) and xterm are opt-in, using their published standard RGBs. */
typedef struct { const char *name; LONG rgb[16]; } COLOR_SCHEME;
static const COLOR_SCHEME schemes[] = {
    /* MS-DOS/VGA RGBs, but in ANSI slot order (slot N = ANSI colour N), because
     * SGR colours are ANSI-ordered (1=red,4=blue) while the CGA hardware attribute
     * order is 1=blue,4=red. Same 16 colours the OS/2 user expects, reindexed. */
    { "MS-DOS", { 0x000000L,0xAA0000L,0x00AA00L,0xAA5500L,0x0000AAL,0xAA00AAL,0x00AAAAL,0xAAAAAAL,
                  0x555555L,0xFF5555L,0x55FF55L,0xFFFF55L,0x5555FFL,0xFF55FFL,0x55FFFFL,0xFFFFFFL } },
    { "Tango",  { 0x2E3436L,0xCC0000L,0x4E9A06L,0xC4A000L,0x3465A4L,0x75507BL,0x06989AL,0xD3D7CFL,
                  0x555753L,0xEF2929L,0x8AE234L,0xFCE94FL,0x729FCFL,0xAD7FA8L,0x34E2E2L,0xEEEEECL } },
    { "xterm",  { 0x000000L,0xCD0000L,0x00CD00L,0xCDCD00L,0x0000EEL,0xCD00CDL,0x00CDCDL,0xE5E5E5L,
                  0x7F7F7FL,0xFF0000L,0x00FF00L,0xFFFF00L,0x5C5CFFL,0xFF00FFL,0x00FFFFL,0xFFFFFFL } },
};
#define NSCHEMES ((int)(sizeof schemes / sizeof schemes[0]))

/* Scheme index by name (case-insensitive), or 0 (MS-DOS default) if unknown. */
static int scheme_by_name(const char *name)
{
    int i;
    if (name) for (i = 0; i < NSCHEMES; i++) {
        const char *a = schemes[i].name, *b = name;
        while (*a && *b && ((*a | 0x20) == (*b | 0x20))) { a++; b++; }
        if (!*a && !*b) return i;
    }
    return 0;
}

/* xterm-256 palette entry 16..255 -> packed 0xRRGGBB: 16..231 = a 6x6x6 cube with
 * levels {0,95,135,175,215,255}; 232..255 = 24 greys 8,18,...,238 (the standard
 * xterm ramps; 0..15 come from the scheme instead). */
static LONG xterm256_rgb(int idx)
{
    static const int lv[6] = { 0, 95, 135, 175, 215, 255 };
    if (idx < 16 || idx > 255) return 0;
    if (idx < 232) {
        int n = idx - 16;
        int r = lv[(n / 36) % 6], g = lv[(n / 6) % 6], b = lv[n % 6];
        return ((LONG)r << 16) | ((LONG)g << 8) | (LONG)b;
    }
    { int y = 8 + (idx - 232) * 10; return ((LONG)y << 16) | ((LONG)y << 8) | (LONG)y; }
}

/* Resolve a CELL colour (index or RGB) to a 24-bit RGB for GpiSetColor. Indices
 * 0..15 go through the LIVE scheme palette, so an indexed cell recolours on a
 * scheme switch; a truecolour (RGB) cell is absolute and unaffected. */
static LONG col_resolve(const LONG *pal, LONG c)
{
    if (COL_IS_RGB(c)) return COL_RGBVAL(c);
    { int idx = COL_IDX(c);
      return idx < 16 ? (pal[idx] & 0xFFFFFF) : xterm256_rgb(idx); }
}

/* Map a libvterm cell colour to a CELL colour: an index stays an index (0..255,
 * so it tracks the scheme / uses the xterm-256 ramp), truecolour stays absolute
 * RGB. Defaults -> scheme fg 7 / bg 0. Bold brightens a dim INDEXED
 * foreground only (a truecolour fg is left exactly as the app sent it). */
static LONG vt_cell_color(const VTermScreen *scr, VTermColor col,
                          int is_fg, int bold, int bold_bright)
{
    if (is_fg && VTERM_COLOR_IS_DEFAULT_FG(&col))
        return COL_INDEX((bold_bright && bold) ? 15 : 7);   /* MS-DOS default fg */
    if (!is_fg && VTERM_COLOR_IS_DEFAULT_BG(&col))
        return COL_INDEX(0);                                /* default bg = black */
    if (VTERM_COLOR_IS_INDEXED(&col)) {
        int idx = col.indexed.idx;
        if (bold_bright && bold && is_fg && idx < 8) idx += 8;
        return COL_INDEX(idx & 0xFF);
    }
    vterm_screen_convert_color_to_rgb(scr, &col);           /* 256/truecolour -> RGB */
    return COL_RGB(((LONG)col.rgb.red << 16) | ((LONG)col.rgb.green << 8) | (LONG)col.rgb.blue);
}

static const CELL cell_blank = { COL_INDEX(7), COL_INDEX(0), ' ' };   /* short-line pad */

/* ===== forward decls (view methods used by session, and vice versa) ========== */
static void view_render(TermView *v);
static int  view_grid(TermView *v, int *rows, int *cols);
static void view_update_scrollbar(TermView *v);
static void view_clear_selection(TermView *v);
static void view_copy_selection(TermView *v);
static void view_paste(TermView *v);
static void view_relayout(TermView *v);      /* Zoom re-runs the font realize path */
static void view_save_prefs(TermView *v);
static void view_set_scheme(TermView *v, int i);
static void view_set_bold_bright(TermView *v, int on);

/* ============================================================================ *
 *  TermSession -- backend (pty + shell) and model (libvterm + cells)
 * ============================================================================ */

/* Map a Unicode codepoint libvterm emits for the DEC special-graphics / ACS set
 * (box drawing, shades, blocks, common TUI glyphs) to the equivalent OS/2
 * codepage-850/437 byte, so full-screen apps (ncurses box(), mc, dialog) draw
 * real lines instead of '?'. Returns 0 when there is no single-byte equivalent.
 * Used only for a font that cannot draw UTF-8 (see font_draws_utf8()). */
static UCHAR unicode_to_cp850(uint32_t ch)
{
    switch (ch) {
    /* single-line box drawing */
    case 0x2500: return 0xC4; case 0x2502: return 0xB3;
    case 0x250C: return 0xDA; case 0x2510: return 0xBF;
    case 0x2514: return 0xC0; case 0x2518: return 0xD9;
    case 0x251C: return 0xC3; case 0x2524: return 0xB4;
    case 0x252C: return 0xC2; case 0x2534: return 0xC1;
    case 0x253C: return 0xC5;
    /* double-line box drawing */
    case 0x2550: return 0xCD; case 0x2551: return 0xBA;
    case 0x2554: return 0xC9; case 0x2557: return 0xBB;
    case 0x255A: return 0xC8; case 0x255D: return 0xBC;
    case 0x2560: return 0xCC; case 0x2563: return 0xB9;
    case 0x2566: return 0xCB; case 0x2569: return 0xCA;
    case 0x256C: return 0xCE;
    /* shades and block elements */
    case 0x2591: return 0xB0; case 0x2592: return 0xB1; case 0x2593: return 0xB2;
    case 0x2588: return 0xDB; case 0x2584: return 0xDC; case 0x2580: return 0xDF;
    case 0x258C: return 0xDD; case 0x2590: return 0xDE;
    case 0x25A0: return 0xFE;
    /* common TUI glyphs */
    case 0x2022: return 0xF9;  /* bullet    */
    case 0x00B7: return 0xFA;  /* middle dot (ACS_BULLET in some setups) */
    case 0x2190: return 0x1B; case 0x2191: return 0x18;   /* arrows */
    case 0x2192: return 0x1A; case 0x2193: return 0x19;
    case 0x2264: return 0xF3; case 0x2265: return 0xF2;   /* <= >= */
    case 0x00B0: return 0xF8; case 0x00B1: return 0xF1;   /* degree, plus-minus */
    case 0x03C0: return 0xE3;                             /* pi */
    default:     return 0;
    }
}

/* A codepoint as the single CP850 byte that renders it, or '?' when CP850 has no
 * byte for it at all. cp850_from_ucs is the exact inverse of the table;
 * unicode_to_cp850 catches the DEC box/shade glyphs the table does not contain.
 * This is the LOSSY route, used only for a font that refused UTF-8, and for the
 * clipboard (OS/2 CF_TEXT is text in the process code page). */
static char cp850_byte(uint32_t ch)
{
    UCHAR m;
    if (ch < 0x80) return (char)ch;
    m = cp850_from_ucs(ch);
    if (!m) m = unicode_to_cp850(ch);
    return (char)(m ? m : '?');
}

/* A codepoint as the bytes to hand GpiCharStringAt for THIS view's font; returns
 * the byte count. A font bound to code page 1208 takes the codepoint's UTF-8
 * directly, which reaches the font's whole coverage -- measured on WSeB 4.5,
 * Courier at 1208 draws U+20AC and the full DEC box-drawing set from their UTF-8
 * bytes, none of which the CP850 fold could express or could express correctly.
 * A font that refused 1208 gets the old single-byte fold. */
static LONG glyph_bytes(const TermView *v, uint32_t ch, char *out)
{
    if (!v->font_utf8) { out[0] = cp850_byte(ch); return 1L; }
    if (ch < 0x80)    { out[0] = (char)ch; return 1L; }
    if (ch < 0x800)   { out[0] = (char)(0xC0 | (ch >> 6));
                        out[1] = (char)(0x80 | (ch & 0x3F)); return 2L; }
    if (ch < 0x10000) { out[0] = (char)(0xE0 | (ch >> 12));
                        out[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
                        out[2] = (char)(0x80 | (ch & 0x3F)); return 3L; }
    if (ch > 0x10FFFF) { out[0] = '?'; return 1L; }
    out[0] = (char)(0xF0 | (ch >> 18));
    out[1] = (char)(0x80 | ((ch >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((ch >> 6) & 0x3F));
    out[3] = (char)(0x80 | (ch & 0x3F));
    return 4L;
}

/* libvterm cell -> our CELL (codepoint + two index-or-RGB colours). Shared by
 * the screen snapshot and the scrollback push so both paths agree byte-for-byte. */
static void cell_from_vt(const TermSession *s, const VTermScreenCell *vc, CELL *out)
{
    int bb = s->view ? s->view->bold_bright : 1;
    uint32_t ch = vc->chars[0];
    LONG fg = vt_cell_color(s->vts, vc->fg, 1, vc->attrs.bold, bb);
    LONG bg = vt_cell_color(s->vts, vc->bg, 0, 0, bb);
    if (vc->attrs.reverse) { LONG t = fg; fg = bg; bg = t; }
    /* Keep the codepoint. Folding to a CP850 byte here would throw away
     * everything CP850 has no byte for before the view ever saw it, and
     * cell_to_vt() would push that byte back into libvterm as if it were a
     * codepoint when scrollback is popped. Folding happens at draw time, and
     * only for a font that cannot take UTF-8. */
    out->ch = ch ? ch : ' ';
    out->fg = fg; out->bg = bg;
}

/* Our CELL -> a libvterm cell, for sb_popline (the window grew and libvterm pulls
 * lines back out of scrollback). Faithful now: an index cell round-trips as an
 * index, a truecolour cell as its RGB (vterm_color_indexed/_rgb are the header's
 * own constructors, vterm.h:186,199). width MUST be 1: libvterm's resize loop
 * advances by cell width (screen.c: `pos.col += sb_buffer[pos.col].width`), so a
 * zero would never terminate. */
static void col_to_vt(const LONG c, VTermColor *out)
{
    if (COL_IS_RGB(c)) { LONG v = COL_RGBVAL(c);
        vterm_color_rgb(out, (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v); }
    else vterm_color_indexed(out, (uint8_t)COL_IDX(c));
}
static void cell_to_vt(const CELL *in, VTermScreenCell *vc)
{
    memset(vc, 0, sizeof *vc);
    vc->chars[0] = in->ch;
    vc->chars[1] = 0;
    vc->width = 1;
    col_to_vt(in->fg, &vc->fg);
    col_to_vt(in->bg, &vc->bg);
}

/* Snapshot libvterm's screen into the session's cell model (whole screen). The
 * cursor is tracked separately via the movecursor callback; view_render overlays
 * it. */
static void session_snapshot(TermSession *s)
{
    int r, c;
    if (!s->vts) return;
    for (r = 0; r < s->rows && r < MAXROWS; r++) {
        for (c = 0; c < s->cols && c < MAXCOLS; c++) {
            VTermPos pos; VTermScreenCell vc;
            pos.row = r; pos.col = c;
            if (!vterm_screen_get_cell(s->vts, pos, &vc)) {
                s->cell[r][c] = cell_blank;
                continue;
            }
            cell_from_vt(s, &vc, &s->cell[r][c]);
        }
    }
}

/* ---- scrollback ring --------------------------------------------------------- */
/* i-th oldest line (0 = oldest, sb_count-1 = newest) and its valid length. */
static CELL *sb_line(TermSession *s, int i)
{
    return &s->sb[((s->sb_head + i) % s->sb_cap) * MAXCOLS];
}
static int sb_line_len(TermSession *s, int i)
{
    return s->sb_len[(s->sb_head + i) % s->sb_cap];
}

/* The line to draw at display row r for the current view offset: the top sb_view
 * rows come from scrollback (oldest of the window first), the rest from the live
 * screen. *len = valid cells; the caller pads with cell_blank. */
static const CELL *session_display_row(TermSession *s, int r, int *len)
{
    if (r < s->sb_view) {
        int i = s->sb_count - s->sb_view + r;
        *len = sb_line_len(s, i);
        return sb_line(s, i);
    }
    *len = s->cols;
    return s->cell[r - s->sb_view];
}

/* Scroll the view to `view` lines back (clamped to [0, sb_count]; forced to 0 in
 * the alt-screen) and repaint + re-mirror the scroll bar if frontmost. */
static void session_set_view(TermSession *s, int view)
{
    if (!s) return;
    if (s->altscreen || !s->sb) view = 0;
    if (view > s->sb_count) view = s->sb_count;
    if (view < 0) view = 0;
    if (view == s->sb_view) return;
    s->sb_view = view;
    if (s->view) s->view->sel_on = 0;        /* scroll invalidates the display-grid selection */
    if (s->view && s->view->cur == s) {
        view_render(s->view);
        if (s->view->hwnd) WinInvalidateRect(s->view->hwnd, NULL, FALSE);
        view_update_scrollbar(s->view);
    }
}

/* Flush accumulated changes to the screen ONCE. libvterm fires many
 * damage/movecursor callbacks per vterm_input_write; rendering in each callback
 * meant a full snapshot + full GPI redraw dozens of times per pty chunk (the
 * "1/4 second per chunk on ls" slowness). Instead the callbacks just set `dirty`
 * and this runs once, after the whole input batch, from WM_APP_DATA. Snapshots
 * the model always (keeps background tabs current); paints only if frontmost. */
static void session_flush_paint(TermSession *s)
{
    if (!s || !s->dirty) return;
    s->dirty = 0;
    session_snapshot(s);
    if (s->view && s->view->cur == s) {
        view_render(s->view);
        if (s->view->hwnd) WinInvalidateRect(s->view->hwnd, NULL, FALSE);
        view_update_scrollbar(s->view);          /* sb_count / sb_view may have moved */
    }
}

/* ---- input encoding: program bytes -> UTF-8 for libvterm -------------- */

/* Append one codepoint's UTF-8. Nothing here exceeds the BMP: CP850 does not
 * reach it and a pass-through sequence is copied verbatim, not re-encoded. */
static void enc_put_ucs(char *buf, int *n, unsigned long uc)
{
    if (uc < 0x80)  { buf[(*n)++] = (char)uc; return; }
    if (uc < 0x800) { buf[(*n)++] = (char)(0xC0 | (uc >> 6));
                      buf[(*n)++] = (char)(0x80 | (uc & 0x3F)); return; }
    buf[(*n)++] = (char)(0xE0 | (uc >> 12));
    buf[(*n)++] = (char)(0x80 | ((uc >> 6) & 0x3F));
    buf[(*n)++] = (char)(0x80 | (uc & 0x3F));
}

/* One CP850 byte as UTF-8. cp850_to_ucs covers 0x80..0xFF; below that CP850 and
 * ASCII agree. OS/2's own command-line tools emit CP850 on the pty. */
static void enc_put_cp850(char *buf, int *n, UCHAR b)
{
    enc_put_ucs(buf, n, b < 0x80 ? (unsigned long)b
                                 : (unsigned long)cp850_to_ucs[b - 0x80]);
}

/* Length of the UTF-8 sequence starting with b, or 0 if b cannot start one.
 * 0xC0/0xC1 are excluded deliberately -- they can only encode an overlong ASCII
 * byte, so a stream containing them is not UTF-8 and AUTO should say so. */
static int enc_seq_len(UCHAR b)
{
    if (b < 0x80)               return 1;
    if (b >= 0xC2 && b <= 0xDF) return 2;
    if (b >= 0xE0 && b <= 0xEF) return 3;
    if (b >= 0xF0 && b <= 0xF4) return 4;
    return 0;
}

/* Would this chunk be well-formed UTF-8, continuing from any carried-over bytes?
 * A trailing INCOMPLETE sequence is not a violation -- a read() chunk can split
 * one -- but a bare continuation byte, an impossible lead byte, or a lead byte
 * whose continuation never arrives all are.
 *
 * WHY PER CHUNK AND NOT PER SEQUENCE. Deciding one sequence at a time is far too
 * eager, because CP850 puts its box-drawing characters at 0xB0..0xDF and a great
 * many CP850 pairs are therefore also well-formed 2-byte UTF-8. Measured: the
 * CP850 bytes C9 CD CD CB CD CD BB ("|=" ... a double rule) rendered as the first
 * six characters and then NOTHING, because the trailing CD BB is a legal UTF-8
 * U+037B (a Greek symbol) that no OS/2 text font has, so it drew blank. Looking
 * at the whole chunk fixes that: the C9 earlier in it is followed by CD, which is
 * not a continuation, so the chunk cannot be UTF-8 and every byte in it is read
 * as CP850.
 *
 * Residual risk, which is why the explicit modes exist: a chunk whose non-ASCII
 * content is ENTIRELY ambiguous -- say a bare "CD BB" with nothing else -- still
 * reads as UTF-8. And one read() spanning two programs' output gets one verdict
 * for both. */
static int enc_chunk_is_utf8(const UCHAR *p, int n, int npend, const UCHAR *pend)
{
    int need = npend ? enc_seq_len(pend[0]) - npend : 0;
    int i;

    for (i = 0; i < n; i++) {
        UCHAR b = p[i];
        if (need) {
            if ((b & 0xC0) != 0x80) return 0;   /* expected a continuation */
            need--;
        } else if (b >= 0x80) {
            int len = enc_seq_len(b);
            if (len < 2) return 0;              /* bare continuation / impossible lead */
            need = len - 1;
        }
    }
    return 1;                                   /* a trailing partial is fine */
}

/* Where a trailing INCOMPLETE sequence begins, or n if the chunk ends cleanly.
 * Those bytes are carried to the next chunk rather than decoded now. */
static int enc_tail_start(const UCHAR *p, int n)
{
    int i;
    for (i = n - 1; i >= 0 && i >= n - 4; i--) {
        int len;
        if ((p[i] & 0xC0) == 0x80) continue;    /* continuation: keep walking back */
        len = enc_seq_len(p[i]);
        return (len > 1 && i + len > n) ? i : n;
    }
    return n;
}

/* One line's worth of program output, under a single encoding verdict. */
static void session_ingest_line(TermSession *s, const char *bytes, int n)
{
    const UCHAR *p = (const UCHAR *)bytes;
    char out[1024];
    int  o = 0, i, cut, as_cp850;

    as_cp850 = (s->enc_mode == ENC_CP850) ||
               !enc_chunk_is_utf8(p, n, s->enc_npend, s->enc_pend);

    /* Carried-over bytes are decided by THIS chunk's verdict: they were held back
     * precisely because we could not judge them alone. */
    for (i = 0; i < s->enc_npend; i++) {
        if (as_cp850) enc_put_cp850(out, &o, s->enc_pend[i]);
        else          out[o++] = (char)s->enc_pend[i];
    }
    s->enc_npend = 0;

    if (as_cp850) {
        for (i = 0; i < n; i++) {
            enc_put_cp850(out, &o, p[i]);       /* worst case 3 bytes out per byte in */
            if (o > (int)sizeof out - 8) { vterm_input_write(s->vt, out, o); o = 0; }
        }
    } else {
        cut = enc_tail_start(p, n);
        if (o) { vterm_input_write(s->vt, out, o); o = 0; }
        if (cut > 0) vterm_input_write(s->vt, (char *)bytes, cut);
        for (i = cut; i < n && s->enc_npend < (int)sizeof s->enc_pend; i++)
            s->enc_pend[s->enc_npend++] = p[i];
    }
    if (o) vterm_input_write(s->vt, out, o);
}

/* Program output -> libvterm, as UTF-8, per the session's encoding. The opposite
 * direction (keystrokes -> the pty master) is session_feed(); do not confuse them,
 * they take the same arguments and writing one into the other's call site sends
 * the program's own output back to it. This is the ONLY way program bytes may
 * enter libvterm: it runs in UTF-8 mode, so CP850 handed to it directly turns
 * every accented letter and box-drawing character into garbage.
 *
 * The encoding verdict is reached per LINE rather than per read(). A read can
 * span two programs' output -- a UTF-8 prompt and then a CP850 tool -- and one
 * verdict for both corrupts whichever half loses. Programs emit whole lines, so
 * the line is the boundary that matches how the output was produced. Splitting on
 * '\n' is safe at any encoding: it is ASCII, so it can never fall inside a UTF-8
 * sequence or stand for part of a CP850 character. */
static void session_ingest(TermSession *s, const char *bytes, int n)
{
    const UCHAR *p = (const UCHAR *)bytes;
    int start = 0;

    if (!s->vt || n <= 0) return;
    if (s->enc_mode == ENC_UTF8) { vterm_input_write(s->vt, (char *)bytes, n); return; }

    while (start < n) {
        int end = start;
        while (end < n && p[end] != '\n') end++;
        if (end < n) end++;                        /* keep the newline with its line */
        session_ingest_line(s, (const char *)(p + start), end - start);
        start = end;
    }
}

/* ---- libvterm screen callbacks (user = the owning session) ------------------ */
/* Callbacks are cheap: they only mark the session dirty. The actual snapshot +
 * render happens once per input batch in session_flush_paint (see WM_APP_DATA). */
static int scr_damage(VTermRect rect, void *user)
{
    TermSession *s = (TermSession *)user;
    (void)rect;                          /* whole-screen snapshot on flush for now */
    s->dirty = 1;
    return 1;
}

static int scr_movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user)
{
    TermSession *s = (TermSession *)user;
    (void)oldpos;
    s->curr = pos.row; s->curc = pos.col; s->cur_vis = visible;
    s->dirty = 1;
    return 1;
}

static int scr_bell(void *user)
{
    /* Rate-limit. A program can emit bells in a tight loop --
     * e.g. a mis-ported full-screen app spinning on a broken input path -- and an
     * unthrottled WinAlarm then pegs the desktop hard enough to hang the box
     * (observed with the OS/2 `less` port). Ring at most ~4x/sec. */
    TermSession *s = (TermSession *)user;
    static ULONG last = 0;
    ULONG now;
    HAB  hab = (s && s->view) ? WinQueryAnchorBlock(s->view->hwnd) : NULLHANDLE;
    if (s && s->view && !s->view->bell_on) return 1;   /* audible bell off */
    now = WinGetCurrentTime(hab);
    if (now - last >= 250) { WinAlarm(HWND_DESKTOP, WA_NOTE); last = now; }
    return 1;
}

static int scr_settermprop(VTermProp prop, VTermValue *val, void *user)
{
    TermSession *s = (TermSession *)user;
    switch (prop) {
    case VTERM_PROP_CURSORVISIBLE:
        s->cur_vis = val->boolean;
        s->dirty = 1;
        break;
    case VTERM_PROP_ALTSCREEN:
        s->altscreen = val->boolean;
        s->dirty = 1;
        break;
    case VTERM_PROP_MOUSE:                /* app enabled/disabled mouse tracking */
        s->mouse_mode = val->number;      /* VTERM_PROP_MOUSE_NONE/CLICK/DRAG/MOVE */
        break;
    case VTERM_PROP_TITLE: {              /* OSC 0/2 -> title bar */
        VTermStringFragment f = val->string;
        if (f.initial) s->tlen = 0;
        if (f.len && s->tlen + (int)f.len < (int)sizeof s->title - 1) {
            memcpy(s->title + s->tlen, f.str, f.len);
            s->tlen += (int)f.len;
            s->title[s->tlen] = 0;
        }
        if (f.final && s->view && s->view->cur == s && s->view->hwndFrame)
            WinSetWindowText(s->view->hwndFrame, s->title);
        break;
    }
    default:
        break;
    }
    return 1;
}

static int scr_resize(int rows, int cols, void *user)
{
    TermSession *s = (TermSession *)user;
    s->rows = rows; s->cols = cols;
    return 1;
}

/* A row scrolled off the top of the primary screen. libvterm fires this only for
 * full-width scrolls of the PRIMARY buffer (screen.c premove(): `screen->buffer ==
 * screen->buffers[BUFIDX_PRIMARY]`), so the alt-screen never lands here; the
 * altscreen check is belt-and-braces. Returns 1 = taken. */
static int scr_sb_pushline(int cols, const VTermScreenCell *cells, void *user)
{
    TermSession *s = (TermSession *)user;
    CELL *line; int i, slot;
    if (!s->sb || s->altscreen) return 0;
    if (cols > MAXCOLS) cols = MAXCOLS;
    if (s->sb_count < s->sb_cap) {
        slot = (s->sb_head + s->sb_count) % s->sb_cap;
        s->sb_count++;
    } else {                                   /* full: the oldest slot is reused */
        slot = s->sb_head;
        s->sb_head = (s->sb_head + 1) % s->sb_cap;
    }
    line = &s->sb[slot * MAXCOLS];
    for (i = 0; i < cols; i++) cell_from_vt(s, &cells[i], &line[i]);
    s->sb_len[slot] = cols;
    s->sb_view = 0;                            /* new output snaps to the bottom */
    if (s->view) s->view->sel_on = 0;          /* content scrolled -> drop the selection   */
    s->dirty = 1;                              /* range changed -> repaint + re-mirror bar */
    return 1;
}

/* The window grew: libvterm asks for the newest scrollback line to refill the top
 * (screen.c resize(), primary buffer only). Fill `cols` cells, pad short lines.
 * Returns 0 when the ring is empty, which ends libvterm's backfill loop. */
static int scr_sb_popline(int cols, VTermScreenCell *cells, void *user)
{
    TermSession *s = (TermSession *)user;
    const CELL *line; int i, n, slot;
    if (!s->sb || s->sb_count == 0) return 0;
    s->sb_count--;
    slot = (s->sb_head + s->sb_count) % s->sb_cap;   /* the newest line */
    line = &s->sb[slot * MAXCOLS]; n = s->sb_len[slot];
    for (i = 0; i < cols; i++)
        cell_to_vt(i < n ? &line[i] : &cell_blank, &cells[i]);
    if (s->sb_view > s->sb_count) s->sb_view = s->sb_count;
    s->dirty = 1;
    return 1;
}

/* ED 3 (`ESC [ 3 J`, xterm "clear scrollback") and similar: drop the ring. */
static int scr_sb_clear(void *user)
{
    TermSession *s = (TermSession *)user;
    s->sb_count = 0; s->sb_head = 0; s->sb_view = 0;
    s->dirty = 1;
    return 1;
}

static const VTermScreenCallbacks screen_cbs = {
    scr_damage,        /* damage      */
    NULL,              /* moverect    */
    scr_movecursor,    /* movecursor  */
    scr_settermprop,   /* settermprop */
    scr_bell,          /* bell        */
    scr_resize,        /* resize      */
    scr_sb_pushline,   /* sb_pushline */
    scr_sb_popline,    /* sb_popline  */
    scr_sb_clear,      /* sb_clear    */
    NULL,              /* sb_pushline4 */
};

/* ---- output to the pty master ----------------------------------------
 * A write to the master can come up short, and OUR pty says so explicitly:
 * ptyWrite returns a short count or -EAGAIN once the ring is full (the master
 * side is bounded even in BLOCKING mode), and -EIO when the far end is gone.
 * Ignoring the result would silently drop the tail of a paste, or of input typed
 * while a full-screen app floods output. A truncated command line can still
 * be a valid command, which is what makes the silence dangerous.
 *
 * Everything bound for the master is queued and drained in order. Appending
 * first, always, is not laziness: writing new bytes while older ones are still
 * queued would REORDER the input stream. */

/* Diagnostics. PMTERM_DEBUG=reader,font (any combination) appends traces of
 * the pty reader thread and of font selection to pmterminal-debug.log in the
 * directory named by TMP (or the current directory). A PM program has no
 * console, so a file is the only place these can go. */
static int dbg_on(const char *cat)
{
    const char *e = getenv("PMTERM_DEBUG");
    return e && strstr(e, cat) != NULL;
}
static FILE *dbg_open(void)
{
    char path[CCHMAXPATH];
    const char *t = getenv("TMP");
    snprintf(path, sizeof path, "%s%spmterminal-debug.log",
             t ? t : "", t && *t && t[strlen(t)-1] != '\\' && t[strlen(t)-1] != '/' ? "/" : "");
    return fopen(path, "a");
}

/* Push as much of the queue as the pty will take right now. Never blocks - the
 * master is O_NONBLOCK, so a full ring answers EAGAIN instead of sleeping, and
 * the PM thread is not the place to wait a second for a wedged slave. */
static void session_write_drain(TermSession *s)
{
    while (s->wr_len > 0) {
        int w = write(s->master, s->wr_buf, s->wr_len);
        if (w > 0) {
            s->wr_len -= w;
            if (s->wr_len) memmove(s->wr_buf, s->wr_buf + w, (size_t)s->wr_len);
            continue;                              /* progress: keep going */
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;                                /* the timer will retry */
        }
        if (w == 0) return;                        /* no progress, no error: later */
        s->wr_err = errno ? errno : EIO;           /* EIO: nothing can be delivered */
        s->wr_len = 0;
        return;
    }
}

/* Say what was lost, once. Silent truncation is the whole defect here: a
 * terminal that quietly drops the tail of a paste is worse than one that admits
 * it, because a truncated command line can still be a valid command. */
static void session_write_report(TermSession *s)
{
    char msg[160];
    int  n;

    if (!s || !s->vt) return;
    if (s->wr_lost > 0) {
        n = snprintf(msg, sizeof msg,
                     "\r\n\x1b[33m[terminal: %d bytes of input dropped - the program "
                     "is not reading]\x1b[0m\r\n", s->wr_lost);
        s->wr_lost = 0;
        if (n > 0) { vterm_input_write(s->vt, msg, n);
                     vterm_screen_flush_damage(s->vts);
                     s->dirty = 1; session_flush_paint(s); }
    }
    if (s->wr_err > 0) {
        n = snprintf(msg, sizeof msg,
                     "\r\n\x1b[31m[terminal: cannot write to the shell (errno %d)]"
                     "\x1b[0m\r\n", s->wr_err);
        s->wr_err = -1;                 /* reported; session_write stays refused */
        if (n > 0) { vterm_input_write(s->vt, msg, n);
                     vterm_screen_flush_damage(s->vts);
                     s->dirty = 1; session_flush_paint(s); }
    }
}

/* Queue bytes for the master and push what fits. Starts/stops the drain timer. */
static void session_write(TermSession *s, const char *bytes, int n)
{
    if (!s || s->master < 0 || n <= 0 || s->wr_err) return;

    if (s->wr_len + n > WR_BACKLOG_MAX) {
        /* Refuse rather than grow without bound. Counted, not silent: the whole
         * point of this change is that dropped input gets reported. */
        s->wr_lost += n;
        return;
    }
    if (s->wr_len + n > s->wr_cap) {
        int   cap = s->wr_cap ? s->wr_cap : 1024;
        char *nb;
        while (cap < s->wr_len + n) cap *= 2;
        nb = (char *)realloc(s->wr_buf, (size_t)cap);
        if (!nb) { s->wr_lost += n; return; }
        s->wr_buf = nb; s->wr_cap = cap;
    }
    memcpy(s->wr_buf + s->wr_len, bytes, (size_t)n);
    s->wr_len += n;

    session_write_drain(s);

    if (s->view && s->view->hwnd) {
        if (s->wr_len > 0) WinStartTimer(WinQueryAnchorBlock(s->view->hwnd),
                                         s->view->hwnd, IDT_DRAIN, DRAIN_MS);
        else               WinStopTimer(WinQueryAnchorBlock(s->view->hwnd),
                                        s->view->hwnd, IDT_DRAIN);
    }
}

/* libvterm output (key encodings, query responses) -> the pty master. libvterm
 * hands these over synchronously from inside its own callback, so this cannot
 * block waiting for room; it queues like everything else. */
static void out_cb(const char *bytes, size_t len, void *user)
{
    TermSession *s = (TermSession *)user;
    if (s && len) session_write(s, bytes, (int)len);
}

/* The starting content for a created ~/.bashrc. Deliberately tiny: whatever
 * ships here we own the bugs in, and the user can edit it in the dialog before a
 * byte is written.
 *
 * THE \[ \] WRAPPING IS LOAD-BEARING. Everything non-printing in PS1 must sit
 * inside \[ ... \] or readline counts those bytes as screen columns, mis-measures
 * the prompt width, and redraws the line wrongly. A prompt we ship must not do
 * that.
 *
 * The \e]0;...\a segment is an OSC 0 title sequence, which this terminal already
 * honours, so this one line also sets the window title to the current
 * directory without any terminal code. */
static const char BASHRC_TEMPLATE[] =
    "# created by pmterminal -- edit freely, it will not be rewritten\r\n"
    "[ -z \"$PS1\" ] && return          # not interactive: do nothing\r\n"
    "\r\n"
    "# Non-printing parts wrapped in \\[ \\] so readline measures the prompt\r\n"
    "# correctly. The \\e]0;...\\a part sets the window title.\r\n"
    "PS1='\\[\\e]0;\\u@\\h:\\w\\a\\][\\u@\\h \\W]\\$ '\r\n"
    "\r\n"
    "[ -r /@unixroot/etc/bash_completion ] && . /@unixroot/etc/bash_completion\r\n";

/* Where the file would go. Empty if HOME is unusable. */
static void bashrc_path(char *buf, size_t cb)
{
    const char *home = getenv("HOME");
    buf[0] = 0;
    if (home && *home) snprintf(buf, cb, "%s/.bashrc", home);
}

static MRESULT EXPENTRY mkrc_proc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    switch (msg) {
    case WM_INITDLG: {
        char path[CCHMAXPATH];
        bashrc_path(path, sizeof path);
        WinSetDlgItemText(hwnd, IDC_RCPATH, (PSZ)path);
        WinSetDlgItemText(hwnd, IDC_RCTEXT, (PSZ)BASHRC_TEMPLATE);
        return (MRESULT)TRUE;
    }
    case WM_COMMAND:
        switch (SHORT1FROMMP(mp1)) {
        case DID_OK:     WinDismissDlg(hwnd, DID_OK);     return (MRESULT)0;
        case DID_CANCEL: WinDismissDlg(hwnd, DID_CANCEL); return (MRESULT)0;
        }
        break;
    }
    return WinDefDlgProc(hwnd, msg, mp1, mp2);
}

/* Offer to create ~/.bashrc. Returns nothing; every outcome is the user's.
 *
 * CREATE ONLY, NEVER OVERWRITE. An existing .bashrc is untouchable -- rechecked
 * immediately before the write, not just before the dialog, because the user has
 * had a dialog's worth of time to create one by other means. The terminal spent
 * months forcing HOME/PATH/PS1 on the child and that was removed today for being
 * an override done silently; writing a file into someone's HOME is the same act
 * unless they saw the content and said yes. */
static void view_offer_bashrc(TermView *v)
{
    char path[CCHMAXPATH];
    HWND dlg;

    bashrc_path(path, sizeof path);
    if (!path[0]) return;

    /* Owner is the FRAME, not the client -- the same as Set Title below. Owning
     * from the client leaves the frame focused, so WinProcessDlg's modality does
     * not take: the dialog draws but every keystroke still reaches the shell.
     * Measured that way round first. */
    dlg = WinLoadDlg(HWND_DESKTOP, v->hwndFrame, mkrc_proc, NULLHANDLE, IDD_MKRC, NULL);
    if (!dlg) return;
    if (WinProcessDlg(dlg) == DID_OK) {
        char *body = (char *)malloc(8192);
        if (body) {
            LONG got = WinQueryDlgItemText(dlg, IDC_RCTEXT, 8192, (PSZ)body);
            FILE *f = (access(path, F_OK) == 0) ? NULL : fopen(path, "wb");
            if (f) { if (got > 0) fwrite(body, 1, (size_t)got, f); fclose(f); }
            free(body);
        }
    }
    if (WinQueryButtonCheckstate(dlg, IDC_RCNEVER))
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP,
                              (PSZ)"NoBashrcOffer", (PSZ)"1");
    WinDestroyWindow(dlg);
}

/* Say what the environment is MISSING -- and only when something is. Silence when
 * everything is present: an advisory printed on every launch is the banner that
 * was just removed wearing a more helpful hat.
 *
 * This only REPORTS. It does not write anything, anywhere. Creating the files it
 * names is a separate, consented step with the content shown first -- because
 * writing into someone's HOME uninvited is the same overreach as forcing PS1 was,
 * which this terminal did until today.
 *
 * Measured on a stock box: CONFIG.SYS supplies USER, HOME, PATH and LANG, but not
 * SHELL; there is no /etc/profile, no profile.d, and no ~/.bashrc -- which is why
 * the prompt is bash's bare default, and why the installed bash-completion is
 * never sourced. */
static void session_env_advice(TermSession *s)
{
    char msg[600], rc[CCHMAXPATH];
    const char *home = getenv("HOME");
    int n = 0, no_rc = 0, no_profile = 0;

    if (!s || !s->vt) return;
    if (home && *home) {
        snprintf(rc, sizeof rc, "%s/.bashrc", home);
        no_rc = (access(rc, R_OK) != 0);
    }
    no_profile = (access("/@unixroot/etc/profile", R_OK) != 0);

    if (!getenv("SHELL")) {
        const char *b = strrchr(s->shell_path, '/');
        n += snprintf(msg + n, sizeof msg - n,
                      "\x1b[33mSHELL is not set; using %s (from the passwd database)."
                      "\x1b[0m\r\n", b ? b + 1 : s->shell_path);
    }
    {   /* ~/.bashrc is a BASH file. Saying "create one" while running dash would be
         * advice that cannot work -- dash reads $ENV, not .bashrc -- and this
         * terminal can now genuinely end up on dash, because the login shell comes
         * from the passwd database and on a stock box that says /usr/bin/sh.exe.
         * Name the mismatch instead of offering a fix for the wrong shell. */
        const char *b = strrchr(s->shell_path, '/');
        int is_bash = (strstr(b ? b + 1 : s->shell_path, "bash") != NULL);

        if (!is_bash)
            n += snprintf(msg + n, sizeof msg - n,
                          "\x1b[33m%s does not read ~/.bashrc (that is a bash file). "
                          "Set SHELL, or change the shell in the passwd database, to use "
                          "bash.\x1b[0m\r\n", b ? b + 1 : s->shell_path);
        else if (no_rc && no_profile)
            n += snprintf(msg + n, sizeof msg - n,
                          "\x1b[33mNo ~/.bashrc and no /etc/profile: the shell is unconfigured "
                          "(default prompt, no completion).\r\n"
                          "Terminal > Create ~/.bashrc... offers one you can edit first."
                          "\x1b[0m\r\n");
    }
    if (n > 0) {
        vterm_input_write(s->vt, msg, n);
        vterm_screen_flush_damage(s->vts);
    }
    /* DELIBERATELY NOT popping the dialog here. Two reasons, one measured:
     *
     * Measured: a modal dialog raised from this point does not take the keyboard.
     * The session is still starting and the frame is not yet activated, so
     * WinProcessDlg's modality does not engage -- the dialog draws, and every
     * keystroke still goes to the shell behind it. The same dialog invoked from a
     * menu WM_COMMAND works, which is how Set Title has always been invoked.
     *
     * Design: an unbidden modal dialog on startup is the wrong shape anyway. The
     * advisory above says what is missing and names the menu item that fixes it,
     * which leaves the decision where it belongs without blocking a terminal the
     * user opened to do something else. */
}

/* Which shell should this terminal run? xterm's order, with OS/2's own traps
 * guarded.
 *
 *   1. $SHELL            -- what the session already decided.
 *   2. getpwnam($USER)   -- the login shell from the passwd database.
 *   3. bash              -- what this terminal used to hardcode.
 *
 * getpwNAM, never getpwUID, and the reason is on this very system: `root` and the
 * ordinary user BOTH have UID 0, so getpwuid(0) returns whichever entry the
 * implementation finds first -- root, whose shell is /usr/sbin/nologin. That is
 * not a shell; it prints a refusal and exits. Looking up by NAME asks the question
 * we actually mean, and CONFIG.SYS sets USER so the name is there.
 *
 * A nologin/false shell is refused even when it comes from $SHELL: a terminal
 * whose whole purpose is to run a shell should not honour an entry that exists to
 * deny one. Anything chosen must also pass access(X_OK), so a stale passwd entry
 * pointing at a removed binary falls through instead of opening a window that
 * dies immediately. */
/* Set by shell_for_session to where the answer came from, so the Shell page can
 * EXPLAIN the choice rather than just show it -- half the value of that page is
 * telling the user why they are getting the shell they are getting. */
static const char *g_shell_src = "?";

static const char *shell_for_session(char *buf, size_t cb)
{
    static const char *const nologin[] = { "nologin", "false", NULL };
    const char *cand[2];
    int i, k;

    {   /* An explicit choice from the Shell page wins: the user said so here, in
         * this application, which outranks both the inherited environment and a
         * passwd entry they may not control. Blank means "decide for me". */
        static char pref[CCHMAXPATH];
        PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Shell",
                              (PSZ)"", pref, sizeof pref);
        cand[0] = pref[0] ? pref : getenv("SHELL");
    }
    cand[1] = NULL;
    {   const char *u = getenv("USER");
        struct passwd *pw = (u && *u) ? getpwnam(u) : NULL;
        if (pw && pw->pw_shell && *pw->pw_shell) cand[1] = pw->pw_shell;
    }
    for (i = 0; i < 2; i++) {
        const char *c = cand[i], *base;
        if (!c || !*c) continue;
        base = strrchr(c, '/');
        base = base ? base + 1 : c;
        for (k = 0; nologin[k]; k++)
            if (strstr(base, nologin[k])) break;
        if (nologin[k]) continue;                 /* an entry that denies a login */
        if (access(c, X_OK) != 0) continue;       /* named but not runnable */
        strncpy(buf, c, cb - 1); buf[cb - 1] = 0;
        g_shell_src = (i == 0) ? (cand[0] == getenv("SHELL") ? "$SHELL"
                                                             : "Preferences")
                               : "passwd database";
        return buf;
    }
    strncpy(buf, "/@unixroot/usr/bin/bash.exe", cb - 1); buf[cb - 1] = 0;
    g_shell_src = "built-in default";
    return buf;
}

/* "-i" (force interactive) is a Unix-shell flag. CMD.EXE and 4OS2 do not
 * know it: `cmd.exe -i` prints "SYS1034: The system cannot find the command
 * processor in the path specified." before its first prompt. They are
 * interactive on a pty without it. */
static int shell_wants_dash_i(const char *path)
{
    const char *b = path, *p;
    char low[16];
    int i;
    for (p = path; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
    for (i = 0; b[i] && i < (int)sizeof low - 1; i++)
        low[i] = (char)((b[i] >= 'A' && b[i] <= 'Z') ? b[i] + 32 : b[i]);
    low[i] = 0;
    return strcmp(low, "cmd.exe") && strcmp(low, "cmd") &&
           strcmp(low, "4os2.exe") && strcmp(low, "4os2");
}

/* Keystrokes -> the backend (pty master). No-op if the shell never started.
 * Typing while scrolled back snaps the view to the live screen first. */
static void session_feed(TermSession *s, const char *bytes, int n)
{
    if (!s) return;
    if (s->sb_view) session_set_view(s, 0);
    session_write(s, bytes, n);
}

/* Same, for keys libvterm encodes (its output callback writes the bytes). */
static void session_vt_key(TermSession *s, VTermKey key, VTermModifier mod)
{
    if (s->sb_view) session_set_view(s, 0);
    vterm_keyboard_key(s->vt, key, mod);
}

/* pty reader thread (one per session). Block on read(master) and hand each chunk
 * to the window thread via WinPostMsg, so libvterm + every PM call stays on the
 * single PM thread (cross-thread safety). The window frees the chunk when it
 * drains WM_APP_DATA.
 *
 * BOUNDED reader: select() with a short timeout, re-checking `stopping` each
 * pass, instead of a bare blocking read(). This is what makes the shutdown
 * handshake robust: session_close() sets `stopping` and joins us (DosWaitThread)
 * -- we exit on the FLAG ALONE, because a force-killed child never runs the
 * pty close path, so the master may never see EOF. Worst case we exit one
 * 200 ms slice after `stopping` is set. */
/* PMTERM_DEBUG=reader: what the reader thread saw from the master -- the one
 * place that tells "nothing arrived" apart from "arrived but not drawn". */
static void rdrlog(const char *what, int a, int b)
{
    static int on = -1;
    FILE *f;
    if (on < 0) on = dbg_on("reader");
    if (!on) return;
    f = dbg_open();
    if (!f) return;
    fprintf(f, "reader: %s a=%d b=%d errno=%d\n", what, a, b, errno);
    fclose(f);
}

static void session_reader(void *arg)
{
    TermSession *s = (TermSession *)arg;
    unsigned char buf[8192];        /* large reads -> fewer chunks/messages/paints */
    int n, exited = 0;
    rdrlog("started, master fd", s->master, 0);
    for (;;) {
        fd_set rf;
        struct timeval tv;
        int r;
        if (s->stopping) break;
        FD_ZERO(&rf); FD_SET(s->master, &rf);
        tv.tv_sec = 0; tv.tv_usec = 200000;      /* 200 ms poll slice */
        r = select(s->master + 1, &rf, NULL, NULL, &tv);
        /* An INTERRUPTED syscall is not a dead session. Breaking on any r < 0
         * would end the reader for good and leave a window that shows its
         * startup banner and then nothing, and EINTR has been seen here in
         * practice. */
        if (r < 0) { rdrlog("select<0", r, errno); if (errno == EINTR) continue; break; }
        if (r == 0) {                            /* timeout: re-check stopping */
            /* The window closes when the SHELL exits, as xterm does on
             * SIGCHLD -- not on master EOF, which a background job still holding
             * the slave can postpone indefinitely. Reaped only on an idle slice, so everything
             * the shell wrote before exiting has already been read and posted;
             * one more idle slice after the reap catches a last trickle. */
            if (s->child_gone) { exited = 1; break; }
            /* With the VIO host in between, the shell is ptyhost's child,
             * and ptyhost is a SESSION child of ours -- not a kLIBC child, so
             * waitpid() cannot see it. ptyhost records the shell's exit (or
             * its own failure) in the host block instead. */
            if (s->vio_blk && s->vio_blk[4] >= 2) {
                rdrlog("viohost: ptyhost state (shell exited / failed)", s->vio_blk[4], 0);
                s->child_pid = 0;                /* gone: never hard-kill a reused pid */
                s->child_gone = 1;
                continue;                        /* one more slice for a last trickle */
            }
            if (s->child_pid > 0 && !s->vio_blk) {
                int st;
                if (waitpid(s->child_pid, &st, WNOHANG) == s->child_pid) {
                    rdrlog("shell exited, status", st, 0);
                    s->child_pid = 0;            /* reaped: never hard-kill the pid */
                    s->child_gone = 1;
                }
            }
            continue;
        }
        if (!FD_ISSET(s->master, &rf)) continue;
        n = read(s->master, buf, sizeof buf);
        rdrlog("read", n, (int)errno);
        if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; break; }
        if (n == 0) { exited = 1; break; }       /* real EOF: the slave is gone */
        if (s->stopping) break;                  /* don't post into a dying window */
        {
            RDR_CHUNK *ch = (RDR_CHUNK *)malloc(sizeof(RDR_CHUNK) + n);
            if (!ch) continue;
            ch->s = s; ch->n = n;
            memcpy(ch + 1, buf, n);
            /* The window frees the chunk when it processes the message, so a
             * post that FAILS (queue full, window gone) must free it here. */
            if (!WinPostMsg(s->view->hwnd, WM_APP_DATA, MPFROMP(ch), MPFROMLONG((LONG)n))) {
                rdrlog("WinPostMsg FAILED", n, 0);
                free(ch);
            } else rdrlog("posted", n, 0);
        }
    }
    rdrlog("EXITED (stopping=%d)", s->stopping, 0);
    if (exited && !s->stopping)
        WinPostMsg(s->view->hwnd, WM_APP_CHILDEXIT, MPFROMP(s), 0);
}

/* Tell the shell the grid changed: resize libvterm, re-snapshot cells, then push
 * the new window size to the pty and nudge the shell (SIGWINCH). */
static void session_resize(TermSession *s, int rows, int cols)
{
    if (!s || !s->vt) return;
    vterm_set_size(s->vt, rows, cols);           /* may sb_popline / sb_pushline */
    s->rows = rows; s->cols = cols;
    if (s->sb_view > s->sb_count) s->sb_view = s->sb_count;
    session_snapshot(s);
    if (s->master >= 0) {
        struct winsize ws;
        memset(&ws, 0, sizeof ws);
        ws.ws_col = (unsigned short)cols; ws.ws_row = (unsigned short)rows;
        ioctl(s->master, TIOCSWINSZ, &ws);
        /* a VIO program latches its geometry when it starts; this only
         * reaches the NEXT one (resize of a running VIO app is out of scope). */
        if (s->vio_blk) { s->vio_blk[0] = (USHORT)rows; s->vio_blk[1] = (USHORT)cols; }
        if (s->child_pid > 0) kill(s->child_pid, SIGWINCH);
    }
}

/* Allocate + init a session bound to `view`. Sets up libvterm + its screen with
 * our callbacks. Returns NULL on failure. */
static TermSession *session_create(TermView *view, int rows, int cols)
{
    TermSession *s = (TermSession *)malloc(sizeof(TermSession));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    s->view = view;
    s->master = s->slave = -1;
    s->child_pid = 0;
    s->reader_tid = (TID)-1;
    s->stopping = 0;
    s->rows = rows; s->cols = cols;
    s->cur_vis = 1;
    s->enc_mode = view ? view->enc_default : ENC_AUTO;

    s->sb_cap = (view && view->sb_lines > 0) ? view->sb_lines : SB_LINES;
    s->sb     = (CELL *)malloc((size_t)s->sb_cap * MAXCOLS * sizeof(CELL));
    s->sb_len = (int *)malloc((size_t)s->sb_cap * sizeof(int));
    if (!s->sb || !s->sb_len) {        /* degrade honestly: no ring, terminal still works */
        free(s->sb); free(s->sb_len);
        s->sb = NULL; s->sb_len = NULL; s->sb_cap = 0;
    }

    s->vt = vterm_new(rows, cols);
    if (!s->vt) { free(s->sb); free(s->sb_len); free(s); return NULL; }  /* don't leak the ring */
    /* libvterm runs in UTF-8 mode ALWAYS, and anything that is not UTF-8 is
     * converted at the door instead (session_ingest). libvterm's 8-bit mode is
     * not a neutral pass-through: its encoding.c does
     * `is_gr = bytes[*pos] & 0x80; c = bytes[*pos] ^ is_gr`, i.e. it STRIPS the
     * high bit off every byte >= 0x80 (a CP850 0xCD box rule would arrive as
     * 0x4D 'M'). */
    vterm_set_utf8(s->vt, 1);
    s->vts = vterm_obtain_screen(s->vt);
    vterm_screen_enable_altscreen(s->vts, 1);            /* vim/less/mc */
    vterm_screen_set_callbacks(s->vts, &screen_cbs, s);
    vterm_screen_reset(s->vts, 1);                       /* hard reset: allocates buffers */
    vterm_output_set_callback(s->vt, out_cb, s);
    s->ready = 1;
    session_snapshot(s);
    return s;
}

/* Full-screen VIO programs, on the same path as everything else.
 *
 * A VIO program (tedit, ...) paints with Vio* calls and reads keys with
 * KbdCharIn; it writes no byte stream, so a pty alone shows nothing. The shell
 * therefore runs inside an invisible full-screen session whose program,
 * ptyhost.exe, registers vhsub.dll as that session's VIO and KBD subsystem,
 * attaches to OUR pty by name and runs the shell on it. Every VIO call any
 * program of that session makes is then answered by vhsub, which turns screen
 * writes into ANSI on the program's own stdout -- the pty -- and serves
 * KbdCharIn from its stdin. So VIO output reaches libvterm by the same path as
 * every other byte, and the terminal never learns which kind of program is
 * running.
 *
 * The block \SHAREMEM\PMTVIO\<id> is the contract with vhsub: [0] rows,
 * [1] cols (written here, at start and on resize), [2] the count of processes
 * that want raw keys (ptyhost reacts to it), [3] set by ptyhost once it holds
 * the slave.
 *
 * Returns 1 if the host session started. 0 means: no VIO support for this tab,
 * fall back to spawning the shell directly (ptyhost.exe missing, PMTERM_VIOHOST=0,
 * or DosStartSession refused -- e.g. 418 when we were not started from the WPS). */
/* Say, in the terminal itself, why full-screen VIO programs will not display in
 * this window. Never silent: the shell still runs, but a user who
 * then starts tedit deserves to know why nothing appears. */
static void vio_notice(TermSession *s, const char *why, long rc)
{
    char m[256];
    int n = snprintf(m, sizeof m,
        "\x1b[33mpmterminal: full-screen VIO programs will not display in this "
        "window: %s", why);
    if (rc >= 0 && n < (int)sizeof m) n += snprintf(m + n, sizeof m - n, " (rc %ld)", rc);
    if (n < (int)sizeof m) n += snprintf(m + n, sizeof m - n, ".\x1b[0m\r\n");
    if (n > (int)sizeof m - 1) n = sizeof m - 1;
    vterm_input_write(s->vt, m, n);
    vterm_screen_flush_damage(s->vts);
    rdrlog(why, (int)rc, 0);
}

/* Keep the host session out of the Window List (Ctrl+Esc). It is started
 * INVISIBLE, yet the Window List still shows it, and selecting it
 * switches the display to a blank full-screen session. SWCNTRL.uchVisibility
 * SWL_INVISIBLE / fbJump SWL_NOTJUMPABLE (pmshl.h:338-344; IBM pm4 "SWCNTRL
 * Field - uchVisibility": "Invisible in startup list") on the entry whose
 * idProcess is ptyhost. The entry is found through WinQuerySwitchList rather
 * than WinQuerySwitchHandle(NULLHANDLE, pid), which on a miss returns the
 * entry of "the most proximal ancestor process" (pm2 "WinQuerySwitchHandle -
 * Remarks") -- that would be OUR window's entry. Returns 1 if hidden. */
static int vio_hide_switch_entry(TermSession *s, PID pid)
{
    static SWBLOCK *swb;
    const ULONG cap = 256;
    HAB hab = (s->view && s->view->hwnd) ? WinQueryAnchorBlock(s->view->hwnd)
                                         : WinQueryAnchorBlock(HWND_DESKTOP);
    ULONG n, i;
    if (!swb) swb = (SWBLOCK *)malloc(sizeof(SWBLOCK) + cap * sizeof(SWENTRY));
    if (!swb) return 0;
    n = WinQuerySwitchList(hab, swb, sizeof(SWBLOCK) + cap * sizeof(SWENTRY));
    if (n > swb->cswentry) n = swb->cswentry;
    for (i = 0; i < n; i++) {
        SWENTRY *e = &swb->aswentry[i];
        if (e->swctl.idProcess != pid) continue;
        e->swctl.uchVisibility = SWL_INVISIBLE;
        e->swctl.fbJump        = SWL_NOTJUMPABLE;
        return WinChangeSwitchEntry(e->hswitch, &e->swctl) == 0;
    }
    return 0;
}

static int session_start_viohost(TermSession *s, const char *ptyname, const char *shell)
{
    static int seq;
    static char envb[32768];
    extern char **environ;
    char exe[CCHMAXPATH], id[32], nm[96], inputs[CCHMAXPATH * 2];
    PPIB ppib; PTIB ptib;
    PVOID pv = NULL;
    STARTDATA sd;
    ULONG sid = 0;
    PID pid = 0;
    APIRET rc;
    char *p, **e;
    int k = 0;

    if (getenv("PMTERM_VIOHOST") && !strcmp(getenv("PMTERM_VIOHOST"), "0")) return 0;  /* opted out */
    DosGetInfoBlocks(&ptib, &ppib);
    if (DosQueryModuleName(ppib->pib_hmte, sizeof exe, exe)) return 0;
    p = strrchr(exe, '\\');
    if (!p) return 0;
    strcpy(p + 1, "ptyhost.exe");
    if (access(exe, 0) != 0) {
        vio_notice(s, "ptyhost.exe is not installed next to pmterm.exe", -1);
        return 0;
    }

    snprintf(id, sizeof id, "%d_%d", getpid(), ++seq);
    snprintf(nm, sizeof nm, "\\SHAREMEM\\PMTVIO\\%s", id);
    rc = DosAllocSharedMem(&pv, (PSZ)nm, 4096, PAG_COMMIT | PAG_READ | PAG_WRITE);
    if (rc) { vio_notice(s, "could not create the host block", (long)rc); return 0; }
    s->vio_blk = (volatile USHORT *)pv;
    memset(pv, 0, 64);                       /* layout: the top of vhost/ptyhost.c */
    s->vio_blk[0] = (USHORT)s->rows; s->vio_blk[1] = (USHORT)s->cols;
    snprintf(nm, sizeof nm, "\\SEM32\\PMTVIO\\%s", id);
    if (DosCreateMutexSem((PSZ)nm, &s->vio_mtx, 0, FALSE)) s->vio_mtx = 0;

    /* The session gets OUR environment (TERM already set) plus its id. */
    for (e = environ; *e && k < (int)sizeof envb - 512; e++)
        if (strncmp(*e, "PMTVIO_ID=", 10)) { strcpy(envb + k, *e); k += strlen(*e) + 1; }
    k += sprintf(envb + k, "PMTVIO_ID=%s", id) + 1;
    envb[k] = 0;

    snprintf(inputs, sizeof inputs, "%s %s%s", ptyname, shell,
             shell_wants_dash_i(shell) ? " -i" : "");
    memset(&sd, 0, sizeof sd);
    sd.Length      = sizeof sd;
    sd.Related     = SSF_RELATED_CHILD;     /* so DosStopSession can end it */
    sd.FgBg        = SSF_FGBG_BACK;
    sd.TraceOpt    = SSF_TRACEOPT_NONE;
    sd.PgmTitle    = (PSZ)"pmterminal VIO host";
    sd.PgmName     = (PSZ)exe;
    sd.PgmInputs   = (PSZ)inputs;
    sd.Environment = (PBYTE)envb;
    sd.InheritOpt  = SSF_INHERTOPT_PARENT;
    sd.SessionType = SSF_TYPE_FULLSCREEN;   /* VioRegister is accepted only there */
    sd.PgmControl  = SSF_CONTROL_INVISIBLE; /* measured: renders + takes input */
    rc = DosStartSession(&sd, &sid, &pid);
    if (rc && rc != ERROR_SMG_START_IN_BACKGROUND) {
        DosFreeMem(pv); s->vio_blk = NULL;
        if (s->vio_mtx) { DosCloseMutexSem(s->vio_mtx); s->vio_mtx = 0; }
        /* 418 is what a terminal started from a non-desktop process (ssh, a
         * detached job) gets: the Session Manager will not start a session
         * for it. The pty path still works; only VIO hosting is lost. */
        vio_notice(s, rc == 418 ? "the session manager refused to start the host "
                                  "session (pmterminal was not started from the desktop)"
                                : "the host session could not be started", (long)rc);
        return 0;
    }
    s->vio_sid = sid;
    s->child_pid = (int)pid;                /* ptyhost: forwards SIGWINCH to the shell */
    /* Our slave must stay open until ptyhost has opened its own: with no slave
     * holder in between the pty reports EOF and the reader thread quits
     * (measured: a blank window). The session starts asynchronously. */
    {   int waited, hidden = 0;
        for (waited = 0; !s->vio_blk[3] && s->vio_blk[4] < 0x10 && waited < 5000; waited += 20)
            DosSleep(20);
        rdrlog("viohost: start rc / waited ms for attach", (int)rc, waited);
        rdrlog("viohost: attached flag, ptyhost pid", s->vio_blk[3], (int)pid);
        if (!s->vio_blk[3]) {               /* ptyhost failed or never ran: fall back */
            static const char *const why[] = {
                "ptyhost did not start", "ptyhost did not start", "ptyhost did not start",
                "the installed LIBCN0.DLL has no pty support (openpts)",
                "ptyhost could not open the terminal's pty",
                "ptyhost could not start the shell" };
            int code = s->vio_blk[4] >= 0x10 ? s->vio_blk[4] - 0x10 : 0;
            DosStopSession(STOP_SESSION_SPECIFIED, sid);
            s->vio_sid = 0; s->child_pid = 0;
            DosFreeMem(pv); s->vio_blk = NULL;
            if (s->vio_mtx) { DosCloseMutexSem(s->vio_mtx); s->vio_mtx = 0; }
            vio_notice(s, code > 0 && code < 6 ? why[code]
                          : "ptyhost did not attach within 5 seconds", code ? code : -1);
            return 0;
        }
        if (s->vio_blk[5])
            vio_notice(s, "VioRegister of the host subsystem failed", (long)s->vio_blk[5]);
        for (waited = 0; waited < 2000 && !(hidden = vio_hide_switch_entry(s, pid)); waited += 50)
            DosSleep(50);
        rdrlog("viohost: Window List entry hidden, ms", hidden, waited);
    }
    return 1;
}

/* Open a pty, start the reader thread, and start the shell on the slave (through
 * the VIO host when available, directly otherwise). Returns 1 on success.
 * openpty() comes from the pty-enabled LIBC Next, which must be the system's
 * libcn0.dll: loading a second copy beside it (LIBPATHSTRICT + BEGINLIBPATH)
 * breaks kLIBC fork(). */
static int session_start_shell(TermSession *s)
{
    struct winsize ws;
    char banner[128];
    int  bn;

    memset(&ws, 0, sizeof ws);
    ws.ws_col = (unsigned short)s->cols; ws.ws_row = (unsigned short)s->rows;
    char ptyname[64];
    if (openpty(&s->master, &s->slave, ptyname, NULL, &ws) != 0) {
        static const char failmsg[] = "\x1b[31mopenpty FAILED\x1b[0m\r\n";
        vterm_input_write(s->vt, failmsg, sizeof failmsg - 1);
        vterm_screen_flush_damage(s->vts);
        return 0;
    }
    /* The MASTER is non-blocking. Writes happen on the PM thread, and a
     * blocking master is bounded but not instant: ptyWrite sleeps in 16 ms
     * slices up to PTY_WR_MASTER_SLICES (about a second) before giving up, which
     * would freeze the window whenever a full-screen app stopped draining. With
     * O_NONBLOCK a full ring answers EAGAIN at once and session_write() queues
     * the remainder. Safe for the reader thread, which is select()-gated and
     * already treats EAGAIN as "nothing yet" rather than as an error.
     * The SLAVE is deliberately left blocking: it belongs to the shell. */
    {
        int fl = fcntl(s->master, F_GETFL, 0);
        if (fl == -1 || fcntl(s->master, F_SETFL, fl | O_NONBLOCK) == -1) {
            static const char nbmsg[] =
                "\x1b[33m(master stayed blocking: input may stall under load)\x1b[0m\r\n";
            vterm_input_write(s->vt, nbmsg, sizeof nbmsg - 1);
        }
    }

    /* No identity banner. The scrollback warning is not decoration -- a
     * failed ring allocation is otherwise completely silent, and the user would
     * just find that scrollback does nothing. */
    if (!s->sb) {
        bn = snprintf(banner, sizeof banner,
            "\x1b[31m(no scrollback: ring allocation failed)\x1b[0m\r\n");
        vterm_input_write(s->vt, banner, bn);
        vterm_screen_flush_damage(s->vts);
    }

    fcntl(s->master, F_SETFD, FD_CLOEXEC);   /* master must NOT reach bash */
    s->reader_tid = (TID)_beginthread(session_reader, NULL, 32768, s);

    /* (the advisory runs after the shell is spawned -- see the end of this function) */
    /* The terminal sets ONLY what the terminal knows. TERM describes what WE
     * emulate, so the system cannot supply it and we must. Everything else comes
     * from OS/2: HOME and PATH as CONFIG.SYS set them (a hard-coded HOME may not
     * exist, and a hard-coded PATH drops whatever the system added), and no PS1,
     * so the user's own profile -- or bash's default -- decides the prompt. */
    putenv("TERM=xterm");                     /* libvterm emulates xterm */
    if (session_start_viohost(s, ptyname, shell_for_session(s->shell_path, sizeof s->shell_path))) {
        /* ptyhost holds the slave now (it opened it by name) */
    } else
    {   /* Interactive bash. Point 0/1/2 at the slave across the spawn only, then
         * restore. dup() can fail (a PM app may not hold 0/1/2 open); guard each
         * save so a -1 is not fed back to dup2 -- restore by closing instead. */
        int o0 = dup(0), o1 = dup(1), o2 = dup(2);
        dup2(s->slave, 0); dup2(s->slave, 1); dup2(s->slave, 2);
        /* -i, NOT -l:
         *
         *   bash -i    (interactive, non-login) reads ~/.bashrc
         *   bash -l -i (interactive LOGIN)      reads /etc/profile and the first
         *                                       of ~/.bash_profile, ~/.bash_login,
         *                                       ~/.profile -- and NOT ~/.bashrc
         *
         * Measured both ways with a marker PS1 in ~/.bashrc: the non-login shell
         * picked it up, the login shell did not. -l would silently disable the
         * very file the Create ~/.bashrc feature writes.
         *
         * Non-login is also the conventional default for a terminal emulator;
         * xfce4-terminal ships "Run command as login shell" OFF. If a login shell
         * is ever wanted it belongs behind that preference, not hardcoded. */
        {   const char *path = shell_for_session(s->shell_path, sizeof s->shell_path);
            const char *base = strrchr(path, '/');
            base = base ? base + 1 : path;
            s->child_pid = shell_wants_dash_i(path)
                         ? spawnl(P_NOWAIT, path, base, "-i", (char *)0)
                         : spawnl(P_NOWAIT, path, base, (char *)0);
        }
        if (o0 >= 0) { dup2(o0, 0); close(o0); } else close(0);
        if (o1 >= 0) { dup2(o1, 1); close(o1); } else close(1);
        if (o2 >= 0) { dup2(o2, 2); close(o2); } else close(2);
    }
    /* Deliberately do NOT pre-set the pty's foreground group here. bash's
     * job-control init loops `while (tcgetpgrp(tty) != getpgrp()) kill(0,SIGTTIN)`
     * and its pgrp is INHERITED from us; claiming the terminal for the child pid
     * would never match and would suspend the shell on SIGTTIN. Leaving it
     * unclaimed lets tcgetpgrp() answer with our group; bash then claims it. */
    close(s->slave); s->slave = -1;          /* bash is the only slave holder */
    /* After the shell exists, so the advisory can name the one actually chosen.
     * Writes nothing to disk -- it only reports (see session_env_advice). */
    session_env_advice(s);
    return 1;
}


/* Is pid still running? The shell is our kLIBC child, but with the VIO host
 * child_pid is ptyhost, a SESSION child: waitpid() answers ECHILD for it at
 * once, which would read as "gone" and skip the process-tree kill. kill(pid, 0)
 * asks LIBC's process table (then the kernel) instead. */
static int pid_alive(pid_t pid)
{
    int st;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == 0)   return 1;                  /* our child, still running */
    if (r == pid) return 0;                  /* our child, now reaped */
    return kill(pid, 0) == 0;
}

/* Ordered teardown of one session (avoids a reader-thread use-after-free):
 *   1. Mark stopping. The bounded-select reader exits within one 200 ms slice on
 *      this flag alone -- no dependency on the child dying or on EOF.
 *   2. JOIN the reader (DosWaitThread): after it returns nothing can touch this
 *      session, its view->hwnd, or the master fd again.
 *   3. THEN end the shell (SIGHUP, then the process tree if it lingers), close
 *      the master, free libvterm, free. */
static void session_close(TermSession *s)
{
    if (!s) return;
    s->stopping = 1;
    if (s->reader_tid != (TID)-1) {
        TID tid = s->reader_tid;
        DosWaitThread(&tid, DCWW_WAIT);      /* reader exits on `stopping` */
        s->reader_tid = (TID)-1;
    }
    if (s->vio_sid) {                        /* ends ptyhost, the shell and its children */
        DosStopSession(STOP_SESSION_SPECIFIED, s->vio_sid);
        s->vio_sid = 0;
    }
    if (s->vio_blk) { DosFreeMem((PVOID)s->vio_blk); s->vio_blk = NULL; }
    if (s->vio_mtx) { DosCloseMutexSem(s->vio_mtx); s->vio_mtx = 0; }
    if (s->child_pid > 0) {
        /* Ask first (SIGHUP, as closing a terminal does on Unix), then, if the
         * shell is still there after half a second, end it and everything it
         * started: many ported programs never act on a signal. */
        int i;
        pid_t pid = s->child_pid;
        kill(-pid, SIGHUP);
        kill(pid, SIGHUP);
        for (i = 0; i < 10 && pid_alive(pid); i++)
            DosSleep(50);
        if (i == 10) {
            DosKillProcess(DKP_PROCESSTREE, (PID)pid);
            for (i = 0; i < 20 && pid_alive(pid); i++)
                DosSleep(50);
        }
        s->child_pid = 0;
    }
    if (s->view && s->view->hwnd)                /* no timer for a dead session */
        WinStopTimer(WinQueryAnchorBlock(s->view->hwnd), s->view->hwnd, IDT_DRAIN);
    free(s->wr_buf); s->wr_buf = NULL; s->wr_len = s->wr_cap = 0;
    if (s->master >= 0) { close(s->master); s->master = -1; }
    if (s->slave  >= 0) { close(s->slave);  s->slave  = -1; }
    if (s->vt) { vterm_free(s->vt); s->vt = NULL; s->vts = NULL; }
    free(s->sb); free(s->sb_len);
    free(s);
}

/* ------- input (WM_CHAR -> key bytes) ---------------------------------------- */
/* Navigation/editing keys route through libvterm so encoding tracks the app
 * cursor/keypad mode and gains Ins/Del/PgUp/PgDn; the output callback
 * writes the encoded bytes to the master. Plain chars and control codes (which
 * PM already delivers correctly, e.g. Ctrl+C = 0x03) go straight to the master,
 * preserving the tested behaviour. */
static void session_on_char(TermSession *s, MPARAM mp1, MPARAM mp2)
{
    USHORT fs   = SHORT1FROMMP(mp1);     /* KC_* flags               */
    USHORT usch = SHORT1FROMMP(mp2);     /* character code           */
    USHORT usvk = SHORT2FROMMP(mp2);     /* virtual-key code         */
    char   c;

    if (!s) return;
    if (fs & KC_KEYUP) return;           /* key-down only            */

    /* Control chords. IMPORTANT: on this PM build a Ctrl+<letter> key-DOWN arrives
     * WITHOUT the KC_CHAR flag, carrying the plain letter in usch (e.g. Ctrl+C ->
     * usch='c'); the C0 code (0x03) only appears on the key-UP, which we ignore.
     * (The IBM-documented behaviour -- KC_CHAR set with usch already 1..26 -- also
     * occurs on some setups.) So whenever Ctrl is held on a non-virtual key,
     * synthesize the C0 code from the character ourselves; this feeds ^C to the
     * pty as 0x03, which the line discipline turns into SIGINT for the fg group.
     * Handles both deliveries: a real 0x03 in usch falls through as < 0x20. */
    if ((fs & KC_CTRL) && !(fs & KC_ALT) && !(fs & KC_VIRTUALKEY)) {
        int ch = usch & 0xFF;
        if      (ch >= 'a' && ch <= 'z') ch = ch - 'a' + 1;   /* ^A..^Z = 1..26 */
        else if (ch >= 'A' && ch <= 'Z') ch = ch - 'A' + 1;
        else if (ch == ' ' || ch == '2' || ch == '@') ch = 0; /* ^@ / ^Space = NUL */
        else if (ch == '[') ch = 0x1B;                        /* ^[ = ESC */
        else if (ch == '\\') ch = 0x1C;
        else if (ch == ']') ch = 0x1D;
        else if (ch == '^' || ch == '6') ch = 0x1E;
        else if (ch == '_' || ch == '/') ch = 0x1F;
        if (ch >= 0 && ch < 0x20) { c = (char)ch; session_feed(s, &c, 1); return; }
    }

    if (fs & KC_VIRTUALKEY) {
        VTermModifier mod = VTERM_MOD_NONE;
        if (fs & KC_SHIFT) mod |= VTERM_MOD_SHIFT;
        if (fs & KC_ALT)   mod |= VTERM_MOD_ALT;
        if (fs & KC_CTRL)  mod |= VTERM_MOD_CTRL;

        /* Scrollback navigation: Shift+PgUp/PgDn page, Shift+Home/End
         * jump to the oldest line / the live screen. These chords are the
         * terminal's OWN, so they are always CONSUMED here and never delivered to
         * the application -- in the alt-screen (where scrollback is excluded) they
         * simply do nothing, rather than leaking a half-decoded `\e[5;2~` into a
         * full-screen editor. Plain PgUp/PgDn (no Shift) still reach the app below.
         * KC_SHIFT = 0x0008 [DOC-IBM pmwin.h WM_CHAR key flags]. */
        if (mod == VTERM_MOD_SHIFT && s->sb) {
            int page = s->rows > 1 ? s->rows - 1 : 1;
            switch (usvk) {
            case VK_PAGEUP:   if (!s->altscreen) session_set_view(s, s->sb_view + page); return;
            case VK_PAGEDOWN: if (!s->altscreen) session_set_view(s, s->sb_view - page); return;
            case VK_HOME:     if (!s->altscreen) session_set_view(s, s->sb_count);       return;
            case VK_END:      if (!s->altscreen) session_set_view(s, 0);                 return;
            default: break;
            }
        }
        /* F1-F12: the OS/2 VK_F1..VK_F12 codes are contiguous, so map
         * straight onto libvterm's VTERM_KEY_FUNCTION(1..12). libvterm emits the
         * xterm-style sequences (\eOP.. / \e[..~), honouring the app's mode, so
         * full-screen programs (vim, mc, nano) get their function keys.
         * CAVEAT: F1 and F10 never reach here -- the system default accelerator
         * table translates them in WinTranslateAccel (called inside WinGetMsg)
         * BEFORE the message is dispatched, so no window proc sees the WM_CHAR:
         * F10 -> WM_SYSCOMMAND/SC_APPMENU=0x8006 (activate the action bar) and
         * F1 -> WM_HELP (0x22) [IBM pm4.txt; PMMERGE TranslateAccel]. So F1=Help
         * and F10=menu are PM/CUA-reserved. Reclaiming F10 would mean suppressing
         * SC_APPMENU, which is also how Alt+T opens the menu -- so it stays the
         * menu key. The other ten F-keys reach the app. */
        if (usvk >= VK_F1 && usvk <= VK_F12) {
            session_vt_key(s, VTERM_KEY_FUNCTION(usvk - VK_F1 + 1), mod);
            return;
        }
        switch (usvk) {
        case VK_UP:       session_vt_key(s, VTERM_KEY_UP,       mod); return;
        case VK_DOWN:     session_vt_key(s, VTERM_KEY_DOWN,     mod); return;
        case VK_RIGHT:    session_vt_key(s, VTERM_KEY_RIGHT,    mod); return;
        case VK_LEFT:     session_vt_key(s, VTERM_KEY_LEFT,     mod); return;
        case VK_HOME:     session_vt_key(s, VTERM_KEY_HOME,     mod); return;
        case VK_END:      session_vt_key(s, VTERM_KEY_END,      mod); return;
        case VK_PAGEUP:   session_vt_key(s, VTERM_KEY_PAGEUP,   mod); return;
        case VK_PAGEDOWN: session_vt_key(s, VTERM_KEY_PAGEDOWN, mod); return;
        case VK_INSERT:   session_vt_key(s, VTERM_KEY_INS,      mod); return;
        case VK_DELETE:   session_vt_key(s, VTERM_KEY_DEL,      mod); return;
        case VK_NEWLINE:                          /* main Enter -> CR (readline) */
        case VK_ENTER:     session_feed(s, "\r", 1);   return;
        case VK_BACKSPACE: session_feed(s, "\x7f", 1); return;  /* DEL = erase */
        case VK_TAB:       session_feed(s, "\t", 1);   return;
        case VK_ESC:       session_feed(s, "\x1b", 1); return;
        case VK_SPACE:     session_feed(s, " ", 1);    return;
        default:           break;
        }
    }
    if ((fs & KC_CHAR) && usch && usch < 0x80) {
        c = (char)usch;                           /* printable/control -> straight to bash */
        session_feed(s, &c, 1);
    }
}

/* ============================================================================ *
 *  TermView -- the window and its double-buffered drawing surface
 * ============================================================================ */

static void view_free_backbuffer(TermView *v)
{
    if (v->hpsMem) {
        GpiSetBitmap(v->hpsMem, NULLHANDLE);        /* unselect before delete */
        if (v->hbm) { GpiDeleteBitmap(v->hbm); v->hbm = NULLHANDLE; }
        GpiDestroyPS(v->hpsMem); v->hpsMem = NULLHANDLE;
    }
    if (v->hdcMem) { DevCloseDC(v->hdcMem); v->hdcMem = NULLHANDLE; }
    v->bmcx = v->bmcy = 0;
}

/* Resolve a face/family name to ONE specific physical font and pin it, so a fixed
 * face can never silently fall back to Courier [os2-reviewer C2; model:
 * ~/os2dev/notepad2/scintilla/os2/PlatPM.cxx ResolveFaceToFattrs]. GpiQueryFonts
 * (os2emx.h:9167) enumerates the public physical fonts matching `name`; we take
 * the first OUTLINE face (fsDefn & FM_DEFN_OUTLINE, os2emx.h:1115), else the IMAGE
 * instance nearest the requested size by sNominalPointSize (decipoints; a point is
 * 10 decipoints) [IBM gpi3.txt]. FONTMETRICS.lMatch is the handle to that exact
 * physical font; placing it in FATTRS.lMatch (os2emx.h:1213) asks for it and
 * nothing else [gpi-fonts-and-metafiles.md 2.1]. Returns 1 with *out fully pinned,
 * 0 if `name` has no public font (caller keeps the dialog's FATTRS = name-only). */
static int font_resolve(HPS hps, const char *name, LONG pts_fixed,
                        FATTRS *out, int *isOutline)
{
    LONG want = 0, avail, i;
    LONG deci_want = ((LONG)(pts_fixed >> 16)) * 10;   /* points -> decipoints */
    FONTMETRICS *fm;
    int  best = -1, best_outline = 0;
    LONG best_delta = 0;

    if (hps == NULLHANDLE || !name || !name[0]) return 0;
    avail = GpiQueryFonts(hps, QF_PUBLIC, (PCSZ)name, &want,
                          (LONG)sizeof(FONTMETRICS), NULL);
    if (avail <= 0) return 0;
    fm = (FONTMETRICS *)malloc((size_t)avail * sizeof(FONTMETRICS));
    if (!fm) return 0;
    want = avail;
    GpiQueryFonts(hps, QF_PUBLIC, (PCSZ)name, &want,
                  (LONG)sizeof(FONTMETRICS), fm);
    if (want <= 0) { free(fm); return 0; }

    for (i = 0; i < want; i++) {
        if (fm[i].fsDefn & FM_DEFN_OUTLINE) { best = (int)i; best_outline = 1; break; }
        {   LONG deci = fm[i].sNominalPointSize;
            LONG d = deci > deci_want ? deci - deci_want : deci_want - deci;
            if (best < 0 || d < best_delta) { best = (int)i; best_outline = 0; best_delta = d; }
        }
    }
    if (best < 0) { free(fm); return 0; }

    memset(out, 0, sizeof *out);
    out->usRecordLength = sizeof(FATTRS);
    out->lMatch     = fm[best].lMatch;        /* "this physical font", not "like it" */
    out->idRegistry = fm[best].idRegistry;
    out->usCodePage = fm[best].usCodePage;
    strncpy(out->szFacename, fm[best].szFacename, FACESIZE - 1);
    if (best_outline) {
        out->fsFontUse = FATTR_FONTUSE_OUTLINE | FATTR_FONTUSE_TRANSFORMABLE;
        out->lMaxBaselineExt = 0;             /* the char box supplies the size */
        out->lAveCharWidth   = 0;
    } else {
        out->fsFontUse = 0;                   /* image font: NOT sized via char box */
        out->lMaxBaselineExt = fm[best].lMaxBaselineExt;
        out->lAveCharWidth   = fm[best].lAveCharWidth;
    }
    *isOutline = best_outline;
    free(fm);
    return 1;
}

/* Select v's font into hpsMem and set the cell size. The default forces
 * a 9x16 char box (font_boxcx>0); a user-chosen font derives the cell from the
 * realised metrics: cellw = lMaxCharInc (fixed-pitch advance), cellh =
 * lMaxBaselineExt (line height), cbaseline = lMaxDescender. An OUTLINE font
 * (font_outline) is first sized from the point size (em pels = pts * screen-Y-res
 * / 72); an IMAGE font is used at the physical size font_resolve pinned. */
/* Create and select the logical font at lcid 1 for a given code page. Any
 * previous lcid 1 is deselected and deleted first: the UTF-8 probe below can bind
 * twice, and GpiCreateLogFont onto an id that is still selected is refused. */
static void font_bind_cp(TermView *v, USHORT cp)
{
    GpiSetCharSet(v->hpsMem, LCID_DEFAULT);
    GpiDeleteSetId(v->hpsMem, 1L);
    v->font_fa.usCodePage = cp;
    GpiCreateLogFont(v->hpsMem, NULL, 1L, &v->font_fa);
    GpiSetCharSet(v->hpsMem, 1L);
}

/* Does the selected font actually DRAW UTF-8, or did GPI merely say it would?
 * GpiCreateLogFont's return code cannot answer: measured on WSeB 4.5 it answers
 * FONT_MATCH for usCodePage 1208, for 65001 and for a nonexistent 9999 alike, and
 * then draws the bytes one at a time regardless. So ask by BEHAVIOUR -- lay out
 * the two bytes of U+00E9 and count the characters GPI made of them. One (the
 * point past the pair left untouched by an image font, or equal to the previous
 * point for an outline one) means 1208 is live; two means this is a single-byte
 * page. Technique from pmft (src/pmft.c:505), re-measured here on our own PS.
 * Probed per realised font, never assumed: the one face measured by hand was the
 * default, and a font chosen from the dialog is a different question each time. */
#define UTF8_PROBE_UNSET  0x7F3F1E2DL
static int font_draws_utf8(HPS hps)
{
    POINTL st, apt[3];
    st.x = 0; st.y = 0;
    apt[2].x = UTF8_PROBE_UNSET;
    if (!GpiQueryCharStringPosAt(hps, &st, 0, 2, (PCH)"\xC3\xA9", NULL, apt))
        return 0;
    return apt[2].x == UTF8_PROBE_UNSET || apt[2].x == apt[1].x;
}

/* What face did GPI ACTUALLY bind, and did the UTF-8 probe pass?
 * PMTERM_DEBUG=font records it. font_draws_utf8() only asks whether the CODE PAGE
 * took -- it says nothing about WHOSE glyphs arrived -- so a substituted face
 * passes it and then draws every ASCII letter as something else. This records
 * the face name so that case is visible instead of inferred. */
static void fontlog(TermView *v, const char *where)
{
    static int on = -1;
    FONTMETRICS fm;
    FILE *f;
    if (on < 0) on = dbg_on("font");
    if (!on) return;
    memset(&fm, 0, sizeof fm);
    GpiQueryFontMetrics(v->hpsMem, sizeof fm, &fm);
    f = dbg_open();
    if (f) {
        fprintf(f, "%-8s asked='%s' cp=%u -> got face='%s' cp=%u utf8=%d "
                   "cell=%dx%d maxinc=%ld\n",
                where, v->font_fa.szFacename, (unsigned)v->font_fa.usCodePage,
                fm.szFacename, (unsigned)fm.usCodePage, v->font_utf8,
                v->cellw, v->cellh, fm.lMaxCharInc);
        fclose(f);
    }
}

static void view_realize_font(TermView *v)
{
    FONTMETRICS fm; SIZEF box;
    if (v->font_boxcx > 0) {                  /* the built-in default: forced 9x16 */
        box.cx = MAKEFIXED(v->font_boxcx, 0);
        box.cy = MAKEFIXED(v->font_boxcy, 0);
        font_bind_cp(v, PMT_CP_UTF8);
        GpiSetCharBox(v->hpsMem, &box);
        v->font_utf8 = font_draws_utf8(v->hpsMem);
        if (!v->font_utf8) {                  /* no UTF-8 here: back to a byte page */
            font_bind_cp(v, 0);
            GpiSetCharBox(v->hpsMem, &box);
        }
        v->cellw = v->font_boxcx; v->cellh = v->font_boxcy; v->cbaseline = 2;
        fontlog(v, "default");
        return;
    }
    /* Lazily re-resolve a persisted face against the CURRENT screen (a window PS --
     * GpiQueryFonts wants a screen-compatible PS; lMatch for a public PM font is
     * valid on the screen-associated memory PS we draw into). We never persisted
     * lMatch [os2-reviewer: it is device-specific], so this rebinds it here. */
    if (v->font_needs_resolve) {
        HPS q = WinGetPS(v->hwnd);
        int resolved = 0;
        if (q != NULLHANDLE) {
            FATTRS r; int outl = v->font_outline;
            if (font_resolve(q, v->font_fa.szFacename, v->font_pts, &r, &outl)) {
                v->font_fa = r; v->font_outline = outl; resolved = 1;
            }
            WinReleasePS(q);
        }
        v->font_needs_resolve = 0;
        if (!resolved) {
            /* The face is not on this machine (or GpiQueryFonts failed). Fall back
             * to the previous default -- Courier forced to a 9x16 box -- rather
             * than letting GpiCreateLogFont substitute something arbitrary and
             * sizing cells from ITS metrics. Announced nowhere, because a terminal
             * that opens is better than one that reports a font problem; the cell
             * size makes it obvious enough. */
            memset(&v->font_fa, 0, sizeof v->font_fa);
            v->font_fa.usRecordLength = sizeof v->font_fa;
            strcpy(v->font_fa.szFacename, "Courier");
            v->font_fa.fsFontUse = FATTR_FONTUSE_TRANSFORMABLE;
            strcpy(v->font_family, "Courier");
            v->font_outline = 0;
            v->font_boxcx = CELLW; v->font_boxcy = CELLH;
            view_realize_font(v);          /* re-enter on the forced-box branch */
            return;
        }
    }
    if (v->font_outline) {                        /* scalable: size from the point size */
        /* pels = points * screen-font-res / 72; in a PU_PELS PS the char box is
         * pels. Size from the SCREEN device resolution (v->dev_fontresy, from
         * DevQueryCaps CAPS_VERTICAL_FONT_RES). Do NOT use this font's own
         * FONTMETRICS.sYDeviceRes: for an OUTLINE font that field is the Em
         * square's notional-units-per-Em (~1000, a font property), not a device
         * DPI [IBM gpi3.txt, FONTMETRICS.sYDeviceRes] -- feeding 1000 into
         * pts*res/72 once blew a 16pt box up to a 133x253 cell. Guard a bad read.
         * Computed BEFORE the bind: it depends only on the point size and the
         * screen, and the UTF-8 probe may bind twice, each needing the box set. */
        LONG res = v->dev_fontresy;
        LONG em;
        if (res < 20 || res > 400) res = 96;
        em = (LONG)(((double)v->font_pts / 65536.0) * (double)res / 72.0 + 0.5);
        if (em < 4) em = 12;
        box.cx = MAKEFIXED(em, 0); box.cy = MAKEFIXED(em, 0);
    }
    font_bind_cp(v, PMT_CP_UTF8);
    if (v->font_outline) GpiSetCharBox(v->hpsMem, &box);
    v->font_utf8 = font_draws_utf8(v->hpsMem);
    if (!v->font_utf8) {                          /* no UTF-8 here: back to a byte page */
        font_bind_cp(v, 0);
        if (v->font_outline) GpiSetCharBox(v->hpsMem, &box);
    }
    memset(&fm, 0, sizeof fm);
    GpiQueryFontMetrics(v->hpsMem, sizeof fm, &fm);
    v->cellw     = fm.lMaxCharInc     > 0 ? (int)fm.lMaxCharInc     : 9;
    v->cellh     = fm.lMaxBaselineExt > 0 ? (int)fm.lMaxBaselineExt : 16;
    v->cbaseline = (int)fm.lMaxDescender;
    if (v->cbaseline < 0) v->cbaseline = 0;
    /* Backstop: never let a misbehaving font hand back an unusable cell. Bounds
     * are generous (any sane terminal font fits); out of range -> the 9x16 default. */
    if (v->cellw < 3 || v->cellw > 100 || v->cellh < 4 || v->cellh > 160) {
        v->cellw = CELLW; v->cellh = CELLH; v->cbaseline = 2;
    }
}

/* (Re)create the back-buffer at cx x cy pels, format-compatible with the screen.
 * Sets up the colour table + monospace font ONCE, then clears to black. */
static int view_make_backbuffer(TermView *v, HPS hpsScreen, LONG cx, LONG cy)
{
    HAB   hab = WinQueryAnchorBlock(v->hwnd);
    HDC   hdcScreen = GpiQueryDevice(hpsScreen);
    SIZEL sizl;
    BITMAPINFOHEADER2 bmp;
    LONG  bitcount = 24;

    view_free_backbuffer(v);
    if (cx < 1) cx = 1;  if (cy < 1) cy = 1;

    v->hdcMem = DevOpenDC(hab, OD_MEMORY, (PSZ)"*", 0L, NULL, hdcScreen);
    if (!v->hdcMem) return 0;
    sizl.cx = 0; sizl.cy = 0;   /* PS grows to the bitmap */
    v->hpsMem = GpiCreatePS(hab, v->hdcMem, &sizl, PU_PELS | GPIA_ASSOC | GPIT_MICRO);
    if (!v->hpsMem) { DevCloseDC(v->hdcMem); v->hdcMem = NULLHANDLE; return 0; }

    if (hdcScreen)
        DevQueryCaps(hdcScreen, CAPS_COLOR_BITCOUNT, 1L, &bitcount);
    /* Screen device font resolution (pels/inch) for point->pel font sizing. Ask
     * the DEVICE (DevQueryCaps), not the font: an outline font's own
     * FONTMETRICS.sYDeviceRes is notional-units-per-Em (~1000), not a DPI [IBM
     * gpi3.txt], and using it blew an outline char box up to a 133x253 cell. */
    v->dev_fontresx = v->dev_fontresy = 0;
    if (hdcScreen) {
        DevQueryCaps(hdcScreen, CAPS_HORIZONTAL_FONT_RES, 1L, &v->dev_fontresx);
        DevQueryCaps(hdcScreen, CAPS_VERTICAL_FONT_RES,   1L, &v->dev_fontresy);
    }
    memset(&bmp, 0, sizeof bmp);
    bmp.cbFix     = sizeof bmp;
    bmp.cx        = cx;
    bmp.cy        = cy;
    bmp.cPlanes   = 1;
    bmp.cBitCount = (USHORT)(bitcount > 0 ? bitcount : 24);
    v->hbm = GpiCreateBitmap(v->hpsMem, &bmp, 0L, NULL, NULL);
    if (!v->hbm) { view_free_backbuffer(v); return 0; }
    GpiSetBitmap(v->hpsMem, v->hbm);
    v->bmcx = cx; v->bmcy = cy;

    /* RGB mode: GpiSetColor takes a literal 24-bit RGB rather than a table index
     * [IBM gpi3.txt:14078 "switched into RGB mode by ... LCOLF_RGB (no color array
     * is passed)"; LCOLF_RGB=3 os2emx.h:8698] -- so cells can carry 256/truecolour
     * instead of only the 16 palette slots. */
    GpiCreateLogColorTable(v->hpsMem, 0L, LCOLF_RGB, 0L, 0L, NULL);
    view_realize_font(v);           /* select the font + set cellw/cellh/cbaseline */

    { POINTL bl, tr; bl.x = 0; bl.y = 0; tr.x = cx - 1; tr.y = cy - 1;
      GpiSetColor(v->hpsMem, 0L); GpiMove(v->hpsMem, &bl);
      GpiBox(v->hpsMem, DRO_FILL, &tr, 0L, 0L); }
    return 1;
}

/* Render the frontmost session's cell model into the back-buffer bitmap. */
/* ---- selection & clipboard -------------------------------- */

/* Pixel (window coords, PM y-up) -> display cell, clamped to the grid. Mirrors
 * view_render's placement: row r occupies y in [top-(r+1)*cellh, top-r*cellh-1]
 * with top = bmcy, and column c occupies x in [c*cellw, (c+1)*cellw-1] (cell size
 * is per-view and changes with the font). */
static void view_point_to_cell(TermView *v, LONG x, LONG y, int *pr, int *pc)
{
    int rows = 1, cols = 1, r, c;
    if (v->cur) { rows = v->cur->rows; cols = v->cur->cols; }
    c = (int)(x / v->cellw);
    r = (int)((v->bmcy - 1 - y) / v->cellh);
    if (c < 0) c = 0; if (c > cols - 1) c = cols - 1;
    if (r < 0) r = 0; if (r > rows - 1) r = rows - 1;
    *pr = r; *pc = c;
}

/* ---- mouse reporting to the application ------------------- */

/* Shift held now? The xterm convention: Shift forces LOCAL selection even while
 * an app has mouse tracking on, so the user can still copy text out of mc/vim.
 * WinGetKeyState high bit (0x8000) = key currently down [os2emx.h:7238; VK_SHIFT
 * 0x09]. */
static int mouse_shift_held(void)
{
    return (WinGetKeyState(HWND_DESKTOP, VK_SHIFT) & 0x8000) != 0;
}

/* PM modifier state -> VTermModifier (VTERM_MOD_* = SHIFT 0x01 / ALT 0x02 /
 * CTRL 0x04, vterm_keycodes.h). VK_CTRL 0x0a, VK_ALT 0x0b (os2emx.h). */
static VTermModifier pm_vt_mods(void)
{
    VTermModifier m = VTERM_MOD_NONE;
    if (WinGetKeyState(HWND_DESKTOP, VK_SHIFT) & 0x8000) m |= VTERM_MOD_SHIFT;
    if (WinGetKeyState(HWND_DESKTOP, VK_CTRL)  & 0x8000) m |= VTERM_MOD_CTRL;
    if (WinGetKeyState(HWND_DESKTOP, VK_ALT)   & 0x8000) m |= VTERM_MOD_ALT;
    return m;
}

/* Should this mouse event go to the APP rather than the local selection? Only
 * when the app enabled tracking, we're on the live screen (tracking is
 * meaningless in scrollback), and Shift is not overriding. */
static int view_mouse_to_app(TermView *v)
{
    return v && v->cur && v->cur->vt
        && v->cur->mouse_mode != VTERM_PROP_MOUSE_NONE
        && v->cur->sb_view == 0
        && !mouse_shift_held();
}

/* Report a button transition to the app at pixel (x,y). libvterm uses the
 * position of the last vterm_mouse_move, so move first, then button. `vtbutton`
 * is the X button number (1=left, 2=middle, 3=right). */
static void view_mouse_report(TermView *v, LONG x, LONG y, int vtbutton, int pressed)
{
    int r, c;
    if (!v->cur || !v->cur->vt) return;
    view_point_to_cell(v, x, y, &r, &c);
    vterm_mouse_move(v->cur->vt, r, c, pm_vt_mods());
    vterm_mouse_button(v->cur->vt, vtbutton, pressed ? 1 : 0, pm_vt_mods());
}

/* ---- mouse wheel ---------------------------------------------------------- *
 * OS/2 has no standard wheel message (none in Toolkit 4.5 pmwin.h). What
 * arrives depends on the mouse driver:
 *   AMouse, registered      -> WM_MOUSEWHEEL_VERT (WM_USER+3111), mp1 high
 *                              SHORT = -lines*120 for UP (AMouse pmwinmou.h;
 *                              sign measured)
 *   AMouse, unregistered    -> WM_VSCROLL SB_LINEUP/DOWN (handled below)
 *   VirtualBox VBoxMouse.sys-> real Up/Down arrow keys injected into KBD$
 *                              (IBM DDK mouse/scroll kbd.c); told apart
 *                              from a keypress by its key-up already being
 *                              queued with the SAME message time (86/86 notches
 *                              measured; a real key's up came >= 12 ms later).
 * All three end up in view_wheel(), which routes like xterm: scrollback at a
 * normal screen, buttons 4/5 to a mouse-reporting app, arrow keys to a
 * full-screen app on the alternate screen (less, man, nano). */
#define WM_MOUSEWHEEL_VERT_AMOUSE  (WM_USER + 3111)

static void wheel_register_amouse(HWND hwnd)
{
    HMODULE hmod; PFN pfn; CHAR fail[16];
    if (DosLoadModule(fail, sizeof fail, (PSZ)"AMOUDLL", &hmod) != 0)
        return;                                   /* no AMouse: nothing to do */
    if (DosQueryProcAddr(hmod, 0, (PSZ)"WinRegisterForWheelMsg", &pfn) == 0)
        ((BOOL (APIENTRY *)(HWND, ULONG))pfn)(hwnd, 0 /* AW_NONE: the client */);
}

/* lines > 0 = wheel up (toward older output). */
static void view_wheel(TermView *v, int lines)
{
    TermSession *s = v ? v->cur : NULL;
    int i, n = lines < 0 ? -lines : lines;
    if (!s || !s->vt || !lines) return;
    if (view_mouse_to_app(v)) {                  /* app tracks the mouse      */
        POINTL pt;
        WinQueryPointerPos(HWND_DESKTOP, &pt);
        WinMapWindowPoints(HWND_DESKTOP, v->hwnd, &pt, 1);
        for (i = 0; i < n; i++)
            view_mouse_report(v, pt.x, pt.y, lines > 0 ? 4 : 5, 1);
    } else if (s->altscreen) {                   /* full-screen app: arrows   */
        for (i = 0; i < n; i++)
            session_vt_key(s, lines > 0 ? VTERM_KEY_UP : VTERM_KEY_DOWN, VTERM_MOD_NONE);
    } else {                                     /* the shell: scrollback     */
        session_set_view(s, s->sb_view + lines);
    }
}

/* Order the anchor/end pair into reading order (start <= end). */
static void view_sel_bounds(TermView *v, int *r0, int *c0, int *r1, int *c1)
{
    if (v->sel_ar < v->sel_cr ||
        (v->sel_ar == v->sel_cr && v->sel_ac <= v->sel_cc)) {
        *r0 = v->sel_ar; *c0 = v->sel_ac; *r1 = v->sel_cr; *c1 = v->sel_cc;
    } else {
        *r0 = v->sel_cr; *c0 = v->sel_cc; *r1 = v->sel_ar; *c1 = v->sel_ac;
    }
}

/* Is display cell (r,c) inside the selection? Linear (wrap-aware) span: every
 * cell from the start to the end in reading order. */
static int view_sel_has(TermView *v, int r, int c)
{
    int r0, c0, r1, c1;
    if (!v->sel_on) return 0;
    view_sel_bounds(v, &r0, &c0, &r1, &c1);
    if (r < r0 || r > r1) return 0;
    if (r == r0 && c < c0) return 0;
    if (r == r1 && c > c1) return 0;
    return 1;
}

/* Drop the selection; repaint if it was showing. */
static void view_clear_selection(TermView *v)
{
    if (!v || !v->sel_on) return;
    v->sel_on = 0;
    view_render(v);
    if (v->hwnd) WinInvalidateRect(v->hwnd, NULL, FALSE);
}

/* Extract the selected text (wrap-aware; per-line trailing spaces trimmed; CR/LF
 * between lines, which is what CF_TEXT wants) and put it on the clipboard. The
 * clipboard requires the text in an unnamed OBJ_GIVEABLE shared object; once
 * WinSetClipbrdData succeeds the system owns it and we must not free it
 * (os2ref clipboard-dde.md: WinSetClipbrdData / CFI_POINTER). */
static void view_copy_selection(TermView *v)
{
    TermSession *s = v->cur;
    int r0, c0, r1, c1, r;
    char *buf; int cap, n = 0;
    HAB  hab;
    PVOID pmem;

    if (!v->sel_on || !s) return;
    view_sel_bounds(v, &r0, &c0, &r1, &c1);

    cap = (r1 - r0 + 1) * (MAXCOLS + 2) + 1;
    buf = (char *)malloc(cap);
    if (!buf) return;

    for (r = r0; r <= r1; r++) {
        int len, cs, ce, c, eol;
        const CELL *line = session_display_row(s, r, &len);
        cs = (r == r0) ? c0 : 0;
        ce = (r == r1) ? c1 : (s->cols - 1);
        eol = n;
        for (c = cs; c <= ce && c < MAXCOLS; c++) {
            /* CF_TEXT is text in the PROCESS code page, so the cell's codepoint is
             * folded here rather than sent as UTF-8 (characters outside the
             * code page become '?'). */
            char ch = (c < len) ? cp850_byte(line[c].ch) : ' ';
            buf[n++] = ch;
            if (ch != ' ') eol = n;            /* remember last non-space           */
        }
        n = eol;                               /* trim trailing spaces on this line */
        if (r < r1) { buf[n++] = '\r'; buf[n++] = '\n'; }
    }
    buf[n++] = '\0';

    if (DosAllocSharedMem(&pmem, NULL, (ULONG)n,
                          PAG_COMMIT | PAG_READ | PAG_WRITE | OBJ_GIVEABLE) == 0) {
        memcpy(pmem, buf, n);
        hab = WinQueryAnchorBlock(v->hwnd);
        if (WinOpenClipbrd(hab)) {
            WinEmptyClipbrd(hab);
            if (!WinSetClipbrdData(hab, (ULONG)pmem, CF_TEXT, CFI_POINTER))
                DosFreeMem(pmem);              /* not taken -> still ours           */
            WinCloseClipbrd(hab);
        } else {
            DosFreeMem(pmem);
        }
    }
    free(buf);
}

/* Paste CF_TEXT into the pty. CF_TEXT lines end CR/LF; a terminal wants a bare
 * CR per line (as if Enter was pressed), so fold CRLF/LF -> CR. Bracketed paste
 * is not implemented. The queried handle is valid only until WinCloseClipbrd,
 * so copy it out first. */
static void view_paste(TermView *v)
{
    HAB hab;
    PSZ text;
    char *in, *out; int ni, no, i;

    if (!v->cur) return;
    hab = WinQueryAnchorBlock(v->hwnd);
    if (!WinOpenClipbrd(hab)) return;
    text = (PSZ)WinQueryClipbrdData(hab, CF_TEXT);
    if (!text) { WinCloseClipbrd(hab); return; }

    ni = (int)strlen((char *)text);
    in = (char *)malloc(ni + 1);
    if (!in) { WinCloseClipbrd(hab); return; }
    memcpy(in, text, ni + 1);
    WinCloseClipbrd(hab);

    out = (char *)malloc(ni + 1);
    if (!out) { free(in); return; }
    for (i = 0, no = 0; i < ni; i++) {
        char ch = in[i];
        if (ch == '\n') out[no++] = '\r';                   /* bare LF -> CR         */
        else if (ch == '\r') { out[no++] = '\r';            /* CR, swallow a CRLF    */
                               if (i + 1 < ni && in[i + 1] == '\n') i++; }
        else out[no++] = ch;
    }
    if (no > 0) session_feed(v->cur, out, no);
    free(in); free(out);
}

/* ---- scrollback search ------------------------------------------ *
 * Line addressing: absolute line L in [0, sb_count) is a scrollback line (via
 * sb_line/sb_line_len, oldest=0); L in [sb_count, sb_count+rows) is live screen
 * row L-sb_count. Matches reuse the selection highlight so view_render draws them.
 */
static const CELL *find_abs_line(TermSession *s, int L, int *len)
{
    if (L < 0) { *len = 0; return NULL; }
    if (L < s->sb_count) { *len = sb_line_len(s, L); return sb_line(s, L); }
    { int lr = L - s->sb_count;
      if (lr >= s->rows || lr >= MAXROWS) { *len = 0; return NULL; }
      *len = s->cols; return s->cell[lr]; }
}

/* Case-insensitive substring of `term` in a CELL line; match column or -1. */
static int find_in_line(const CELL *line, int len, const char *term, int tlen)
{
    int i, j;
    if (!line || tlen <= 0) return -1;
    if (len > MAXCOLS) len = MAXCOLS;
    for (i = 0; i + tlen <= len; i++) {
        for (j = 0; j < tlen; j++) {
            int a = line[i + j].ch, b = (unsigned char)term[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (j == tlen) return i;
    }
    return -1;
}

/* Scan from absolute line startL in direction dir (-1 older, +1 newer). */
static int session_find(TermSession *s, const char *term, int tlen,
                        int startL, int dir, int *mL, int *mC)
{
    int total = s->sb_count + s->rows;
    int L;
    if (total <= 0 || tlen <= 0) return 0;
    for (L = startL; L >= 0 && L < total; L += dir) {
        int len; const CELL *line = find_abs_line(s, L, &len);
        int c = find_in_line(line, len, term, tlen);
        if (c >= 0) { *mL = L; *mC = c; return 1; }
    }
    return 0;
}

/* Find the next match and scroll+highlight it. newer!=0 searches toward newer
 * lines; else toward older (the default for a fresh Enter, from the newest). */
static void view_find_next(TermView *v, int newer)
{
    TermSession *s = v->cur;
    int total, startL, mL = 0, mC = 0, r;
    if (!s || v->find_len <= 0) return;
    total = s->sb_count + s->rows;
    if (v->find_have) startL = v->find_lastL + (newer ? 1 : -1);
    else              startL = newer ? 0 : total - 1;
    if (!session_find(s, v->find_term, v->find_len, startL, newer ? 1 : -1, &mL, &mC)) {
        WinAlarm(HWND_DESKTOP, WA_WARNING);        /* no (more) matches */
        return;
    }
    v->find_lastL = mL; v->find_lastC = mC; v->find_have = 1;
    if (mL < s->sb_count) {                          /* a scrollback line */
        int view = s->sb_count - mL + (s->rows / 2); /* centre-ish */
        if (view < s->sb_count - mL + 1) view = s->sb_count - mL + 1; /* keep it in band */
        if (view > s->sb_count) view = s->sb_count;
        session_set_view(s, view);
        r = mL - (s->sb_count - s->sb_view);         /* invert session_display_row */
    } else {                                         /* a live-screen line */
        session_set_view(s, 0);
        r = (mL - s->sb_count) + s->sb_view;
    }
    if (r < 0) r = 0; if (r >= s->rows) r = s->rows - 1;
    v->sel_on = 1;                                   /* set_view cleared it; set the span */
    v->sel_ar = v->sel_cr = r;
    v->sel_ac = mC; v->sel_cc = mC + v->find_len - 1;
    view_render(v);
    if (v->hwnd) WinInvalidateRect(v->hwnd, NULL, FALSE);
}

/* Enter search mode (Ctrl+Shift+F or the Find... menu item). */
static void view_find_enter(TermView *v)
{
    v->find_active = 1; v->find_len = 0; v->find_term[0] = 0; v->find_have = 0;
    view_clear_selection(v);
    view_render(v); if (v->hwnd) WinInvalidateRect(v->hwnd, NULL, FALSE);
}

/* A keystroke while the find bar is up. Consumes it (never reaches bash). */
static void view_find_key(TermView *v, USHORT fs, USHORT usch, USHORT usvk)
{
    int repaint = 0;
    if (fs & KC_VIRTUALKEY) {
        switch (usvk) {
        case VK_ESC:
            v->find_active = 0; v->find_have = 0; view_clear_selection(v);
            view_render(v); if (v->hwnd) WinInvalidateRect(v->hwnd, NULL, FALSE);
            return;
        case VK_NEWLINE: case VK_ENTER: case VK_F3:
            view_find_next(v, (fs & KC_SHIFT) ? 1 : 0);
            return;
        case VK_BACKSPACE:
            if (v->find_len > 0) { v->find_term[--v->find_len] = 0; repaint = 1; }
            break;
        default: break;
        }
    }
    if (!repaint && (fs & KC_CHAR) && usch >= 0x20 && usch < 0x7f
        && v->find_len < (int)sizeof v->find_term - 1) {
        v->find_term[v->find_len++] = (char)usch;
        v->find_term[v->find_len] = 0; repaint = 1;
    }
    if (repaint) { view_render(v); if (v->hwnd) WinInvalidateRect(v->hwnd, NULL, FALSE); }
}

/* Apply colour scheme i: copy its 16 RGBs into v->palette and, once
 * there is a window, repaint. Indexed cells (0..15) resolve through v->palette at
 * paint (col_resolve), so a repaint recolours them on screen and in scrollback;
 * 256/truecolour cells are absolute RGB and unaffected. At init (no hpsMem yet)
 * it just records the palette. */
static void view_set_scheme(TermView *v, int i)
{
    if (i < 0) i = NSCHEMES - 1;
    if (i >= NSCHEMES) i = 0;
    v->scheme = i;
    memcpy(v->palette, schemes[i].rgb, sizeof v->palette);
    /* RGB-mode renderer: cells hold indices (0..15) or absolute RGB, resolved
     * through v->palette at paint (col_resolve). So a repaint alone recolours
     * every indexed cell on screen AND in scrollback; truecolour cells stay put.
     * No colour-table reinstall and no re-snapshot needed. */
    if (v->hpsMem) { view_render(v); if (v->hwnd) WinInvalidateRect(v->hwnd, NULL, FALSE); }
}

/* Toggle bold-as-bright; re-snapshot (bold changes the stored index) + repaint. */
static void view_set_bold_bright(TermView *v, int on)
{
    v->bold_bright = on ? 1 : 0;
    if (v->cur) session_snapshot(v->cur);
    if (v->hpsMem) { view_render(v); if (v->hwnd) WinInvalidateRect(v->hwnd, NULL, FALSE); }
}

static void view_render(TermView *v)
{
    TermSession *s = v->cur;
    POINTL ptl, bl, tr;
    int r, c, top;
    if (!v->hpsMem) return;
    top = v->bmcy;

    /* Clear the whole back-buffer first. Guarantees the non-cell margins (present
     * whenever the client size isn't an exact multiple of CELLW/CELLH) and any
     * glyph-descender bleed below the last row are wiped every frame -- otherwise
     * those pixels ghost as the screen scrolls (only visible at "unaligned"
     * window sizes). One fill per render (we render once per input batch). */
    { POINTL z, e; z.x = 0; z.y = 0; e.x = v->bmcx - 1; e.y = v->bmcy - 1;
      GpiSetColor(v->hpsMem, 0L); GpiMove(v->hpsMem, &z);
      GpiBox(v->hpsMem, DRO_FILL, &e, 0L, 0L); }

    if (!s) return;

    for (r = 0; r < s->rows && r < MAXROWS; r++) {
        int len;
        const CELL *line = session_display_row(s, r, &len);   /* scrollback or live */
        for (c = 0; c < s->cols && c < MAXCOLS; c++) {
            const CELL *cp = (c < len) ? &line[c] : &cell_blank;
            char  ch[8];       /* one glyph: up to 4 UTF-8 bytes */
            /* the cursor belongs to the live screen: hidden while scrolled back */
            int   is_cur = (s->sb_view == 0 && s->cur_vis && r == s->curr && c == s->curc);
            int   sel = view_sel_has(v, r, c);               /* inside the selection */
            LONG  fg = col_resolve(v->palette, cp->fg);      /* -> 24-bit RGB  */
            LONG  bg = col_resolve(v->palette, cp->bg);

            /* Reverse video marks both cursor and selection; XOR so the cursor
             * still stands out as a normal-video cell inside a selection. */
            if (is_cur ^ sel) { LONG tmp = fg; fg = bg; bg = tmp; }

            bl.x = c * v->cellw;        bl.y = top - (r + 1) * v->cellh;
            tr.x = bl.x + v->cellw - 1; tr.y = bl.y + v->cellh - 1;
            GpiSetColor(v->hpsMem, (LONG)bg);
            GpiMove(v->hpsMem, &bl);
            GpiBox(v->hpsMem, DRO_FILL, &tr, 0L, 0L);

            if (cp->ch && cp->ch != ' ') {
                LONG n = glyph_bytes(v, cp->ch, ch);
                GpiSetColor(v->hpsMem, (LONG)fg);
                ptl.x = c * v->cellw;
                ptl.y = top - (r + 1) * v->cellh + v->cbaseline;
                /* Positioned per cell, so the font's own advance never matters --
                 * a multi-byte UTF-8 glyph cannot push the rest of the row off
                 * the grid the way a batched run would. */
                GpiCharStringAt(v->hpsMem, &ptl, n, ch);
            }
        }
    }

    /* the find bar -- a self-drawn status line overlaid on the bottom
     * cell row (like vim's :/). Purely visual, drawn after the cell loop; RGB
     * mode so the colours are literal. */
    if (v->find_active) {
        POINTL o, e; char buf[160]; int n;
        o.x = 0; o.y = 0;                           /* bottom-left of the client */
        e.x = v->bmcx - 1; e.y = v->cellh - 1;
        GpiSetColor(v->hpsMem, 0x0000AAL);          /* blue bar */
        GpiMove(v->hpsMem, &o);
        GpiBox(v->hpsMem, DRO_FILL, &e, 0L, 0L);
        n = snprintf(buf, sizeof buf, "Find: %s_", v->find_term);
        if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
        GpiSetColor(v->hpsMem, 0x00FFFFFFL);        /* white text */
        o.x = 2; o.y = v->cbaseline;
        GpiCharStringAt(v->hpsMem, &o, (LONG)n, buf);
    }
}

/* Mirror the frontmost session's scrollback state into the frame's vertical
 * scroll bar. Range [0, sb_count]; slider = sb_count - sb_view, so the bottom of
 * the bar is the live screen; thumb = rows visible out of sb_count + rows.
 * Message contracts [DOC-IBM PM Reference pm3.txt, entries "SBM_SETSCROLLBAR"
 * and "SBM_SETTHUMBSIZE"]: SBM_SETSCROLLBAR mp1 = sslider (SHORT), mp2 = sfirst
 * (SHORT, low) + slast (SHORT, high); SBM_SETTHUMBSIZE mp1 = svisible (SHORT,
 * low) + stotal (SHORT, high), mp2 = reserved 0. Constants: pmwin.h
 * SBM_SETSCROLLBAR 0x01a0, SBM_SETTHUMBSIZE 0x01a6, FID_VERTSCROLL 0x8006
 * (kLIBC's os2emx.h). The bar is the FRAME's child (FCF_VERTSCROLL), retrieved
 * exactly as IBM shows -- `WinWindowFromID(hwndFrame, FID_VERTSCROLL)`
 * [DOC-IBM pmv2base.txt:6912-6917] -- each time rather than cached. SHORT range
 * is ample: SB_LINES + MAXROWS < 32767. */
static void view_update_scrollbar(TermView *v)
{
    HWND sb; TermSession *s; int total, rows, pos;
    if (!v || !v->hwndFrame) return;
    sb = WinWindowFromID(v->hwndFrame, FID_VERTSCROLL);
    if (!sb) return;
    s = v->cur;
    total = s ? s->sb_count : 0;
    rows  = s ? s->rows : 1;
    pos   = total - (s ? s->sb_view : 0);
    WinSendMsg(sb, SBM_SETSCROLLBAR, MPFROMSHORT(pos), MPFROM2SHORT(0, total));
    WinSendMsg(sb, SBM_SETTHUMBSIZE, MPFROM2SHORT(rows, total + rows), MPFROMLONG(0));
    WinEnableWindow(sb, total > 0);
}

/* Paint: blit the back-buffer to the screen (no per-cell drawing). */
static void view_paint(TermView *v)
{
    HPS    hps;
    RECTL  rcl;
    POINTL aptl[4];

    hps = WinBeginPaint(v->hwnd, NULLHANDLE, &rcl);
    if (v->hpsMem && v->bmcx > 0 && v->bmcy > 0) {
        RECTL rc;
        WinQueryWindowRect(v->hwnd, &rc);
        aptl[0].x = 0;         aptl[0].y = 0;
        aptl[1].x = rc.xRight; aptl[1].y = rc.yTop;
        aptl[2].x = 0;         aptl[2].y = 0;
        aptl[3].x = rc.xRight; aptl[3].y = rc.yTop;
        GpiBitBlt(hps, v->hpsMem, 4L, aptl, ROP_SRCCOPY, BBO_IGNORE);
    } else {
        WinFillRect(hps, &rcl, CLR_BLACK);   /* no back-buffer yet */
    }
    WinEndPaint(hps);
}

/* Compute the character grid the current client area holds. */
static int view_grid(TermView *v, int *rows, int *cols)
{
    RECTL rc;
    int cc, rr;
    WinQueryWindowRect(v->hwnd, &rc);
    cc = rc.xRight / v->cellw; rr = rc.yTop / v->cellh;
    if (cc < 1) cc = 1; if (cc > MAXCOLS) cc = MAXCOLS;
    if (rr < 1) rr = 1; if (rr > MAXROWS) rr = MAXROWS;
    *cols = cc; *rows = rr;
    return 1;
}

/* Add a session to the view's tab list. Returns its index, or -1 if full. */
static int view_add_session(TermView *v, TermSession *s)
{
    if (v->nsess >= MAX_TABS) return -1;
    v->sessions[v->nsess] = s;
    return v->nsess++;
}

/* ============================================================================ *
 *  Settings menu -- colour scheme + bold-as-bright, on the system menu
 * ============================================================================ */

/* Persist scheme + bold + menu-bar visibility + font to OS2.INI. The font is
 * stored as the resolved FACE name + point size + outline flag (strings/ints),
 * NOT the binary FATTRS -- FATTRS.lMatch is a device-specific physical-font
 * handle IBM warns not to persist [os2-reviewer], so we re-resolve the face
 * against the live screen on load (font_needs_resolve). */
static void view_save_prefs(TermView *v)
{
    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Scheme",
                          (PSZ)schemes[v->scheme].name);
    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"BoldBright",
                          (PSZ)(v->bold_bright ? "1" : "0"));
    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"MenuBar",
                          (PSZ)(v->menubar_visible ? "1" : "0"));
    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"CopyOnSel",
                          (PSZ)(v->copy_on_sel ? "1" : "0"));
    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Encoding",
                          (PSZ)(v->enc_default == ENC_UTF8  ? "utf8"  :
                                v->enc_default == ENC_CP850 ? "cp850" : "auto"));
    /* audible bell + scrollback size + a custom (edited) palette. */
    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Bell",
                          (PSZ)(v->bell_on ? "1" : "0"));
    {   char num[24];
        snprintf(num, sizeof num, "%d", v->sb_lines > 0 ? v->sb_lines : SB_LINES);
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Scrollback", (PSZ)num);
    }
    if (v->scheme_custom) {                  /* 16 space-separated 6-hex RGBs */
        char pal[16 * 7 + 1]; int i, o = 0;
        for (i = 0; i < 16; i++)
            o += snprintf(pal + o, sizeof pal - o, "%06lx ",
                          (unsigned long)(v->palette[i] & 0xFFFFFF));
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Palette", (PSZ)pal);
    } else {
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Palette", NULL);
    }
    /* Old binary blob (carried lMatch) is dead -- clear it either way. */
    PrfWriteProfileData(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Font", NULL, 0);
    if (v->font_boxcx == 0) {               /* a user-chosen (metric-sized) font */
        char num[24];
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"FontFace",
                              (PSZ)v->font_fa.szFacename);
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"FontFamily",
                              (PSZ)v->font_family);
        /* Store POINTS (a small int as a string), not the FIXED value. Reading a
         * stored 1048576 (=MAKEFIXED(16,0)) back via PrfQueryProfileInt did not
         * round-trip in testing (came back as the default) -- IBM's PrfQueryProfileInt
         * doc [pm1.txt] documents no magnitude cap, so this is observed shipped
         * behaviour, not a documented one; we sidestep it by storing "16" and
         * reading it back as a string + atol below, which is robust regardless. */
        snprintf(num, sizeof num, "%d", (int)(v->font_pts >> 16));
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"FontPts", (PSZ)num);
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"FontOutline",
                              (PSZ)(v->font_outline ? "1" : "0"));
    } else {                                 /* default 9x16 box -> forget any font */
        PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"FontFace", NULL);
    }
}

/* Reflect current state in the menu checkmarks (Terminal pull-down + system menu).*/
static void view_sync_menu(TermView *v)
{
    int i;
    if (v->menu_view) {                       /* schemes + bold + the bar toggle */
        for (i = 0; i < NSCHEMES; i++)
            WinCheckMenuItem(v->menu_view, IDM_SCHEME_BASE + i, (BOOL)(i == v->scheme));
        WinCheckMenuItem(v->menu_view, IDM_BOLD_BRIGHT, (BOOL)(v->bold_bright != 0));
        WinCheckMenuItem(v->menu_view, IDM_MENUBAR, (BOOL)(v->menubar_visible != 0));
    }
    if (v->settings_menu)                     /* Terminal menu */
        WinCheckMenuItem(v->settings_menu, IDM_COPYSEL, (BOOL)(v->copy_on_sel != 0));
    if (v->menu_enc) {                        /* Terminal > Character Encoding */
        int e = v->cur ? v->cur->enc_mode : v->enc_default;
        WinCheckMenuItem(v->menu_enc, IDM_ENC_AUTO,  (BOOL)(e == ENC_AUTO));
        WinCheckMenuItem(v->menu_enc, IDM_ENC_UTF8,  (BOOL)(e == ENC_UTF8));
        WinCheckMenuItem(v->menu_enc, IDM_ENC_CP850, (BOOL)(e == ENC_CP850));
    }
    if (v->sysmenu_drop)
        WinCheckMenuItem(v->sysmenu_drop, IDM_MENUBAR, (BOOL)(v->menubar_visible != 0));
}

/* Insert one item at the end of a menu window. */
static void view_menu_insert(HWND menu, USHORT style, USHORT id, HWND sub, const char *text)
{
    MENUITEM mi;
    memset(&mi, 0, sizeof mi);
    mi.iPosition = MIT_END; mi.afStyle = style; mi.id = id; mi.hwndSubMenu = sub;
    WinSendMsg(menu, MM_INSERTITEM, MPFROMP(&mi), MPFROMP((PSZ)(text ? text : "")));
}

/* Show or hide the action-bar menu. Reparent it in/out of the frame and
 * WM_UPDATEFRAME so the frame reclaims/yields its row -- which resizes the client,
 * and the client's WM_SIZE re-fits the terminal grid. */
static void view_show_menubar(TermView *v, int show)
{
    if (!v->menubar) return;
    v->menubar_visible = show ? 1 : 0;
    if (show) {
        WinSetParent(v->menubar, v->hwndFrame, FALSE);
        WinSetWindowUShort(v->menubar, QWS_ID, FID_MENU);
    } else {
        WinSetParent(v->menubar, HWND_OBJECT, FALSE);
    }
    WinSendMsg(v->hwndFrame, WM_UPDATEFRAME, MPFROMLONG(FCF_MENU), (MPARAM)0);
    view_sync_menu(v);
}

/* Build the "Terminal" action-bar menu (colour schemes + bold) and a "Menu bar"
 * show/hide toggle in the always-reachable system menu. Menu selections reach the
 * FRAME (WM_COMMAND from the bar, WM_SYSCOMMAND/WM_COMMAND from the sysmenu),
 * caught by the frame subclass. */
/* ---- Commands the xfce-shaped menu asks for --------------------------------- */

/* Select All. The selection model is display-grid based (view_sel_bounds works in
 * screen rows), so this selects the VISIBLE screen, not the whole scrollback --
 * xfce selects the buffer. Honest limit rather than a silent half-measure: the
 * anchor/end pair would have to become absolute ring coordinates to do more, and
 * that is the same change Find already wants. */
static void view_select_all(TermView *v)
{
    TermSession *s = v->cur;
    if (!s) return;
    v->sel_ar = 0;            v->sel_ac = 0;
    v->sel_cr = s->rows - 1;  v->sel_cc = s->cols - 1;
    v->sel_on = 1;
    if (v->copy_on_sel) view_copy_selection(v);
    s->dirty = 1; session_flush_paint(s);
}

/* Reset (and optionally drop the scrollback with it). This is the command that
 * gets a terminal back after something dumps binary into it: a hard libvterm
 * reset restores the character set, attributes, margins, cursor state and
 * alt-screen flag that an escape sequence left wrong. */
static void view_reset_terminal(TermView *v, int clear_scrollback)
{
    TermSession *s = v->cur;
    if (!s || !s->vts) return;
    vterm_screen_reset(s->vts, 1);            /* 1 = hard */
    if (clear_scrollback) {
        s->sb_count = 0;
        s->sb_head  = 0;
        s->sb_view  = 0;
    }
    v->sel_on = 0;
    s->dirty = 1; session_flush_paint(s);
}

/* Zoom. This terminal has TWO font paths and zoom has to drive whichever is live,
 * which is what the first cut of this got wrong:
 *
 *   - the BUILT-IN DEFAULT forces a char box (font_boxcx/cy, the 9x16 DOS cell)
 *     and view_realize_font returns on it BEFORE font_pts is ever read. Point
 *     size is meaningless here, so zoom scales the box instead, keeping the 9:16
 *     aspect so the cell stays a DOS cell shape;
 *   - a USER-CHOSEN font derives its cell from the realised metrics, so zoom
 *     steps font_pts -- and must set font_needs_resolve, because the resolve that
 *     re-pins lMatch to a physical instance at the new size only runs on that flag.
 *
 * Both are clamped: a 1pt cell divides to a zero-column grid, a huge one leaves
 * no room for any. */
#define ZOOM_MIN_PTS   6
#define ZOOM_MAX_PTS  36
#define ZOOM_DEF_PTS  10
#define ZOOM_MIN_CX    5
#define ZOOM_MAX_CX   20
#define ZOOM_DEF_CX    9                     /* the 9x16 default cell */
/* Size the FRAME so the client holds exactly rows x cols of the CURRENT cell.
 * Returns 0 if there is no frame to size.
 *
 * This is how the window follows the font rather than the other way round -- both
 * for zoom (xterm's rule: the grid is what stays fixed) and for the first layout,
 * where the initial guess in main() is made before any font has been realised.
 *
 * WinCalcFrameRect counts the frame's own controls -- title bar, menu bar, scroll
 * bar -- instead of guessing at them, and its rectangle is in SCREEN coordinates
 * [DOC-IBM pm2.txt "WinCalcFrameRect - Remarks"]. The y is compensated along with
 * the height because PM measures y from the BOTTOM: resizing without it walks the
 * title bar up or down the screen on every call. */
static int view_fit_frame_to_grid(TermView *v, int rows, int cols)
{
    RECTL rcl;
    SWP   swp;

    if (!v->hwndFrame || v->cellw < 1 || v->cellh < 1) return 0;
    rcl.xLeft = 0; rcl.yBottom = 0;
    rcl.xRight = (LONG)cols * v->cellw;
    rcl.yTop   = (LONG)rows * v->cellh;
    if (!WinCalcFrameRect(v->hwndFrame, &rcl, FALSE)) return 0;
    if (!WinQueryWindowPos(v->hwndFrame, &swp))       return 0;
    {
        LONG cx = rcl.xRight - rcl.xLeft, cy = rcl.yTop - rcl.yBottom;
        WinSetWindowPos(v->hwndFrame, HWND_TOP,
                        swp.x, swp.y + (swp.cy - cy), cx, cy,
                        SWP_MOVE | SWP_SIZE);
    }
    return 1;
}

static void view_zoom(TermView *v, int delta)
{
    if (v->font_boxcx > 0) {                 /* built-in default: scale the box */
        int cx = delta ? v->font_boxcx + delta : ZOOM_DEF_CX;
        if (cx < ZOOM_MIN_CX) cx = ZOOM_MIN_CX;
        if (cx > ZOOM_MAX_CX) cx = ZOOM_MAX_CX;
        if (cx == v->font_boxcx) return;
        v->font_boxcx = cx;
        v->font_boxcy = (cx * 16 + 4) / 9;   /* keep the DOS cell's 9:16 aspect */
    } else {                                 /* chosen font: step the point size */
        int pts = (int)(v->font_pts >> 16);
        pts = delta ? pts + delta : ZOOM_DEF_PTS;
        if (pts < ZOOM_MIN_PTS) pts = ZOOM_MIN_PTS;
        if (pts > ZOOM_MAX_PTS) pts = ZOOM_MAX_PTS;
        if (pts == (int)(v->font_pts >> 16)) return;
        v->font_pts = MAKEFIXED(pts, 0);
        v->font_needs_resolve = 1;           /* re-pin lMatch at the new size */
    }
    /* XTERM'S RULE: the GRID is what stays fixed. Changing the font changes the
     * cell, so the WINDOW has to grow or shrink to keep the same rows x cols --
     * otherwise zooming in silently narrows the shell (80 columns became 60),
     * reflowing whatever is running, which is a worse thing to do to the user
     * than the zoom is worth.
     *
     * Order matters: realise the font FIRST so cellw/cellh reflect the new size,
     * then size the frame from the client rectangle those imply. WinCalcFrameRect
     * counts the frame's own controls rather than guessing at them -- the same
     * mechanism as the default-size path -- and its rectangle is in SCREEN
     * coordinates [DOC-IBM pm2.txt "WinCalcFrameRect - Remarks"].
     *
     * The WinSetWindowPos below raises WM_SIZE, which runs view_relayout and
     * re-derives the grid; with the window sized to fit it comes back to the same
     * rows x cols. When the frame cannot grow (the screen is not big enough) the
     * grid shrinks instead, which is the honest outcome and not worth preventing. */
    view_realize_font(v);                         /* new cellw/cellh first */
    if (!view_fit_frame_to_grid(v, v->cur ? v->cur->rows : 25,
                                   v->cur ? v->cur->cols : 80))
        view_relayout(v);                         /* no frame to size: at least redraw */
    view_save_prefs(v);
}

/* Terminal > Set Title... The title is normally driven by the running program
 * through OSC 0/2. This
 * pins a user-chosen one instead; the next OSC the program sends will still win,
 * which matches xfce4-terminal, where Set Title is likewise not a lock. */
static MRESULT EXPENTRY settitle_proc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    switch (msg) {
    case WM_INITDLG: {
        char cur[256];
        HWND owner = (HWND)mp2;                 /* the frame, passed as the param */
        if (owner) {
            WinQueryWindowText(owner, sizeof cur, (PSZ)cur);
            WinSetDlgItemText(hwnd, IDC_TITLE, (PSZ)cur);
        }
        WinSetFocus(HWND_DESKTOP, WinWindowFromID(hwnd, IDC_TITLE));
        return (MRESULT)TRUE;                   /* we set the focus ourselves */
    }
    case WM_COMMAND:
        switch (SHORT1FROMMP(mp1)) {
        case DID_OK: {
            char t[256];
            WinQueryDlgItemText(hwnd, IDC_TITLE, sizeof t, (PSZ)t);
            WinDismissDlg(hwnd, (ULONG)(t[0] ? 1 : 0));   /* caller re-reads the field */
            return (MRESULT)0;
        }
        case DID_CANCEL:
            WinDismissDlg(hwnd, 0);
            return (MRESULT)0;
        }
        break;
    }
    return WinDefDlgProc(hwnd, msg, mp1, mp2);
}

static void view_set_title(TermView *v)
{
    /* WinLoadDlg + WinProcessDlg, NOT WinDlgBox: WinDismissDlg only ends the
     * modal loop and hides the dialog, so the entry field is still alive
     * afterwards and its text can be read here. WinDlgBox would have destroyed
     * it before returning, which is why the result has to be carried out of the
     * proc some other way when you use that. We destroy it explicitly below. */
    char captured[256];
    HWND dlg;
    captured[0] = 0;
    dlg = WinLoadDlg(HWND_DESKTOP, v->hwndFrame, settitle_proc, NULLHANDLE,
                     IDD_SETTITLE, (PVOID)v->hwndFrame);
    if (dlg == NULLHANDLE) { WinAlarm(HWND_DESKTOP, WA_WARNING); return; }
    if (WinProcessDlg(dlg) == 1)
        WinQueryDlgItemText(dlg, IDC_TITLE, sizeof captured, (PSZ)captured);
    WinDestroyWindow(dlg);
    if (captured[0]) WinSetWindowText(v->hwndFrame, (PSZ)captured);
}

static void view_about(TermView *v)
{
    WinMessageBox(HWND_DESKTOP, v->hwndFrame,
                  (PSZ)"pmterminal\n\n"
                       "A native OS/2 Presentation Manager terminal, hosting programs\n"
                       "over a real pseudo-terminal implemented in kLIBC / LIBC Next.\n\n"
                       "VT engine: libvterm (neovim/libvterm 934bc2f, MIT).",
                  (PSZ)"About", 0, MB_OK | MB_INFORMATION);
}

static HWND view_make_drop(TermView *v)
{
    return WinCreateWindow(v->hwndFrame, WC_MENU, (PSZ)"", 0L, 0, 0, 0, 0,
                           v->hwndFrame, HWND_TOP, 0, NULL, NULL);
}

/* The action bar, shaped like xfce4-terminal's: File / Edit / View / Terminal /
 * Help, as xfce4-terminal has it.
 *
 * WHAT IS DELIBERATELY ABSENT. xfce's File menu is mostly tab commands and its
 * Tabs menu is entirely so, and there are no tabs yet. "Paste Selection" is
 * X11's primary selection and has no OS/2 equivalent. "Copy as HTML", "Show
 * Toolbar" and "Show Window Borders" have nothing behind them here. */
static void view_build_menus(TermView *v, int menubar_on)
{
    HWND sysmenu, drop; MENUITEM mi; SHORT id0; int i; char buf[40];

    v->menu_file     = view_make_drop(v);
    v->menu_edit     = view_make_drop(v);
    v->menu_view     = view_make_drop(v);
    v->settings_menu = view_make_drop(v);          /* "Terminal" -- the checked items live here */
    v->menu_help     = view_make_drop(v);
    v->menu_enc      = view_make_drop(v);          /* Terminal > Character Encoding */

    view_menu_insert(v->menu_file, MIS_TEXT, IDM_NEWWIN,   0, "~New Window\tCtrl+Shift+N");
    view_menu_insert(v->menu_file, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->menu_file, MIS_TEXT, IDM_CLOSEWIN, 0, "Close ~Window");

    view_menu_insert(v->menu_edit, MIS_TEXT, IDM_COPY,      0, "~Copy\tCtrl+Ins");
    view_menu_insert(v->menu_edit, MIS_TEXT, IDM_PASTE,     0, "~Paste\tShift+Ins");
    view_menu_insert(v->menu_edit, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->menu_edit, MIS_TEXT, IDM_SELECTALL, 0, "Select ~All");
    view_menu_insert(v->menu_edit, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->menu_edit, MIS_TEXT, IDM_PREFS,     0, "P~references...");

    view_menu_insert(v->menu_view, MIS_TEXT, IDM_ZOOM_IN,    0, "Zoom ~In\tCtrl++");
    view_menu_insert(v->menu_view, MIS_TEXT, IDM_ZOOM_OUT,   0, "Zoom ~Out\tCtrl+-");
    view_menu_insert(v->menu_view, MIS_TEXT, IDM_ZOOM_RESET, 0, "~Normal Size\tCtrl+0");
    view_menu_insert(v->menu_view, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->menu_view, MIS_TEXT, IDM_MENUBAR,      0, "Show ~Menubar");
    view_menu_insert(v->menu_view, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->menu_view, MIS_TEXT, IDM_FONT,         0, "~Font...");
    view_menu_insert(v->menu_view, MIS_TEXT, IDM_FONT_DEFAULT, 0, "~Default Font");
    view_menu_insert(v->menu_view, MIS_SEPARATOR, 0, 0, "");
    for (i = 0; i < NSCHEMES; i++) {
        snprintf(buf, sizeof buf, "Colour scheme: %s", schemes[i].name);
        view_menu_insert(v->menu_view, MIS_TEXT, (USHORT)(IDM_SCHEME_BASE + i), 0, buf);
    }
    view_menu_insert(v->menu_view, MIS_TEXT, IDM_BOLD_BRIGHT, 0, "~Bold as bright");

    view_menu_insert(v->settings_menu, MIS_TEXT, IDM_SETTITLE,    0, "~Set Title...");
    view_menu_insert(v->settings_menu, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->settings_menu, MIS_TEXT, IDM_FIND,        0, "~Find...\tCtrl+Shift+F");
    view_menu_insert(v->settings_menu, MIS_TEXT, IDM_FINDNEXT,    0, "Find Ne~xt\tF3");
    view_menu_insert(v->settings_menu, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->settings_menu, MIS_TEXT, IDM_RESET,       0, "~Reset");
    view_menu_insert(v->settings_menu, MIS_TEXT, IDM_RESET_CLEAR, 0, "Clear ~Scrollback and Reset");
    view_menu_insert(v->settings_menu, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->settings_menu, MIS_TEXT, IDM_COPYSEL,     0, "Copy on ~select");
    view_menu_insert(v->settings_menu, MIS_SEPARATOR, 0, 0, "");
    /* Reachable even after "do not offer this again" -- declining the offer should
     * not remove the ability to ask for it. */
    view_menu_insert(v->settings_menu, MIS_TEXT, IDM_MKRC, 0, "Create ~~/.bashrc...");
    view_menu_insert(v->settings_menu, MIS_SEPARATOR, 0, 0, "");
    view_menu_insert(v->settings_menu, MIS_TEXT | MIS_SUBMENU, IDM_ENCODING, v->menu_enc,
                     "Character ~Encoding");

    /* xfce4-terminal calls this "Set Character Encoding" and lists every encoding
     * it knows. Three is the whole useful set here: what a program on this system
     * actually emits is UTF-8 or CP850, and AUTO covers the common case where one
     * shell session produces both. */
    view_menu_insert(v->menu_enc, MIS_TEXT, IDM_ENC_AUTO,  0, "~Auto-detect");
    view_menu_insert(v->menu_enc, MIS_TEXT, IDM_ENC_UTF8,  0, "~UTF-8");
    view_menu_insert(v->menu_enc, MIS_TEXT, IDM_ENC_CP850, 0, "OS/2 ~CP850");

    view_menu_insert(v->menu_help, MIS_TEXT, IDM_ABOUT, 0, "~About");

    v->menubar = WinCreateWindow(v->hwndFrame, WC_MENU, (PSZ)"",
                                 MS_ACTIONBAR | WS_VISIBLE, 0, 0, 0, 0,
                                 v->hwndFrame, HWND_TOP, FID_MENU, NULL, NULL);
    if (v->menubar) {
        view_menu_insert(v->menubar, MIS_TEXT | MIS_SUBMENU, IDM_FILE,     v->menu_file,     "~File");
        view_menu_insert(v->menubar, MIS_TEXT | MIS_SUBMENU, IDM_EDIT,     v->menu_edit,     "~Edit");
        view_menu_insert(v->menubar, MIS_TEXT | MIS_SUBMENU, IDM_VIEW,     v->menu_view,     "~View");
        view_menu_insert(v->menubar, MIS_TEXT | MIS_SUBMENU, IDM_TERMINAL, v->settings_menu, "~Terminal");
        view_menu_insert(v->menubar, MIS_TEXT | MIS_SUBMENU, IDM_HELP,     v->menu_help,     "~Help");
    }

    /* "Show Menubar" is ALSO in the system menu, because once the bar is hidden
     * the View menu that would turn it back on is hidden with it. */
    sysmenu = WinWindowFromID(v->hwndFrame, FID_SYSMENU);
    if (sysmenu) {
        memset(&mi, 0, sizeof mi);
        id0 = (SHORT)SHORT1FROMMP(WinSendMsg(sysmenu, MM_ITEMIDFROMPOSITION, MPFROMSHORT(0), (MPARAM)0));
        if (WinSendMsg(sysmenu, MM_QUERYITEM, MPFROM2SHORT(id0, FALSE), MPFROMP(&mi))) {
            drop = mi.hwndSubMenu ? mi.hwndSubMenu : sysmenu;
            v->sysmenu_drop = drop;
            view_menu_insert(drop, MIS_SEPARATOR, 0, 0, "");
            view_menu_insert(drop, MIS_TEXT, IDM_MENUBAR, 0, "Show Menubar");
        }
    }

    view_show_menubar(v, menubar_on);       /* apply initial visibility + sync checks */
}

/* ---- Font chooser ------------------------------------------------ *
 * Re-realise the font at the current window size: rebuild the back buffer (which
 * runs view_realize_font -> fresh cellw/cellh/cbaseline), re-fit the pty grid to
 * the new cell size, and repaint. Shared by the chooser and any later change. */
static void view_relayout(TermView *v)
{
    HPS hps; RECTL rc; int rows, cols;
    if (!v->hwnd) return;
    WinQueryWindowRect(v->hwnd, &rc);
    hps = WinGetPS(v->hwnd);
    view_make_backbuffer(v, hps, rc.xRight, rc.yTop);
    WinReleasePS(hps);
    view_grid(v, &rows, &cols);
    if (v->cur) session_resize(v->cur, rows, cols);
    view_render(v);
    WinInvalidateRect(v->hwnd, NULL, TRUE);
}

/* Restore the built-in default: Courier forced into the 9x16 DOS cell. This is
 * the only way back once a font has been chosen (a chosen font always uses
 * metric sizing); view_save_prefs then drops the persisted Font key. */
/* THE default font, in exactly one place: System VIO at 10 points -- the classic
 * OS/2 text cell, measured 8x12 pels on WSeB 4.5.
 *
 * It cannot be selected the way the old Courier default was. That built a FATTRS
 * by NAME with FATTR_FONTUSE_TRANSFORMABLE and forced a char box, and System VIO
 * is an IMAGE face: asking for it that way comes back FONT_DEFAULT carrying
 * somebody else's metrics, silently. Image faces are not sized by a char box
 * either -- they ship in a fixed set of pel sizes (17 for this face), so the point
 * size NAMES one of that set rather than scaling anything. So the default takes
 * the same path a user-chosen font takes: font_needs_resolve sends it through
 * font_resolve(), which enumerates with GpiQueryFonts, picks the nearest nominal
 * point size and pins lMatch; font_boxcx = 0 selects metric sizing.
 *
 * WHY THIS IS A FUNCTION. The default was written out in two places -- WM_CREATE
 * and View > Default Font -- and they drifted: changing startup alone would have
 * left the menu item resetting to the OLD font, so "Default Font" would hand back
 * something other than what the terminal opens with. */
static void view_default_font_fields(TermView *v)
{
    memset(&v->font_fa, 0, sizeof v->font_fa);
    v->font_fa.usRecordLength = sizeof v->font_fa;
    strcpy(v->font_fa.szFacename, "System VIO");
    strcpy(v->font_family, "System VIO");
    v->font_pts = MAKEFIXED(ZOOM_DEF_PTS, 0);
    v->font_outline = 0;
    v->font_needs_resolve = 1;
    v->font_boxcx = 0; v->font_boxcy = 0;
    v->cellw = 8; v->cellh = 12; v->cbaseline = 2;   /* until the first realize */
}

static void view_set_default_font(TermView *v)
{
    view_default_font_fields(v);
    view_relayout(v);
    view_save_prefs(v);
}

/* Open the PM font dialog (monospace only) seeded with the current font. On OK,
 * adopt the chosen FATTRS, switch to metric-derived cell sizing (font_boxcx=0),
 * relayout, and persist. We seed with pszFamilyname + fxPointSize and NOT
 * FNTS_INITFROMFATTRS, which traps in this WinFontDlg. */
static void view_choose_font(TermView *v)
{
    FONTDLG fd; char family[FACESIZE]; HPS hps;

    memset(&fd, 0, sizeof fd);
    memset(family, 0, sizeof family);
    strncpy(family, v->font_family, sizeof family - 1);

    hps = WinGetPS(v->hwnd);
    fd.cbSize         = sizeof fd;
    fd.hpsScreen      = hps;
    fd.pszTitle       = (PSZ)"Terminal font";
    fd.pszFamilyname  = (PSZ)family;
    fd.usFamilyBufLen = sizeof family;
    fd.fxPointSize    = v->font_pts > 0 ? v->font_pts : MAKEFIXED(10, 0);
    fd.fl             = FNTS_CENTER | FNTS_FIXEDWIDTHONLY;
    fd.clrFore        = CLR_BLACK;
    fd.clrBack        = CLR_WHITE;

    WinFontDlg(HWND_DESKTOP, v->hwnd, &fd);

    if (fd.lReturn == DID_OK) {
        FATTRS r; int outl = 0;
        v->font_pts = fd.fxPointSize;
        /* Pin the chosen font to a real physical font. Try the FACE the dialog
         * resolved (e.g. "Courier Bold"), then the FAMILY buffer; if neither is a
         * public font, fall back to the dialog's own FATTRS (name-only, as before)
         * -- honest, and still works for the common case. hps (a screen PS) is the
         * right PS for GpiQueryFonts, so resolve BEFORE releasing it. */
        if (font_resolve(hps, (char *)fd.fAttrs.szFacename, v->font_pts, &r, &outl) ||
            font_resolve(hps, family,                       v->font_pts, &r, &outl)) {
            v->font_fa = r;
            v->font_outline = outl;
        } else {
            v->font_fa = fd.fAttrs;
            v->font_fa.usRecordLength = sizeof(FATTRS);
            v->font_outline = (fd.fAttrs.fsFontUse & FATTR_FONTUSE_OUTLINE) ? 1 : 0;
        }
        v->font_needs_resolve = 0;               /* just resolved */
        v->font_boxcx = 0; v->font_boxcy = 0;    /* metric-derived cell now */
        memset(v->font_family, 0, sizeof v->font_family);
        strncpy(v->font_family, family, sizeof v->font_family - 1);
        WinReleasePS(hps);
        view_relayout(v);
        view_save_prefs(v);
    } else {
        WinReleasePS(hps);
    }
}

/* ============================================================================ *
 *  Preferences notebook. Resource-based: the dialog templates
 *  live in pmterm.rc (bound into the exe by wrc); this wires them to the view.
 *  Colours/scheme/bold apply LIVE (the terminal is the preview); Cancel restores
 *  a snapshot taken on open. Behaviour toggles also apply live; scrollback size
 *  is next-launch. OK persists via view_save_prefs.
 * ============================================================================ */
typedef struct {                 /* snapshot for Cancel-restore */
    TermView *v;
    HWND page_colors, page_behavior; /* pages: focus target + read scrollback on OK */
    HWND page_shell;                 /* Shell page: read the override on OK   */
    LONG palette[16];
    int  scheme, scheme_custom, bold_bright, copy_on_sel, menubar_visible, bell_on;
    LONG min_cx, min_cy;             /* the size the template laid out: the floor */
    LONG pend_dcx, pend_dcy;         /* size change not yet applied (see WM_TIMER) */
} PREFSNAP;

#define TID_PREFS_RELAYOUT  1        /* coalesces a drag's WM_WINDOWPOSCHANGED burst */

/* Repaint the terminal after a live settings change from the dialog. */
static void prefs_live_repaint(TermView *v)
{
    if (!v) return;
    if (v->hpsMem) view_render(v);
    if (v->hwnd)   WinInvalidateRect(v->hwnd, NULL, FALSE);
    view_sync_menu(v);
}

/* Load palette[idx]'s R/G/B into the page's three entry fields. */
static void prefs_load_rgb(HWND page, TermView *v, int idx)
{
    LONG rgb = (idx >= 0 && idx < 16) ? (v->palette[idx] & 0xFFFFFF) : 0;
    WinSetDlgItemShort(page, IDC_RED,   (USHORT)((rgb >> 16) & 0xFF), FALSE);
    WinSetDlgItemShort(page, IDC_GREEN, (USHORT)((rgb >>  8) & 0xFF), FALSE);
    WinSetDlgItemShort(page, IDC_BLUE,  (USHORT)( rgb        & 0xFF), FALSE);
}

/* A notebook page is a separate dialog window from the OK/Cancel buttons (they
 * live in the container), so Enter/Esc pressed with a page control focused never
 * reach them. Forward those to the container (page owner = notebook; notebook
 * owner = container dialog) so the dialog is closable from the keyboard. Returns
 * 1 if consumed. */
static int prefs_page_key(HWND page, MPARAM mp1, MPARAM mp2)
{
    USHORT fs = SHORT1FROMMP(mp1), vk = SHORT2FROMMP(mp2);
    USHORT ch = (USHORT)((ULONG)mp2 & 0xFF);   /* the character byte */
    HWND cont; int cancel;
    if (fs & KC_KEYUP) return 0;
    /* Accept Esc/Enter whether PM delivers them as a virtual key or a character. */
    if ((fs & KC_VIRTUALKEY) && (vk == VK_ESC || vk == VK_ENTER || vk == VK_NEWLINE))
        cancel = (vk == VK_ESC);
    else if (ch == 0x1b || ch == 0x0d || ch == 0x0a)   /* ESC / CR / LF */
        cancel = (ch == 0x1b);
    else
        return 0;
    /* Container = the dialog that owns OK/Cancel. The notebook reparents page
     * windows into an internal holder and the owner chain dead-ends at NULL, so
     * walk PARENTS up to the window whose id is IDD_PREFS (the container). */
    for (cont = page; cont; cont = WinQueryWindow(cont, QW_PARENT))
        if (WinQueryWindowUShort(cont, QWS_ID) == IDD_PREFS) break;
    if (cont)
        WinSendMsg(cont, WM_COMMAND,
                   MPFROMSHORT(cancel ? DID_CANCEL : DID_OK),
                   MPFROM2SHORT(CMDSRC_PUSHBUTTON, TRUE));
    return 1;
}

/* Colours page: scheme radios, a 16-slot palette editor, bold-as-bright. */
static MRESULT EXPENTRY prefs_colors_proc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    TermView *v = (TermView *)WinQueryWindowULong(hwnd, QWL_USER);
    switch (msg) {
    case WM_INITDLG: {
        int i; char buf[24];
        v = (TermView *)PVOIDFROMMP(mp2);
        WinSetWindowULong(hwnd, QWL_USER, (ULONG)v);
        for (i = 0; i < 16; i++) {
            snprintf(buf, sizeof buf, "%2d", i);
            WinSendDlgItemMsg(hwnd, IDC_COLORLIST, LM_INSERTITEM,
                              MPFROMSHORT(LIT_END), MPFROMP(buf));
        }
        WinSendDlgItemMsg(hwnd, IDC_COLORLIST, LM_SELECTITEM, MPFROMSHORT(0), MPFROMSHORT(TRUE));
        prefs_load_rgb(hwnd, v, 0);
        WinCheckButton(hwnd, IDC_SCHEME_MSDOS + (v->scheme_custom ? 99 : v->scheme), TRUE);
        WinCheckButton(hwnd, IDC_BOLDBRIGHT, (USHORT)(v->bold_bright ? 1 : 0));
        return (MRESULT)FALSE;
    }
    case WM_CHAR:
        if (prefs_page_key(hwnd, mp1, mp2)) return (MRESULT)TRUE;
        break;
    case WM_CONTROL: {
        USHORT id = SHORT1FROMMP(mp1), note = SHORT2FROMMP(mp1);
        if (!v) break;
        if (id == IDC_COLORLIST && note == LN_SELECT) {
            LONG sel = (LONG)WinSendDlgItemMsg(hwnd, IDC_COLORLIST, LM_QUERYSELECTION,
                                               MPFROMSHORT(LIT_FIRST), 0);
            if (sel >= 0 && sel < 16) prefs_load_rgb(hwnd, v, (int)sel);
        } else if (note == BN_CLICKED &&
                   (id == IDC_SCHEME_MSDOS || id == IDC_SCHEME_TANGO || id == IDC_SCHEME_XTERM)) {
            view_set_scheme(v, id - IDC_SCHEME_MSDOS);   /* schemes[] order = MS-DOS,Tango,xterm */
            v->scheme_custom = 0;
            prefs_load_rgb(hwnd, v, 0);
            WinSendDlgItemMsg(hwnd, IDC_COLORLIST, LM_SELECTITEM, MPFROMSHORT(0), MPFROMSHORT(TRUE));
            prefs_live_repaint(v);
        } else if (id == IDC_BOLDBRIGHT && note == BN_CLICKED) {
            view_set_bold_bright(v, (int)WinQueryButtonCheckstate(hwnd, IDC_BOLDBRIGHT));
            prefs_live_repaint(v);
        }
        return (MRESULT)FALSE;
    }
    case WM_COMMAND:
        if (v && SHORT1FROMMP(mp1) == IDC_SETCOLOR) {
            LONG sel = (LONG)WinSendDlgItemMsg(hwnd, IDC_COLORLIST, LM_QUERYSELECTION,
                                               MPFROMSHORT(LIT_FIRST), 0);
            SHORT r = 0, g = 0, b = 0;
            if (sel < 0 || sel > 15) sel = 0;
            WinQueryDlgItemShort(hwnd, IDC_RED,   &r, FALSE);
            WinQueryDlgItemShort(hwnd, IDC_GREEN, &g, FALSE);
            WinQueryDlgItemShort(hwnd, IDC_BLUE,  &b, FALSE);
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            v->palette[sel] = ((LONG)r << 16) | ((LONG)g << 8) | (LONG)b;
            v->scheme_custom = 1;
            prefs_live_repaint(v);
            return (MRESULT)0;
        }
        break;
    }
    return WinDefDlgProc(hwnd, msg, mp1, mp2);
}

/* Behaviour page: copy-on-select, menu bar, audible bell, scrollback, font. */
static MRESULT EXPENTRY prefs_behavior_proc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    TermView *v = (TermView *)WinQueryWindowULong(hwnd, QWL_USER);
    switch (msg) {
    case WM_INITDLG:
        v = (TermView *)PVOIDFROMMP(mp2);
        WinSetWindowULong(hwnd, QWL_USER, (ULONG)v);
        WinCheckButton(hwnd, IDC_COPYSEL, (USHORT)(v->copy_on_sel ? 1 : 0));
        WinCheckButton(hwnd, IDC_MENUBAR, (USHORT)(v->menubar_visible ? 1 : 0));
        WinCheckButton(hwnd, IDC_BELL,    (USHORT)(v->bell_on ? 1 : 0));
        WinSetDlgItemShort(hwnd, IDC_SCROLLBACK, (USHORT)(v->sb_lines > 0 ? v->sb_lines : SB_LINES), FALSE);
        return (MRESULT)FALSE;
    case WM_CHAR:
        if (prefs_page_key(hwnd, mp1, mp2)) return (MRESULT)TRUE;
        break;
    case WM_CONTROL: {
        USHORT id = SHORT1FROMMP(mp1), note = SHORT2FROMMP(mp1);
        if (!v || note != BN_CLICKED) break;
        if (id == IDC_COPYSEL) v->copy_on_sel = (int)WinQueryButtonCheckstate(hwnd, IDC_COPYSEL);
        else if (id == IDC_MENUBAR) view_show_menubar(v, (int)WinQueryButtonCheckstate(hwnd, IDC_MENUBAR));
        else if (id == IDC_BELL) v->bell_on = (int)WinQueryButtonCheckstate(hwnd, IDC_BELL);
        return (MRESULT)FALSE;
    }
    case WM_COMMAND:
        if (v && SHORT1FROMMP(mp1) == IDC_FONTBTN) { view_choose_font(v); return (MRESULT)0; }
        break;
    }
    return WinDefDlgProc(hwnd, msg, mp1, mp2);
}

/* PM does not auto-move keyboard focus into a notebook page's controls -- the
 * WC_NOTEBOOK keeps focus and swallows keys (Tab/type/Esc do nothing). Put focus on
 * the page's first tab-stop control so the page (and prefs_page_key's Enter/Esc
 * forwarding) actually receive keystrokes. [WinEnumDlgItem/EDI_FIRSTTABITEM
 * os2emx.h:6786,6830] */
static void prefs_focus_page(HWND page)
{
    HWND ctl;
    if (!page) return;
    ctl = WinEnumDlgItem(page, NULLHANDLE, EDI_FIRSTTABITEM);
    if (ctl) WinSetFocus(HWND_DESKTOP, ctl);
}

/* Shell page. Shows WHERE the current shell came from, not just what it is,
 * and keeps the startup-file offer next to it -- an rc file is only meaningful for
 * the shell that will actually run, and this terminal can end up on dash, which
 * never reads ~/.bashrc. */
static void prefs_shell_refresh(HWND hwnd)
{
    char sh[CCHMAXPATH], line[CCHMAXPATH + 64];
    const char *u = getenv("USER"), *b;
    int is_bash;

    shell_for_session(sh, sizeof sh);          /* also sets g_shell_src */
    b = strrchr(sh, '/'); b = b ? b + 1 : sh;
    is_bash = (strstr(b, "bash") != NULL);

    WinSetDlgItemText(hwnd, IDC_SHUSER, (PSZ)((u && *u) ? u : "(not set)"));
    snprintf(line, sizeof line, "%s  (from %s)", sh, g_shell_src);
    WinSetDlgItemText(hwnd, IDC_SHRESOLVED, (PSZ)line);
    WinSetDlgItemText(hwnd, IDC_SHRCNOTE, (PSZ)(is_bash
        ? "This shell reads ~/.bashrc."
        : "This shell does NOT read ~/.bashrc (that is a bash file)."));
}

static MRESULT EXPENTRY prefs_shell_proc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    TermView *v = (TermView *)WinQueryWindowULong(hwnd, QWL_USER);

    switch (msg) {
    case WM_INITDLG: {
        char pref[CCHMAXPATH];
        WinSetWindowULong(hwnd, QWL_USER, (ULONG)PVOIDFROMMP(mp2));
        PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Shell",
                              (PSZ)"", pref, sizeof pref);
        WinSetDlgItemText(hwnd, IDC_SHPATH, (PSZ)pref);
        prefs_shell_refresh(hwnd);
        return (MRESULT)TRUE;
    }
    case WM_COMMAND:
        switch (SHORT1FROMMP(mp1)) {
        case IDC_SHUSEBASH:
            WinSetDlgItemText(hwnd, IDC_SHPATH,
                              (PSZ)"/@unixroot/usr/bin/bash.exe");
            return (MRESULT)0;
        case IDC_SHMKRC:
            if (v) view_offer_bashrc(v);
            return (MRESULT)0;
        }
        break;
    }
    return WinDefDlgProc(hwnd, msg, mp1, mp2);
}

/* Read the Shell page back. Saved on OK only, like the rest of the notebook.
 * Takes effect for the NEXT session -- the running shell cannot be swapped under
 * a live pty, and pretending otherwise would be worse than saying so. */
static void prefs_shell_save(HWND page)
{
    char buf[CCHMAXPATH];
    if (!page) return;
    WinQueryDlgItemText(page, IDC_SHPATH, sizeof buf, (PSZ)buf);
    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Shell",
                          buf[0] ? (PSZ)buf : NULL);
}

/* Insert one page dialog into the notebook as a major tab; returns the page. */
/* Apply one accumulated size change. Everything that moves goes in a SINGLE
 * WinSetMultWindowPos: three separate WinSetWindowPos calls are three separate
 * paint cycles, and that is half the flicker. XWorkplace's window mover makes
 * the same call for the same stated reason -- "now set all windows at once,
 * this saves a lot of repainting" [SRC xwp-src/src/Daemon/pg_move.c:366].
 * WinSetMultWindowPos [DOC-IBM os2emx.h:5918].
 *
 * The page windows are left to the notebook: they carry BKA_AUTOPAGESIZE, so
 * it sizes them to the page rectangle itself. Placing them by hand from
 * BKM_CALCPAGERECT was tried and measurably put them FURTHER from the page
 * rect than AUTOPAGESIZE did -- at WM_INITDLG the notebook has not laid itself
 * out yet, so there is no final page rectangle to ask for. */
static void prefs_relayout(HWND hwnd, PREFSNAP *sn)
{
    HWND  book = WinWindowFromID(hwnd, IDC_NOTEBOOK);
    HWND  ok   = WinWindowFromID(hwnd, DID_OK);
    HWND  can  = WinWindowFromID(hwnd, DID_CANCEL);
    LONG  dcx, dcy;
    SWP   a[3], sw;
    ULONG n = 0;

    if (!sn) return;
    dcx = sn->pend_dcx; dcy = sn->pend_dcy;
    sn->pend_dcx = sn->pend_dcy = 0;
    if (!dcx && !dcy) return;

    /* the notebook absorbs the whole gain; it is anchored bottom-left, so it
     * grows right and UP and the button strip below it stays where it is */
    if (book && WinQueryWindowPos(book, &sw)) {
        a[n] = sw; a[n].hwnd = book; a[n].hwndInsertBehind = NULLHANDLE;
        a[n].cx = sw.cx + dcx; a[n].cy = sw.cy + dcy;
        a[n].fl = SWP_SIZE; n++;
    }
    /* OK/Cancel hug the bottom-right corner: they follow x only */
    if (ok && WinQueryWindowPos(ok, &sw)) {
        a[n] = sw; a[n].hwnd = ok; a[n].hwndInsertBehind = NULLHANDLE;
        a[n].x = sw.x + dcx; a[n].fl = SWP_MOVE; n++;
    }
    if (can && WinQueryWindowPos(can, &sw)) {
        a[n] = sw; a[n].hwnd = can; a[n].hwndInsertBehind = NULLHANDLE;
        a[n].x = sw.x + dcx; a[n].fl = SWP_MOVE; n++;
    }
    if (n) WinSetMultWindowPos(WinQueryAnchorBlock(hwnd), a, n);
}

static HWND prefs_add_page(HWND book, PFNWP proc, ULONG dlgid, const char *tab, TermView *v)
{
    HWND page = WinLoadDlg(book, book, proc, NULLHANDLE, dlgid, (PVOID)v);
    ULONG pid;
    if (!page) return NULLHANDLE;
    pid = (ULONG)WinSendMsg(book, BKM_INSERTPAGE, 0,
              MPFROM2SHORT(BKA_MAJOR | BKA_AUTOPAGESIZE, BKA_LAST));
    WinSendMsg(book, BKM_SETPAGEWINDOWHWND, MPFROMLONG(pid), MPFROMHWND(page));
    WinSendMsg(book, BKM_SETTABTEXT, MPFROMLONG(pid), MPFROMP((PSZ)tab));
    return page;
}

/* Notebook container: build the pages, commit on OK, restore snapshot on Cancel. */
static MRESULT EXPENTRY prefs_dlg_proc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    PREFSNAP *sn = (PREFSNAP *)WinQueryWindowULong(hwnd, QWL_USER);
    switch (msg) {
    case WM_INITDLG: {
        TermView *v = (TermView *)PVOIDFROMMP(mp2);
        HWND book = WinWindowFromID(hwnd, IDC_NOTEBOOK);

        /* paint the notebook's page background the DIALOG colour.
         *
         * IBM: "Notebook page background ... This color is set initially to
         * SYSCLR_PAGEBACKGROUND" [DOC-IBM pm5.txt "Changing Colors Using
         * BKM_SETNOTEBOOKCOLORS"], and on this system that resolves to WHITE.
         * The page window does not cover the page rectangle exactly, so a
         * 4-pixel column of that white showed down the left of every page --
         * the "white vertical bar" a stock WPS notebook does not have. It does
         * not have it because its page background matches its pages, not
         * because its pages fit better: measured, the strip is the background
         * itself, not a border and not the binding.
         *
         * Our pages are dialogs, so the page background should be the dialog
         * colour. That makes the strip invisible whatever residual offset
         * remains, which is the robust fix -- the offset is the notebook's to
         * choose and it changes with the font.
         *
         * BKM_SETNOTEBOOKCOLORS 0x0364, BKA_BACKGROUNDPAGECOLORINDEX 0x0001,
         * SYSCLR_DIALOGBACKGROUND -34 [DOC-IBM os2emx.h:10717, :10785, :8080].
         * param2 is MPFROMLONG to match IBM's own example in that topic. */
        if (book)
            WinSendMsg(book, BKM_SETNOTEBOOKCOLORS,
                       MPFROMLONG(SYSCLR_DIALOGBACKGROUND),
                       MPFROMLONG(BKA_BACKGROUNDPAGECOLORINDEX));

        sn = (PREFSNAP *)malloc(sizeof *sn);
        if (sn) {
            sn->v = v; memcpy(sn->palette, v->palette, sizeof sn->palette);
            sn->scheme = v->scheme; sn->scheme_custom = v->scheme_custom;
            sn->bold_bright = v->bold_bright; sn->copy_on_sel = v->copy_on_sel;
            sn->menubar_visible = v->menubar_visible; sn->bell_on = v->bell_on;
            WinSetWindowULong(hwnd, QWL_USER, (ULONG)sn);
        }
        {   HWND cp = prefs_add_page(book, prefs_colors_proc, IDD_PAGE_COLORS,
                                     "Colours", v);
            HWND bp = prefs_add_page(book, prefs_behavior_proc, IDD_PAGE_BEHAVIOR,
                                     "Behaviour", v);
            HWND sp = prefs_add_page(book, prefs_shell_proc, IDD_PAGE_SHELL,
                                     "Shell", v);
            if (sn) { sn->page_colors = cp; sn->page_behavior = bp; sn->page_shell = sp; }
            if (sn) {                       /* never shrink below the template */
                SWP sw0;
                sn->min_cx = sn->min_cy = 0;
                if (WinQueryWindowPos(hwnd, &sw0))
                    { sn->min_cx = sw0.cx; sn->min_cy = sw0.cy; }
            }
            prefs_focus_page(cp);   /* focus IN the front page, not the notebook */
        }
        return (MRESULT)TRUE;
    }
    case WM_WINDOWPOSCHANGED: {
        /* A sizeable dialog is NEVER sent WM_SIZE. Measured: a
         * WinSetWindowPos(...SWP_SIZE) on this dialog visibly grew the frame
         * and delivered no WM_SIZE to this procedure at all.
         * PM posts WM_WINDOWPOSCHANGED instead, with mp1 pointing at TWO SWP
         * structures -- the new one, then the old one.
         *   [SRC xworkplace src/Treesize/treesize.c, case WM_WINDOWPOSCHANGED:
         *    "since we have a sizeable dlg, we need to update the controls'
         *     sizes also, or PM will display garbage. This is the trick how to
         *     use sizeable dlgs, because they do _not_ get sent WM_SIZE"]
         *   WM_WINDOWPOSCHANGED 0x0055, SWP_SIZE 0x0001, SWP_MINIMIZE 0x0400
         *   [DOC-IBM os2emx.h:6030, :4651, :4661]
         *
         * Controls move by the DELTA, not to absolute positions. That keeps
         * whatever the template laid out -- which is in dialog units against
         * the presparam font, so its numbers are not ours to recompute -- and
         * needs no assumption about where the client area sits inside the
         * frame, which is what made the absolute-geometry attempt wrong even
         * where it did run. */
        PSWP pnew = (PSWP)PVOIDFROMMP(mp1);
        PSWP pold = pnew ? pnew + 1 : NULL;

        if (sn && pnew && pold &&
            (pnew->fl & SWP_SIZE) && !(pnew->fl & SWP_MINIMIZE)) {
            /* Accumulate, do not lay out. Dragging the frame delivers a BURST
             * of these -- one per mouse step -- and re-laying the notebook out
             * on every one is what makes it flicker: each pass repaints the
             * tabs, the page frame and every control on the page. Restart a
             * short one-shot timer instead and do the work once, when the drag
             * settles. That is the behaviour the WPS notebook shows too: its
             * contents snap at the end rather than tracking the border.
             *
             * The delta is accumulated rather than recomputed because each
             * message carries only ITS own old/new pair; summing them across
             * the burst is what makes one late re-layout equal to all the
             * skipped ones. */
            sn->pend_dcx += pnew->cx - pold->cx;
            sn->pend_dcy += pnew->cy - pold->cy;
            WinStartTimer(WinQueryAnchorBlock(hwnd), hwnd,
                          TID_PREFS_RELAYOUT, 60);   /* restarts if pending */
        }
        break;                       /* let WinDefDlgProc see it too */
    }

    case WM_TIMER:
        if (SHORT1FROMMP(mp1) == TID_PREFS_RELAYOUT) {
            WinStopTimer(WinQueryAnchorBlock(hwnd), hwnd, TID_PREFS_RELAYOUT);
            prefs_relayout(hwnd, sn);
            return (MRESULT)0;
        }
        break;

    case WM_ADJUSTWINDOWPOS: {
        /* Floor the size at what the template asked for. Without this the user
         * can drag the frame smaller than the pages were laid out for, which is
         * the crowding this dialog was made resizable to cure, not to cause.
         * WM_ADJUSTWINDOWPOS 0x0008 [DOC-IBM os2emx.h:5445]; it arrives WHILE
         * the frame is being tracked, so the clamp is felt during the drag. */
        PSWP    p  = (PSWP)PVOIDFROMMP(mp1);
        MRESULT mr = WinDefDlgProc(hwnd, msg, mp1, mp2);
        if (sn && p && (p->fl & (SWP_SIZE | SWP_MINIMIZE)) == SWP_SIZE) {
            if (sn->min_cx && p->cx < sn->min_cx) p->cx = sn->min_cx;
            if (sn->min_cy && p->cy < sn->min_cy) p->cy = sn->min_cy;
        }
        return mr;
    }

    case WM_CONTROL:            /* keep focus in the page across tab switches */
        if (SHORT1FROMMP(mp1) == IDC_NOTEBOOK && SHORT2FROMMP(mp1) == BKN_PAGESELECTED) {
            HWND book = WinWindowFromID(hwnd, IDC_NOTEBOOK);
            ULONG np  = ((PPAGESELECTNOTIFY)PVOIDFROMMP(mp2))->ulPageIdNew;
            HWND pg   = (HWND)WinSendMsg(book, BKM_QUERYPAGEWINDOWHWND, MPFROMLONG(np), 0);
            prefs_focus_page(pg);
        }
        break;
    case WM_COMMAND: {
        USHORT id = SHORT1FROMMP(mp1);
        if (id == DID_OK) {
            if (sn) {                                    /* commit scrollback (next launch) */
                SHORT n = 0;
                prefs_shell_save(sn->page_shell);   /* applies from the next session */
                if (sn->page_behavior &&
                    WinQueryDlgItemShort(sn->page_behavior, IDC_SCROLLBACK, &n, FALSE)) {
                    if (n < 100)     n = 100;
                    if (n > 30000)   n = 30000;
                    sn->v->sb_lines = n;
                }
                view_save_prefs(sn->v);
                WinStopTimer(WinQueryAnchorBlock(hwnd), hwnd, TID_PREFS_RELAYOUT);
                free(sn); WinSetWindowULong(hwnd, QWL_USER, 0);
            }
            WinDismissDlg(hwnd, TRUE);
            return (MRESULT)0;
        }
        if (id == DID_CANCEL) {
            if (sn) {                                    /* restore the snapshot */
                TermView *v = sn->v;
                memcpy(v->palette, sn->palette, sizeof v->palette);
                v->scheme = sn->scheme; v->scheme_custom = sn->scheme_custom;
                v->bold_bright = sn->bold_bright; v->copy_on_sel = sn->copy_on_sel;
                v->bell_on = sn->bell_on;
                if (v->menubar_visible != sn->menubar_visible)
                    view_show_menubar(v, sn->menubar_visible);
                prefs_live_repaint(v);
                WinStopTimer(WinQueryAnchorBlock(hwnd), hwnd, TID_PREFS_RELAYOUT);
                free(sn); WinSetWindowULong(hwnd, QWL_USER, 0);
            }
            WinDismissDlg(hwnd, FALSE);
            return (MRESULT)0;
        }
        break;
    }
    case WM_CLOSE:
        WinPostMsg(hwnd, WM_COMMAND, MPFROMSHORT(DID_CANCEL), 0);
        return (MRESULT)0;
    }
    return WinDefDlgProc(hwnd, msg, mp1, mp2);
}

/* Open the modal Preferences notebook. Also reads the scrollback-lines
 * field on OK -- applied at the NEXT launch (the ring is fixed-size at create). */
static void view_open_prefs(TermView *v)
{
    /* Owner is the FRAME, not the client. Owned from the client, WinDlgBox's
     * modality does not take: the dialog draws but the terminal keeps the
     * keyboard, so notebook pages cannot be reached with Ctrl+PgDn and Alt+Space
     * resizes the terminal behind the dialog instead of the dialog. Measured that
     * way round; the same mistake was in the Create-startup-file dialog. */
    WinDlgBox(HWND_DESKTOP, v->hwndFrame, prefs_dlg_proc, NULLHANDLE, IDD_PREFS, (PVOID)v);
    view_save_prefs(v);   /* ensure any live-applied changes persist */
}

/* spawn another instance of ourselves -- a second independent PM
 * terminal (its own frame + bash), inheriting our environment (so the
 * BEGINLIBPATH=C:\ptylib from runterm2.cmd carries over and readln8 resolves)
 * and reading the same OS2.INI settings. pib_pchcmd is our own fully-qualified
 * exe path [os2emx.h:2956]; DosGetInfoBlocks [os2emx.h:3005]. The child is an
 * independent process (survives us closing). */
static void spawn_new_window(void)
{
    PTIB ptib; PPIB ppib; int rc = -1;
    if (DosGetInfoBlocks(&ptib, &ppib) == 0 && ppib && ppib->pib_pchcmd)
        rc = spawnl(P_NOWAIT, ppib->pib_pchcmd, ppib->pib_pchcmd, (char *)0);
    if (rc < 0) WinAlarm(HWND_DESKTOP, WA_WARNING);
}

/* Frame subclass: catch our menu commands (from the action bar as WM_COMMAND, or
 * the system-menu toggle as WM_SYSCOMMAND/WM_COMMAND -- handle both), else chain
 * to the original frame procedure (NOT WinDefWindowProc). */
static MRESULT EXPENTRY FrameSubProc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    HWND client = WinWindowFromID(hwnd, FID_CLIENT);
    TermView *v = client ? (TermView *)WinQueryWindowULong(client, QWL_USER) : NULL;
    if (v && (msg == WM_COMMAND || msg == WM_SYSCOMMAND)) {
        USHORT id = SHORT1FROMMP(mp1);
        if (id >= IDM_SCHEME_BASE && id < IDM_SCHEME_BASE + NSCHEMES) {
            view_set_scheme(v, id - IDM_SCHEME_BASE);
            view_sync_menu(v); view_save_prefs(v);
            return (MRESULT)0;
        }
        if (id == IDM_BOLD_BRIGHT) {
            view_set_bold_bright(v, !v->bold_bright);
            view_sync_menu(v); view_save_prefs(v);
            return (MRESULT)0;
        }
        if (id == IDM_MENUBAR) {
            view_show_menubar(v, !v->menubar_visible);
            view_save_prefs(v);
            return (MRESULT)0;
        }
        if (id == IDM_FONT) {
            view_choose_font(v);
            return (MRESULT)0;
        }
        if (id == IDM_FONT_DEFAULT) {
            view_set_default_font(v);
            return (MRESULT)0;
        }
        if (id == IDM_COPYSEL) {
            v->copy_on_sel = !v->copy_on_sel;
            view_sync_menu(v); view_save_prefs(v);
            return (MRESULT)0;
        }
        if (id == IDM_COPY)      { view_copy_selection(v);        return (MRESULT)0; }
        if (id == IDM_PASTE)     { view_paste(v);                 return (MRESULT)0; }
        if (id == IDM_SELECTALL) { view_select_all(v);            return (MRESULT)0; }
        if (id == IDM_ZOOM_IN)   { view_zoom(v, +1);              return (MRESULT)0; }
        if (id == IDM_ZOOM_OUT)  { view_zoom(v, -1);              return (MRESULT)0; }
        if (id == IDM_ZOOM_RESET){ view_zoom(v, 0);               return (MRESULT)0; }
        if (id == IDM_FINDNEXT)  { view_find_next(v, 0);          return (MRESULT)0; }
        if (id == IDM_RESET)     { view_reset_terminal(v, 0);     return (MRESULT)0; }
        if (id == IDM_RESET_CLEAR){view_reset_terminal(v, 1);     return (MRESULT)0; }
        if (id == IDM_SETTITLE)  { view_set_title(v);              return (MRESULT)0; }
        if (id == IDM_ABOUT)     { view_about(v);                 return (MRESULT)0; }
        if (id == IDM_MKRC)      { view_offer_bashrc(v);           return (MRESULT)0; }
        if (id == IDM_ENC_AUTO || id == IDM_ENC_UTF8 || id == IDM_ENC_CP850) {
            /* Applies to the live session AND becomes the default for the
             * next one. Any half-decoded sequence is dropped: it was being read
             * under the old rule, and carrying it into the new one would decode
             * its bytes two different ways. */
            int e = (id == IDM_ENC_UTF8) ? ENC_UTF8 :
                    (id == IDM_ENC_CP850) ? ENC_CP850 : ENC_AUTO;
            v->enc_default = e;
            if (v->cur) { v->cur->enc_mode = e; v->cur->enc_npend = 0; }
            view_sync_menu(v);
            view_save_prefs(v);
            return (MRESULT)0;
        }
        if (id == IDM_CLOSEWIN)  { WinPostMsg(v->hwndFrame, WM_CLOSE, 0, 0); return (MRESULT)0; }
        if (id == IDM_NEWWIN) {
            spawn_new_window();
            return (MRESULT)0;
        }
        if (id == IDM_PREFS) {
            view_open_prefs(v);
            return (MRESULT)0;
        }
        if (id == IDM_FIND) {
            view_find_enter(v);
            return (MRESULT)0;
        }
    }
    if (v && v->old_frame_proc) return v->old_frame_proc(hwnd, msg, mp1, mp2);
    return WinDefWindowProc(hwnd, msg, mp1, mp2);
}

/* ============================================================================ *
 *  Window procedure -- owns a TermView*, routes to session/view methods
 * ============================================================================ */
MRESULT EXPENTRY TermWndProc(HWND hwnd, ULONG msg, MPARAM mp1, MPARAM mp2)
{
    TermView *v = (TermView *)WinQueryWindowULong(hwnd, QWL_USER);


    switch (msg) {
    case WM_CREATE: {
        TermSession *s;
        v = (TermView *)malloc(sizeof(TermView));
        if (!v) return (MRESULT)TRUE;
        memset(v, 0, sizeof(*v));
        v->hwnd = hwnd;
        v->hwndFrame = WinQueryWindow(hwnd, QW_PARENT);   /* frame owns the title bar */
        v->sel = -1;
        /* The default font lives in one place -- see view_default_font_fields.
         * WM_CREATE and View > Default Font both go through it so they cannot
         * drift apart again. */
        view_default_font_fields(v);
        {   /* A persisted user font: stored as a FACE name + point size +
             * outline flag (never the device-specific lMatch). We load the name and
             * mark font_needs_resolve so the first view_realize_font rebinds it to a
             * physical font on THIS screen via font_resolve. Absent -> 9x16 default.
             * cellw/cellh stay default until the first WM_SIZE realises the font. */
            char face[FACESIZE];
            PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"FontFace",
                          (PSZ)"", face, sizeof face);
            if (face[0]) {
                memset(&v->font_fa, 0, sizeof v->font_fa);
                v->font_fa.usRecordLength = sizeof v->font_fa;
                strncpy(v->font_fa.szFacename, face, FACESIZE - 1);
                {   /* points, stored as a string (see view_save_prefs: a FIXED size
                     * did not round-trip through PrfQueryProfileInt in testing) */
                    char pbuf[16];
                    PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP,
                          (PSZ)"FontPts", (PSZ)"10", pbuf, sizeof pbuf);
                    v->font_pts = MAKEFIXED(atol(pbuf), 0);
                }
                v->font_outline = PrfQueryProfileInt(HINI_USERPROFILE,
                          (PSZ)INI_APP, (PSZ)"FontOutline", 1L) ? 1 : 0;
                PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"FontFamily",
                          (PSZ)face, v->font_family, sizeof v->font_family);
                v->font_boxcx = 0; v->font_boxcy = 0;
                v->font_needs_resolve = 1;
            }
        }
        {   /* Initial colour scheme + bold-as-bright from OS2.INI, else the
             * defaults (MS-DOS, bold on). Set BEFORE session_create -- its
             * snapshot reads palette + bold. */
            char sbuf[40];
            PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Scheme",
                          (PSZ)"MS-DOS", sbuf, sizeof sbuf);
            v->bold_bright = PrfQueryProfileInt(HINI_USERPROFILE, (PSZ)INI_APP,
                          (PSZ)"BoldBright", 1L) ? 1 : 0;
            v->copy_on_sel = PrfQueryProfileInt(HINI_USERPROFILE, (PSZ)INI_APP,
                          (PSZ)"CopyOnSel", 0L) ? 1 : 0;   /* default off */
            v->bell_on  = PrfQueryProfileInt(HINI_USERPROFILE, (PSZ)INI_APP,
                          (PSZ)"Bell", 1L) ? 1 : 0;        /* default on  */
            v->wheel_keys = PrfQueryProfileInt(HINI_USERPROFILE, (PSZ)INI_APP,
                          (PSZ)"WheelFromKeys", 1L) ? 1 : 0; /* default on */
            wheel_register_amouse(hwnd);
            {   /* input encoding. Read BEFORE session_create, which copies it. */
                char ebuf[16];
                PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Encoding",
                                      (PSZ)"auto", ebuf, sizeof ebuf);
                v->enc_default = !strcmp(ebuf, "utf8")  ? ENC_UTF8 :
                                 !strcmp(ebuf, "cp850") ? ENC_CP850 : ENC_AUTO;
            }
            v->sb_lines = (int)PrfQueryProfileInt(HINI_USERPROFILE, (PSZ)INI_APP,
                          (PSZ)"Scrollback", (LONG)SB_LINES);   /* read before session_create */
            if (v->sb_lines < 100) v->sb_lines = 100;
            if (v->sb_lines > 30000) v->sb_lines = 30000;
            view_set_scheme(v, scheme_by_name(sbuf));
            {   /* a persisted custom (edited) palette overrides the scheme. */
                char pal[16 * 7 + 8];
                if (PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Palette",
                                          (PSZ)"", pal, sizeof pal) > 6) {
                    int i; char *p = pal;
                    for (i = 0; i < 16 && *p; i++) {
                        v->palette[i] = (LONG)(strtoul(p, &p, 16) & 0xFFFFFF);
                        while (*p == ' ') p++;
                    }
                    v->scheme_custom = 1;
                }
            }
        }
        WinSetWindowULong(hwnd, QWL_USER, (ULONG)v);

        s = session_create(v, 25, 80);
        if (!s) return (MRESULT)TRUE;
        view_add_session(v, s);
        v->sel = 0; v->cur = s;
        /* One path for every program: stream programs and full-screen VIO
         * programs both arrive over the pty (see session_start_viohost). */
        session_start_shell(s);
        {   /* action-bar "Terminal" menu + a system-menu "Menu bar"
             * toggle. Bar shown by default; OS2.INI remembers the choice. */
            int menubar_on = PrfQueryProfileInt(HINI_USERPROFILE, (PSZ)INI_APP,
                             (PSZ)"MenuBar", 1L) ? 1 : 0;
            v->old_frame_proc = WinSubclassWindow(v->hwndFrame, FrameSubProc);
            view_build_menus(v, menubar_on);
        }
        return (MRESULT)FALSE;
    }

    case WM_SIZE: {
        int cx = SHORT1FROMMP(mp2), cy = SHORT2FROMMP(mp2);
        int cols, rows;
        /* minimizing shrinks the client to a few pels. Re-fitting the grid
         * to that (6x4) told the shell to reflow, and libvterm truncated every
         * line on screen and in scrollback to 6 columns -- content destroyed,
         * not just hidden. A minimized terminal keeps its grid, as xterm does;
         * the WM_SIZE on restore brings the real size back.
         * WS_MINIMIZED [pmwin.h:287], QWL_STYLE [pmwin.h:802]. */
        if (v && v->hwndFrame
            && (WinQueryWindowULong(v->hwndFrame, QWL_STYLE) & WS_MINIMIZED))
            return (MRESULT)FALSE;
        if (v) {
            HPS hps = WinGetPS(hwnd);            /* screen PS for format + blit-compat */
            view_make_backbuffer(v, hps, cx, cy);
            WinReleasePS(hps);
            view_grid(v, &rows, &cols);
            if (v->cur) session_resize(v->cur, rows, cols);
            view_render(v);
            view_update_scrollbar(v);            /* thumb size follows the row count */
            /* FIRST layout only: main() sized the frame before any font existed,
             * from the CELLW/CELLH constants. Those describe the OLD default font,
             * so the moment the default changed the opening window held 90x33
             * instead of 80x25. Now that the font is realised, fit the frame to
             * the cell it actually produced. Skipped when a saved geometry was
             * restored -- that is the user's size and not ours to override. */
            if (!v->fitted) {
                v->fitted = 1;
                WinPostMsg(hwnd, WM_APP_FIT, 0, 0);   /* after this WM_SIZE, not during */
            }
        }
        WinInvalidateRect(hwnd, NULL, FALSE);    /* WM_PAINT will blit the buffer */
        return (MRESULT)FALSE;
    }

    case WM_MOUSEWHEEL_VERT_AMOUSE:               /* AMouse, registered */
        if (v) {
            SHORT d = (SHORT)SHORT2FROMMP(mp1);       /* -120 per line UP       */
            int lines = -d / 120;
            if (!lines && d) lines = d < 0 ? 1 : -1;
            view_wheel(v, lines);
        }
        return (MRESULT)0;

    case WM_VSCROLL: {
        /* From the frame's FID_VERTSCROLL bar: "If the scroll bar is a frame
         * control window, the frame window passes the message to its client
         * window" [DOC-IBM PM Programming Guide, pmv2base.txt:6684, :6870].
         * mp1 = usidentifier; mp2 = sslider (SHORT, low) + uscmd (USHORT, high)
         * [DOC-IBM PM Reference pm3.txt "WM_VSCROLL"]. Positions are in
         * scroll-bar units (see view_update_scrollbar). */
        TermSession *s = v ? v->cur : NULL;
        if (s && s->sb) {
            SHORT  pos = SHORT1FROMMP(mp2);
            USHORT cmd = SHORT2FROMMP(mp2);
            int page = s->rows > 1 ? s->rows - 1 : 1;
            switch (cmd) {
            case SB_LINEUP:         session_set_view(s, s->sb_view + 1);    break;
            case SB_LINEDOWN:       session_set_view(s, s->sb_view - 1);    break;
            case SB_PAGEUP:         session_set_view(s, s->sb_view + page); break;
            case SB_PAGEDOWN:       session_set_view(s, s->sb_view - page); break;
            case SB_SLIDERTRACK:    session_set_view(s, s->sb_count - pos); break;
            case SB_SLIDERPOSITION:
                /* pm3.txt: sslider is 0 here when the button was released outside
                 * the tracking rectangle; the TRACK messages already placed us, so
                 * only a non-zero final position is honoured. */
                if (pos) session_set_view(s, s->sb_count - pos);
                break;
            default: break;                        /* SB_ENDSCROLL: nothing to do */
            }
        }
        return (MRESULT)0;
    }

    case WM_TIMER:
        if (SHORT1FROMMP(mp1) == IDT_DRAIN && v) {
            int i, busy = 0;
            for (i = 0; i < v->nsess; i++) {
                TermSession *s = v->sessions[i];
                if (!s || s->master < 0) continue;
                session_write_drain(s);
                session_write_report(s);
                if (s->wr_len > 0) busy = 1;
            }
            if (!busy) WinStopTimer(WinQueryAnchorBlock(hwnd), hwnd, IDT_DRAIN);
        }
        return (MRESULT)0;

    case WM_APP_OFFERRC:
        if (v) view_offer_bashrc(v);
        return (MRESULT)0;

    case WM_APP_CHILDEXIT: {                  /* the shell exited        */
        TermSession *s = (TermSession *)PVOIDFROMMP(mp1);
        int i, live = 0;
        if (v) for (i = 0; i < v->nsess; i++) if (v->sessions[i] == s) { live = 1; break; }
        /* One session per window today, so its shell ending ends the window --
         * the same path as the close button. With tabs this would close only
         * that tab. */
        if (live && v->hwndFrame)
            WinPostMsg(v->hwndFrame, WM_CLOSE, 0, 0);
        return (MRESULT)0;
    }

    case WM_APP_FIT:
        /* First layout only: main() sized the frame before any font existed, from
         * the CELLW/CELLH constants, which need not match the default font (with
         * System VIO 10, 8x12, the window would open at 90x33 instead of 80x25).
         * The font is realised by now, so fit the frame to its real cell. */
        if (v) view_fit_frame_to_grid(v, 25, 80);
        return (MRESULT)0;

    case WM_APP_DATA: {                       /* pty output from a session's reader */
        RDR_CHUNK *ch = (RDR_CHUNK *)PVOIDFROMMP(mp1);
        if (ch) {
            TermSession *s = ch->s;
            int i, live = 0;
            if (v) for (i = 0; i < v->nsess; i++) if (v->sessions[i] == s) { live = 1; break; }
            if (live && s && s->vt && ch->n > 0) {
                /* Output arriving means the slave is alive and consuming, which
                 * is the best moment to retry anything the ring refused. */
                if (s->wr_len > 0) session_write_drain(s);
                session_ingest(s, (char *)(ch + 1), ch->n);
                vterm_screen_flush_damage(s->vts);   /* fires callbacks -> sets dirty */
                /* Coalesce: if more pty chunks are already queued, defer the paint
                 * so a burst (e.g. `ls` flooding output) renders ONCE at the end
                 * instead of once per 512-byte chunk. */
                {
                    QMSG qm;
                    HAB  hab = WinQueryAnchorBlock(hwnd);
                    if (!WinPeekMsg(hab, &qm, hwnd, WM_APP_DATA, WM_APP_DATA, PM_NOREMOVE))
                        session_flush_paint(s);
                }
            }
            free(ch);
        }
        return (MRESULT)FALSE;
    }

    /* ---- mouse selection -------------------------------- */
    case WM_BUTTON1DOWN:
        if (v) {
            LONG x = (LONG)(SHORT)SHORT1FROMMP(mp1), y = (LONG)(SHORT)SHORT2FROMMP(mp1);
            WinSetFocus(HWND_DESKTOP, hwnd);         /* clicking focuses for keys   */
            WinSetCapture(HWND_DESKTOP, hwnd);       /* keep moves + the up event   */
            if (view_mouse_to_app(v)) {              /* app tracking on  */
                view_mouse_report(v, x, y, 1, 1);
                v->mouse_app_drag = 1;
            } else {                                 /* local selection   */
                int r, c;
                view_point_to_cell(v, x, y, &r, &c);
                v->sel_ar = v->sel_cr = r; v->sel_ac = v->sel_cc = c;
                v->sel_drag = 1; v->sel_on = 1;
                view_render(v); WinInvalidateRect(hwnd, NULL, FALSE);
            }
        }
        return (MRESULT)TRUE;

    case WM_MOUSEMOVE:
        if (v && v->cur) {
            LONG x = (LONG)(SHORT)SHORT1FROMMP(mp1), y = (LONG)(SHORT)SHORT2FROMMP(mp1);
            if (v->mouse_app_drag ||                 /* drag report, or bare-move mode */
                (v->cur->mouse_mode == VTERM_PROP_MOUSE_MOVE && view_mouse_to_app(v))) {
                int r, c;
                view_point_to_cell(v, x, y, &r, &c);
                vterm_mouse_move(v->cur->vt, r, c, pm_vt_mods());  /* libvterm throttles */
            } else if (v->sel_drag) {
                int r, c;
                view_point_to_cell(v, x, y, &r, &c);
                if (r != v->sel_cr || c != v->sel_cc) {
                    v->sel_cr = r; v->sel_cc = c;
                    view_render(v); WinInvalidateRect(hwnd, NULL, FALSE);
                }
            }
        }
        break;                                       /* default sets the pointer    */

    case WM_BUTTON1UP:
        if (v && v->mouse_app_drag) {                /* release to the app*/
            view_mouse_report(v, (LONG)(SHORT)SHORT1FROMMP(mp1),
                                 (LONG)(SHORT)SHORT2FROMMP(mp1), 1, 0);
            v->mouse_app_drag = 0;
            WinSetCapture(HWND_DESKTOP, NULLHANDLE);
            return (MRESULT)TRUE;
        }
        if (v && v->sel_drag) {
            v->sel_drag = 0;
            WinSetCapture(HWND_DESKTOP, NULLHANDLE);  /* release capture             */
            if (v->sel_ar == v->sel_cr && v->sel_ac == v->sel_cc)
                view_clear_selection(v);              /* a plain click: no selection */
            else if (v->copy_on_sel)
                view_copy_selection(v);               /* auto-copy         */
        }
        return (MRESULT)TRUE;

    case WM_BUTTON2DOWN:                              /* right: app else copy*/
        if (view_mouse_to_app(v)) {
            view_mouse_report(v, (LONG)(SHORT)SHORT1FROMMP(mp1),
                                 (LONG)(SHORT)SHORT2FROMMP(mp1), 3, 1);
            return (MRESULT)TRUE;
        }
        if (v) view_copy_selection(v);
        return (MRESULT)TRUE;

    case WM_BUTTON2UP:                               /* only meaningful in app mode  */
        if (v && v->cur && v->cur->mouse_mode != VTERM_PROP_MOUSE_NONE && v->cur->sb_view == 0) {
            view_mouse_report(v, (LONG)(SHORT)SHORT1FROMMP(mp1),
                                 (LONG)(SHORT)SHORT2FROMMP(mp1), 3, 0);
            return (MRESULT)TRUE;
        }
        break;

    case WM_BUTTON3DOWN:                              /* middle -> app button 2       */
        if (view_mouse_to_app(v)) {
            view_mouse_report(v, (LONG)(SHORT)SHORT1FROMMP(mp1),
                                 (LONG)(SHORT)SHORT2FROMMP(mp1), 2, 1);
            return (MRESULT)TRUE;
        }
        break;

    case WM_BUTTON3UP:
        if (v && v->cur && v->cur->mouse_mode != VTERM_PROP_MOUSE_NONE && v->cur->sb_view == 0) {
            view_mouse_report(v, (LONG)(SHORT)SHORT1FROMMP(mp1),
                                 (LONG)(SHORT)SHORT2FROMMP(mp1), 2, 0);
            return (MRESULT)TRUE;
        }
        break;

    case WM_CHAR:
        if (v) {
            USHORT fs   = SHORT1FROMMP(mp1);          /* KC_* flags                  */
            USHORT usch = SHORT1FROMMP(mp2);          /* character code              */
            USHORT usvk = SHORT2FROMMP(mp2);          /* virtual-key code            */
            /* Ctrl+Shift+F opens scrollback search (Ctrl+F alone still
             * reaches bash as ^F). On this PM build a Ctrl+letter arrives without
             * KC_CHAR, the letter (or its C0 code) in usch -- accept f/F/^F. */
            if (!(fs & KC_KEYUP) && (fs & KC_CTRL) && (fs & KC_SHIFT) && !(fs & KC_ALT)
                && ((usch & 0xFF) == 'f' || (usch & 0xFF) == 'F' || (usch & 0xFF) == 6)) {
                view_find_enter(v);
                return (MRESULT)TRUE;
            }
            /* while the find bar is up, keys drive the search, not bash. */
            if (v->find_active) {
                if (!(fs & KC_KEYUP)) view_find_key(v, fs, usch, usvk);
                return (MRESULT)TRUE;
            }
            /* an Up/Down whose key-up is already queued with the same
             * message time is a VBoxMouse wheel notch, not a keypress. */
            if (v->wheel_keys && !(fs & KC_KEYUP) && (fs & KC_VIRTUALKEY)
                && (usvk == VK_UP || usvk == VK_DOWN)
                && !(fs & (KC_SHIFT | KC_CTRL | KC_ALT))) {
                HAB  hab = WinQueryAnchorBlock(hwnd);
                QMSG q;
                if (WinPeekMsg(hab, &q, hwnd, WM_CHAR, WM_CHAR, PM_NOREMOVE)
                    && (SHORT1FROMMP(q.mp1) & KC_KEYUP)
                    && SHORT2FROMMP(q.mp2) == usvk
                    && q.time == WinQueryMsgTime(hab)) {
                    WinPeekMsg(hab, &q, hwnd, WM_CHAR, WM_CHAR, PM_REMOVE);
                    view_wheel(v, usvk == VK_UP ? 1 : -1);
                    return (MRESULT)TRUE;
                }
            }
            /* Zoom accelerators. Ctrl+plus / Ctrl+minus / Ctrl+0, matching
             * xfce4-terminal. ACCEPT BOTH SPELLINGS OF EACH: "Ctrl+plus" is
             * Ctrl+equals on most layouts and only reaches us as '+' when Shift
             * is also down, so taking just one of the pair loses roughly half the
             * presses. Same reasoning for '-' and '_'. Consumed here so they
             * never reach the shell. Ctrl+letter arrives without KC_CHAR on this
             * build (see the Ctrl+Shift+F note above), so match on usch. */
            if (!(fs & KC_KEYUP) && (fs & KC_CTRL) && !(fs & KC_ALT)) {
                USHORT c = (USHORT)(usch & 0xFF);
                if (c == '+' || c == '=') { view_zoom(v, +1); return (MRESULT)TRUE; }
                if (c == '-' || c == '_') { view_zoom(v, -1); return (MRESULT)TRUE; }
                if (c == '0')             { view_zoom(v,  0); return (MRESULT)TRUE; }
            }
            /* Ctrl+Ins = copy, Shift+Ins = paste, handled at the view. */
            if (!(fs & KC_KEYUP) && (fs & KC_VIRTUALKEY) && usvk == VK_INSERT) {
                if (fs & KC_CTRL)  { view_copy_selection(v); return (MRESULT)TRUE; }
                if (fs & KC_SHIFT) { view_paste(v);          return (MRESULT)TRUE; }
            }
            /* A real keystroke drops the selection -- but NOT a bare modifier
             * (Ctrl/Shift/Alt): Ctrl+Ins arrives as Ctrl-down THEN Ins, and
             * clearing on the Ctrl-down would erase the selection before the
             * copy on the Ins could read it (the bug this guard fixes). */
            if (!(fs & KC_KEYUP)) {
                USHORT vk = (fs & KC_VIRTUALKEY) ? usvk : 0;
                if (vk != VK_SHIFT && vk != VK_CTRL && vk != VK_ALT)
                    view_clear_selection(v);
            }
            session_on_char(v->cur, mp1, mp2);
        }
        return (MRESULT)TRUE;

    case WM_PAINT:
        if (v) view_paint(v);
        return (MRESULT)FALSE;

    case WM_ERASEBACKGROUND:
        /* Return FALSE = "do NOT erase". Returning TRUE makes PM fill the client
         * with the (~white) window background before our WM_PAINT blit -> a white
         * flash on every resize. We paint every pixel in view_paint. */
        return (MRESULT)FALSE;

    case WM_DESTROY:
        if (v) {
            int i;
            {   /* remember the window rect for next launch. Skip a
                 * minimized/maximized close so we don't persist the icon/maxed
                 * rect over a good restore size. Frame is still queryable here
                 * (children get WM_DESTROY before the frame itself). */
                SWP swp;
                if (v->hwndFrame && WinQueryWindowPos(v->hwndFrame, &swp)
                    && !(swp.fl & (SWP_MINIMIZE | SWP_MAXIMIZE))
                    && swp.cx > 50 && swp.cy > 50) {
                    char g[48];
                    snprintf(g, sizeof g, "%d %d %d %d",
                             (int)swp.x, (int)swp.y, (int)swp.cx, (int)swp.cy);
                    PrfWriteProfileString(HINI_USERPROFILE, (PSZ)INI_APP,
                                          (PSZ)"Geometry", (PSZ)g);
                }
            }
            for (i = 0; i < v->nsess; i++)     /* tear down every hosted session */
                session_close(v->sessions[i]);
            v->nsess = 0; v->cur = NULL;
            view_free_backbuffer(v);
            free(v);
        }
        return (MRESULT)FALSE;
    }
    return WinDefWindowProc(hwnd, msg, mp1, mp2);
}

int main(void)
{
    static CHAR clsClient[] = "PMTERM";
    HAB  hab;
    HMQ  hmq;
    HWND hwndFrame, hwndClient;
    QMSG qmsg;
    ULONG fl = FCF_TITLEBAR | FCF_SYSMENU | FCF_SIZEBORDER | FCF_MINMAX |
               FCF_SHELLPOSITION | FCF_TASKLIST |
               FCF_VERTSCROLL;                   /* scrollback bar; 0x40 in os2emx.h:5937 */
    LONG  cxsb;

    hab = WinInitialize(0);
    hmq = WinCreateMsgQueue(hab, 0);
    WinRegisterClass(hab, clsClient, TermWndProc, CS_SIZEREDRAW, sizeof(PVOID));
    /* WS_VISIBLE. IBM suggests hiding the frame while calculating a client rect
     * ["WinCalcFrameRect - Remarks"], which would also avoid the brief resize as
     * the frame snaps to the calculated size. Creating it hidden has not been
     * validated, so the frame is created visible, the way it has been tested. */
    hwndFrame = WinCreateStdWindow(HWND_DESKTOP, WS_VISIBLE, &fl, clsClient,
                                   "pmterminal", 0L, 0, 0, &hwndClient);
    /* Keep an 80-column client: the frame sizes its scroll bar from the system
     * value SV_CXVSCROLL and hangs it on the right edge [DOC-IBM pmv2base.txt:6889];
     * SV_CXVSCROLL = 22 (os2emx.h:7986). */
    cxsb = WinQuerySysValue(HWND_DESKTOP, SV_CXVSCROLL);
    {   /* restore the saved window geometry if present and on-screen,
         * else the default 80x25 client. Sanity-gate against a stale/off-screen
         * rect (a smaller desktop, etc.) so we never open where the user can't
         * reach the title bar. Coords stored as "x y cx cy" (small ints -> string,
         * not PrfQueryProfileInt). */
        char g[48]; int gx, gy, gcx, gcy;
        LONG dcx = WinQuerySysValue(HWND_DESKTOP, SV_CXSCREEN);
        LONG dcy = WinQuerySysValue(HWND_DESKTOP, SV_CYSCREEN);
        PrfQueryProfileString(HINI_USERPROFILE, (PSZ)INI_APP, (PSZ)"Geometry",
                              (PSZ)"", g, sizeof g);
        if (sscanf(g, "%d %d %d %d", &gx, &gy, &gcx, &gcy) == 4
            && gcx > 50 && gcy > 50 && gcx <= (int)dcx && gcy <= (int)dcy
            && gx > 20 - gcx && gy > 20 - gcy && gx < (int)dcx - 20 && gy < (int)dcy - 20) {
            /* A restored size is the USER'S and must not be second-guessed, so
             * mark the view fitted BEFORE moving the window: SWP_SIZE sends
             * WM_SIZE synchronously, and the first-layout fit in that handler
             * would otherwise snap the frame back to 80x25 before this function
             * could set the flag. */
            TermView *vv = (TermView *)WinQueryWindowULong(hwndClient, QWL_USER);
            if (vv) vv->fitted = 1;
            WinSetWindowPos(hwndFrame, HWND_TOP, gx, gy, gcx, gcy,
                            SWP_MOVE | SWP_SIZE | SWP_SHOW | SWP_ACTIVATE);
        }
        else {
            /* Size the frame from the CLIENT rectangle we actually want, rather
             * than guessing the chrome: a guessed border/title allowance makes
             * the client wider than 80 cells, view_grid's floor then reports 81
             * columns, and every full-screen app lays out one column into space
             * that is not there.
             *
             * WinCalcFrameRect answers exactly this: it sends WM_CALCFRAMERECT
             * to the frame, so the frame's OWN controls -- title bar, menu bar,
             * and the FCF_VERTSCROLL scroll bar -- are COUNTED rather than
             * estimated, so cxsb does not have to be added by hand. The rectangle must be in SCREEN coordinates
             * [DOC-IBM pm2.txt "WinCalcFrameRect - Remarks"]. */
            RECTL rcl;
            rcl.xLeft = 0; rcl.yBottom = 0;
            rcl.xRight = 80 * CELLW; rcl.yTop = 25 * CELLH;
            if (WinCalcFrameRect(hwndFrame, &rcl, FALSE))
                WinSetWindowPos(hwndFrame, HWND_TOP, 0, 0,
                                rcl.xRight - rcl.xLeft, rcl.yTop - rcl.yBottom,
                                SWP_SIZE | SWP_SHOW | SWP_ACTIVATE);
            else
                /* Fall back to the old estimate rather than open at nothing. */
                WinSetWindowPos(hwndFrame, HWND_TOP, 0, 0,
                                80 * CELLW + 20 + cxsb, 25 * CELLH + 40,
                                SWP_SIZE | SWP_SHOW | SWP_ACTIVATE);
        }
    }
    while (WinGetMsg(hab, &qmsg, NULLHANDLE, 0, 0))
        WinDispatchMsg(hab, &qmsg);
    WinDestroyWindow(hwndFrame);
    WinDestroyMsgQueue(hmq);
    WinTerminate(hab);
    return 0;
}
