# Pseudo-terminals for LIBC Next (kLIBC)

These nine patches add a pseudo-terminal (the `openpty` family) to LIBC Next, the C
runtime of current OS/2 ports, plus the job-control and console pieces a shell needs on
top of it. pmterminal cannot run without them: stock LIBC has no pty, so `pmterm.exe`
does not link against it and would not run on it.

| patch | what it does |
|---|---|
| 0001 | `setpgid()`, on top of the process group LIBC already tracked |
| 0002 | `struct winsize`, `TIOC[GS]WINSZ`, `TIOC[GS]PGRP`, `ONLCR` |
| 0003 | the pty itself: `openpty`, `forkpty`, `posix_openpt`, `grantpt`, `unlockpt`, `ptsname`, `openpts`; new exports 2036-2042 |
| 0004 | `open("/dev/tty")` gives the controlling pty; `open("/dev/pty/<id>")` opens a slave |
| 0005 | `_read_kbd()` and `_scrsize()` read keys and screen size from the controlling pty |
| 0006 | `ttyname()` names pty descriptors |
| 0007 | `getpass()` turns echo off on a pty (ssh no longer shows typed passwords) |
| 0008 | a native (non-LIBC) child's stdin relay is released when it exits on a pty |
| 0009 | an exec stub waits for a LIBC child to finish inheriting its handles (fixes random `ENOTSOCK` in shell pipelines; independent of the pty, also present in stock LIBC) |

## Applying

The base is `bitwiseworks/libc` `master` at commit `a505565` (0.1.15 plus four later
commits). Several of the files involved have CRLF line endings, so keep them:

    git clone https://github.com/bitwiseworks/libc
    cd libc
    git checkout -b pty a505565
    git am --keep-cr /path/to/patches/libc/*.patch

Without `--keep-cr` the patches to the CRLF files fail to apply.

## Building and installing

Build the release flavour as described in LIBC Next's own documentation (for a netlabs
RPM build, rebuild the `libc` source RPM with the patches added). Existing ordinals do
not change; seven exports (2036-2042) are added at the end of `libc.def`, so every existing program
keeps working.

The patched `libcn0.dll` has to **be** the system LIBC: do not load it beside the stock
one with `LIBPATHSTRICT`/`BEGINLIBPATH`, which breaks `fork()`. Because the running system
holds `libcn0.dll` open, replace it with an unlock tool (`unlock.exe`) and reboot; the
pmterminal installer does exactly that.

These patches are offered to bitwiseworks upstream. New files are LGPL-2+ like the LIBC
files they extend; changes to existing files keep those files' licences.
