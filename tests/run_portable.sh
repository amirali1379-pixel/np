#!/usr/bin/env bash
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

PASS=0
FAIL=0
run_step() {
    local name="$1"
    shift
    printf '[ RUN      ] %s\n' "$name"
    if "$@"; then
        printf '[       OK ] %s\n' "$name"
        PASS=$((PASS + 1))
    else
        printf '[  FAILED  ] %s\n' "$name"
        FAIL=$((FAIL + 1))
    fi
}

cd "$ROOT" || exit 2

run_step "GBTR portable wire-format/replay contract" bash -c '
    gcc -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
        -Iinclude/np -Itests/portable \
        tests/portable/gbtr_replay_io.c tests/portable/gbtr_contract_test.c \
        -o "$1/gbtr_contract_test" &&
    "$1/gbtr_contract_test"
' _ "$BUILD_DIR"

run_step "GameBubble MT lane promotion tests" bash -c '
    gcc -I. -Iinclude/np -Inp-c -IQOS-c/qos_engine -IDNSM-C/dns_mux \
        -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
        tests/gamebubble_mt_lane_priority_test.c -o "$1/mt_lane_test" &&
    "$1/mt_lane_test"
' _ "$BUILD_DIR"

run_step "CAKE production arithmetic" bash -c '
    gcc -I. -Iinclude/np -Inp-c -IQOS-c/qos_engine -IDNSM-C/dns_mux \
        -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
        tests/cake_shaper_arithmetic_test.c -o "$1/cake_test" &&
    "$1/cake_test"
' _ "$BUILD_DIR"

run_step "bounded asynchronous DNS hook queue" bash -c '
    gcc -I. -Iinclude/np -Inp-c -IQOS-c/qos_engine -IDNSM-C/dns_mux \
        -std=c11 -O2 -Wall -Wextra -Werror -pedantic -pthread \
        tests/dns_async_hook_latency_test.c -o "$1/dns_async_test" &&
    "$1/dns_async_test"
' _ "$BUILD_DIR"

for test in dns_mux_domain_match dns_mux_persist_time dns_mux_persist_crc; do
    run_step "$test" bash -c '
        gcc -I. -Iinclude/np -Inp-c -IQOS-c/qos_engine -IDNSM-C/dns_mux \
            -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
            "tests/'"$test"'.c" -o "$1/'"$test"'" &&
        "$1/'"$test"'"
    ' _ "$BUILD_DIR"
done

for test in gamebubble_config_validation_test gamebubble_logic3_online_expert_test gamebubble_tcp_rtt_state_test gamebubble_ipv6_flow_key_test gamebubble_ipv6_parser_test gamebubble_qos_np_override_test; do
    run_step "$test" bash -c '
        gcc -I. -Iinclude/np -Inp-c -IQOS-c/qos_engine -IDNSM-C/dns_mux \
            -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
            "tests/'"$test"'.c" -o "$1/'"$test"'" &&
        "$1/'"$test"'"
    ' _ "$BUILD_DIR"
done

run_step "portable Logic 3 replay helper" bash -c '
    gcc -I. -Iinclude/np -Inp-c -IQOS-c/qos_engine -IDNSM-C/dns_mux \
        -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
        tests/gamebubble_logic3_replay_test.c -lm -o "$1/l3_replay" &&
    "$1/l3_replay" --config PacketConfig/np_config.ini --sweep-deadline-k >/dev/null
' _ "$BUILD_DIR"

for test in "$ROOT"/tests/check_*.py; do
    [ -f "$test" ] || continue
    name="$(basename "$test")"
    run_step "$name" python3 "$test"
done

run_step "Python Pattern Memory/Trace suite" python3 -m unittest discover -s tools/tests -p 'test_*.py'

printf '\nPORTABLE TEST SUMMARY: PASS=%d FAIL=%d\n' "$PASS" "$FAIL"
printf 'LOCAL-VERIFY: full MSVC x64 Release DLL link and Windows runtime packet capture remain for final local verification.\n'
[ "$FAIL" -eq 0 ]
