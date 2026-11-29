#!/bin/bash
# Run every file of the official Lua 5.4.8 suite against Wua and record the
# first line of output + exit status. Sequential: one timeout per file.
SUITE="/c/Users/eman5/AppData/Local/hermes/cache/scratch/lua-tests/lua-5.4.8-tests"
WUA="/c/Users/eman5/AppData/Local/hermes/cache/scratch/wua/wua_head.exe"
LOG="/c/Users/eman5/AppData/Local/hermes/cache/scratch/wua/suite_run.log"
# ONE sweep at a time: two overlapping sweeps both write this log and slow each
# other down enough that heavy files (constructs.lua needs ~115 s) time out and
# report a failure that is not real.
LOCK="$LOG.lock"
if [ -e "$LOCK" ] && kill -0 "$(cat "$LOCK" 2>/dev/null)" 2>/dev/null; then
  echo "suite.sh: another sweep is already running (pid $(cat "$LOCK"))" >&2
  exit 1
fi
echo $$ > "$LOCK"
trap 'rm -f "$LOCK"' EXIT
: > "$LOG"
cd "$SUITE" || exit 1
n_lua=$(ls -1 *.lua 2>/dev/null | wc -l)
if [ "$n_lua" -ne 33 ]; then
  echo "suite.sh: expected the 33 corpus files, found $n_lua -- something else was" >&2
  echo "          written into this directory (a probe once overwrote big.lua, and a" >&2
  echo "          patched copy of db.lua showed up as dbr.lua). Clean it up first." >&2
  rm -f "$LOCK"; exit 1
fi
for f in *.lua; do
  case "$f" in all.lua|main.lua) continue;; esac
  start=$(date +%s)
  out=$(timeout 400 "$WUA" "$f" 2>&1)
  rc=$?
  end=$(date +%s)
  last=$(printf '%s' "$out" | grep -v '^>>>' | tail -1 | tr -d '\r')
  if [ $rc -eq 0 ]; then verdict=PASS; else verdict="FAIL($rc)"; fi
  printf '%-16s %-8s %4ss  %s\n' "$f" "$verdict" "$((end-start))" "$last" >> "$LOG"
done
echo DONE >> "$LOG"
