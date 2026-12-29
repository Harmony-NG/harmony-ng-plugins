#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
: "${TC_PREFIX:?Specify absolute MIPS toolchain prefix}"
cd "$ROOT/deps"
echo 'e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81  dropbear-2026.94.tar.bz2' | sha256sum -c -
rm -rf dropbear-2026.94
tar -xjf dropbear-2026.94.tar.bz2
cd dropbear-2026.94
cp "$ROOT/dropbear-localoptions.h" localoptions.h
./configure --host=mips-buildroot-linux-uclibc --prefix=/ --disable-zlib --disable-lastlog --disable-utmp --disable-utmpx --disable-wtmp --disable-wtmpx --disable-loginfunc --enable-bundled-libtom CC="${TC_PREFIX}gcc" AR="${TC_PREFIX}ar" RANLIB="${TC_PREFIX}ranlib" CFLAGS="-Os -ffunction-sections -fdata-sections -fno-strict-overflow" LDFLAGS="-Wl,--gc-sections,-z,noexecstack"
make -j4 PROGRAMS=dbclient MULTI=0
mkdir -p "$ROOT/bin"
cp dbclient "$ROOT/bin/dbclient"
"${TC_PREFIX}strip" "$ROOT/bin/dbclient"
"${TC_PREFIX}readelf" -h -l -d "$ROOT/bin/dbclient"
