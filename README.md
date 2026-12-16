# pmterminal — a Presentation Manager terminal for OS/2, on a real pseudo-terminal

**Status: preview. Not complete, and it has bugs.** It's published now rather than when it's
perfect.

pmterminal is a native PM terminal window. The shell inside it (bash, `cmd.exe`, `4os2`) runs
on a **pseudo-terminal**, which OS/2 has never had. The pty is implemented inside kLIBC /
LIBC Next and is offered upstream to bitwiseworks: see
[bitwiseworks/libc PR — TODO link]. Because the shell has a real tty, line editing, job
control, Ctrl+C to the whole pipeline, window resizing (`SIGWINCH`) and ncurses
full-screen programs all work.

## What works

- bash, `cmd.exe`, `4os2`, and the OS/2 and Unix command-line tools, on a real tty
- ncurses programs: GNU nano 9.2 was ported to test with (built in the binary zip).
  Arrow and navigation keys need the patched `tinfo6.dll` (see *Runtime*).
- xterm-class terminal emulation through [libvterm](https://www.leonerd.org.uk/code/libvterm/)
  (alt-screen, 16/256/truecolour, OSC titles, application cursor keys, mouse reporting)
- resizing: the shell gets `SIGWINCH` and the new size
- scrollback, mouse selection, PM clipboard copy/paste, UTF-8 end to end with a per-line
  CP850 fallback
- font zoom (Ctrl+plus/minus/0), colour schemes, a Preferences notebook, a choice of shell

## Known problems

Measured on the release build (2026-12-16) unless marked otherwise.

- **Full-screen VIO programs don't work.** `tedit` run inside the terminal crashes (`SYS1811`,
  trap 0000). An earlier experimental build hosted VIO programs; bringing that in is the main
  missing piece.
- **Ctrl-D doesn't end input** (`cat > file` needs Ctrl-C). A libc pty defect.
- **A very large paste into bash itself can lose or reorder lines** (1,500 lines did; 200 were
  fine). The same paste into a program such as `cat` or nano arrives intact.
- Ctrl-C at the prompt doesn't discard the line, and the next key is lost.
- The mouse wheel recalls shell history instead of scrolling the window.
- Minimizing the window shrinks the terminal to 6 columns and cuts the screen and scrollback to
  that width.
- nano's mouse mode (`nano -m`) ignores clicks, although the terminal sends them.
- Underlined text doesn't show as underlined.
- Typing `exit` leaves the window open.
- `ssh` run inside the terminal echoes the password as you type it.
- With `cmd.exe` as the shell, each command line appears twice.
- When a PM program started from the shell exits, the prompt sometimes waits for a key (not
  re-measured).
- `posix_openpt()` is still a stub. Use `openpty()`.

## Runtime (what the binary zip installs, and why)

| file | goes to | why |
|---|---|---|
| `libcn0.dll` | `C:\usr\lib\` (**replaces** the system libc) | carries the pty. Stock libc has no `openpty`, so the terminal can't load against it. |
| `readln8.dll`, `histor8.dll` | `C:\ptylib\` only | patched readline: typed-ahead or pasted characters were being dropped. Only bash under the terminal sees it, through `BEGINLIBPATH`. |
| `tinfo6.dll` | `C:\usr\lib\` | ncurses fix: escape-sequence keys took a full second (`ESCDELAY`) on a pty. |
| `os2term.exe`, `runterm.cmd` | anywhere | the terminal and its launcher |
| `nano.exe` | anywhere on `PATH` | GNU nano 9.2, unmodified, built for OS/2 |

**The patched libc must be the system libc.** Loading a second `libcn0.dll` with
`LIBPATHSTRICT` + `BEGINLIBPATH` breaks `fork()`. Installing it over the live DLL needs an
unlock utility, because the DLL is in use, and then a reboot. Don't install it from
`CONFIG.SYS` (the boot hangs at `PMSHELL.EXE`) or from `STARTUP.CMD` (the DLL is already
locked by then). The installer keeps the stock DLL as `libcn0.stock.dll`.

**LIBC version:** the preview libc is LIBC Next **0.1.15** (bitwiseworks master `a505565`) plus
the pty: every 0.1.14 and 0.1.15 export at its usual ordinal, with the pty functions appended at
2036–2041. It can replace a 0.1.14 or 0.1.15 system libc; the installer refuses anything newer.
Stop yum replacing it (`exclude=libc` in the `[main]` section of `/@unixroot/etc/yum/yum.conf`), or `os2term.exe` loses `openpty`.

## Building

On OS/2, with gcc and wlink from the netlabs repository:

1. Build LIBC Next with the pty series (the `pty-upstream` branch of the libc fork,
   [TODO link]). The netlabs `libc` SRPM is the easiest route.
2. Fetch libvterm 0.3.3 into `third_party/libvterm` and apply
   `patches/libvterm-decset-47-altscreen.patch` (adds `DECSET 47`, the alternate screen
   older xterm terminfo entries use).
3. `LIBC_BT=<libc build tree>/src/emx sh build/build.sh` writes `out/os2term.exe`.

`build/` also carries the scripts used for nano, readline and ncurses. `patches/` holds the
readline and ncurses fixes, which are being offered to bitwiseworks separately. The ncurses
patch goes to bitwiseworks/ncurses-os2. Rebuilding `tinfo6.dll` has to match the netlabs
configure exactly, or its export ordinals shift (`build-ncurses-widec-match.sh`).

`tests/` has off-screen pty tests. A pty echoes what you type, so getting text back proves
nothing. Each test needs output only the far end could produce, such as arithmetic.

## Licence

pmterminal's own code (`src/`, `build/`, `tests/`, `docs/`) is under the
**BSD 3-Clause licence**, copyright (c) 2026 phaelonimaire (see `LICENSE`).

The files in `patches/` are changes to other projects and keep those projects' licences:
readline (GPLv3), ncurses (MIT-X11), libvterm (MIT). The libc pty work keeps kLIBC's
licence. GNU nano, built unmodified from the 9.2 release tarball with
`build/build-nano.sh`, is GPLv3.
