#!/bin/sh
# Builds plugins for the Hub and runs their host tests: ./build_and_test.sh <plugin>... (or "all")
# Fetches the toolchain and BearSSL on the first run (scripts/pins.txt), into ~/.cache/harmony-ng-plugins
# or $HARMONY_PLUGINS_CACHE. BearSSL only when one of the plugins uses it.
# The toolchain runs on x86_64 Linux. Anywhere else (a Mac), or with CONTAINER=1, all of it runs in a Docker
# container, which keeps its cache in the volume harmony-ng-plugins.
# PLATFORM=linux-arm64 (see build_plugins.sh): builds for that platform.
set -eu
cd "$(dirname "$0")"
[ $# -gt 0 ] || { echo "usage: $0 <plugin>... (or \"all\")" >&2; exit 2; }
for p; do
    [ "$p" = all ] || [ -d "$p" ] || { echo "[!] there is no plugin $p" >&2; exit 1; }
done
export PLATFORM="${PLATFORM:-v4-time64}"

if [ "${CONTAINER:-0}" = 1 ] || [ "$(uname -sm)" != "Linux x86_64" ]; then
    command -v docker >/dev/null || { echo "[!] This needs Docker: the toolchain runs on x86_64 Linux only" >&2; exit 1; }
    docker build -q --platform linux/amd64 -t harmony-ng-plugins - < scripts/Dockerfile >/dev/null
    exec docker run --rm --init --platform linux/amd64 --user "$(id -u):$(id -g)" -e PLATFORM \
        -v "$PWD:/plugins" -v harmony-ng-plugins:/cache -w /plugins harmony-ng-plugins ./build_and_test.sh "$@"
fi

for tool in curl gcc git openssl python3 xz; do
    command -v $tool >/dev/null || { echo "[!] $tool is missing: install it, or set CONTAINER=1 to use Docker" >&2; exit 1; }
done
cache="${HARMONY_PLUGINS_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/harmony-ng-plugins}"
TOOLCHAIN_BIN=$(sh scripts/get_toolchain.sh "$PLATFORM" "$cache")
export TOOLCHAIN_BIN BEARSSL_DIR="$cache/bearssl" PLUGINS="$*"
if sh scripts/needs_bearssl.sh "$@"; then
    sh scripts/get_bearssl.sh "$BEARSSL_DIR"
fi
bash build_plugins.sh
bash scripts/run_host_tests.sh
