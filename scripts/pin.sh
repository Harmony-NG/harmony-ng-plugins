#!/bin/sh
# pin.sh <name>: its line in scripts/pins.txt, without the name
awk -v name="$1" '$1 == name { $1 = ""; print substr($0, 2); found = 1 } END { exit !found }' "$(dirname "$0")/pins.txt" \
    || { echo "[!] scripts/pins.txt has no $1" >&2; exit 1; }
