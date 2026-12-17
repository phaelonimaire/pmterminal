#!/bin/sh
# Build the patched OS/2 readline 8.0 (fixes the dropped-character bug in
# rl_getc/waiting_char). Builds in a local work directory (BLD) for speed.
# NOTE: OS/2 has no /bin/sh, so CONFIG_SHELL/SHELL must point at sh.exe or
# configure dies running support/config.sub.
set -e
# The readline-os2 tag has no generated configure script: run `autoconf` in SRC
# first (the netlabs spec runs `autoreconf -fvi`; with autoconf 2.71 its autoheader
# step stops on missing templates, after configure is written, and the tree's own
# config.h.in is the one to use).
SRC=${SRC:?set SRC to the bitwiseworks readline-os2 8.0 source with patches/readline-os2-pty-input.patch applied}
BLD=${BLD:-C:/var/tmp/rlbuild}
SH=/@unixroot/usr/bin/sh.exe
rm -rf $BLD; mkdir -p $BLD
cp -r $SRC/. $BLD/
cd $BLD
chmod +x configure support/* 2>/dev/null || true
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
# NOTE: spec adds -lcx, but -Zomf resolves it to cx_s.a which libcx-devel does not
# ship (it provides libcx.a/libcx0.a). readline uses no libcx APIs, so drop it.
export LDFLAGS="-Zhigh-mem -Zomf -Zargs-wild -Zargs-resp"
export CONFIG_SHELL=$SH SHELL=$SH
# OS/2 PATH is ";"-separated but configure splits on ":", so name the tools absolutely.
export CC=/@unixroot/usr/bin/gcc.exe
export AR=/@unixroot/usr/bin/ar.exe
export RANLIB=/@unixroot/usr/bin/ranlib.exe
# configure also PATH-searches for its text tools, and an OS/2 PATH
# ("C:/usr/bin;C:/...") is unparseable when split on ":" -- so name these
# absolutely too (autoconf honours these as precious variables).
export GREP=/@unixroot/usr/bin/grep.exe
export EGREP="/@unixroot/usr/bin/grep.exe -E"
export FGREP="/@unixroot/usr/bin/grep.exe -F"
export SED=/@unixroot/usr/bin/sed.exe
export AWK=/@unixroot/usr/bin/gawk.exe
echo "== configure =="
$SH ./configure --prefix=/@unixroot/usr --with-curses --disable-install-examples \
    > $BLD/conf.log 2>&1 || { echo "CONFIGURE FAILED"; tail -25 $BLD/conf.log; exit 1; }
echo "configure ok"
echo "== make =="
make SHELL=$SH SHLIB_LIBS="/@unixroot/usr/lib/tinfo.lib /@unixroot/usr/lib/ncurses.lib" > $BLD/make.log 2>&1 || { echo "MAKE FAILED"; tail -30 $BLD/make.log; exit 1; }
echo "make ok"
echo "== artifacts =="
find $BLD -name "*.dll" -o -name "libreadline*" 2>/dev/null | head -10
