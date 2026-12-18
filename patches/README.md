# Patches

Changes to other projects, each under that project's licence.

| file | project | what it fixes |
|---|---|---|
| `libc/` | LIBC Next (kLIBC), bitwiseworks | the pseudo-terminal itself; see [libc/README.md](libc/README.md) |
| `readline-os2-pty-input.patch` | GNU readline 8.0, OS/2 port | typed-ahead or pasted characters were dropped |
| `ncurses-os2-lib_twait-select-pty.patch` | ncurses 6.4, OS/2 port | 1-second delays on arrow keys in ncurses programs on a pty |
| `libvterm-decset-47-altscreen.patch` | libvterm (neovim/libvterm `934bc2f`) | adds `DECSET 47`, the alternate screen older xterm terminfo entries use |
| `less-pty-keys.patch` | less 668, OS/2 port | arrows and PgUp/PgDn on a pty |
| `openssh-os2-pty-input.patch` | OpenSSH, OS/2 port (bitwiseworks openssh-os2) | ssh logged in on a pty and then ignored every key |

## OpenSSH: how the `ssh.exe` in the binary zip was built

`openssh-os2-pty-input.patch` is against bitwiseworks' openssh-os2 `master`. The binary zip's
`ssh.exe` is the same change built on the source of the netlabs package the system already
has, `openssh-7.7p1-4.oc00` (from `openssh-7.7p1-4.oc00.src.rpm` on rpm.netlabs.org), so it
matches the installed client in everything else. On that tree the patch needs fuzz 3 (7.7p1
has `FD_ZERO` where `master` has `memset` in the context), and gives exactly the
`clientloop.c` that was built:

```sh
cd openssh-7.7p1                 # unpacked from the SRPM's openssh-git-master-os2.zip
patch -p1 -F3 < .../patches/openssh-os2-pty-input.patch
autoreconf -fvi                  # as the spec does; any host with autoconf
```

Then on OS/2, with `compat-openssl10-devel` installed (the netlabs `ssh.exe` uses
`crypto10`), the spec's `%configure` options and:

```sh
SH=/@unixroot/usr/bin/sh.exe
export CONFIG_SHELL=$SH SHELL=$SH PATH_SEPARATOR=';' ac_executable_extensions='.exe'
export LDFLAGS="-Zhigh-mem -Zomf -Zargs-wild -Zargs-resp" LIBS="-lcx"
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export CFLAGS="-O2 -g -march=i386 -mtune=i686 -mstackrealign -fno-common"
$SH ./configure --host=i386-pc-os2-emx --build=i386-pc-os2-emx \
    --prefix=/@unixroot/usr --exec-prefix=/@unixroot/usr --bindir=/@unixroot/usr/bin \
    --sbindir=/@unixroot/usr/sbin --includedir=/@unixroot/usr/include \
    --libdir=/@unixroot/usr/lib --localstatedir=/@unixroot/var \
    --sharedstatedir=/@unixroot/usr/com --mandir=/@unixroot/usr/share/man \
    --infodir=/@unixroot/usr/share/info --sysconfdir=/@unixroot/etc/ssh \
    --libexecdir=/@unixroot/usr/libexec/openssh --datadir=/@unixroot/usr/share/openssh \
    --with-pid-dir=/@unixroot/var/run \
    --with-default-path=/@unixroot/usr/local/bin:/@unixroot/bin:/@unixroot/usr/bin \
    --with-superuser-path=/@unixroot/usr/local/sbin:/@unixroot/usr/local/bin:/@unixroot/sbin:/@unixroot/bin:/@unixroot/usr/sbin:/@unixroot/usr/bin \
    --with-privsep-path=/@unixroot/var/empty/sshd \
    --disable-strip --without-zlib-version-check --with-ssl-engine --with-ipaddr-display \
    --with-pie=no --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx \
    --with-mantype=man --without-pam --without-kerberos5 --without-libedit
make SHELL=$SH ssh.exe
```

Only `ssh.exe` is replaced; the rest of the openssh-clients package stays as installed. There
is no build script for this in `build/`: a rebuild from these steps has not been checked to
give a byte-identical `ssh.exe` (the binary links `libcn0.dll` directly rather than through
the netlabs build's `libc066` forwarder, and carries the build tree's paths in its debug
information).
