#!/usr/bin/env bash
# tests/run_all.sh - build and run the complete test suite.
#
# Usage:  tests/run_all.sh [plain|tsan|asan|valgrind|demo]   (default: plain)
#
#   plain     unit tests (plain + ASan + Valgrind) and the O0..O7 integration
#             suite against ./bin/server
#   tsan      unit tests and the O0..O7 integration suite under ThreadSanitizer
#   asan      unit tests and the O0..O7 integration suite under AddressSanitizer
#   valgrind  unit tests and the O0..O7 integration suite under Valgrind
#   demo      the O0..O7 integration suite under TSan, then ASan, then Valgrind,
#             printing a summary for each (this is what the report's demo shows)
#
# O7_encoding.sh covers opt-in Base64 upload/download together with the raw
# protocol fallback, LIST size, invalid input, oversize, maximum-size and NUL
# byte edge cases.
#
# Every unit test binary and server binary is written into bin/ so `make clean`
# removes them. The script stops at the first failure (`set -e`).
set -euo pipefail

MODE="${1:-plain}"
case "$MODE" in
    plain|tsan|asan|valgrind|demo) ;;
    *) echo "usage: $0 [plain|tsan|asan|valgrind|demo]" >&2; exit 2 ;;
esac

# Always run from the project root, however the script was invoked.
cd "$(cd "$(dirname "$0")/.." && pwd)"
CC=${CC:-gcc}
BIN=bin
mkdir -p "$BIN"

CFLAGS=(-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude)
TSAN=(-fsanitize=thread)
ASAN=(-fsanitize=address)
# Unit tests: keep the original reporting flags (all leak kinds are shown).
VG_UNIT=(valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all)
# Server under Valgrind: a real error or leak must make the server exit nonzero
# so the integration scripts' exit-code checks catch it. --track-fds reports the
# guest's open file descriptors at exit; fd leaks are not heap errors, so suite()
# asserts the "FILE DESCRIPTORS: 3 open (3 std)" line explicitly below.
VG_SRV=(valgrind --leak-check=full --show-leak-kinds=all --track-fds=yes --error-exitcode=99)

need_valgrind() {
    command -v valgrind >/dev/null 2>&1 || { echo "run_all: valgrind not installed" >&2; exit 127; }
}

SUITE_LOGS=""
cleanup_suite_logs() { [ -z "$SUITE_LOGS" ] || rm -rf "$SUITE_LOGS"; }
trap cleanup_suite_logs EXIT

# fd_check_log <logfile> <label>: with --track-fds=yes, Valgrind prints
# "FILE DESCRIPTORS: N open (M std) at exit." for the server. A correct shutdown
# closes the listener, the stop pipe and every client socket, leaving only
# stdin/stdout/stderr (N=M=3). A missing report means the flag did not take effect.
fd_check_log() {
    local log=$1 label=$2 line n total=0 bad=0
    while IFS= read -r line; do
        case "$line" in
            *"FILE DESCRIPTORS:"*)
                total=$((total + 1))
                n=${line#*FILE DESCRIPTORS: }
                n=${n%% *}
                if [ "$n" != 3 ]; then
                    echo "FAIL $label: server left $n open fds at exit, expected 3 (std only): $line"
                    bad=1
                fi
                ;;
        esac
    done < "$log"
    if [ "$total" -eq 0 ]; then
        echo "FAIL $label: no Valgrind 'FILE DESCRIPTORS:' report (is --track-fds=yes active?)"
        bad=1
    fi
    [ "$bad" -eq 0 ]
}

# asan_check_log <logfile> <label>: a clean ASan/LSan run prints no report, so
# the presence of "AddressSanitizer" or "LeakSanitizer" in the captured output
# is the failure (ASAN_OPTIONS=halt_on_error=1 makes it exit nonzero as well).
asan_check_log() {
    local log=$1 label=$2 report
    report=$(grep -E 'ERROR: (Address|Leak)Sanitizer|SUMMARY: (Address|Leak)Sanitizer' \
                  "$log" 2>/dev/null | head -3 || true)
    if [ -n "$report" ]; then
        echo "FAIL $label: AddressSanitizer/LeakSanitizer report:"
        printf '%s\n' "$report"
        return 1
    fi
    return 0
}

# ---- test source lists -------------------------------------------------------
# The Base64 codec has its own unit test; it is also linked into the session and
# server builds below because both encode/decode on the wire.
base64_srcs=(tests/base64_test.c src/base64.c)
net_srcs=(tests/net_test.c src/net.c)
task_srcs=(tests/task_test.c src/task.c src/queue.c)
pqueue_srcs=(tests/pqueue_test.c src/pqueue.c)
users_srcs=(tests/users_test.c src/users.c)
queue_srcs=(tests/queue_test.c src/queue.c)
storage_srcs=(tests/storage_test.c src/storage.c)
worker_srcs=(tests/worker_test.c src/worker.c src/storage.c src/pqueue.c src/task.c src/queue.c)
session_srcs=(tests/session_test.c src/session.c src/worker.c src/storage.c src/pqueue.c src/task.c src/queue.c src/users.c src/net.c src/base64.c)
server_srcs=(src/server.c src/session.c src/worker.c src/storage.c src/pqueue.c src/task.c src/queue.c src/users.c src/net.c src/base64.c)

build() {   # build <out-name> <extra flags...> <sources...>
    local out=$1; shift
    "$CC" "${CFLAGS[@]}" "$@" -o "$BIN/$out"
}

# Current kernels can place TSan's shadow mapping outside the range it expects,
# which makes the process die at startup with "unexpected memory mapping".
# Running TSan binaries with ASLR disabled is the standard workaround; fall back
# to a plain command when setarch is unavailable.
tsan_setarch() {
    command -v setarch >/dev/null 2>&1 &&
        setarch "$(uname -m)" -R true >/dev/null 2>&1
}
run_tsan() {
    if tsan_setarch; then
        setarch "$(uname -m)" -R "$@"
    else
        "$@"
    fi
}
tsan_server_cmd() {
    if tsan_setarch; then
        printf 'setarch %s -R ./%s/server_tsan' "$(uname -m)" "$BIN"
    else
        printf './%s/server_tsan' "$BIN"
    fi
}

unit_asan() {           # ASan build + run
    local name=$1; shift
    local -a srcs=("$@")
    build "${name}_asan" "${ASAN[@]}" "${srcs[@]}"
    ASAN_OPTIONS=halt_on_error=1:detect_leaks=1 "$BIN/${name}_asan"
}

unit_plain() {          # plain build + run, then ASan build + run, then Valgrind
    local name=$1; shift
    local -a srcs=("$@")
    build "$name" "${srcs[@]}"
    "$BIN/$name"
    unit_asan "$name" "${srcs[@]}"
    "${VG_UNIT[@]}" "$BIN/$name"
}

unit_tsan() {           # TSan build + run
    local name=$1; shift
    local -a srcs=("$@")
    build "${name}_tsan" "${TSAN[@]}" "${srcs[@]}"
    run_tsan "$BIN/${name}_tsan"
}

unit_valgrind() {       # plain build + run under Valgrind
    local name=$1; shift
    local -a srcs=("$@")
    build "$name" "${srcs[@]}"
    "${VG_UNIT[@]}" "$BIN/$name"
}

# Register the codec unit test inside run_unit_all so plain, ASan, TSan and
# Valgrind unit runs include it.
run_unit_all() {        # run_unit_all <unit mode function>
    local fn=$1
    "$fn" base64_test    "${base64_srcs[@]}"
    "$fn" net_test       "${net_srcs[@]}"
    "$fn" task_test      "${task_srcs[@]}"
    "$fn" pqueue_test    "${pqueue_srcs[@]}"
    "$fn" users_test     "${users_srcs[@]}"
    "$fn" queue_test     "${queue_srcs[@]}"
    "$fn" storage_test   "${storage_srcs[@]}"
    "$fn" worker_test    "${worker_srcs[@]}"
    "$fn" session_test   "${session_srcs[@]}"
}

suite() {               # suite <server command (may include a valgrind prefix)>
    local srv=$1
    local -a envs=()
    local vg=0 asan=0 capture=0
    case "$srv" in
        *valgrind*) vg=1 ;;
        *asan*) asan=1 ;;
    esac
    if [ "$srv" != "./$BIN/server" ]; then
        # Slow instrumented runs need generous timeouts (see each script's header).
        envs+=(TO=60 XT=60 STALL_XT=90 PROMPT=40 STALL_MAX=60 LOAD_MAX=60 RT=90)
    fi
    if [ "$vg" -eq 1 ] || [ "$asan" -eq 1 ]; then
        capture=1
        [ -z "$SUITE_LOGS" ] || rm -rf "$SUITE_LOGS"
        SUITE_LOGS=$(mktemp -d "${TMPDIR:-/tmp}/run_all_suite.XXXXXX")
    fi
    local t
    # O7, like O0..O5, leaves its server output on the console so suite() can run
    # ASan and Valgrind report checks on it. Do not redirect the server log inside
    # O7 unless you also update the skip/check logic.
    for t in O0_smoke O1_single_client O2_many_client O3_same_user \
             O4_quota_race O5_bad_input O6_shutdown O7_encoding; do
        echo "=== $t ==="
        if [ "$capture" -eq 1 ]; then
            # O0..O5 and O7 leave the sanitizer output on the console; capture it
            # so the expected report can be asserted. O6 redirects server output
            # into its own $TMP/srv.log and asserts there (shutdown_check), so it
            # is skipped.
            env "${envs[@]+"${envs[@]}"}" SRV="$srv" bash "tests/$t.sh" 2>&1 \
                | tee "$SUITE_LOGS/$t.log"
            if [ "$t" != O6_shutdown ]; then
                if [ "$vg" -eq 1 ]; then
                    fd_check_log "$SUITE_LOGS/$t.log" "$t"
                fi
                if [ "$asan" -eq 1 ]; then
                    asan_check_log "$SUITE_LOGS/$t.log" "$t"
                fi
            fi
        else
            env "${envs[@]+"${envs[@]}"}" SRV="$srv" bash "tests/$t.sh"
        fi
    done
}

# ---- dispatch ---------------------------------------------------------------
case "$MODE" in
    plain)
        run_unit_all unit_plain
        build server "${server_srcs[@]}"
        suite "./$BIN/server"
        ;;
    tsan)
        run_unit_all unit_tsan
        build server_tsan "${TSAN[@]}" "${server_srcs[@]}"
        TSAN_OPTIONS=halt_on_error=1 suite "$(tsan_server_cmd)"
        ;;
    asan)
        run_unit_all unit_asan
        build server_asan "${ASAN[@]}" "${server_srcs[@]}"
        ASAN_OPTIONS=halt_on_error=1:detect_leaks=1 suite "./$BIN/server_asan"
        echo "ASAN SUMMARY: no AddressSanitizer or LeakSanitizer reports (halt_on_error=1)"
        ;;
    valgrind)
        need_valgrind
        run_unit_all unit_valgrind
        build server "${server_srcs[@]}"
        suite "${VG_SRV[*]} ./$BIN/server"
        echo "VALGRIND SUMMARY: no errors or leaks; every server closed all non-std fds (3 open (3 std))"
        ;;
    demo)
        need_valgrind
        run_unit_all unit_plain
        build server_tsan "${TSAN[@]}" "${server_srcs[@]}"
        echo "======== TSan integration suite ========"
        TSAN_OPTIONS=halt_on_error=1 suite "$(tsan_server_cmd)"
        echo "TSAN SUMMARY: no ThreadSanitizer reports (halt_on_error=1)"
        build server_asan "${ASAN[@]}" "${server_srcs[@]}"
        echo "======== ASan integration suite ========"
        ASAN_OPTIONS=halt_on_error=1:detect_leaks=1 suite "./$BIN/server_asan"
        echo "ASAN SUMMARY: no AddressSanitizer or LeakSanitizer reports (halt_on_error=1)"
        build server "${server_srcs[@]}"
        echo "======== Valgrind integration suite ========"
        suite "${VG_SRV[*]} ./$BIN/server"
        echo "VALGRIND SUMMARY: no errors or leaks; every server closed all non-std fds (3 open (3 std))"
        ;;
esac

echo "ALL TESTS PASSED ($MODE)"
