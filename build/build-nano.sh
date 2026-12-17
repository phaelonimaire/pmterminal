#!/bin/sh
# Build GNU nano 9.2 for OS/2 (kLIBC + ncursesw), as shipped with pmterminal.
#
#   SRC=<unpacked nano-9.2 source>  [BLD=<local work dir>]  sh build/build-nano.sh
#
# Build deps: gcc, watcom-wlink-hll, ncurses-devel, and libcx-devel matching the
# installed libcx. Builds in a local work directory (not a network or VirtualBox
# share), so make's timestamp logic is reliable.
#
# Linked as a.out, not -Zomf: gnulib's lib/libgnu.a cannot be fed to the OMF
# linker ("is not an a.out file"). The ncurses import libraries link either way.
set -x
SRC=${SRC:?set SRC to the unpacked GNU nano 9.2 source}
BLD=${BLD:-C:/var/tmp/nanobuild}

# fresh local copy
rm -rf "$BLD"
mkdir -p "$BLD"
cp -r "$SRC"/. "$BLD"/ || exit 1
cd "$BLD" || exit 1

# The OS/2 autoconf settings. Keep the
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

# a.out build (see the top of this file): no -Zomf, no EMXOMFLD_TYPE
export CC=gcc
export CFLAGS="-O2"
export CPPFLAGS="-I/@unixroot/usr/include"
export LDFLAGS="-Zhigh-mem -Zargs-wild -Zargs-resp -lcx"
# pre-set so PKG_CHECK_MODULES([NCURSESW]) skips pkg-config and uses these
export NCURSESW_CFLAGS="-I/@unixroot/usr/include"
export NCURSESW_LIBS="/@unixroot/usr/lib/ncursesw_dll.a /@unixroot/usr/lib/tinfo_dll.a"

# The same staleness bites configure itself: automake's depfiles step runs make,
# which then tries aclocal-1.16 and configure exits 2. Touch the generated
# inputs newest before configuring too.
touch aclocal.m4
touch configure config.h.in
find . -name 'Makefile.in' -exec touch {} +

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
# lib and src only: the top level would build the docs, which needs makeinfo.
{ make -C lib SHELL=/usr/bin/sh.exe && make -C src SHELL=/usr/bin/sh.exe; } > make.log 2>&1
echo "make rc=$? (tail:)"; tail -40 make.log
ls -la src/nano.exe 2>/dev/null || ls -la src/nano 2>/dev/null
