#!/bin/sh
# The BearSSL sources of the commit in scripts/pins.txt: get_bearssl.sh <dir>. Leaves them when they
# are there. Tries again when the server does not answer.
set -eu
dir=${1:?usage: get_bearssl.sh <dir>}
pin=$(sh "$(dirname "$0")/pin.sh" bearssl)
url=${pin% *} commit=${pin#* }
[ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" != "$commit" ] || exit 0
for wait in 5 15 45 last; do
    rm -rf "$dir"
    if git clone -q "$url" "$dir"; then
        git -C "$dir" checkout -q --detach "$commit"
        exit 0
    fi
    [ "$wait" = last ] || sleep "$wait"
done
echo "[!] BearSSL cannot be fetched from $url" >&2
exit 1
