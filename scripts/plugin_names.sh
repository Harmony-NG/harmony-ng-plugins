#!/bin/sh
# plugin_names.sh <name>...: prints the plugins with a space between them, without the slash that the
# shell's completion adds ("wol/"). Fails when a name is no plugin (a folder with a manifest): the build
# and the tests would skip it and still end well. "all" stays "all".
set -eu
cd "$(dirname "$0")/.."
names=
for p; do
    p=${p%/}
    # compared with the list, not looked up: "./wol", and "WOL" on a Mac, are folders too
    [ "$p" = all ] || ls -d */manifest.json */manifest.template.json | sed 's|/.*||' | grep -qxF -e "$p" \
        || { echo "[!] there is no plugin $p" >&2; exit 1; }
    names="${names:+$names }$p"
done
echo "$names"
