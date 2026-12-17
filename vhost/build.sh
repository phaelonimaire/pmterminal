#!/bin/sh
# Build vhsub.dll with OpenWatcom, cross-compiling from a Linux host.
# vhsub is built -s (no stack probes): it runs on vhentry.asm's private stack,
# which has no C runtime frame. ptyhost.c is a kLIBC program and is built on
# OS/2 with gcc (build/build.sh). Set WATCOM to your OpenWatcom directory.
set -e
cd "$(dirname "$0")"
: "${WATCOM:?set WATCOM to your OpenWatcom installation directory}"
export WATCOM PATH="$WATCOM/binl:$PATH" INCLUDE="$WATCOM/h;$WATCOM/h/os2"
wasm -zq -bt=os2 -fo=vhentry.obj vhentry.asm
wcc386 -zq -wx -bm -s -bt=os2 -fo=vhsub.obj vhsub.c
wlink @vhsub.lnk name vhsub.dll file '{' vhsub.obj vhentry.obj '}'
ls -l vhsub.dll
