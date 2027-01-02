#!/bin/bash
# scripts/plugin_names.sh, and the three scripts that take plugin names: none of them may skip a name
# that is no plugin, or one that they have no line for, and end well. Run from run_host_tests.sh.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
fail=0
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
echo "[*] names of plugins"

# names <expected> <name>...
names() {
    local want="$1" got; shift
    got=$(sh "$ROOT/scripts/plugin_names.sh" "$@" 2>&1) && [ "$got" = "$want" ] && ok "'$*' is '$want'" || bad "'$*': '$got'"
}
names wol wol
names wol wol/
names "wol template roku-ecp" wol/ template roku-ecp/
names all all
names ""

# Each script stops at the platform "none" when it takes the names, so nothing is built or tested here
run() { # <script> <names>
    case "$1" in
        build_and_test.sh) sh "$ROOT/$1" $2 ;;
        build_plugins.sh) PLUGINS="$2" bash "$ROOT/$1" ;;
        run_host_tests.sh) PLUGINS="$2" HOST_GROUP=2 HOST_GROUPS=1 bash "$ROOT/scripts/$1" ;; # there is no group 2 of 1
    esac 2>&1
}
export PLATFORM=none CONTAINER=0
new=$(mktemp -d); trap 'rm -rf "$new"' EXIT
# on a Mac build_and_test.sh goes on in a container: it stops at this docker
mkdir "$new/scripts" "$new/path"
printf '#!/bin/sh\nexit 1\n' > "$new/path/docker"; chmod +x "$new/path/docker"
export PATH="$new/path:$PATH"
for s in build_and_test.sh build_plugins.sh run_host_tests.sh; do
    for n in scripts no-such-plugin ./wol "wol scripts/"; do
        out=$(run "$s" "$n") && bad "$s: '$n' ends well" && continue
        grep -q "there is no plugin" <<< "$out" && ok "$s: '$n' refused" || bad "$s: '$n': $out"
    done
    for n in wol/ "wol template/" all; do
        out=$(run "$s" "$n")
        grep -q "there is no plugin" <<< "$out" && bad "$s: '$n': $out" || ok "$s: '$n' taken"
    done
done
out=$(run build_and_test.sh "")
[ $? = 2 ] && grep -q "^usage" <<< "$out" && ok "build_and_test.sh: no name refused" || bad "build_and_test.sh without a name: $out"

# every plugin of the repository has its lines, or needs none
for p in $(cd "$ROOT" && ls -d */manifest.json */manifest.template.json | sed 's|/.*||'); do names "$p" "$p"; done

# a new plugin, in a copy of what the scripts read. Not a name that an author would take: the copy would
# have its lines
cp "$ROOT/build_and_test.sh" "$ROOT/build_plugins.sh" "$new/"
cp "$ROOT"/scripts/*.sh "$ROOT/scripts/pins.txt" "$new/scripts/"
cp -r "$ROOT/template" "$new/plugin-without-lines"
ROOT=$new
missing() { # <file that the scripts have to name> <when>
    local s out
    for s in build_and_test.sh build_plugins.sh run_host_tests.sh; do
        out=$(run "$s" plugin-without-lines) && bad "$s: a new plugin $2 ends well" && continue
        grep -qF "$1 has no line for plugin-without-lines" <<< "$out" && ok "$s: a new plugin $2: $1 named" || bad "$s: a new plugin $2: $out"
    done
}
missing build_plugins.sh "with the template's manifest"
mv "$new/plugin-without-lines/manifest.template.json" "$new/plugin-without-lines/manifest.json"
missing build_plugins.sh "without lines"
printf '%s\n' "# build_c plugin-without-lines my_device.c my_device" "build_c plugin-without-lines-2 my_device.c my_device" >> "$new/build_plugins.sh"
missing build_plugins.sh "with a comment and the line of another"
echo "build_c plugin-without-lines my_device.c my_device" >> "$new/build_plugins.sh"
missing scripts/run_host_tests.sh "without a test"
cp "$new/scripts/run_host_tests.sh" "$new/before"
for l in "build_tv plugin-without-lines my_device.c test_my_device.py" "PART=keys build_tv plugin-without-lines my_device.c test_my_device.py" "if mine plugin-without-lines; then" "if mine plugin-without-lines:self-check; then"; do
    { cat "$new/before"; echo "$l"; } > "$new/scripts/run_host_tests.sh"
    names plugin-without-lines plugin-without-lines/
done
exit "$fail"
