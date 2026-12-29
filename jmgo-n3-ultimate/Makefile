CC ?= cc
CFLAGS ?= -O2
WARN = -std=c99 -Wall -Wextra -Werror -Wformat=2
SRC = jmgo.c vendor/cJSON.c
INC = -Ivendor -DCJSON_NESTING_LIMIT=32
TC_PREFIX ?= mips-buildroot-linux-uclibc-
HUB_CC = $(TC_PREFIX)gcc
.PHONY: all test test-socket hub package clean
all: build/jmgo
build/jmgo: $(SRC) vendor/cJSON.h
	mkdir -p build
	$(CC) $(CFLAGS) $(WARN) $(INC) $(SRC) -o $@ -lm
build/test_sim: tests/test_sim.c $(SRC) vendor/cJSON.h vendor/ble_adv_payload.h
	mkdir -p build
	$(CC) $(CFLAGS) $(WARN) $(INC) tests/test_sim.c vendor/cJSON.c -o $@ -lm
test: build/jmgo build/test_sim
	./build/test_sim
test-socket: build/jmgo
	python3 tests/test_plugin.py
hub:
	mkdir -p bin
	printf '#include <features.h>\n' | $(HUB_CC) -dM -E -x c - | grep '__UCLIBC_USE_TIME64__'
	printf '' | $(HUB_CC) -dM -E -x c - | grep '__MIPSEB__'
	$(HUB_CC) -Os $(WARN) $(INC) -ffunction-sections -fdata-sections -Wl,--gc-sections,-z,noexecstack $(SRC) -o bin/jmgo -lm
	$(TC_PREFIX)strip bin/jmgo
	$(TC_PREFIX)readelf -h -A -l -d bin/jmgo
package: hub
	mkdir -p dist
	tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' -cf - manifest.json bin/jmgo LICENSE THIRD-PARTY-NOTICES.txt | gzip -n -9 > dist/jmgo-n3-ultimate-plugin-v4-time64.tar.gz
	test "$$(wc -c < dist/jmgo-n3-ultimate-plugin-v4-time64.tar.gz)" -lt 1048576
clean:
	rm -rf build bin dist
