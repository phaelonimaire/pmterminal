#!/bin/sh
# Build less 668 for OS/2 with patches/less-pty-keys.patch (the netlabs
# less-668-1.oc00 build flags).
#
#   SRC=<bitwiseworks less-os2 668-os2 tree, patch applied, configure generated>
#   [BLD=<local work dir>]  sh build/build-less.sh
#
# The less-os2 tree from GitHub has no generated configure script; run the
# project's autogen/autoreconf step (as the netlabs spec does) before this.
SRC=${SRC:?set SRC to the patched less-os2 668-os2 source tree}
BLD=${BLD:-C:/var/tmp/lessbuild}
rm -rf "$BLD"; mkdir -p "$BLD"; cp -r "$SRC"/. "$BLD"/ || exit 1; cd "$BLD" || exit 1
SH=/@unixroot/usr/bin/sh.exe
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export CONFIG_SHELL=$SH SHELL=$SH PATH_SEPARATOR=';' ac_executable_extensions='.exe'
export LDFLAGS="-Zhigh-mem -Zomf -Zargs-wild -Zargs-resp" LIBS="-lcx"
export CFLAGS="-O2 -march=pentium4 -D_GNU_SOURCE -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64"
$SH ./configure --prefix=/@unixroot/usr > configure.out 2>&1; echo "configure rc=$?"; tail -5 configure.out
make SHELL=$SH > make.out 2>&1; echo "make rc=$?"; tail -15 make.out
ls -l less.exe lesskey.exe lessecho.exe
