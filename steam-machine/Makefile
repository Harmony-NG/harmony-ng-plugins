CC ?= cc
CFLAGS ?= -O2
WARN = -std=c99 -Wall -Wextra -Werror -Wformat=2
INC = -Ivendor -DCJSON_NESTING_LIMIT=32
SRC = steam_machine.c vendor/cJSON.c
TC_PREFIX ?= mips-buildroot-linux-uclibc-
HUB_CC = $(TC_PREFIX)gcc
.PHONY: all test hub package client clean
all: build/steam_machine
build/steam_machine: $(SRC) vendor/cJSON.h
	mkdir -p build
	$(CC) $(CFLAGS) $(WARN) $(INC) $(SRC) -o $@ -lm
build/test_sim: tests/test_sim.c $(SRC) vendor/cJSON.h
	mkdir -p build
	$(CC) $(CFLAGS) $(WARN) $(INC) tests/test_sim.c vendor/cJSON.c -o $@ -lm
test: all build/test_sim
	./build/test_sim
client:
	TC_PREFIX="$(TC_PREFIX)" ./build-dbclient.sh
hub:
	mkdir -p bin
	printf '#include <features.h>\n' | $(HUB_CC) -dM -E -x c - | grep '__UCLIBC_USE_TIME64__'
	printf '' | $(HUB_CC) -dM -E -x c - | grep '__MIPSEB__'
	$(HUB_CC) -Os $(WARN) $(INC) -ffunction-sections -fdata-sections -Wl,--gc-sections,-z,noexecstack $(SRC) -o bin/steam_machine -lm
	$(TC_PREFIX)strip bin/steam_machine
	$(TC_PREFIX)readelf -h -l -d bin/steam_machine
package: hub
	test -x bin/dbclient
	mkdir -p dist
	tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' -cf - manifest.json bin/steam_machine bin/dbclient LICENSE DROPBEAR-LICENSE THIRD-PARTY-NOTICES.txt README.md | gzip -n -9 > dist/steam-machine-plugin-0.1.1-v4-time64.tar.gz
	test "$$(wc -c < dist/steam-machine-plugin-0.1.1-v4-time64.tar.gz)" -lt 1048576
clean:
	rm -rf build bin dist host-build
