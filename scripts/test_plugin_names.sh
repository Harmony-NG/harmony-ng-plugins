#!/bin/bash
# scripts/plugin_names.sh, and the three scripts that take plugin names: none of them may skip a name
# that is no plugin and end well. Run from run_host_tests.sh.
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
exit "$fail"
