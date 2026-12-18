# pmterminal — a Presentation Manager terminal for OS/2, on a real pseudo-terminal

**Status: a preview, and above all an example of what a real pseudo-terminal makes possible
on OS/2.** It is not complete and it has bugs; it is published now rather than when it is
perfect.

OS/2 has never had a pseudo-terminal (pty). This project implements one inside kLIBC /
LIBC Next (`patches/libc/`, offered upstream to bitwiseworks), and pmterminal is the first
program built on it: a native PM terminal window whose shell runs on a real tty. Because it
does, bash line editing, job control, Ctrl+C to a whole pipeline, window resizing
(`SIGWINCH`), ncurses full-screen programs and an interactive `ssh` session all work, and
full-screen **VIO** programs such as `tedit` run in the same window. The pty itself is the
main deliverable; the terminal shows it working.

Binary release: https://github.com/phaelonimaire/pmterminal/releases/tag/v0.1-preview

## What works

- bash and the OS/2 and Unix command-line tools, on a real tty. `cmd.exe` and `4os2` run as
  the shell or from bash, without their line editors (see *Known problems*). When the shell
  exits, the window closes.
- `ssh` to another machine: an interactive session with full-screen programs and Ctrl+C,
  using the patched OpenSSH client in the binary zip (`patches/openssh-os2-pty-input.patch`).
- **Full-screen VIO programs** (`tedit`, File Commander/2, …) display and take keys in the
  same window, and the shell's screen comes back when they exit. See [docs/VIO.md](docs/VIO.md).
- ncurses programs: GNU nano 9.2 and a patched `less` (both in the binary zip).
- xterm-class emulation through [libvterm](https://www.leonerd.org.uk/code/libvterm/):
  alternate screen, 16/256/truecolour, OSC titles, application cursor keys, mouse reporting.
- Resizing: the shell gets `SIGWINCH` and the new size.
- Scrollback, mouse selection, PM clipboard copy and paste, find in scrollback.
- UTF-8 end to end, with a CP850 fallback.
- The mouse wheel scrolls the scrollback at a prompt, and reaches full-screen and
  mouse-aware programs as they expect — also under VirtualBox, whose mouse driver delivers the
  wheel as arrow keys. See [docs/WHEEL.md](docs/WHEEL.md).
- Font zoom (Ctrl+plus/minus/0), colour schemes, a Preferences notebook, a choice of shell.
- In the libc: `openpty`, `forkpty`, and the POSIX sequence `posix_openpt` → `grantpt` →
  `unlockpt` → `open(ptsname())`; `ttyname`; `getpass` without echo, so `ssh` inside the
  terminal does not show the password you type.

Feature list: [docs/SPEC.md](docs/SPEC.md).

## Known problems

- A key typed in the instant a full-screen VIO program exits can be lost.
- Full-screen VIO programs have no mouse, and programs that draw into the logical video buffer
  (`VioGetBuf`/`VioShowBuf`) do not display.
- F10 opens pmterminal's menu bar instead of reaching the program (F1 likewise goes to PM).
- Ctrl+C at the prompt doesn't clear the line, and the key typed right after Ctrl+C can be
  lost.
- Underlined text doesn't show as underlined.
- In `less`, `G` on a file with CRLF line endings shows `...skipping...` and an empty screen.
- nano's mouse mode (`nano -m`) ignores clicks, although the terminal sends them.
- Shift+Tab sends nothing.
- Ctrl+C at ssh's password prompt does not abort ssh; it becomes part of the password.
- `cmd.exe` and `4os2` run commands, but without their own line editors: Up/Down do not
  recall history (the pty echoes `^[[A`), and 4os2's Tab does not complete. Both programs
  turn their editors on only when standard input is the OS/2 console, and on the pty it is
  a pipe. bash is the recommended shell.
- With `cmd.exe` as the shell, each command line appears twice.
- `ssh` (the patched client in the binary zip): the remote side sees a 0x0 terminal size,
  because the OS/2 port does not report the window size; for remote full-screen programs set
  it with `stty rows N cols M`. `ssh -n` and ssh with piped input fail with
  `select: Invalid argument`, as with the stock client.
- Under VirtualBox's mouse driver the wheel is recognised by timing (see
  [docs/WHEEL.md](docs/WHEEL.md)). If a tool of yours injects arrow keys and they turn into
  scrolling, set `WheelFromKeys` to `0` (see *Settings*).

## Installing the binary zip

Read the zip's `README.txt` first: **it replaces the system C library.** In short:

    sh install.sh                 (installs to C:/pmterminal; or give a directory)
    setboot /b                    (reboot -- required)

Then start `C:\pmterminal\runterm.cmd`, or run `mkobject.cmd` there for a desktop object.

| file | goes to | why |
|---|---|---|
| `libcn0.dll` | `C:\usr\lib\` (**replaces** the system libc; stock kept as `libcn0.stock.dll`) | carries the pty. Stock libc has no `openpty`, so the terminal can't load against it. |
| `readln8.dll`, `histor8.dll` | `C:\ptylib\` only | patched readline: typed-ahead or pasted characters were being dropped. Only the terminal's shell sees it, through `BEGINLIBPATH`. |
| `vhsub.dll` | `C:\ptylib\` | the VIO/KBD subsystem for full-screen VIO programs |
| `tinfo6.dll` | `C:\usr\lib\` (stock kept as `tinfo6.stock.dll`) | ncurses fix: escape-sequence keys took a full second (`ESCDELAY`) on a pty |
| `pmterm.exe`, `ptyhost.exe`, `runterm.cmd`, `mkobject.cmd` | the install directory | the terminal, its VIO host (must sit next to `pmterm.exe`), and the launcher |
| `nano.exe` | `/usr/bin` | GNU nano 9.2, unmodified, built for OS/2 |
| `less.exe` | `/usr/bin` (stock kept as `less.stock.exe`) | less 668 with `patches/less-pty-keys.patch`: arrows and PgUp/PgDn work on a pty |

**The patched libc must be the system libc.** Loading a second `libcn0.dll` with
`LIBPATHSTRICT` + `BEGINLIBPATH` breaks `fork()`. Installing it over the live DLL needs an
unlock utility, because the DLL is in use, and then a reboot. Don't install it from
`CONFIG.SYS` (the boot hangs at `PMSHELL.EXE`) or from `STARTUP.CMD` (the DLL is already
locked by then).

**LIBC version:** LIBC Next **0.1.15** (bitwiseworks master `a505565`) plus the pty series:
every 0.1.14 and 0.1.15 export at its usual ordinal, with the pty functions appended at
2036–2042. It can replace a 0.1.14 or 0.1.15 system libc; the installer refuses anything
newer. Stop yum replacing it (`exclude=libc` in the `[main]` section of
`/@unixroot/etc/yum/yum.conf`), or `pmterm.exe` loses `openpty`.

## Settings and diagnostics

Settings live in `OS2.INI` under the application name **`pmterminal`** (colours, font, window
position, shell override, scrollback length, `WheelFromKeys`, …). Change them through
Edit > Preferences.

- `PMTERM_DEBUG=reader,font` (either or both): `pmterm.exe` appends a trace of the pty reader
  and of font selection to `pmterminal-debug.log` in `%TMP%`.
- `PMTVIO_HOSTLOG=<file>`: `ptyhost.exe` logs the VIO host's start-up there.
- `PMTERM_VIOHOST=0`: start the shell without the VIO host (no full-screen VIO programs).

## Building

On OS/2, with gcc and wlink from the netlabs repository:

1. Build LIBC Next with the pty series in `patches/libc/` (see its README: base
   `bitwiseworks/libc` `a505565`, `git am --keep-cr`), and install it as the system libc.
2. Check out libvterm at neovim/libvterm commit `934bc2f`
   (`934bc2fbf21800ac3458a499df8820ca5fb45fd3`, the tree the released `pmterm.exe` was built
   from; its Makefile still says 0.3.3, but `pmterm.c` uses `sb_pushline4`, which the 0.3.3
   tarball lacks) into `third_party/libvterm`, and apply
   `patches/libvterm-decset-47-altscreen.patch` (adds `DECSET 47`, the alternate screen
   older xterm terminfo entries use):

   ```sh
   git clone https://github.com/neovim/libvterm third_party/libvterm
   git -C third_party/libvterm checkout 934bc2fbf21800ac3458a499df8820ca5fb45fd3
   (cd third_party/libvterm && patch -p1 < ../../patches/libvterm-decset-47-altscreen.patch)
   ```
3. `LIBC_BT=<libc build tree>/src/emx sh build/build.sh` writes `out/pmterm.exe` and
   `out/ptyhost.exe`.
4. `WATCOM=<OpenWatcom 1.9> sh vhost/build.sh` (on a Linux host) writes `vhost/vhsub.dll`.
   `vhost/cptab.h` is generated by `python3 vhost/tools/gen-cptab.py > vhost/cptab.h`.

`build/` also has the scripts for nano, less, readline and ncurses. `patches/` holds the libc,
readline, ncurses, libvterm, less and OpenSSH changes (listed in
[patches/README.md](patches/README.md), with how the OpenSSH client was built); those for
bitwiseworks' ports are being offered to them separately. Rebuilding `tinfo6.dll` has to match the netlabs configure exactly, or its
export ordinals shift (`build-ncurses-widec-match.sh`).

`tests/` has command-line pty tests. A pty echoes what you type, so getting text back proves
nothing; each test needs output only the far end could produce. See
[tests/README.md](tests/README.md).

## Licence

pmterminal's own code (`src/`, `vhost/`, `build/`, `tests/`, `docs/`) is under the
**BSD 3-Clause licence**, copyright (c) 2026 phaelonimaire (see `LICENSE`).

## Third-party notices

| component | used as | licence |
|---|---|---|
| libvterm (Paul Evans), neovim/libvterm commit `934bc2f` | statically linked into `pmterm.exe` | MIT |
| kLIBC / LIBC Next (bitwiseworks; Knut St. Osmundsen and contributors) | `libcn0.dll`, with `patches/libc/` | LGPL-2+ for most of the library (some files GPL-2+ or BSD; each file states its own); the new pty files are LGPL-2+ |
| GNU readline 8.0, OS/2 port by bitwiseworks | `readln8.dll`, `histor8.dll`, with `patches/readline-os2-pty-input.patch` | GPLv3 |
| ncurses 6.4, OS/2 port by bitwiseworks | `tinfo6.dll`, with `patches/ncurses-os2-lib_twait-select-pty.patch` | MIT-X11 |
| GNU nano 9.2 | `nano.exe`, unmodified (`build/build-nano.sh`) | GPLv3 |
| less 668 (Mark Nudelman), OS/2 port by bitwiseworks | `less.exe`, with `patches/less-pty-keys.patch` | GPLv3 or the Less Licence |
| OpenSSH 7.7p1, OS/2 port (netlabs `openssh-7.7p1-4.oc00`) | `ssh.exe`, with `patches/openssh-os2-pty-input.patch` | BSD-style (OpenSSH's `LICENCE`) |

The files in `patches/` are changes to those projects and keep their licences. The binary zip
carries each licence text in its `licenses/` folder.
