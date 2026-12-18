# pty / terminal tests

Command-line tests for the pseudo-terminal in the patched LIBC (`patches/libc/`) and for
the programs that run on it. None of them needs the terminal window.

**A pty echoes.** Anything written to the master comes back, so "the text came back" proves
nothing. Every test here passes only on output the program under test had to compute
(arithmetic on a random number, a transform of a nonce, a count only `wc` produces), and
several carry a positive control so that "nothing happened" cannot be mistaken for a pass.
Every read is behind a bounded `select()`, and child processes are ended on every exit path,
including a failed step, a timeout and SIGINT/SIGTERM/SIGHUP/SIGPIPE to the test.
`DosKillProcess` on the child's tree is not enough for an interactive `bash`: kLIBC delivers it
as `SIGTERM`, which `bash -i` ignores. The tests that start `bash -i` (`bashcmd`, `nativexit`,
`lesstest`) therefore also send it `SIGKILL`, which kLIBC queues to a LIBC process as a signal
it can neither catch nor ignore, wait for it, and exit with status 3 if it is still running.
They need no external kill tool. A test that is itself killed with no chance to clean up
(an external hard kill) cannot end its child.

## Building

On OS/2, with the same environment `build/build.sh` uses (`LIBC_BT` = the patched libc build
tree's `src/emx`):

```sh
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export C_INCLUDE_PATH="$LIBC_BT/include;$LIBC_BT/src/include"
export LIBRARY_PATH="$LIBC_BT/out/opt/omf;$LIBC_BT/out/opt/omf/tcpipv4"
LIBS="$LIBC_BT/out/opt/omf/libc_alias.lib $LIBC_BT/out/opt/omf/libc_dll.lib"
for t in ptycheck bashcmd echotest canontest canonfull ttytest ttychild \
         sshecho nativexit lesstest posixpt pipetest canonlong canonline onlcr \
         tcsaflush vdisable getpassredir seltimeout vminvtime ownerdied fkpty ptyleak; do
    gcc -Zomf -O2 -o $t.exe $t.c $LIBS
done
```

Run them on a system whose `libcn0.dll` **is** the patched libc (installed as described in
`patches/libc/README.md`), from the build directory (`ttytest` executes `./ttychild.exe`).
Tests that start an interactive `bash` need the patched readline on `BEGINLIBPATH`
(`set BEGINLIBPATH=C:\ptylib` after a pmterminal install); without it bash loses
characters of burst input.

## What each test asks

| test | asks | passes when |
|---|---|---|
| `ptycheck` | does the pty work at all, without and with a shell? | line-discipline echo; `cat` on the slave returns the payload; bash computes a product (with and without readline). Prints `RESULT:` and exits nonzero if any line says FAIL |
| `bashcmd` | does an interactive bash on a pty read and run a command? | bash prints `R<a*b>X` for random a, b (`PT_CMD=...` runs any command and only prints) |
| `echotest` | does the line discipline honour `ECHO`, via `TCSANOW` and `TCSAFLUSH`? | with ECHO off nothing comes back; positive control with ECHO on |
| `canontest` | canonical-mode EOF and the hand-over of a half-typed line when `ICANON` is turned off | `read()` return values on the slave: 0 for Ctrl-D on an empty line, the pending line delivered once |
| `canonfull` | the same hand-over when the input queue is full | every byte read back, in order |
| `ttytest` + `ttychild` | does a program **exec'd** with the slave on 0/1/2 reach the same tty through `/dev/tty`, and does clearing ECHO there take effect? | no echo after the child clears it; positive control first |
| `sshecho` | drives the real `ssh.exe` through a pty, types a wrong password | ssh reads and rejects it, nothing is echoed, echo is back on afterwards |
| `nativexit` | after a native (non-LIBC) program such as `cmd.exe /c exit` ends, does bash carry on by itself? | `M42` arrives with no further input, and the next command keeps its first keystroke |
| `lesstest` | does `less` take keys on a pty, from a file and from a pipe? | Down, pressed three times as pmterminal sends it (one key per write, `ESC O B` once `less` has set application cursor keys), brings lines 25, 26, 27 in, one per key; `G` reaches line 300; `q` returns to bash, which computes `L27` |
| `posixpt` | `posix_openpt` → `grantpt` → `unlockpt` → `open(ptsname())`, and the error cases | data both ways with a transform; EIO for a locked slave, EINVAL/EBADF/ENOENT where POSIX says; `ALL PASS` |
| `pipetest [N]` | do shell pipelines work on a pty? | every `seq 1 300 \| tr -d x \| wc -l` counts 300 |
| `pipetest -r [N]` | does a builtin redirect (`echo x > file`) leave stdout intact for the next command? | every external `printf` after it prints its result |
| `nopty.sh [N]` | the `pipetest` pipeline with no pty at all (`bash -c`, stdin `/dev/null`) | every pipeline counts 300 |
| `canonlong` | can a canonical line that fills the line buffer still be ended with Enter? | one read returns the kept `x`s and the newline |
| `canonline` | does a canonical `read()` return at most one line, including a line ended by Ctrl-D? | `"one\n"` then `"two\n"`; `"abc"` then `"def\n"`; 0 for Ctrl-D on an empty line |
| `onlcr` | do `ONLCR`/`OLCUC` as `<termio.h>` defines them do what they say on the pty? | `OPOST\|ONLCR` gives CR NL, `OPOST\|OLCUC` does not |
| `tcsaflush` | does `tcsetattr(TCSAFLUSH)` discard type-ahead? | only the input typed after it is read; control: `TCSANOW` keeps it |
| `vdisable` | is a control character set to `_POSIX_VDISABLE` off? | a typed 0xFF raises no SIGINT and is read as data; control: ^C does signal |
| `getpassredir` | with stdin redirected and stdout on the pty, is a `getpass()` password echoed? | `getpass` returns it (the child reports a transform), it is not echoed, echo is back on after |
| `seltimeout` | does `select()` on a pty keep its timeout? | 200/500/1000 ms, measured with `QSV_MS_COUNT`, never early and at most 100 ms late |
| `vminvtime` | do raw reads follow `VMIN`/`VTIME`? | six cases (poll, timed read, a late byte not extending the timer, minimum count, inter-byte timer, inter-byte timer restarted by each byte) return what and when termios says |
| `ownerdied` | after a process dies holding the pty's mutex, is the pty locked again? | a new mutex exists and makes another writer wait, also for a second process still on the old mutex; dup/open/fork work before anyone recovers; two threads on one fd move it one generation; after a second death a writer waits for the next mutex; the data arrives intact |
| `fkpty` | does `forkpty()` give the child a terminal on 0/1/2, as its foreground group? | the child reports tty, leader and foreground, and prints `n*3+1` for a typed `n` |
| `ptyleak` | are a pty's named objects gone after every close, and does `openpty()` survive a name still in use? | nothing left behind on three close paths; 4500 opens with one pty held all succeed |

Run `lesstest` as `LT97_LF=1 ./lesstest.exe`: without it the test file has CRLF line ends and its
`G` step meets the known `...skipping...` problem (see the top-level README, *Known problems*).
`lesstest` tests the first `less.exe` on your `PATH` and prints which one that is; to test another
build, put its directory first (`PATH="<dir>;$PATH" LT97_LF=1 ./lesstest.exe`). A `less` built
with `patches/less-pty-keys.patch` passes; stock `less` 668 fails both Down steps (its OS/2 build
expects arrow keys as the console's `0xE0` codes). `ptycheck` has an opt-in burst-write test,
`PTYCHECK_BURST=1`; with it, TEST5 currently fails (the line bash runs after the burst has lost
its first character: `bash: cho: command not found`), so `ptycheck` exits 1.
`sshecho` needs OpenSSH installed and an ssh server to connect to.

## Two traps worth knowing before writing another test

- **`fprintf(NULL, ...)`**: `fopen("/tmp/...")` fails on OS/2 when there is no `/tmp`, and a
  child that then crashes *before* its `tcsetattr` gives a convincing false reproduction of
  the bug under test. Check every `FILE *`; these tests log to `$TMP`.
- **`execl("/usr/bin/ssh.exe", ...)` can fail with ENOENT** from a forked child, while
  `execl("$UNIXROOT/usr/bin/ssh.exe", ...)` works. Prefix `$UNIXROOT` when starting a
  program by an absolute `/usr` path.
