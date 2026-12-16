#!/bin/sh
# Build os2term.exe on OS/2 (kLIBC gcc, -Zomf).
#
#   LIBC_BT=<patched libc build tree>/src/emx  sh build/build.sh
#
# Needs: gcc + binutils + wlink (netlabs RPMs), a resource compiler (OpenWatcom wrc,
# or the IBM Toolkit rc.exe), and LIBC_BT pointing at a built LIBC Next tree that
# carries the pty patches -- stock libc has no openpty, so the link fails without it.
# libvterm 0.3.3 is fetched into third_party/libvterm (see README) and patched with
# patches/libvterm-decset-47-altscreen.patch.
set -u
: "${LIBC_BT:?set LIBC_BT to the patched libc build tree's src/emx directory}"
TOP=$(cd "$(dirname "$0")/.." && pwd)
VT=$TOP/third_party/libvterm
OUT=$TOP/out
mkdir -p "$OUT"
export EMXOMFLD_TYPE=WLINK EMXOMFLD_LINKER=wl.exe
export C_INCLUDE_PATH="$LIBC_BT/include;$LIBC_BT/src/include"
export LIBRARY_PATH="$LIBC_BT/out/opt/omf;$LIBC_BT/out/opt/omf/tcpipv4"
# Do NOT put the build tree on BEGINLIBPATH: side-loading a second libcn0.dll
# breaks fork(). The patched libc must be the system libc to RUN the result.

echo "== libvterm (static, OMF) =="
rc=0
for f in encoding keyboard mouse parser pen screen state unicode vterm; do
    gcc -Zomf -std=gnu99 -O2 -c -I"$VT/include" -I"$VT/src" "$VT/src/$f.c" -o "$OUT/vt_$f.o" || rc=1
done
[ $rc -eq 0 ] || { echo "libvterm compile FAILED"; exit 1; }
rm -f "$OUT/libvterm.a"
ar rcs "$OUT/libvterm.a" "$OUT"/vt_*.o || exit 1

echo "== os2term =="
# Remove the old exe first: a failed build must not leave a stale one looking new.
rm -f "$OUT/os2term.o" "$OUT/os2term.exe"
gcc -Zomf -O2 -c -I"$VT/include" "$TOP/src/os2term.c" -o "$OUT/os2term.o" || exit 1
gcc -Zomf -o "$OUT/os2term.exe" "$OUT/os2term.o" "$OUT/libvterm.a" "$TOP/src/os2term.def" -los2 || exit 1

echo "== bind resources (the Preferences notebook lives here) =="
cd "$TOP/src"
if command -v wrc >/dev/null 2>&1; then
    wrc -bt=os2 os2term.rc "$OUT/os2term.exe" || exit 1
elif command -v rc.exe >/dev/null 2>&1; then
    # os2tk45 rc finds messages.msg through DPATH; without it it binds nothing and exits 0.
    DPATH="C:/usr/share/os2/lang;${DPATH:-}" rc.exe os2term.rc "$OUT/os2term.exe" || exit 1
else
    echo "!! no resource compiler (wrc or rc.exe): os2term.exe would have no dialogs"; exit 1
fi
ls -l "$OUT/os2term.exe"
