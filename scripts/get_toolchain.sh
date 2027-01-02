#!/bin/sh
# The toolchain that scripts/pins.txt names for a platform: get_toolchain.sh <platform> <dir>
# Unpacks it into <dir> unless it is there, and prints the path of its bin folder.
set -eu
pin=$(sh "$(dirname "$0")/pin.sh" "$1")
name=${pin% *} sha=${pin#* } dir=$2
if [ ! -d "$dir/$name" ]; then
    mkdir -p "$dir"
    tmp=$(mktemp -d "$dir/tmp.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    echo "[*] Fetching the toolchain $name..." >&2
    curl -fsSL --retry 5 --retry-all-errors -o "$tmp/archive" \
        "https://toolchains.bootlin.com/downloads/releases/toolchains/${name%%--*}/tarballs/$name.tar.xz"
    echo "$sha  $tmp/archive" | sha256sum -c - >&2
    mkdir "$tmp/unpacked"
    tar -xJf "$tmp/archive" -C "$tmp/unpacked" --strip-components=1
    mv "$tmp/unpacked" "$dir/$name"
fi
echo "$dir/$name/bin"
