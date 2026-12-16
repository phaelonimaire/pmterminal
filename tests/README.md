# pty / terminal harnesses

Off-GUI tests for the pty layer. Each carries a **positive control**, because on
this project an empty result has repeatedly meant a broken probe rather than a
working system — see the notes in each file.

Build on the build VM with the same environment `m6term/build-gcc.sh` uses:

```sh
BT=C:/home/os2/rpmbuild/BUILD/libc-0.1.14/src/emx
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export C_INCLUDE_PATH="$BT/include;$BT/src/include"
export LIBRARY_PATH="$BT/out/opt/omf;$BT/out/opt/omf/tcpipv4"
gcc -Zomf -g -O0 -o echotest.exe echotest.c      # etc.
```

| file | asks |
|---|---|
| `echotest.c` | does the line discipline honour `ECHO`? (TCSANOW **and** TCSAFLUSH, which is what ssh uses) |
| `canontest.c` | canonical-mode EOF (Ctrl-D on an empty line → `read()` returns 0) and the hand-over of a half-typed line when `ICANON` is turned off |
| `canonfull.c` | the same hand-over when the input queue is full: the pending line must not be cut short |
| `ttytest.c` + `ttychild.c` | does a program **exec'd** with the pty slave on 0/1/2 reach the same tty via `/dev/tty`, and does clearing ECHO there take effect? |
| `sshecho.c` | drives the **real** `ssh.exe` through a pty, types a deliberately wrong password, and reports whether it echoes. Tracker #90. |

All four passed except `sshecho.c`, which is the open defect.

Two traps these cost real time to find, both worth knowing before writing another one:

- **`fprintf(NULL, ...)`**: `fopen("/tmp/...")` fails on OS/2 (no `/tmp`), and the
  child then died *before* its `tcsetattr` — producing a convincing FALSE
  reproduction of the bug under test. Check the `FILE *` and pick a path that exists.
- **`execl("/usr/bin/ssh.exe", ...)` fails ENOENT** from a forked child;
  `execl("$UNIXROOT/usr/bin/ssh.exe", ...)` works. Prefix `$UNIXROOT` when
  spawning by absolute `/usr` path.
