#!/bin/sh
# Live matches on this machine over loopback UDP: the C toy against toy2, each as host, then toy2 changed
# on purpose (TOY2_BUG) to see the mismatch caught. Needs the build (README.md). Usage: live.sh [workdir]
# SPDX-License-Identifier: MIT OR Apache-2.0
here=$(cd "$(dirname "$0")" && pwd)
b="$here/build"
w=${1:-"$here/build/live"}
mkdir -p "$w"
# Check the binding before starting a host that would wait forever for a failed guest.
(cd "$here" && python3 -B -c 'import toy2; toy2.library()') || exit 1
"$b/toy" make "$w/match.omr" 42 1800 || exit 1

# match <name> <host command...> -- <guest command...>; the guest gets the join code in place of CODE
match() {
  name=$1; shift
  host=""; while [ "$1" != "--" ]; do host="$host \"$1\""; shift; done; shift
  rm -f "$w/$name.code"
  eval "$host --code-file \"$w/$name.code\"" >"$w/$name.host.log" 2>&1 &
  hp=$!
  i=0; while [ ! -s "$w/$name.code" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
  code=$(cat "$w/$name.code")
  guest=""; for a in "$@"; do [ "$a" = CODE ] && a=$code; guest="$guest \"$a\""; done
  eval "$guest" >"$w/$name.guest.log" 2>&1
  ge=$?
  wait $hp
  he=$?
  echo "== $name"
  echo "   host  (exit $he): $(grep END "$w/$name.host.log")"
  echo "   guest (exit $ge): $(grep END "$w/$name.guest.log" || echo "plain C toy adapter, prints nothing")"
  if [ -f "$w/$name.host.omr.receipt" ] && [ -f "$w/$name.guest.omr.receipt" ]; then
    cmp -s "$w/$name.host.omr.receipt" "$w/$name.guest.omr.receipt" && echo "   receipts: the same bytes" ||
      echo "   receipts: DIFFERENT bytes"
  fi
}

match c-hosts-toy2 "$b/ctoy" host "$w/match.omr" "$w/c-hosts-toy2.host.omr" -- \
  "$here/toy2.py" join CODE "$w/match.omr" 1 "$w/c-hosts-toy2.guest.omr"
match toy2-hosts-c "$here/toy2.py" host "$w/match.omr" "$w/toy2-hosts-c.host.omr" -- \
  "$b/ctoy" join CODE "$w/match.omr" 1 "$w/toy2-hosts-c.guest.omr"
match toy2-hosts-plain-toy "$here/toy2.py" host "$w/match.omr" "$w/toy2-hosts-plain-toy.host.omr" -- \
  "$b/toy" join CODE "$w/match.omr" 1 "$w/toy2-hosts-plain-toy.guest.omr"
export TOY2_BUG=1
match c-hosts-broken-toy2 "$b/ctoy" host "$w/match.omr" "$w/c-hosts-broken-toy2.host.omr" -- \
  "$here/toy2.py" join CODE "$w/match.omr" 1 "$w/c-hosts-broken-toy2.guest.omr"
unset TOY2_BUG

echo "== every record against the match played"
for r in "$w"/*-hosts-*.omr; do
  printf '   %-40s ' "$(basename "$r")"
  "$b/omc" diff "$w/match.omr" "$r" | tr '\n' ' ' | sed 's/  */ /g'
  echo
done
