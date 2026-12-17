# Full-screen VIO programs in pmterminal

pmterminal runs `tedit`, File Commander/2 and other full-screen VIO programs in the same
window as bash, `nano` or `less`, on the same pseudo-terminal. There is no mode to choose:
whatever the shell starts is shown.

## Why this needs work

A program that writes a byte stream (bash, `CMD.EXE`, `ping`, ncurses programs) works on a
pty as it stands. A full-screen VIO program does not write a byte stream at all: it calls
`VioWrtCellStr`, `VioScrollUp`, `VioSetCurPos` and friends to paint a screen, and reads keys
with `KbdCharIn`. Run from a terminal emulator, those calls go to a screen nobody sees.

OS/2 lets a session replace its video and keyboard subsystems: `VioRegister` and
`KbdRegister` name a DLL whose entry point then receives the session's `Vio*`/`Kbd*` calls.
IBM's own telnet server uses the same mechanism. `VioRegister` is accepted only from a
full-screen session.

## How it works

```
pmterm.exe (PM window, libvterm)
   │  pty master
   │  pty slave
ptyhost.exe   ← program of a hidden full-screen session
   │  VioRegister + KbdRegister("VHSUB")   → the whole session uses vhsub.dll
   └─ the shell (bash, CMD.EXE, 4OS2) on the pty
        └─ tedit   Vio* calls  → vhsub.dll → ANSI text → stdout → pty → window
                   KbdCharIn   ← vhsub.dll ← stdin  ← pty ← keys typed in the window
```

1. **A hidden full-screen session.** When a window opens, `pmterm.exe` starts `ptyhost.exe`
   with `DosStartSession` as an invisible, background, full-screen child session, and hides
   its Window List entry.
2. **ptyhost registers the replacement and attaches to the pty.** It registers `vhsub.dll`
   for VIO and KBD, opens the window's pty slave by name (`openpts()`, from the patched
   LIBC), makes it stdin/stdout/stderr and starts the shell. The registration applies to the
   whole session, so every program the shell starts — directly or through `CMD.EXE` — is
   routed through `vhsub.dll`. ptyhost checks this at start: `VioGetMode` must report the
   pty's size, which only the replacement knows.
3. **Screen calls become terminal output.** The routers call `vhsub.dll` through a small
   16-to-32-bit entry (`vhentry.asm`). vhsub keeps its own copy of the screen, so reads such
   as `VioReadCellStr` are answered from it, and turns writes into ANSI sequences: cursor
   moves, colours, and characters converted from the session's code page to UTF-8. It writes
   them to the program's stdout, which leads to the pty, so the window draws them like any
   other output.
4. **Keys come back the same way.** A thread in vhsub reads the program's stdin, decodes the
   terminal's key sequences (arrows, function keys, Ctrl/Alt/Shift combinations) into OS/2
   key records with the matching scan codes, and serves `KbdCharIn`, `KbdPeek`,
   `KbdGetStatus` and `KbdFlushBuffer` from that queue.
5. **Coordination.** ptyhost and vhsub share a small named memory block:
   - the pty's size, which `VioGetMode` reports (a VIO program reads its geometry once, at
     start);
   - how many processes want raw keys: while a VIO program reads the keyboard, ptyhost puts
     the pty in raw mode, and restores the shell's settings before the program finishes
     exiting;
   - full-screen nesting: the first full-screen paint switches the window to the alternate
     screen, and the outermost program's exit switches back, so the shell's screen returns;
   - that the shell has exited, so the window can close.

If `ptyhost.exe` is missing, `vhsub.dll` cannot be registered, or the session cannot start,
the window's first line says so and the shell starts without VIO support.

## Installing

`ptyhost.exe` goes next to `pmterm.exe`. `vhsub.dll` must be found by every program in the
hidden session, whatever its directory; the installer puts it in `C:\ptylib`, which the
launcher adds to `BEGINLIBPATH`.

## Limits

- **No mouse** for VIO programs (`MouRegister` is not implemented); they run keyboard-only.
- **Programs that draw into the logical video buffer** (`VioGetBuf`/`VioShowBuf`) do not
  display.
- **One VIO call at a time per process:** a second thread calling VIO while the first is
  inside falls back to the hidden screen and is lost.
- **Ctrl-C** reaches a VIO program as the key 0x03, not as a signal (stream programs get
  SIGINT as usual).
- **F10** opens pmterminal's menu bar, so a program's F10 binding does not work.
- **Nested VIO programs:** when an inner one exits, the outer one is not repainted.
- **Type-ahead:** a key typed in the instant a VIO program exits can be lost.
- **Resizing:** a VIO program uses the size the window had when it started.
- kLIBC programs that call `Vio*` directly are untested.
