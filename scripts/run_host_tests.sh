#!/bin/bash
# Host tests of the plugins (x86 gcc, no Hub needed):
#  - device templates: checked against the Hub's limits, devices/index.json up to date
#  - gen_repository.py: the release every Hub runs at the top level, newer ones in "next"
#  - android-tv key names, app links and generated client certificate (test_android_tv.c)
#  - android-tv against a fake TV over TLS (test_fake_tv.py: holds, releases owed to the TV,
#    stale repeats, errors, a TV that does not ping, lost sessions, the device state reports)
# Needs gcc, python3, openssl, and for plugins with TLS the BearSSL sources in BEARSSL_DIR. Host BearSSL
# is built once into $WORK/bearssl_host. ./build_and_test.sh <plugin> fetches what is missing.
#
# Without settings every test runs, one after the other. CI runs them on several machines at the
# same time: HOST_GROUP=<1..HOST_GROUPS> HOST_GROUPS=<n> runs one group (scripts/host_groups.sh deals
# them by their times in scripts/host_test_times.txt), HOST_GROUP=rust runs only harmony-matter, which
# is in none of the numbered groups. A new test: a build_tv line needs nothing more; any other block
# goes into "if mine <name>; then ... fi" (outside of it, it runs in every group).
# PLUGINS="wol xbox" runs only the tests of these plugins, and the checks that belong to none (CI: the
# plugins a change touches, scripts/changed_plugins.py). Not set, or "all": every plugin.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

HOST_GROUP=${HOST_GROUP-}
HOST_GROUPS=${HOST_GROUPS-}
PLUGINS=$(sh "$ROOT/scripts/plugin_names.sh" ${PLUGINS-all})
export PLUGINS # host_groups.sh deals only the tests of these
case "$HOST_GROUP:$HOST_GROUPS" in
    :|rust:) ;;
    *) sh "$ROOT/scripts/host_groups.sh" "$HOST_GROUPS" "$HOST_GROUP" check ;; # refuses a wrong group
esac
RAN=0
# Does this machine run the test <name>? Counts the ones that it runs.
mine() {
    local g
    case " $PLUGINS " in " all "|*" ${1%%[:/]*} "*) ;; *) return 1 ;; esac
    case "$HOST_GROUP" in
        '') ;;
        rust) [ "$1" = harmony-matter ] || return 1 ;;
        *)  [ "$1" != harmony-matter ] || return 1
            # "if mine" and "mine ||" switch "set -e" off: a failure has to stop the script here
            g=$(sh "$ROOT/scripts/host_groups.sh" "$HOST_GROUPS" "$1") || { echo "[!] no group for $1" >&2; exit 1; }
            [ "$g" = "$HOST_GROUP" ] || return 1 ;;
    esac
    RAN=$((RAN + 1))
}

bash "$ROOT/scripts/test_host_groups.sh"
bash "$ROOT/scripts/test_plugin_names.sh"
echo "[*] which plugins a change needs"
python3 "$ROOT/scripts/test_changed_plugins.py"
echo "[*] device templates (devices/*.json and devices/index.json)"
python3 "$ROOT/scripts/device_templates.py" "$ROOT"
python3 "$ROOT/scripts/test_device_templates.py"
echo "[*] repository.json generator (top level and next releases)"
python3 "$ROOT/scripts/test_gen_repository.py"
bash "$ROOT/scripts/test_publish_index.sh"
python3 "$ROOT/scripts/test_publish_releases.py"
echo "[*] BD Remote plugins (ps3-bd-remote input, ps3 output): one code space"
python3 "$ROOT/scripts/check_bd_plugins.py" "$ROOT"
WORK="${WORK:-$ROOT/build/host_tests}"
mkdir -p "$WORK"
# For the plugins with TLS. harmony-matter does not use it.
LIB=""
if [ "$HOST_GROUP" != rust ] && sh "$ROOT/scripts/needs_bearssl.sh" $PLUGINS; then
    : "${BEARSSL_DIR:?set BEARSSL_DIR to the BearSSL source tree}"
    LIB="$WORK/bearssl_host/libbearssl.a"
fi

if mine jmgo-n3-ultimate; then
    echo "[*] jmgo-n3-ultimate virtual-clock simulation"
    mkdir -p "$ROOT/jmgo-n3-ultimate/build"
    gcc -std=c99 -Wall -Wextra -Werror -I"$ROOT/common" -I"$ROOT/jmgo-n3-ultimate/vendor" "$ROOT/jmgo-n3-ultimate/tests/test_sim.c" -o "$ROOT/jmgo-n3-ultimate/build/test_sim"
    "$ROOT/jmgo-n3-ultimate/build/test_sim"
    timeout 180 python3 "$ROOT/jmgo-n3-ultimate/tests/test_plugin.py"
fi

if mine openwebif; then
    echo "[*] OpenWebif against a simulated receiver"
    gcc -Wall -Werror -I"$ROOT/common" "$ROOT/openwebif/openwebif.c" -o "$WORK/openwebif"
    timeout 30 python3 "$ROOT/openwebif/test.py" "$WORK/openwebif"
fi

if [ -n "$LIB" ] && [ ! "$LIB" -nt "$BEARSSL_DIR/src" ]; then
    echo "[*] Building BearSSL for the host..."
    mkdir -p "$WORK/bearssl_host/o"
    (cd "$BEARSSL_DIR" && find src -name '*.c' -print0 | OUT="$WORK/bearssl_host/o" xargs -0 -n 1 -P "$(nproc)" \
        sh -c 'gcc -O2 -Iinc -Isrc -c "$1" -o "$OUT/$(echo "$1" | tr / _).o"' sh)
    ar rcs "$LIB" "$WORK"/bearssl_host/o/*.o
fi

if mine jmgo-n3-ultimate; then
    E2E="$WORK/jmgo_remote"
    rm -rf "$E2E" && mkdir -p "$E2E"
    gcc -Wall -Wextra -Werror -DATV_DATA_DIR="\"$E2E/data\"" -DATV_STATUS="\"$E2E/status\"" -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/jmgo-n3-ultimate/tests/test_remote.c" "$LIB" -o "$E2E/test_remote"
    gcc -Wall -Wextra -Werror -DJMGO_TEST_PORT_OVERRIDE -DATV_DATA_DIR="\"$E2E/data\"" -DATV_STATUS="\"$E2E/status\"" \
        -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/jmgo-n3-ultimate/jmgo.c" "$ROOT/jmgo-n3-ultimate/remote_worker.c" \
        "$ROOT/jmgo-n3-ultimate/tests/slow_key.c" "$ROOT/jmgo-n3-ultimate/tests/socketpair_ipc.c" "$LIB" \
        -Wl,--wrap=br_rsa_i31_keygen,--wrap=socket,--wrap=bind,--wrap=sendto -o "$E2E/jmgo"
    "$E2E/test_remote" fuzz
    timeout 150 python3 "$ROOT/jmgo-n3-ultimate/tests/test_remote_tls.py" "$E2E/test_remote" "$E2E" "$E2E/jmgo"
fi

if mine android-tv; then
    echo "[*] android-tv self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/android-tv/test_android_tv.c" "$LIB" -o "$WORK/atv_selfcheck"
    "$WORK/atv_selfcheck"

    echo "[*] android-tv fake TV"
    E2E="$WORK/atv_e2e"
    rm -rf "$E2E" && mkdir -p "$E2E"
    gcc -Wall -Werror -DATV_DATA_DIR="\"$E2E/data\"" -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        "$ROOT/android-tv/android_tv.c" "$LIB" -o "$E2E/android_tv"
    timeout 180 python3 "$ROOT/android-tv/test_fake_tv.py" "$E2E/android_tv" "$E2E" || {
        echo "--- plugin log ---"; cat "$E2E/plugin.log"; exit 1; }
fi
if mine android-tv:state; then
    echo "[*] android-tv device state, against a fake TV and a fake Hub"
    E2E="$WORK/atv_state"
    rm -rf "$E2E" && mkdir -p "$E2E"
    gcc -Wall -Werror -DATV_DATA_DIR="\"$E2E/data\"" -I"$BEARSSL_DIR/inc" -I"$ROOT/common" -DHUB_API_PORT=18089 \
        -DINVENTORY_MS=400 -DATV_HEARTBEAT_MS=2000 -DATV_ACTIVE_MS=4000 -DATV_STATE_RETRY_MS=6000 -DATV_STATE_SOON_MS=400 \
        -DATV_STATE_SOON_FOR_MS=3000 -DATV_STATE_REFUSED_MS=1000 -DATV_STATE_STABLE_MS=2000 \
        "$ROOT/android-tv/android_tv.c" "$LIB" -o "$E2E/android_tv"
    timeout 240 python3 "$ROOT/android-tv/test_fake_tv.py" "$E2E/android_tv" "$E2E" state || {
        echo "--- plugin log ---"; cat "$E2E/plugin.log"; exit 1; }
fi

if mine roku-ecp; then
    echo "[*] roku-ecp fake Roku"
    gcc -Wall -Werror "$ROOT/roku-ecp/roku_ecp.c" -o "$WORK/roku_ecp"
    timeout 60 python3 "$ROOT/roku-ecp/test_fake_roku.py" "$WORK/roku_ecp" "$WORK/roku_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/roku_e2e/plugin.log"; exit 1; }
fi

if mine sky-q; then
    echo "[*] sky-q mock box"
    gcc -Wall -Werror -DHUB_API_PORT=18089 -I"$ROOT/common" "$ROOT/sky-q/skyq_plugin.c" "$ROOT/sky-q/skyq_protocol.c" -o "$WORK/skyq"
    timeout 180 python3 "$ROOT/sky-q/tests/mock_skyq.py" "$WORK/skyq" "$WORK/skyq_e2e"
fi

if mine ps5-wake; then
    echo "[*] ps5-wake self-check"
    gcc -Wall -Werror -Wno-unused-function "$ROOT/ps5-wake/test_ps5_wake.c" -o "$WORK/ps5_selfcheck"
    "$WORK/ps5_selfcheck"
    gcc -Wall -Werror "$ROOT/ps5-wake/ps5_page.c" -o "$WORK/ps5_page"
    sh -n "$ROOT/ps5-wake/ps5_wake_helper.sh"
    echo "[*] ps5-wake on-demand fake hub_btstack"
    mkdir -p "$WORK/ps5_e2e"
    gcc -Wall -Werror -DHUB_BTSTACK_SOCK="\"$WORK/ps5_e2e/bt.sock\"" -DHARMONY_SUP="\"$WORK/ps5_e2e/harmony_sup\"" "$ROOT/ps5-wake/ps5_wake.c" -o "$WORK/ps5_wake"
    timeout 60 python3 "$ROOT/ps5-wake/test_ps5_wake_ondemand.py" "$WORK/ps5_wake" "$WORK/ps5_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/ps5_e2e/plugin.log"; exit 1; }
fi

if mine switch2-wake; then
    echo "[*] switch2-wake self-check"
    gcc -Wall -Werror -Wno-unused-function "$ROOT/switch2-wake/test_switch2_wake.c" -o "$WORK/switch2_selfcheck"
    "$WORK/switch2_selfcheck"
    echo "[*] switch2-wake fake hub_btstack"
    mkdir -p "$WORK/switch2_e2e"
    gcc -Wall -Werror -DHUB_BTSTACK_SOCK="\"$WORK/switch2_e2e/bt.sock\"" "$ROOT/switch2-wake/switch2_wake.c" -o "$WORK/switch2_wake"
    timeout 60 python3 "$ROOT/switch2-wake/test_fake_btstack.py" "$WORK/switch2_wake" "$WORK/switch2_e2e"
fi

if mine onkyo-eiscp:self-check; then
    echo "[*] onkyo-eiscp self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/onkyo-eiscp/test_onkyo_eiscp.c" -o "$WORK/onkyo_eiscp_selfcheck"
    "$WORK/onkyo_eiscp_selfcheck"
fi
if mine yamaha-musiccast:self-check; then
    echo "[*] yamaha-musiccast self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/yamaha-musiccast/test_yamaha_musiccast.c" -o "$WORK/yamaha_musiccast_selfcheck"
    "$WORK/yamaha_musiccast_selfcheck"
fi
if mine denon-avr:self-check; then
    echo "[*] denon-avr self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/denon-avr/test_denon_avr.c" -o "$WORK/denon_avr_selfcheck"
    "$WORK/denon_avr_selfcheck"
fi

if mine wol; then
    echo "[*] wol"
    gcc -Wall -Werror -I"$ROOT/common" "$ROOT/wol/wol.c" -o "$WORK/wol"
    timeout 60 python3 "$ROOT/wol/test_wol.py" "$WORK/wol" "$WORK/wol_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/wol_e2e/plugin.log"; exit 1; }
fi

if mine mantelmount-udp; then
    echo "[*] mantelmount-udp against a fake mount"
    gcc -Wall -Werror -I"$ROOT/common" "$ROOT/mantelmount-udp/mantelmount_udp.c" -o "$WORK/mantelmount_udp"
    timeout 60 python3 "$ROOT/mantelmount-udp/test_fake_mount.py" "$WORK/mantelmount_udp" "$WORK/mantelmount_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/mantelmount_e2e/plugin.log"; exit 1; }
fi

# Plugins on common/ against fake devices (scripts/fake_ws.py): build_tv <dir> <source> <test> [cflags]
build_tv() {
    local d=$1 src=$2 t=$3
    shift 3
    mine "$d/$t${PART:+:$PART}" || return 0
    echo "[*] $d against a fake device"
    gcc -Wall -Werror -I"$ROOT/common" ${LIB:+-I"$BEARSSL_DIR/inc"} "$@" "$ROOT/$d/$src" ${LIB:+"$LIB"} -o "$WORK/$d"
    rm -rf "$WORK/${d}_e2e"
    timeout 180 python3 "$ROOT/$d/$t" "$WORK/$d" "$WORK/${d}_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/${d}_e2e/plugin.log"; exit 1; }
}
if mine apple-tv:self-check; then
    echo "[*] apple-tv self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/apple-tv/test_apple_tv.c" "$LIB" -o "$WORK/apple_tv_selfcheck"
    "$WORK/apple_tv_selfcheck"
fi

build_tv apple-tv apple_tv.c test_fake_apple_tv.py
# INVENTORY_MS: a plugin that used it would read the list so often
ATV=(-DHUB_API_PORT=18089 -DINVENTORY_MS=1500 -DREPORT_GAP_MS=500 -DHEARTBEAT_MS=2500)
PART=list build_tv apple-tv apple_tv.c test_hub_list.py "${ATV[@]}"
PART=commands build_tv apple-tv apple_tv.c test_hub_list.py "${ATV[@]}"
ATV=(-DHUB_API_PORT=18089 -DRETRY_UNIT_MS=100 -DLOST_MS=3000 -DSTEADY_MS=4000)
PART=commands build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}"
PART=states build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DQUIET_MS=3000
PART=loss build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DQUIET_MS=3000
PART=waits build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DQUIET_MS=3000
PART=dead build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DQUIET_MS=3000
PART=many build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DQUIET_MS=3000
PART=slow build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DQUIET_MS=3000
PART=missed build_tv apple-tv apple_tv.c test_power.py -DHUB_API_PORT=18089 -DSTEADY_MS=1000
PART=mute build_tv apple-tv apple_tv.c test_power.py -DHUB_API_PORT=18089 -DSTEADY_MS=1000
PART=silent build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DMUTE_UNIT_MS=100
ATV=(-DHUB_API_PORT=18089 -DRETRY_UNIT_MS=100 -DLOST_MS=12000 -DSTEADY_MS=1000 -DQUIET_MS=6000)
PART=numbers255 build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DXID_FIRST=244
PART=numbers65408 build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DXID_FIRST=65397
PART=numbers65535 build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DXID_FIRST=65524
PART=numbers2147483648 build_tv apple-tv apple_tv.c test_power.py "${ATV[@]}" -DXID_FIRST=2147483637
PART=leaks build_tv apple-tv apple_tv.c test_power.py -DHUB_API_PORT=18089 -DRETRY_UNIT_MS=1 -DSTEADY_MS=0
build_tv sony-bravia sony_bravia.c test_fake_bravia.py -DBRAVIA_PORT=18080 -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DBRAVIA_STATE_INTERVAL_MS=1200 -DBRAVIA_OFFLINE_MAX_MS=4000
build_tv sony-audio sony_audio.c test_fake_sony_audio.py -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DPOLL_ACTIVE_MS=300 -DPOLL_IDLE_MS=300 -DMIN_REPORT_GAP_MS=250 -DOFFLINE_RETRY_MS=1500
build_tv sony-bravia-theatre sony_bravia_theatre.c test_fake_quad.py
build_tv fire-tv fire_tv.c test_fake_fire_tv.py -DTV_PORT=18080 -DDIAL_PORT=18009 -DWAKE_WAIT_MS=1500
if mine android-adb:self-check; then
    echo "[*] android-adb self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        "$ROOT/android-adb/test_android_adb.c" "$LIB" -o "$WORK/adb_selfcheck"
    "$WORK/adb_selfcheck" "$WORK/adb_selfcheck_data"
fi
build_tv android-adb android_adb.c test_fake_adb.py -DREPLY_MS=1000 -DRUN_MS=3000 -DPAIR_MS=4000 -DHID_RETRY_MS=2000
TV=(-DIDLE_PING_MS=1500 -DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DPOLL_MS=400 -DPOLL_SILENT_MS=800 -DPOLL_FAST_MS=150
    -DFAST_FOR_MS=2500 -DPOLL_WAIT_MS=500 -DLOOKUP_AGAIN_MS=1500 -DHEARTBEAT_MS=2500 -DHOLD_REPORT_MS=1800 -DSTILL_MS=1000
    -include "$ROOT/samsung-tv/test_net.h")
PART=keys build_tv samsung-tv samsung_tv.c test_fake_samsung.py "${TV[@]}"
PART=state build_tv samsung-tv samsung_tv.c test_fake_samsung.py "${TV[@]}"
build_tv samsung-tv samsung_tv.c test_ip_control.py -DHUB_API_PORT=18089
build_tv samsung-tv samsung_tv.c test_commands.py -DHUB_API_PORT=18089 -DIPC_REST_MS=2000
build_tv samsung-tv samsung_tv.c test_apps.py -DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DPOLL_MS=400 -DHEARTBEAT_MS=2500 -DHOLD_REPORT_MS=1800 \
    -DPOLL_SILENT_MS=800 -DPOLL_FAST_MS=150 -DFAST_FOR_MS=2500 -DREAD_MS=1000 -DREAD_SOON_MS=300 -DLIST_OLD_MS=1500 -DIPC_REST_MS=2000
build_tv samsung-tv samsung_tv.c test_events.py -DHUB_API_PORT=18089 -DHEARTBEAT_MS=60000 -DPOLL_MS=20000 -DPOLL_SILENT_MS=20000 -DPOLL_FAST_MS=500 -DFAST_FOR_MS=15000 -DREAD_MS=60000
build_tv samsung-tv samsung_tv.c test_wake.py -DHUB_API_PORT=18089 -DWAKE_FOR_MS=12000
build_tv samsung-tv samsung_tv.c test_state.py -DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DPOLL_MS=400 -DPOLL_SILENT_MS=800 \
    -DPOLL_FAST_MS=150 -DFAST_FOR_MS=2500 -DPOLL_WAIT_MS=500 -DHEARTBEAT_MS=2500 -DHOLD_REPORT_MS=1800 -DREAD_MS=1000 \
    -DREAD_SOON_MS=300 -DIPC_REST_MS=2000 -DUPNP_SEARCH_MS=1000 '-DSSDP_ADDR="127.0.0.1"' -DSSDP_PORT=19900
BAR=(-DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DREAD_MS=4000 -DREAD_UPNP_MS=800 -DREAD_SOON_MS=300 -DRETRY_MS=300 -DHEARTBEAT_MS=2500
    -DGET_MS=700 -DJUST_ON_MS=1000 -DWAKE_FOR_MS=12000 -DREST_MS=1000 -DSEARCH_MS=1200 -DUPNP_SEARCH_MS=1000 '-DSSDP_ADDR="127.0.0.1"' -DSSDP_PORT=19900
    -DREAD_IPC_MS=700 -DREAD_SLOW_MS=1500 -DREAD_OFF_MS=1200 -DTOKEN_GAP_MS=1000 -DSOUND_KEY_MS=200 -include "$ROOT/samsung-tv/test_net.h")
PART=commands build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
PART=sound build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
PART=state build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
PART=finding build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
build_tv samsung-soundbar samsung_soundbar.c test_ip_control.py "${BAR[@]}"
PART=events build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py -DHUB_API_PORT=18089 -DHEARTBEAT_MS=60000
PART=events build_tv samsung-soundbar samsung_soundbar.c test_ip_control.py -DHUB_API_PORT=18089 -DHEARTBEAT_MS=60000 -DREAD_IPC_MS=60000 -DREAD_SLOW_MS=60000 \
    -DREAD_OFF_MS=60000
build_tv lg-webos lg_webos.c test_fake_lg.py -DIDLE_PING_MS=1500
LG=(-DHUB_API_PORT=18089 -DINVENTORY_MS=60000 -DIDLE_PING_MS=800 -DPONG_MS=1500 -DDOUBT_MS=4000 -DASK_AGAIN_MS=700
    -DHEARTBEAT_MS=2000 -DHOLD_MS=1500 -DOFF_CHECK_MS=700 -DRETRY_UNIT_MS=200 -DSTABLE_MS=1000 -DOTHER_TV_MS=1500)
PART=power build_tv lg-webos lg_webos.c test_state.py "${LG[@]}"
PART=volume build_tv lg-webos lg_webos.c test_state.py "${LG[@]}"
PART=input build_tv lg-webos lg_webos.c test_state.py "${LG[@]}"
PART=together build_tv lg-webos lg_webos.c test_state.py "${LG[@]/PONG_MS=1500/PONG_MS=6000}" -DLATE_MS=500 -DREGISTER_MS=4000
PART=trouble build_tv lg-webos lg_webos.c test_state.py "${LG[@]/INVENTORY_MS=60000/INVENTORY_MS=1000}"
if mine sonos-upnp:self-check; then
    echo "[*] sonos-upnp self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/sonos-upnp/test_sonos_upnp.c" -o "$WORK/sonos_upnp_selfcheck"
    "$WORK/sonos_upnp_selfcheck"
    (cd "$ROOT/sonos-upnp" && python3 -B -m unittest test_browser)
fi
build_tv sonos-upnp sonos_upnp.c test_fake_sonos.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve
build_tv sonos-upnp sonos_upnp.c test_household.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -DSONOS_ADD_TIMEOUT_MS=5000 -DSTEP_TTL_MS=1200
build_tv sonos-upnp sonos_upnp.c test_state.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -DHUB_API_PORT=18089 -DSTATE_POLL_MS=800 -DSTATE_HEARTBEAT_MS=3000 \
    -DINVENTORY_MS=1500
build_tv sonos-upnp sonos_upnp.c test_now_playing.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -DHUB_API_PORT=18090 -DSTATE_POLL_MS=800 -DSTATE_HEARTBEAT_MS=3000 \
    -DINVENTORY_MS=1500
build_tv music-assistant music_assistant.c test_fake_ma.py -DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000 \
    -DRETRY_MS=500 -DJOB_TTL_MS=2500 -DRESULT_TIMEOUT_MS=1500 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve
KODI=(-DHUB_API_PORT=18091 -DINVENTORY_MS=1000 -DGRACE_MS=3000 -DLEAVING_MS=2000 -DSILENT_MS=1500 -DPONG_MS=700 -DANSWER_MS=1500
    -DCONNECT_MS=1500 -DSTABLE_MS=2000 -DRETRY_MS=200,400,800 -DEAGER_MS=200 -DEAGER_FOR_MS=2500 -DSTOP_MS=500 -DSTARTING_MS=2500 -DREAD_PLAYER_MS=3000 -DREAD_WIND_MS=600
    -DLOADING_MS=4000 -DREPORT_MS=300 -DHEARTBEAT_MS=2000 -DPAIR_MS=4000 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
if mine kodi:self-check; then
    echo "[*] kodi self-check"
    gcc -Wall -Werror -Wno-unused-function -g -fsanitize=address,undefined -fno-sanitize-recover=all -I"$BEARSSL_DIR/inc" \
        -I"$ROOT/common" "$ROOT/kodi/test_kodi.c" "$LIB" -o "$WORK/kodi_selfcheck"
    (cd "$WORK" && ./kodi_selfcheck)
fi
PART=state build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=keys build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=scroll build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=sound build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=saver build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=joins build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=loading build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=config build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]/-DINVENTORY_MS=1000/-DINVENTORY_MS=60000}"
PART=shutdown build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]/-DREPORT_MS=300/-DREPORT_MS=2000}" -DREPORT_SOON_MS=1100 \
    -DSHUTDOWN_MS=2000 -DCHECK_MS=1000 -DSLOW_MS=2000 -DBACK_MS=1500 -include "$ROOT/kodi/test_net.h"
PART=wakes build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]/-DREPORT_MS=300/-DREPORT_MS=2000}" -DREPORT_SOON_MS=1100 \
    -DSHUTDOWN_MS=2000 -DCHECK_MS=1000 -DBACK_MS=1500 -include "$ROOT/kodi/test_net.h"
PART=slow build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]/-DREPORT_MS=300/-DREPORT_MS=2000}" -DREPORT_SOON_MS=1100 \
    -DSHUTDOWN_MS=2000 -DCHECK_MS=1000 -DBACK_MS=1500 -DSLOW_MS=6000 -DRECHECK_MS=1000 -include "$ROOT/kodi/test_net.h"
PART=races build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=leaving build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=outages build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}"
PART=retry build_tv kodi kodi.c test_fake_kodi.py "${KODI[@]}" -include "$ROOT/kodi/test_tries.h"
ROON=(-DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000 -DRETRY_MS=500 -DJOB_TTL_MS=2500
    -DANSWER_MS=1500 -DQUIET_MS=2500 -DPAIR_MS=4000 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve)
PART=keys build_tv roon roon.c test_fake_roon.py "${ROON[@]}"
PART=app build_tv roon roon.c test_fake_roon.py "${ROON[@]}"
LYRION=(-DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000 -DRETRY_MS=500 -DJOB_TTL_MS=2500
    -DANSWER_MS=1500 -DTELL_S=1 -DPAIR_MS=4000 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve)
PART=keys build_tv lyrion lyrion.c test_fake_lyrion.py "${LYRION[@]}"
PART=app build_tv lyrion lyrion.c test_fake_lyrion.py "${LYRION[@]}"
PART=outages build_tv lyrion lyrion.c test_fake_lyrion.py "${LYRION[@]}"
SPOTIFY=(-DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000 -DRETRY_MS=500 -DJOB_TTL_MS=2500
    -DANSWER_MS=2500 -DPAIR_MS=6000 -DPOLL_APP_MS=500 -DPOLL_PLAY_MS=1500 -DPOLL_IDLE_MS=4000 -DMISSING_MS=800
    -DSETTLE_MS=200 -DSETTLED_MS=900 -DBREAK_MS=3000 -DQUOTA_MS=3000 -DASKED_MAX_MS=8000 -DTOGGLE_OLD_MS=1000 -DKEEP_MS=1500 -DKEY_MS=2000 -DAPP_MS=1500 -DACT_LOOK_MS=500
    -DACT_POLL_MS=700 -DACT_IDLE_MS=60000 -DQUEUE_MS=100 -DDAY_MAX=200 '-DHUB_FETCH="./hub_fetch"')
PART=sign build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=keys build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=speakers build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=app build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=queue build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=budget build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=trouble build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=day build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
PART=late build_tv spotify spotify.c test_fake_spotify.py "${SPOTIFY[@]}"
WLED=(-g -fsanitize=address,undefined -Wextra -DHUB_API_PORT=18091 -DINVENTORY_MS=60000 -DHEARTBEAT_MS=2000 -DRETRY_MS=200 -DRETRY_MAX_MS=800
    -DPING_MS=800 -DPING_WAIT_MS=600 -DJOB_TTL_MS=1500 -DREPLY_MS=2000 -DAWAY_MS=1000
    -DQUIET_MS=300 -DPRESETS_MS=400 -DFIRST_MS=500 -DHOLD_MS=1500 -DLIST_MS=700 -DLIST_QUIET_MS=250 -DFLAGS_MS=500 -DSOON_MS=100 -DSTEADY_MS=500 -DIDLE_MS=4000 -DSTATE_OLD_MS=2000 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve)
PART=commands build_tv wled wled.c test_fake_wled.py "${WLED[@]}"
PART=colours build_tv wled wled.c test_fake_wled.py "${WLED[@]}"
PART=outages build_tv wled wled.c test_fake_wled.py "${WLED[@]}"
PART=waiting build_tv wled wled.c test_fake_wled.py "${WLED[@]}"
PART=firmware build_tv wled wled.c test_fake_wled.py "${WLED[@]}"
PART=rules build_tv wled wled.c test_fake_wled.py "${WLED[@]}"
if mine weather; then
    echo "[*] weather against a fake Open-Meteo"
    "$ROOT/weather/run_tests.sh" "$WORK/weather_e2e"
fi
if mine ps5-remote; then
    echo "[*] ps5-remote self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        "$ROOT/ps5-remote/test_ps5_remote.c" "$LIB" -o "$WORK/ps5_remote_selfcheck"
    "$WORK/ps5_remote_selfcheck"
    echo "[*] ps5-remote fake PS5"
    E2E_PS5="$WORK/ps5_remote_e2e"
    rm -rf "$E2E_PS5" && mkdir -p "$E2E_PS5"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        -DPS5_DISCOVERY_PORT=29302 -DPS5_SESSION_PORT=29295 -DPS5_STREAM_PORT=29296 \
        -DPS5_REGIST_SETTLE_MS=10 -DPS5_WAKE_POLL_MS=80 -DPS5_WAKE_TIMEOUT_MS=3000 -DPS5_INTER_REPEAT_MS=40 \
        "$ROOT/ps5-remote/ps5_remote.c" "$LIB" -o "$E2E_PS5/ps5_remote"
    timeout 60 python3 "$ROOT/ps5-remote/test_fake_ps5.py" "$E2E_PS5/ps5_remote" "$E2E_PS5" || {
        echo "--- plugin log ---"; cat "$E2E_PS5/plugin.log"; exit 1; }
fi
if mine ps5-ava; then
    echo "[*] ps5-ava self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" -I"$ROOT/ps5-ava" \
        "$ROOT/ps5-ava/test_ps5_ava.c" "$ROOT/ps5-ava/third_party/monocypher/monocypher.c" -o "$WORK/ps5_ava_selfcheck"
    "$WORK/ps5_ava_selfcheck"
    echo "[*] ps5-ava fake PS5"
    E2E_PS5_AVA="$WORK/ps5_ava_e2e"
    rm -rf "$E2E_PS5_AVA" && mkdir -p "$E2E_PS5_AVA"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" -I"$ROOT/ps5-ava" \
        "$ROOT/ps5-ava/ps5_ava.c" "$ROOT/ps5-ava/third_party/monocypher/monocypher.c" -o "$E2E_PS5_AVA/ps5_ava"
    timeout 60 python3 "$ROOT/ps5-ava/test_fake_ps5_ava.py" "$E2E_PS5_AVA/ps5_ava" "$E2E_PS5_AVA" || {
        echo "--- plugin log ---"; cat "$E2E_PS5_AVA/plugin.log"; exit 1; }
fi
if mine template:fake-hub; then
    echo "[*] the fake Hub finds the rules that a plugin breaks"
    timeout 120 python3 "$ROOT/scripts/test_fake_hub.py"
fi
# With the sanitizers: the fake Hub also sends broken messages
build_tv template my_plugin.c test_my_plugin.py -DBURST_MS=3000 -g -fsanitize=address,undefined -fno-sanitize-recover=all
build_tv onkyo-eiscp onkyo_eiscp.c test_fake_onkyo.py
build_tv oppo-bluray oppo_bluray.c test_fake_oppo.py -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DKEEPALIVE_INTERVAL_MS=2000 -DPROBE_RETRY_MS=400 -DPROBE_RETRY_MAX_MS=1500 -DEVENT_ASK_MS=300 -DEVENT_REPORT_MS=800
build_tv wiim wiim.c test_fake_wiim.py -DHUB_API_PORT=18089 -DINVENTORY_MS=1500 -DSTATE_POLL_MS=700 \
    -DHEARTBEAT_MS=4000 -DOFFLINE_POLL_MS=5000 -DOFFLINE_FAST_MS=1000 -DRETRY_MS=300 -DWIIM_TIMEOUT_MS=800 \
    -DSOURCE_GAP_MS=1000 -DFAIL_FAST_MS=1500 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve
EVERSOLO=(-DHUB_API_PORT=18089 -DINVENTORY_MS=1500 -DSTATE_POLL_MS=700
    -DINPUT_POLL_MS=5000 -DHEARTBEAT_MS=4000 -DOFFLINE_POLL_MS=1000 -DOFFLINE_FAST_MS=1000 -DRETRY_MS=300 -DIDLE_MS=1500
    -DWAKE_MS=6000 -DFAIL_FAST_MS=1000 -DANSWER_MS=800 -DSEEK_MS=500 -DEV_WOL_PORT=19009 '-DEV_BCAST="127.0.0.2"'
    -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve)
PART=keys build_tv eversolo eversolo.c test_fake_eversolo.py "${EVERSOLO[@]}"
PART=song build_tv eversolo eversolo.c test_fake_eversolo.py "${EVERSOLO[@]}"
build_tv yamaha-musiccast yamaha_musiccast.c test_fake_yamaha.py -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DREPORT_MIN_GAP_MS=200 -DPOLL_ACTIVE_MS=30000 -DPOLL_IDLE_MS=30000 -DOFFLINE_RETRY_MS=1500
build_tv denon-avr denon_avr.c test_fake_denon.py -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DREPORT_MIN_GAP_MS=200 -DREPORT_SETTLE_MS=50 -DHTTP_POLL_ACTIVE_MS=300 -DHTTP_POLL_IDLE_MS=1000 -DCMD_ONLY_IDLE_MS=400
EPSON=(-DHUB_API_PORT=18089 -DINVENTORY_MS=300 -DPOLL_MS=600 -DBURST_POLL_MS=250 -DBURST_MS=3000 -DREPORT_GAP_MS=150
    -DSTILL_MS=400 -DCOOL_WAIT_MS=8000 -DHEARTBEAT_MS=2500 -DESCVP_PORT=19629 -DWEB_PORT=19080
    '-DEP_WOL_BCAST="127.0.0.1"' -DEP_WOL_PORT=19009 -DWAKE_WAIT_MS=6000 -DWAKE_RETRY_MS=400 -DCMD_HOLD_MS=1000)
build_tv epson-projector epson_projector.c test_fake_epson.py "${EPSON[@]}" -DADHOC_IDLE_MS=1500
build_tv epson-projector epson_projector.c test_fake_epson_web.py "${EPSON[@]}" -DADHOC_IDLE_MS=1500
build_tv epson-projector epson_projector.c test_fake_epson_rules.py "${EPSON[@]}" -DADHOC_IDLE_MS=1500
if mine jblav; then
    echo "[*] jblav against a fake device"
    mkdir -p /tmp/plugins
    gcc -Wall -Werror -I"$ROOT/common" -I"$ROOT/jblav/src" -DHUB_API_PORT=26120 -DCONNECT_RETRY_MS=300 -DIDLE_CLOSE_MS=1500 -DCMD_WAIT_MS=2500 -DPAIR_WAIT_MS=1500 -DREPORT_GAP_MS=120 -DREPORT_SETTLE_MS=40 -DPOLL_MS=400 -DSEND_GAP_MS=100 -DCONNECT_GAP_MS=300 -DHEALTHY_MS=3000 -DHNG_TEST_WAKE_PORT=26122 "$ROOT/jblav/src/jblav.c" -o "$WORK/jblav"
    gcc -Wall -Werror -I"$ROOT/common" -I"$ROOT/jblav/src" -DHUB_API_PORT=26121 -DHNG_TEST_WAKE_PORT=26122 "$ROOT/jblav/src/jblav.c" -o "$WORK/jblav_real"
    for t in test_jblav.py test_limits.py; do
        for m in "whole 0" "bytes 50"; do
            rm -rf "$WORK/jblav_e2e" "$WORK/jblav_e2e"_*
            FAKE_CHUNK="${m% *}" FAKE_TERMINATOR_DELAY_MS="${m#* }" PLUGINS_ROOT="$ROOT" PYTHONDONTWRITEBYTECODE=1 HNG_REAL_BIN="$WORK/jblav_real" \
                timeout 600 python3 "$ROOT/jblav/tests/$t" "$WORK/jblav" "$WORK/jblav_e2e" || { echo "[!] jblav: $t failed ($m)"; exit 1; }
        done
    done
fi

if mine epson-projector:review; then
    echo "[*] epson-projector review points against a fake device"
    gcc -Wall -Werror -I"$ROOT/common" -I"$BEARSSL_DIR/inc" "${EPSON[@]}" -DADHOC_IDLE_MS=20000 "$ROOT/epson-projector/epson_projector.c" "$LIB" -o "$WORK/epson-projector_long"
    rm -rf "$WORK/epson-projector_review"
    timeout 400 python3 "$ROOT/epson-projector/test_fake_epson_review.py" "$WORK/epson-projector_long" "$WORK/epson-projector_review" || {
        echo "--- plugin logs ---"; tail -n 60 "$WORK"/epson-projector_review/*/plugin.log 2>/dev/null; exit 1; }
fi
if mine epson-projector:round2; then
    echo "[*] epson-projector second review points and the command matrix against a fake device"
    gcc -Wall -Werror -I"$ROOT/common" -I"$BEARSSL_DIR/inc" "${EPSON[@]}" -DADHOC_IDLE_MS=20000 "$ROOT/epson-projector/epson_projector.c" "$LIB" -o "$WORK/epson-projector_long2"
    rm -rf "$WORK/epson-projector_round2"
    timeout 400 python3 "$ROOT/epson-projector/test_fake_epson_round2.py" "$WORK/epson-projector_long2" "$WORK/epson-projector_round2" || {
        echo "--- plugin logs ---"; tail -n 60 "$WORK"/epson-projector_round2/*/plugin.log 2>/dev/null; exit 1; }
fi
if mine xbox; then
    echo "[*] xbox self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/xbox/test_xbox.c" "$LIB" -o "$WORK/xbox_selfcheck"
    "$WORK/xbox_selfcheck"
    gcc -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" \
        -I"$ROOT/common" "$ROOT/xbox/test_xbox.c" "$LIB" -o "$WORK/xbox_selfcheck_asan"
    "$WORK/xbox_selfcheck_asan"
    echo "[*] xbox against fake consoles"
    E2E_XBOX="$WORK/xbox_e2e"
    rm -rf "$E2E_XBOX" && mkdir -p "$E2E_XBOX"
    # With the sanitizers: the consoles also send malformed packets
    gcc -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Werror -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        -include "$ROOT/xbox/test_net.h" "$ROOT/xbox/xbox.c" "$LIB" -o "$E2E_XBOX/xbox"
    timeout 120 python3 "$ROOT/xbox/test_fake_xbox.py" "$E2E_XBOX/xbox" "$E2E_XBOX"
fi
if mine hdmi-cec; then
    echo "[*] hdmi-cec against a fake HDMI-CEC bus"
    rm -rf "$WORK/hdmi_cec_e2e" && mkdir -p "$WORK/hdmi_cec_e2e"
    gcc -Wall -Werror -DHUB_API_PORT=18091 -I"$ROOT/common" "$ROOT/hdmi-cec/hdmi_cec.c" -o "$WORK/hdmi_cec"
    timeout 120 python3 "$ROOT/hdmi-cec/test_fake_cec.py" "$WORK/hdmi_cec" "$WORK/hdmi_cec_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/hdmi_cec_e2e/plugin.log"; exit 1; }
fi
if mine harmony-matter; then
    if command -v cargo >/dev/null 2>&1; then
        echo "[*] harmony-matter unit tests"
        export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$ROOT/build/harmony-matter}"
        (cd "$ROOT/harmony-matter" && cargo test --locked --quiet && cargo build --locked --quiet)
        echo "[*] harmony-matter against a fake Hub"
        rm -rf "$WORK/harmony_matter_e2e" && mkdir -p "$WORK/harmony_matter_e2e"
        timeout 90 python3 "$ROOT/harmony-matter/test_fake_hub.py" "$CARGO_TARGET_DIR/debug/harmony-matter" "$WORK/harmony_matter_e2e" || {
            echo "--- plugin log ---"; cat "$WORK/harmony_matter_e2e/plugin.log"; exit 1; }
    elif [ -n "${CI:-}" ]; then
        echo "[!] harmony-matter: cargo is missing" >&2; exit 1
    else
        echo "[-] harmony-matter tests left out: cargo is not installed"
    fi
fi

if mine hdfury; then
    echo "[*] hdfury against a fake device"
    started=$SECONDS
    mkdir -p /tmp/plugins
    gcc -Wall -Werror -I"$ROOT/common" -I"$ROOT/hdfury/src" -DHUB_API_PORT=26740 -DCONNECT_RETRY_MS=300 -DIDLE_CLOSE_MS=1500 -DCMD_WAIT_MS=2500 -DPAIR_WAIT_MS=1500 -DREPORT_GAP_MS=120 -DREPORT_SETTLE_MS=40 -DPOLL_MS=400 -DSEND_GAP_MS=100 -DCONNECT_GAP_MS=300 -DHEALTHY_MS=3000 "$ROOT/hdfury/src/hdfury.c" -o "$WORK/hdfury"
    gcc -Wall -Werror -I"$ROOT/common" -I"$ROOT/hdfury/src" -DHUB_API_PORT=26741 "$ROOT/hdfury/src/hdfury.c" -o "$WORK/hdfury_real"
    for t in test_fake_hdfury.py test_fault_hdfury.py test_order_hdfury.py test_pacing_hdfury.py; do
        for m in "whole 0" "bytes 50"; do
            rm -rf "$WORK/hdfury_e2e" "$WORK/hdfury_e2e"_*
            FAKE_CHUNK="${m% *}" FAKE_TERMINATOR_DELAY_MS="${m#* }" PLUGINS_ROOT="$ROOT" PYTHONDONTWRITEBYTECODE=1 HNG_REAL_BIN="$WORK/hdfury_real" \
                timeout 600 python3 "$ROOT/hdfury/tests/$t" "$WORK/hdfury" "$WORK/hdfury_e2e" || { echo "[!] hdfury: $t failed ($m)"; exit 1; }
        done
    done
    echo "[*] hdfury: host tests took $((SECONDS - started)) s"
fi

# a plugin can be without a test (ps3: data only)
[ "$RAN" -gt 0 ] || [ "$PLUGINS" != all ] || { echo "[!] group $HOST_GROUP of $HOST_GROUPS has no test" >&2; exit 1; }
echo "[+] Host tests passed ($RAN)"
