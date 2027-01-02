#!/bin/sh
# plugin_names.sh <name>...: prints the plugins with a space between them, without the slash that the
# shell's completion adds ("wol/"). Fails when a name is no plugin (a folder with a manifest), or has no
# line yet that builds or tests it: the build and the tests would skip it and still end well. "all" stays
# "all".
set -eu
cd "$(dirname "$0")/.."
# has_line <plugin> <file> <pattern>: a line of the file, not a comment, has the pattern
has_line() {
    grep -qE "^[^#]*($3)" "$2" || { echo "[!] $2 has no line for $1 yet: add it (template/README.md, step 4)" >&2; exit 1; }
}
names=
for p; do
    p=${p%/}
    if [ "$p" != all ]; then
        # compared with the list, not looked up: "./wol", and "WOL" on a Mac, are folders too
        ls -d */manifest.json */manifest.template.json 2>/dev/null | sed 's|/.*||' | grep -qxF -e "$p" \
            || { echo "[!] there is no plugin $p" >&2; exit 1; }
        # data only (ps3): packaged without a line, and nothing to test
        if ! grep -qs '"platform": *"any"' "$p/manifest.json"; then
            # the template is only compiled, by its path
            has_line "$p" build_plugins.sh "(build_c|wants) $p[ ;]|PLUGINS_ROOT/$p/"
            has_line "$p" scripts/run_host_tests.sh "(build_tv|mine) $p[ ;:]"
        fi
    fi
    names="${names:+$names }$p"
done
echo "$names"
