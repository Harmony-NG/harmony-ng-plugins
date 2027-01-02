#!/bin/sh
# needs_bearssl.sh <plugin>...: succeeds when one of them uses TLS, which its manifest says with
# "requires_libs": ["libbearssl.so.0"]. "all": yes.
cd "$(dirname "$0")/.." || exit 1
for p; do
    [ "$p" != all ] || exit 0
    ! grep -qs '"libbearssl\.so\.0"' "$p/manifest.json" || exit 0
done
exit 1
