# M6 PM Terminal — UI feature specification

_2026-08-10. Reference model: xfce4-terminal. Rendering stays on PM/GPI codepage text for
now (UTF-8/FreeType deliberately deferred — see STATUS.md); this spec is about terminal
features and the architecture that keeps them cheap to add._

> **SCOPE (added 2026-09-18): this specifies the PTY HALF ONLY.** The product hosts both pty
> applications and **VIO** applications (stock `CMD.EXE`, `tedit`, any full-screen program that
> paints through the VIO API and writes no byte stream). Nothing about VIO hosting is specified
> here, so **"complete against SPEC.md" does not mean complete against the product** — tracker #20
> owns that gap, and `m6term/HANDOFF.md` is the VIO half's design document. The menu bar and
> preferences dialog specified below are also far from the xfce4-terminal model they cite: one
> "Terminal" pull-down and two notebook pages against xfce4's File/Edit/View/Terminal/Tabs/Help and
> its six-tab dialog. Measure the reference before extending either.

## Engine

**Recommended: replace libtmt with libvterm** (the xterm-class VT state machine from the
neovim ecosystem; portable C, no OS dependencies). It provides alt-screen, OSC, full SGR
(16/256/truecolor), mouse-reporting encode, and damage callbacks — every Tier-1 feature
below lands on a callback we'd otherwise hand-roll into libtmt. `TERM` should then be an
xterm entry **verified to exist in the rpm ncurses terminfo on the VM** (check
`/@unixroot/usr/share/terminfo` before hardcoding a name).

Fallback (engine A): keep libtmt and extend it by hand. Acceptable for Tier 1 minus
alt-screen/OSC, but each Tier-2 item becomes parser work. Decision reversible until
scrollback lands; after that, migration cost grows.

## Architecture rule — tabs-ready from day one

Tabs are **not** v1, but the design must never have to be unwound to add them:

- **`TermSession`** — everything about one shell: pty master fd, child pid, VT state,
  scrollback ring, title, dirty region. No HWND, no HPS, no PM types. N per process.
- **`TermView`** — everything about showing one session: HWND, HPS, font/char box,
  palette, scroll position, selection anchor. Holds a `TermSession*`.
- Window ↔ view via window words (`QWL_USER`), as the code already does. **No file-scope
  mutable state**; `static` for functions and const tables only. The reader thread, the
  killer of the current UAF bug, belongs to the session and must have a clean shutdown
  handshake (see "known defects" below).
- The session layer must be testable headless (bashcmd-style harness driving a
  `TermSession` with no window) — this keeps pty regressions catchable without GUI
  automation.

## Tier 1 — table stakes (v1)

1. **Scrollback** _(DONE 2026-09-05)_: ring buffer, default 1000 lines (configurable), PM vertical scrollbar +
   Shift+PgUp/PgDn, snap-to-bottom on output/keystroke, alt-screen excluded.
2. **Selection & clipboard** _(DONE 2026-09-05; right-click menu + bracketed paste deferred)_: mouse drag selection (wrap-aware), copy Ctrl+Ins /
   right-click menu (`CF_TEXT`, process codepage), paste Shift+Ins.
   _Prereq: the readline burst-input fix (rlsrc), else paste drops characters; bracketed
   paste follows._
3. **Fonts** _(DONE 2026-09-05; live resize + grid re-fit + INI persistence + "Default font" reset. GpiQueryFonts + lMatch pinning done (#11): a chosen face is resolved to a specific physical font — outline sized via char box, image via nearest sNominalPointSize — proven with the non-Courier "System VIO" face rendering as itself, not a silent Courier fallback. lMatch is re-resolved on load, never persisted.)_: PM font dialog (monospace only), char-box recompute, persisted.
4. **Color schemes** _(DONE 2026-09-05; built-ins + live switch + bold toggle + INI persistence, on a toggleable menu bar; per-swatch editor deferred to prefs)_: editable 16-color palette; built-ins: CGA (current), Tango (xfce
   default), xterm. Bold-as-bright toggle.
5. **Title** _(DONE; `scr_settermprop` VTERM_PROP_TITLE → `WinSetWindowText`)_: OSC 0/2 → `WinSetWindowText`.
6. **Bell** _(DONE; `scr_bell` → `WinAlarm(WA_NOTE)`, rate-limited 250 ms; visual flash not done)_: `WinAlarm` and/or visual flash (option).
7. **Key encoding** _(DONE 2026-09-05; arrows/Home/End/PgUp/PgDn/Ins/Del + F1–F12 route through
   libvterm, so encoding tracks the app's cursor/keypad mode. CAVEAT: F1 and F10 are consumed by
   PM's input queue (SC_HELP*/SC_APPMENU) before any window proc, so F1=Help and F10=action-bar
   stay PM-reserved; the other ten F-keys reach the app. Title/Bell = #5/#6.)_ matched to the
   chosen TERM: fixes End (`\x1b[Y` → readline expects `\x1b[F`), adds Del/Ins/PgUp/PgDn, F1–F12,
   keypad application mode.

## Tier 2 — comfort

8. Preferences dialog (PM notebook), persisted profile INI, CLI overrides. _(DONE 2026-09-06,
   resource-based: os2term.rc (a WC_NOTEBOOK + Colours/Behaviour page dialogs) bound into the exe by
   Open Watcom `wrc` — a new build-gcc.sh step. "Preferences..." menu item opens it (WinDlgBox);
   Colours = scheme radios + a 16-slot RGB palette editor + bold-as-bright; Behaviour = copy-on-select,
   menu bar, audible bell, scrollback lines (next launch), Font button. Live-apply with a snapshot
   Cancel; OK persists (Palette/Bell/Scrollback added to OS2.INI). **VERIFIED keyboard + mouse**
   (deployed md5 04dfe13188ad…): typing an RGB value into the palette editor + Set recolours the
   terminal live, Esc cancels/reverts, Enter=OK commits+persists, mouse scheme-radio/Set/OK/Cancel
   work, no terminal regression. Keyboard-focus fix (#14): PM does not auto-focus a notebook page's
   controls, so prefs_focus_page WinSetFocus's the page's first tab item on WM_INITDLG + BKN_PAGESELECTED;
   prefs_page_key forwards Esc/Enter to the container found by walking QW_PARENT up to IDD_PREFS.
   CLI overrides = deferred.)_
9. Geometry/font/scheme persistence. _(DONE 2026-09-05: window rect saved on close (skips a
   minimized/maximized close), restored at launch behind an on-screen sanity gate; font+scheme+bold+
   menubar+copy-on-select already persisted. Verified: moved window reopened at the saved position.)_
10. **256-color and truecolor rendering** _(DONE 2026-09-05)_: GPI RGB color table; parser side free with
    libvterm. The cell now carries fg/bg each as a self-describing index-or-RGB (`COL_*` macros); the
    PS renders in `LCOLF_RGB` mode so `GpiSetColor` takes a literal 24-bit RGB. Indexed cells (0..15)
    resolve through the live scheme palette (so they still recolor on a scheme switch), 16..255 use the
    xterm-256 cube/greys, truecolor is absolute. Proven with a smooth 72-step gradient + the 256 cube.
11. **Mouse reporting to applications** _(DONE 2026-09-05)_: mc/vim/htop. The app enables tracking
    via DECSET 1000/1002/1003 (libvterm fires settermprop VTERM_PROP_MOUSE); PM WM_BUTTON*/WM_MOUSEMOVE
    then route through `vterm_mouse_move`/`vterm_mouse_button` → out_cb → pty. Holding **Shift** forces
    local selection (xterm convention) so text is still copyable; tracking is ignored while scrolled
    back. Proven: an injected click emits `\e[<0;19;7M`/`m` (SGR, DECSET 1006); Shift+drag selects
    locally with no report; tracking-off drag selects as before. Wheel→app (buttons 4/5) deferred.
12. Multiple windows _(DONE 2026-09-06: spawn-self — "New window" menu item spawns another
    os2term.exe via `spawnl(P_NOWAIT, pib_pchcmd, …)`, inheriting our env (BEGINLIBPATH so readln8
    resolves) + the same OS2.INI; each is a fully independent PM terminal with its own bash. Verified
    two coexisting windows, each running its own shell. In-process multi-window/tabs = a later step
    on the session/view split.)_ (spawn-self first; in-process multi-window builds on the
    session/view split).
13. Search in scrollback. _(DONE 2026-09-06: Ctrl+Shift+F or "Find..." opens a vim-style find bar
    over the ring + live screen; case-insensitive; Enter/F3 = next (older), Shift+Enter/Shift+F3 =
    newer; scrolls to and highlights the match (reusing the selection highlight); Esc exits. Verified:
    "marker 137" scrolled back and highlighted; F3 stepped 399→398→397; Ctrl+F alone still reaches
    bash.)_
14. Copy-on-select toggle. _(DONE 2026-09-05: "Copy on select" menu item; when on, a completed
    drag auto-copies to the clipboard via the proven view_copy_selection. Persisted; verified toggle+
    checkmark+persistence across a relaunch.)_

## Menu bar — xfce4-terminal's structure _(DONE 2026-09-24)_

The measure for this spec is xfce4-terminal, and its menu structure was read out of the installed
binary's string table rather than from memory: **File / Edit / View / Terminal / Tabs / Help**.
Ours is now the same minus Tabs:

| menu | ours |
|---|---|
| File | New Window, Close Window |
| Edit | Copy, Paste, Select All, Preferences… |
| View | Zoom In / Zoom Out / Normal Size, Show Menubar, Font…, Default Font, colour schemes, Bold as bright |
| Terminal | Set Title…, Find…, Find Next, **Reset**, **Clear Scrollback and Reset**, Copy on select |
| Help | About |

**Blocked on Tier-3 #15 (tabs)**, because they are tab commands: xfce's New Tab, Undo Close Tab,
Detach Tab, Close Tab, Close Other Tabs, Copy Input To All Tabs, and its entire Tabs menu.

**Deliberately not ported:** Paste Selection (X11 primary selection — no OS/2 equivalent), Copy as
HTML, Show Toolbar (there is no toolbar), Show Window Borders, Save Contents…, Read-Only,
Scroll on Output.

**Every item verified on the VM** (2026-09-25, against a real interactive bash on the full
three-DLL stack): the five-item bar; About; Zoom In and Normal Size (banner visibly wider, then
restored exactly); Select All (whole grid highlighted); Copy then Paste (the multi-line paste
arrived intact, which also exercises the readline burst-input fix this spec names as a prereq for
#2); Set Title (typed title appeared in the title bar); Find (scrolled into the ring and
highlighted) and Find Next (stepped `_10` -> `_9` -> `_8`); Reset (screen cleared, selection
dropped); Clear Scrollback and Reset (scrollbar returned to full height, and the shell still
answered `echo $((7*8))` -> 56 afterwards); Close Window.

**Known limit:** Select All selects the *visible grid*, not the scrollback — xfce selects the
buffer. The selection anchor/end pair is in screen rows; matching xfce needs absolute ring
coordinates, which is the same change Find (#13) already wants.

**Behaviour worth not mistaking for a bug:** Esc in the find bar clears the match position
(`find_have`) but keeps the search term, so a later Find Next restarts from the newest match rather
than continuing. That is deliberate — Esc leaves find mode — and it briefly read as "Find Next does
nothing" during testing.

## Tier 3 — parity / stretch

15. **Tabs** (per-session `TermSession`, notebook or owner-drawn tab bar; the v1
    architecture makes this a UI task, not a refactor).
16. URL detection + launch (`WinStartApp` / default browser).
17. Named profiles; `-e` / `--command` CLI.
18. Fullscreen; drop-down mode.
19. Shutdown/session-manager integration; WPS program object installer.

## Non-goals (current cycle)

~~UTF-8 rendering (deferred with the FreeType plan)~~ — **DONE 2026-09-25 (#59), and the
deferral was wrong twice over**: the FreeType plan is dropped (see STATUS.md "pmft: MEASURED,
DROPPED"), and UTF-8 never needed it. GPI draws UTF-8 directly from a logical font created with
`usCodePage = 1208`; cells carry Unicode codepoints, and `Terminal > Character Encoding` picks
how a program's bytes are read (auto-detect / UTF-8 / OS/2 CP850). Background transparency (PM
cannot), ligatures, sixel.

## Known defects to fold into the v1 milestone — ⚠ CLOSED LIST, kept as history

> Every item below was resolved (os2term's list on 2026-09-05, readline and F-12 on 2026-08-10).
> This list is NOT the current defect list and must not be treated as one — **`track ls` is**.
> Defects found since, by reading the code rather than running it, include unchecked `write()` to
> the pty master, a reader thread that dies on `EINTR`, and the VIO-side mask/handler drift; none
> of them appear here, which is the point.

- os2term: **all FIXED as of 2026-09-05 (this list was stale — predates the libvterm
  migration + reader-thread rework):** `WM_DESTROY` UAF vs reader thread + `close(master)`
  while reader blocked → the ordered teardown in `session_close` (mark `stopping` → JOIN
  the bounded-select reader via `DosWaitThread` → hard-kill child → close master → free);
  unchecked `dup()` → each `dup(0/1/2)` in `session_start_shell` is guarded before `dup2`;
  openpty-failure message length → `vterm_input_write(..., sizeof failmsg - 1)` is correct;
  End key → routed through libvterm (`VTERM_KEY_END`). Also fixed 2026-09-05: `session_create`
  leaked the scrollback ring on `vterm_new` failure (now frees `sb`/`sb_len` on that path).
- readline burst input (rlsrc patch has a known regression + arrow-key gap — finish
  before paste lands). **Separate deliverable (`rlsrc/`), not os2term.**
- F-12 (fg_pid is a pid, not a pgrp) — needed for Ctrl-C to reach pipelines. **Lives in the
  libc pty layer (`libc/`), not os2term; STATUS.md 2026-08-10 reports the F-11/F-12
  pipeline-interrupt work product-verified (`sleep 60 | sleep 60` + Ctrl-C kills both) —
  re-confirm before declaring v1 done.**
