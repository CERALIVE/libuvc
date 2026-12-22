#!/usr/bin/env bash
# Run from the repository root. Never overwrite a maintainer's changes.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
header=include/libuvc/libuvc.h

# decl emits a blank separator after every control, including the last.
# The header uses its closing marker in place of that final separator.
if ! awk '
  $0 == "/* AUTO-GENERATED control accessors! Update them with the output of `ctrl-gen.py decl`. */" { start++; first = NR; next }
  $0 == "/* end AUTO-GENERATED control accessors */" { stop++; last = NR; next }
  start && !stop { print }
  END { if (start != 1 || stop != 1 || first >= last) exit 1; print "" }
' "$header" > "$tmp/decl"; then
  echo 'invalid control markers' >&2
  exit 1
fi

compare() {
  python3 src/ctrl-gen.py -i standard-units.yaml "$1" > "$tmp/generated"
  if ! diff -u "$2" "$tmp/generated"; then
    echo "stale $3" >&2
    exit 1
  fi
}
compare def src/ctrl-gen.c src/ctrl-gen.c
compare decl "$tmp/decl" "$header"
compare yaml standard-units.yaml standard-units.yaml
