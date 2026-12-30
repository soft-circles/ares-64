#!/usr/bin/env bash
# Checks that a CPU trace leaves emulated timing alone: runs a ROM untraced, traced throughout and traced in two
# windows, and compares the CPU counters after every frame and the ROM's log. Each run is its own process, since a
# second loadRom in one process does not boot exactly like the first.
#
# Usage: tests/trace-timing.sh <rom.z64> [frames, 300 by default]
#   ARES_TEST names the runner, built with ARES_ENABLE_DEBUG_TOOLS (the linux-headless-debug preset by default).
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
ARES_TEST=${ARES_TEST:-$root/build_headless_debug/test-runner/ares-test}
rom=${1:?usage: trace-timing.sh <rom.z64> [frames]} frames=${2:-300}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

record() { # record NAME [WINDOW...]
  local name=$1
  shift
  "$ARES_TEST" "$root/tests/trace-timing.js" "$rom" "$work/$name" "$frames" "$@" --timeout 1800 >"$work/$name.log" 2>&1
}

record untraced & untraced=$!
record traced "0-$frames" & traced=$!
record windows "1-$((frames / 3))" "$((frames * 2 / 3))-$frames" & windows=$!
fail=0
for run in untraced traced windows; do
  if ! wait "${!run}"; then
    echo "FAIL $run: the run failed"
    tail -n 5 "$work/$run.log"
    fail=1
  fi
done
[[ $fail -eq 0 ]] || exit 1
for run in traced windows; do
  if difference=$(diff "$work/untraced.txt" "$work/$run.txt"); then
    echo "ok $run: $frames frames as untraced"
  else
    echo "FAIL $run: differs from untraced"
    head -n 4 <<<"$difference"
    fail=1
  fi
done
exit $fail
