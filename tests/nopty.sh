#!/bin/sh
# nopty.sh [N] -- the pipetest pipeline with NO pty: N times (default 40)
# `seq 1 300 | tr -d x | wc -l` under `bash --norc -c`, stdin from /dev/null.
# Passes when every pipeline counts 300 (wc's count; nothing echoes here).
# This is the no-pty control for pipetest: the exec-stub race fixed by the
# series' last commit (sockets closed before the child inherits them) shows
# up without any pty, as "Socket operation on non-socket" and a count of 0.
N=${1:-40}
OUT=${TMP:-/tmp}/nopty.$$.txt
bash --norc -c 'for i in $(seq 1 '"$N"'); do echo R$i=$(seq 1 300 | tr -d x | wc -l); done' \
    </dev/null > "$OUT" 2>&1
good=$(grep -c '=300$' "$OUT")
echo "pipelines without a pty: $good/$N counted 300"
grep -i 'error' "$OUT" | sort | uniq -c
rm -f "$OUT"
if [ "$good" -eq "$N" ]; then echo "RESULT: PASS"; exit 0; fi
echo "RESULT: FAIL"; exit 1
