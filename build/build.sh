#!/bin/sh
# Build pmterm.exe and ptyhost.exe on OS/2 (kLIBC gcc, -Zomf).
#
#   LIBC_BT=<patched libc build tree>/src/emx  [OUT=<dir>]  sh build/build.sh
#
# vhsub.dll (the VIO/KBD subsystem ptyhost registers) is built separately with
# OpenWatcom: see vhost/build.sh. ptyhost.exe and vhsub.dll are what let
# full-screen VIO programs (tedit, File Commander/2, ...) run in the window.
#
# Needs: gcc + binutils + wlink (netlabs RPMs), a resource compiler (OpenWatcom wrc,
# or the IBM Toolkit rc.exe), and LIBC_BT pointing at a built LIBC Next tree that
# carries the pty patches -- stock libc has no openpty, so the link fails without it.
# libvterm is neovim/libvterm commit 934bc2f, checked out into third_party/libvterm
# (see README) and patched with patches/libvterm-decset-47-altscreen.patch. This
# script does not fetch it; it stops if the tree is missing and checks the commit
# when the tree is a git checkout.
set -u
: "${LIBC_BT:?set LIBC_BT to the patched libc build tree's src/emx directory}"
TOP=$(cd "$(dirname "$0")/.." && pwd)
VT=$TOP/third_party/libvterm
OUT=${OUT:-$TOP/out}
mkdir -p "$OUT"
VT_COMMIT=934bc2fbf21800ac3458a499df8820ca5fb45fd3
[ -f "$VT/include/vterm.h" ] || {
    echo "!! no libvterm in $VT: git clone https://github.com/neovim/libvterm third_party/libvterm,"
    echo "   check out $VT_COMMIT and apply patches/libvterm-decset-47-altscreen.patch (see README)"
    exit 1; }
if [ -d "$VT/.git" ] && command -v git >/dev/null 2>&1; then
    head=$(git -C "$VT" rev-parse HEAD 2>/dev/null)
    [ "$head" = "$VT_COMMIT" ] || {
        echo "!! $VT is at ${head:-?}, not $VT_COMMIT (the libvterm pmterm.exe is built from)"
        echo "   git -C third_party/libvterm checkout $VT_COMMIT, then apply the patch"; exit 1; }
else
    echo "note: cannot check that $VT is libvterm $VT_COMMIT (not a git checkout, or no git)"
fi
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export C_INCLUDE_PATH="$LIBC_BT/include;$LIBC_BT/src/include"
export LIBRARY_PATH="$LIBC_BT/out/opt/omf;$LIBC_BT/out/opt/omf/tcpipv4"
# Link against the patched libc's import libraries explicitly, so the
# binaries bind to its pty exports (openpty, ptsname, ...).
LIBS="$LIBC_BT/out/opt/omf/libc_alias.lib $LIBC_BT/out/opt/omf/libc_dll.lib"
# Do NOT put the build tree on BEGINLIBPATH: side-loading a second libcn0.dll
# breaks fork(). The patched libc must be the system libc to RUN the result.

echo "== libvterm (static, OMF) =="
rc=0
for f in encoding keyboard mouse parser pen screen state unicode vterm; do
    gcc -Zomf -std=gnu99 -O2 -c -I"$VT/include" -I"$VT/src" "$VT/src/$f.c" -o "$OUT/vt_$f.o" || rc=1
done
[ $rc -eq 0 ] || { echo "libvterm compile FAILED"; exit 1; }
rm -f "$OUT/libvterm.a"
# -Zomf objects are OMF: archive them with emxomfar. A plain "ar" archive makes
# emxomfld treat the library as a.out ("is not an a.out file") and the link fails.
emxomfar rcs "$OUT/libvterm.a" "$OUT"/vt_*.o || exit 1

echo "== pmterm =="
# Remove the old exe first: a failed build must not leave a stale one looking new.
rm -f "$OUT/pmterm.o" "$OUT/pmterm.exe"
gcc -Zomf -O2 -c -I"$VT/include" "$TOP/src/pmterm.c" -o "$OUT/pmterm.o" || exit 1
gcc -Zomf -o "$OUT/pmterm.exe" "$OUT/pmterm.o" "$OUT/libvterm.a" "$TOP/src/pmterm.def" -los2 $LIBS || exit 1

echo "== ptyhost (runs the shell in the hidden full-screen session) =="
rm -f "$OUT/ptyhost.exe"
gcc -Zomf -O2 -o "$OUT/ptyhost.exe" "$TOP/vhost/ptyhost.c" $LIBS || exit 1

echo "== bind resources (the Preferences notebook lives here) =="
cd "$TOP/src"
if command -v wrc >/dev/null 2>&1; then
    wrc -bt=os2 pmterm.rc "$OUT/pmterm.exe" || exit 1
elif command -v rc.exe >/dev/null 2>&1; then
    # os2tk45 rc finds messages.msg through DPATH; without it it binds nothing and exits 0.
    DPATH="C:/usr/share/os2/lang;${DPATH:-}" rc.exe pmterm.rc "$OUT/pmterm.exe" || exit 1
else
    echo "!! no resource compiler (wrc or rc.exe): pmterm.exe would have no dialogs"; exit 1
fi
ls -l "$OUT/pmterm.exe" "$OUT/ptyhost.exe"
