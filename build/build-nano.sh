#!/bin/sh
# KNOWN ISSUE (2026-12-16 clean-clone build): the final link fails with
#   emxomf: libgnu.a(...) is not an a.out file
# because lib/libgnu.a holds OMF objects. Workaround used for the released nano.exe:
# extract it (cd src/gl && ar x ../../lib/libgnu.a) and link the .o files directly,
# with -lcx. Build deps on a fresh box: watcom-wlink-hll (wl.exe), ncurses-devel,
# and libcx-devel pinned to the installed libcx version (the newest needs libc 0.1.15).
# Build GNU nano 9.2 for OS/2 (kLIBC + ncursesw), for use as a real full-screen
# app test of the M6 terminal. Runs on the VM. Builds on a LOCAL path (C:/build)
# not the VBox share, so make's timestamp logic is reliable.
set -x
SRC=${SRC:?set SRC to the unpacked GNU nano 9.2 source}
WORK=C:/build/nano-9.2

# fresh local copy
rm -rf C:/build/nano-9.2
mkdir -p C:/build
cp -r "$SRC" C:/build/ || exit 1
cd "$WORK" || exit 1

# The OS/2 autoconf trio (recipes/rebuild-a-netlabs-package.md section 3). Keep the
# ambient ';'-separated, drive-lettered PATH (so the kLIBC shell finds its tools)
# and instead tell autoconf about the platform:
#  - PATH_SEPARATOR=';'      autoconf's ':'-split would shred "C:/usr/bin;..." ;
#                            honoured when preset ("the user is always right").
#  - ac_executable_extensions='.exe'  tools are grep.exe/gcc.exe; kLIBC stat()
#                            won't find the extensionless name.
export PATH_SEPARATOR=';'
export ac_executable_extensions='.exe'

# OS/2 has no /bin/sh -- point configure + its sub-scripts (config.sub/guess) at
# the real kLIBC shell, invoke configure THROUGH it (the #!/bin/sh shebang would
# otherwise fail), and pass SHELL= to make (Makefile hardcodes /bin/sh).
export CONFIG_SHELL=/usr/bin/sh.exe
export SHELL=/usr/bin/sh.exe

# OS/2 gcc/OMF toolchain (same as build-gcc.sh) + wlink
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export CC=gcc
export CFLAGS="-O2 -Zomf"
export CPPFLAGS="-I/@unixroot/usr/include"
export LDFLAGS="-Zomf -Zhigh-mem -Zargs-wild -Zargs-resp -lcx"
# pre-set so PKG_CHECK_MODULES([NCURSESW]) skips pkg-config and uses these
export NCURSESW_CFLAGS="-I/@unixroot/usr/include"
export NCURSESW_LIBS="/@unixroot/usr/lib/ncursesw_dll.a /@unixroot/usr/lib/tinfo_dll.a"

echo "===== CONFIGURE ====="
"$CONFIG_SHELL" ./configure --host=i686-pc-os2-emx \
            --disable-nls --disable-libmagic \
            > cfg.log 2>&1
echo "configure rc=$? (tail:)"; tail -25 cfg.log

# Un-stale the autotools outputs. The tree was copied (cp, not cp -p), so source
# files (configure.ac, *.am) can end up a second newer than their generated
# outputs -> make tries to re-run aclocal/automake, which aren't installed. Touch
# the generated files newest, upstream-first, so nothing looks out of date.
echo "===== un-stale autotools outputs ====="
touch aclocal.m4
touch configure config.h.in
find . -name 'Makefile.in' -exec touch {} +
touch config.status
find . -name 'Makefile' -exec touch {} +
touch config.h 2>/dev/null
find . -name 'stamp-h*' -exec touch {} + 2>/dev/null

echo "===== MAKE ====="
make SHELL=/usr/bin/sh.exe > make.log 2>&1
echo "make rc=$? (tail:)"; tail -40 make.log
ls -la src/nano.exe 2>/dev/null || ls -la src/nano 2>/dev/null
