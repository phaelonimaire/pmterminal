# pmterminal — feature specification

The reference model is **xfce4-terminal**: where pmterminal has a feature, it behaves the way
xfce4-terminal does unless OS/2 forces otherwise. This document lists what the terminal does,
what it deliberately does not do, and what is still to come.

pmterminal runs two kinds of program in the same window, without being told which is which:

- **Programs that write a byte stream** — bash and everything under it, `CMD.EXE`, `4OS2`,
  `ping`, `ifconfig`, ncurses programs such as `nano` and `less`. They run on a
  pseudo-terminal provided by the patched LIBC (`patches/libc/`).
- **Full-screen VIO programs** — `tedit`, File Commander/2 and other programs that paint
  through the OS/2 VIO API and never write a byte stream. They are hosted through a replacement
  VIO/KBD subsystem and appear in the same window; see [VIO.md](VIO.md).

## Engine and architecture

- **libvterm** (the xterm-class state machine used by neovim) parses output. It provides the
  alternate screen, OSC titles, full SGR colour (16, 256 and truecolour), mouse-report encoding
  and damage callbacks. `TERM` is set to `xterm`.
- **`TermSession`** holds everything about one shell: the pty master, the child process, the
  VT state, the scrollback ring, the title. It has no window and no PM types.
  **`TermView`** holds everything about showing a session: the window, the presentation space,
  the font and palette, the scroll position and the selection. A window shows one session; the
  split is what tabs would attach to.
- One reader thread per session reads the pty master with a bounded `select()`, so closing a
  window never waits on a blocked read.

## Features

### Terminal

| feature | behaviour |
|---|---|
| Scrollback | Ring buffer, 1000 lines by default (configurable). PM scroll bar, Shift+PgUp/PgDn, Shift+Home/End. Output or a keystroke snaps back to the bottom. The alternate screen has no scrollback. |
| Mouse wheel | Scrolls the scrollback at a shell prompt; is reported as buttons 4/5 to a program that asked for mouse reports; sends arrow keys to a full-screen program on the alternate screen. See [WHEEL.md](WHEEL.md). |
| Selection and clipboard | Mouse drag (wrap-aware). Copy Ctrl+Ins, paste Shift+Ins, Select All. Optional copy-on-select. Shift+drag selects locally even when a program is tracking the mouse. |
| Colour | 16-colour palette with built-in schemes (MS-DOS, Tango, xterm) and an editor; bold-as-bright toggle; 256-colour and 24-bit colour. |
| Text encoding | UTF-8 drawn directly by GPI (a logical font with code page 1208). Terminal > Character Encoding chooses how program output is read: auto-detect, UTF-8 or OS/2 CP850. |
| Fonts | PM font dialog (monospaced faces only); the chosen face is pinned to a specific physical font, so a missing face is not silently replaced. Zoom in/out/normal. |
| Title | OSC 0/2 sets the window title; Terminal > Set Title overrides it. |
| Bell | `WinAlarm`, rate-limited; can be turned off. |
| Keys | Arrows, Home/End, PgUp/PgDn, Ins/Del and F2–F12 are encoded by libvterm, so they follow the program's cursor and keypad modes. |
| Mouse reporting | DECSET 1000/1002/1003 with SGR (1006) encoding, for programs that use the mouse. |
| Find | Ctrl+Shift+F opens a find bar over the scrollback and screen; F3 / Shift+F3 step older/newer; Esc leaves. |
| Resize | Live: the grid follows the window and the program gets the new size (SIGWINCH). |
| Windows | File > New Window starts another independent terminal. Closing a window ends its shell and everything the shell started. |
| Shell | The override in Preferences if set, else `$SHELL`, else the passwd entry. `CMD.EXE` and `4OS2` work as the shell. When the shell exits, the window closes. |

### Menus

| menu | items |
|---|---|
| File | New Window, Close Window |
| Edit | Copy, Paste, Select All, Preferences… |
| View | Zoom In / Zoom Out / Normal Size, Show Menubar, Font…, Default Font, colour schemes, Bold as bright |
| Terminal | Set Title…, Find…, Find Next, Reset, Clear Scrollback and Reset, Copy on select, Character Encoding |
| Help | About |

Preferences is a PM notebook: colours (scheme, palette editor, bold-as-bright), behaviour
(copy-on-select, menu bar, bell, scrollback length, font) and the shell. Settings are stored in
`OS2.INI` under the application name `pmterminal`; the window position is restored at the next
start.

## Not ported, on purpose

- Paste Selection (X11's primary selection has no OS/2 equivalent), Copy as HTML, toolbar,
  Show Window Borders, Save Contents, Read-Only.
- Background transparency (PM cannot), ligatures, sixel graphics.
- **F1 and F10** belong to PM (help and the menu bar) and never reach the program.

## Still to come

- Tabs, and with them xfce4-terminal's tab commands (New Tab, Detach Tab, Close Other Tabs,
  Copy Input To All Tabs). The session/view split above is where they attach.
- Right-click menu in the terminal body; an editable confirmation box for multi-line paste;
  Scroll on Output toggle; Send Signal menu; File > Open Folder.
- Select All covers the visible screen only; xfce4-terminal selects the whole buffer.
- URL detection, named profiles, `-e`/`--command`, fullscreen.
- Mouse support for full-screen VIO programs.
