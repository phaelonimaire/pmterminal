#!/bin/sh
# widec6 build that MATCHES the netlabs stock configure so tinfo6.dll's export
# table (and ordinals) equal the shipped one. The earlier build used
# --without-progs, which dropped the 31 tic functions (_nc_capcmp, _nc_parse_entry,
# ...) from tinfo6 -> shifted ordinals -> stock binaries (infocmp) hit SYS2070
# (bad ordinal). This drops --without-progs and adds the two --with flags the
# spec passes. Builds into C:/build/ncurses/widec6b. (tracker #1)
set -x
SRC=C:/build/ncurses
WORK=$SRC/widec6b
grep -c "KbdPeek() only from now on" $SRC/ncurses/tty/lib_twait.c || { echo "source not patched"; exit 1; }

export PATH_SEPARATOR=';' ac_executable_extensions='.exe'
export CONFIG_SHELL=/usr/bin/sh.exe SHELL=/usr/bin/sh.exe
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export CC=gcc CXX=g++ CXXCPP="g++ -E" CXXLIBS="-lstdc++"
export GREP=grep AR_OPTS="cru"
export LDFLAGS="-Zbin-files -Zhigh-mem -Zomf -Zargs-wild -Zargs-resp"
# NO -lcx (2026-09-19). The netlabs spec passes it, but under -Zomf the linker
# resolves -lcx to cx_s.a, which libcx-devel does NOT ship -- it provides
# libcx.a/libcx0.a only. With it, configure dies at the first link with the
# uninformative "C compiler cannot create executables" (rc=77), and the real
# error is only visible in widec6b/config.log. rlsrc/build-readline.sh hit the
# same trap and documents the same conclusion. If a later ncurses genuinely
# needs a libcx API this will surface as an unresolved symbol at link time --
# which is a legible failure, unlike the one above.
export LIBS=""

rm -rf "$WORK"; mkdir -p "$WORK" && cd "$WORK" || exit 1
# stock os2 common_options + widec6, progs ENABLED (no --without-progs)
"$CONFIG_SHELL" ../configure \
    --prefix=/@unixroot/usr \
    --enable-colorfgbg --enable-hard-tabs --enable-overwrite --enable-pc-files \
    --enable-xmc-glitch --disable-root-access --disable-setuid-environ \
    --disable-stripping --disable-wattr-macros --with-cxx-shared \
    --with-ospeed=unsigned --with-pkg-config-libdir=/@unixroot/usr/lib/pkgconfig \
    --with-shared --with-terminfo-dirs=/@unixroot/etc/terminfo:/@unixroot/usr/share/terminfo \
    --with-termlib=tinfo --without-ada --with-abi-version=6 --enable-widec \
    > cfg.log 2>&1
echo "configure rc=$? (tail:)"; tail -12 cfg.log
