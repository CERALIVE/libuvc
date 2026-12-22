#!/usr/bin/env bash
# Exercise the real checker on isolated copies, never the source tree.
set -eu
checker=$PWD/tests/check-controls.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/src" "$tmp/include/libuvc"
cp src/ctrl-gen.{c,py} "$tmp/src/"
cp standard-units.yaml "$tmp/"
header=include/libuvc/libuvc.h
cp "$header" "$tmp/$header"
cd "$tmp"

case $1 in
  stale)
    sed -i '1s/AUTO-GENERATED/STALE/' src/ctrl-gen.c
    expected='stale src/ctrl-gen.c' ;;
  missing_marker)
    sed -i '/end AUTO-GENERATED control accessors/d' "$header"
    expected='invalid control markers' ;;
  *) exit 2 ;;
esac
if result=$(bash "$checker" 2>&1); then
  echo "checker accepted $1" >&2
  exit 1
fi
printf '%s\n' "$result"
grep -Fxq "$expected" <<< "$result"
