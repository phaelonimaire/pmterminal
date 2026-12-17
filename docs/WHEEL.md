# The mouse wheel in pmterminal

OS/2 has no standard wheel message: the Toolkit's `pmwin.h` defines none. What a program
receives depends on the mouse driver, and pmterminal handles all three cases.

## What arrives

### VirtualBox's mouse driver (VBoxMouse.sys)

The Guest Additions' mouse driver is built from IBM's DDK scroll-mouse driver. It turns each
wheel notch into a **real arrow key**: it injects the Up or Down scan code into the keyboard
driver, so the window receives a `WM_CHAR` make and break that are identical, word for word,
to the ones a real grey Up or Down key produces. There is no `WM_VSCROLL`, no wheel message
and no button message. Unhandled, a wheel turn at the bash prompt walks the command history.

IBM's later driver has a `/NOKEYSCROLL` option that turns this injection off. VirtualBox's
driver is built from an older revision and does not have it: adding the option to the
`DEVICE=` line changes nothing. There is no driver setting a VirtualBox user can change.

### AMouse (AMOUSE.SYS + AMOUDLL)

AMouse, which ships with ArcaOS, sends to the window under the pointer:

- If the window registered with `WinRegisterForWheelMsg` (exported by `AMOUDLL`), it gets
  only `WM_MOUSEWHEEL_VERT` (`WM_USER+3111`). The high word of `mp1` is the distance in
  units of 120 per line, **negative for up** (the opposite of Windows). The magnitude grows
  when notches come quickly, so it is a line count, not a notch count.
- Otherwise, a window with a vertical scroll bar gets `WM_VSCROLL` `SB_LINEUP`/`SB_LINEDOWN`,
  several per notch.

Under VBoxMouse the registration succeeds but nothing arrives: AMouse needs its own driver.

## Telling a wheel notch from a key press under VirtualBox

Two tests were measured:

1. **The physical key state** (the heuristic Mozilla's OS/2 port uses): at a wheel key-down
   `WinGetPhysKeyState` reports the key up, at a real key-down it reports it down. That holds
   only if the window procedure runs before the key is released. With the terminal busy for
   300 ms, real taps read as "up" too, so real arrow keys would be taken for the wheel.
   **Not reliable.**
2. **Is the key-up already queued, with the same time stamp?** At a wheel key-down, the
   matching key-up is already in the queue (`WinPeekMsg(..., WM_CHAR, WM_CHAR, PM_NOREMOVE)`)
   and its `QMSG.time` equals `WinQueryMsgTime()`. This held for every notch measured (86 of
   86 on two systems), including with the terminal 300 ms late. For a real key the key-up
   was either not queued yet or at least 12 ms later; nobody releases a key in the same
   millisecond tick they pressed it. **Reliable.** The one thing it can misread is software
   that injects a make and a break in the same tick.

## What pmterminal does

- **AMouse:** at window creation it loads `AMOUDLL` if present, registers the terminal window
  with `WinRegisterForWheelMsg`, and handles `WM_MOUSEWHEEL_VERT`. Without AMouse this step is
  skipped silently.
- **VBoxMouse:** in `WM_CHAR`, an Up or Down key-down with no Shift/Ctrl/Alt whose key-up is
  already queued with the same time stamp is taken as one wheel line, and its key-up is
  removed from the queue. The setting `WheelFromKeys` (`OS2.INI`, application `pmterminal`,
  `0` to turn it off) disables this for anyone whose input tool injects same-tick key pairs.
- **Unregistered AMouse and the scroll bar:** `WM_VSCROLL` scrolls the scrollback.

All three routes then do what xterm does:

| where the wheel turns | what happens |
|---|---|
| at a shell prompt (normal screen) | the scrollback scrolls |
| in a program that asked for mouse reports | buttons 4 (up) / 5 (down) are reported at the pointer's cell |
| in a full-screen program on the alternate screen (`less`, `man`, `nano`) | Up/Down arrow keys are sent |

## Not covered

Only VirtualBox's emulated PS/2 wheel mouse was measured. Real hardware with ArcaOS's USB
mouse stack, AMouse's per-class `WM_CHAR` mode and the horizontal wheel were not.
