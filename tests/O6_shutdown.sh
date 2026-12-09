#!/bin/bash
# tests/06_shutdown.sh - graceful shutdown: SIGINT (and SIGTERM) in every situation the server can be in
# Usage (project root, after building bin/server):  tests/06_shutdown.sh
# Env overrides: PORT (5606), SRV (./bin/server, may be a wrapper), PROMPT (3 s: bound for an idle shutdown),
#                STALL_MAX (15 s: bound when a client is stalled mid-upload), LOAD_MAX (15 s: bound under load),
#                RT (30 s: reader timeout for client connections), M (8 load clients, 1..8),
#                DELAYS ("0.02 0.05 0.1 0.2 0.4": seconds between starting the load and sending SIGINT),
#                FLOOD (80 connections for the full-queue case; must exceed the 64-slot client queue)
#                Under TSan/Valgrind use e.g. PROMPT=40 STALL_MAX=60 LOAD_MAX=60 RT=90
#
# What must hold after SIGINT, whatever the server was doing:
#   - the process exits by itself, within a bound, with exit code 0 (so no sanitizer/valgrind error either)
#   - every client connection is closed by the server (none left hanging)
#   - no ~ temp file is left; every file on disk is complete; every upload that was acknowledged is on disk
#   - the listening socket is closed, and a new server can start on the same port
#   - what was uploaded before the shutdown is still there after a restart, with quota accounting rebuilt
export LC_ALL=C
PORT=${PORT:-5606}
SRV=${SRV:-./bin/server}
PROMPT=${PROMPT:-3}
STALL_MAX=${STALL_MAX:-15}
LOAD_MAX=${LOAD_MAX:-15}
RT=${RT:-30}
M=${M:-8}
DELAYS=${DELAYS:-"0.02 0.05 0.1 0.2 0.4"}
FLOOD=${FLOOD:-80}
QUOTA=1048576
LET=fghijklm        # one data letter per load client; none of them occurs in "OK bye" or digits
fail=0
PID=""
ELAPSED=0
EXIT_RC=""
TOTAL_CUT=0
TOTAL_ACK=0
TMP=$(mktemp -d)

cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; rm -rf "$TMP"; }
trap cleanup EXIT

if [ "$M" -lt 1 ] || [ "$M" -gt 8 ]; then echo "M must be between 1 and 8"; exit 2; fi

check() {   # name expected actual
    if [ "$2" = "$3" ]; then echo "PASS $1"
    else
        echo "FAIL $1"
        echo "  expected: $(printf '%q' "$2")"
        echo "  actual:   $(printf '%q' "$3")"
        fail=1
    fi
}

# talk <payload>: short text session on a fresh connection, reads until the server closes it
talk() {
    exec 3<>/dev/tcp/127.0.0.1/$PORT || return 1
    printf '%s' "$1" >&3
    timeout 10 cat <&3
    exec 3>&-
}

# exchange <reqfile>: send the file, read the reply into $TMP/out. Status: 0 = server closed, 124 = still open after $RT s
exchange() {
    local r rc
    exec 3<>/dev/tcp/127.0.0.1/$PORT || return 125
    timeout "$RT" cat <&3 > "$TMP/out" & r=$!
    cat "$1" >&3 2>/dev/null
    wait $r; rc=$?
    exec 3>&-
    return $rc
}

wait_for_text() {   # wait_for_text <file> <exact line>: up to 20 s
    local w
    for ((w = 0; w < 400; w++)); do
        grep -qx "$2" "$1" 2>/dev/null && return 0
        sleep 0.05
    done
    return 1
}

start_server() {   # start_server <client threads> <workers> [keep]   (keep = do not wipe storage/)
    local i
    [ "${3:-}" = keep ] || rm -rf storage
    : > "$TMP/srv.log"
    $SRV $PORT "$1" "$2" >> "$TMP/srv.log" 2>&1 & PID=$!
    for i in $(seq 300); do
        (exec 9<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break
        kill -0 $PID 2>/dev/null || break
        sleep 0.1
    done
    if ! kill -0 $PID 2>/dev/null; then
        echo "FAIL server did not start"; fail=1; PID=""; return 1
    fi
    return 0
}

# stop_server <signal name> <max seconds> [twice]: sets ELAPSED (ms) and EXIT_RC; returns 1 if it had to be killed
stop_server() {
    local sig=$1 max=$2 t0 t1 i
    t0=$(date +%s%N)
    kill -"$sig" "$PID" 2>/dev/null
    [ "${3:-}" = twice ] && kill -"$sig" "$PID" 2>/dev/null
    for ((i = 0; i < max * 20; i++)); do
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.05
    done
    t1=$(date +%s%N)
    ELAPSED=$(( (t1 - t0) / 1000000 ))
    if kill -0 "$PID" 2>/dev/null; then
        EXIT_RC=hang
        kill -9 "$PID" 2>/dev/null; wait "$PID" 2>/dev/null; PID=""
        return 1
    fi
    wait "$PID"; EXIT_RC=$?; PID=""
    return 0
}

# shutdown_check <name> <signal> <max seconds> [twice]
shutdown_check() {
    if stop_server "$2" "$3" "${4:-}"; then
        echo "info: $1: the server exited after $ELAPSED ms"
        check "$1: exit code 0" 0 "$EXIT_RC"
        case "$SRV" in
            *valgrind*)
                local fds
                fds=$(grep -o 'FILE DESCRIPTORS: [0-9][0-9]* open ([0-9][0-9]* std)' \
                            "$TMP/srv.log" 2>/dev/null | tail -1 || true)
                check "$1: closed all non-std fds" \
                      "FILE DESCRIPTORS: 3 open (3 std)" "$fds"
                ;;
        esac
    else
        echo "FAIL $1: the server was still running ${3}s after SIG$2 (killed with -9)"
        fail=1
    fi
    check "$1: no sanitizer report, assert or crash in the server output" "" \
          "$(grep -E 'ThreadSanitizer|AddressSanitizer|LeakSanitizer|Assertion|Segmentation' "$TMP/srv.log" | head -3)"
}

# 0 or 1 = the server closed the connection (1 = cat saw a reset, normal when unread data was pending); 124 = left open
closed_ok() { [ "$1" = 0 ] || [ "$1" = 1 ]; }

# =====================================================================================================
# S-IDLE: idle connections, some held by client threads, some still waiting in the client queue
# =====================================================================================================
scenario_idle() {
    local fd rc bad="" rp=()
    echo "--- idle connections at SIGINT (2 client threads, 6 connections)"
    start_server 2 2 || return
    talk $'SIGNUP idler pw12345\nQUIT\n' > /dev/null
    for fd in 10 11 12 13 14 15; do
        eval "exec $fd<>/dev/tcp/127.0.0.1/$PORT"
        timeout "$RT" cat <&"$fd" > "$TMP/idle.$fd" & rp[fd]=$!
        if [ "$fd" = 10 ]; then          # first connection logs in, so it is the one a thread is serving
            printf 'LOGIN idler pw12345\n' >&10
            wait_for_text "$TMP/idle.10" "OK logged in"
            check "I0 the first connection is logged in" 0 $?
        fi
    done
    sleep 0.5       # 2 connections are held by threads, 4 sit in the client queue
    shutdown_check "I1 idle shutdown" INT "$PROMPT"
    for fd in 10 11 12 13 14 15; do
        wait "${rp[fd]}"; rc=$?
        closed_ok $rc || bad+="fd$fd:status$rc "
    done
    check "I2 every connection (served or still queued) was closed by the server" "" "$bad"
    check "I3 the logged-in connection received only its login reply" "OK logged in" "$(cat "$TMP/idle.10")"
    check "I4 the other connections received nothing" "" "$(cat "$TMP/idle.11" "$TMP/idle.12" "$TMP/idle.13" "$TMP/idle.14" "$TMP/idle.15")"
    for fd in 10 11 12 13 14 15; do eval "exec $fd>&-"; done
}

# =====================================================================================================
# S-STALL: a client stopped in the middle of an upload; the server must not wait for it forever
# =====================================================================================================
scenario_stall() {
    local rp rc
    echo "--- stalled upload at SIGINT"
    start_server 2 2 || return
    talk $'SIGNUP stall pw12345\nQUIT\n' > /dev/null
    exec 10<>/dev/tcp/127.0.0.1/$PORT
    timeout "$RT" cat <&10 > "$TMP/stall.out" & rp=$!
    printf 'LOGIN stall pw12345\nUPLOAD big.bin 100000\n0123456789' >&10     # 10 of 100000 bytes, then silence
    wait_for_text "$TMP/stall.out" "OK logged in"
    sleep 0.3
    shutdown_check "T1 shutdown with a client stalled mid-upload" INT "$STALL_MAX"
    echo "info: T1 a stalled upload delays shutdown by up to the receive timeout (about 5 s); measured above"
    wait $rp; rc=$?
    closed_ok $rc; check "T2 the stalled connection was closed by the server" 0 $?
    check "T3 the stalled client only got its login reply" "OK logged in" "$(cat "$TMP/stall.out")"
    check "T4 the unfinished upload left no file and no temp file" 0 "$(ls -A storage/stall 2>/dev/null | wc -l | tr -d ' ')"
    exec 10>&-
}

# =====================================================================================================
# S-PERSIST: listener closed, same port reusable, files and quota survive a restart
# =====================================================================================================
scenario_persist() {
    local refused first
    echo "--- shutdown, port release, restart"
    start_server 2 2 || return
    head -c 30000 /dev/urandom > "$TMP/p.bin"
    { printf 'SIGNUP pers pw12345\nLOGIN pers pw12345\nUPLOAD p.bin 30000\n'; cat "$TMP/p.bin"; printf 'QUIT\n'; } > "$TMP/req"
    exchange "$TMP/req"
    check "P1 upload before the shutdown" $'OK signed up\nOK logged in\nOK uploaded\nOK bye' "$(cat "$TMP/out")"
    shutdown_check "P2 shutdown after a completed upload" INT "$PROMPT"
    refused=$( (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && echo open || echo refused )
    check "P3 the listening socket is closed after exit (connect is refused)" refused "$refused"
    check "P4 no temp files on disk after shutdown" "" "$(find storage -name '~*')"

    start_server 2 2 keep || return                 # same port, storage/ kept
    printf 'SIGNUP pers pw12345\nLOGIN pers pw12345\nLIST\nDOWNLOAD p.bin\nQUIT\n' > "$TMP/req"
    exchange "$TMP/req"
    first=$(head -n 1 "$TMP/out")
    # accounts live in memory (assumption): normally "OK signed up"; "ERR EXISTS" is fine if you persist them
    case $first in "OK signed up" | "ERR EXISTS") check "P5 signup after restart" ok ok ;;
                   *) check "P5 signup after restart" "OK signed up" "$first" ;; esac
    { printf 'OK logged in\nOK 1\np.bin 30000\nOK 30000\n'; cat "$TMP/p.bin"; printf 'OK bye\n'; } > "$TMP/exp"
    tail -n +2 "$TMP/out" > "$TMP/out2"
    if cmp -s "$TMP/out2" "$TMP/exp"; then echo "PASS P6 after restart LIST shows the file and DOWNLOAD returns identical bytes"
    else echo "FAIL P6 after restart: $(cmp "$TMP/out2" "$TMP/exp" 2>&1)"; fail=1; fi

    # quota accounting must be rebuilt from disk: 30000 bytes are already used, so only 3 of 4 x 256 KB fit
    head -c 262144 /dev/zero | tr '\0' x > "$TMP/fill.bin"
    { printf 'LOGIN pers pw12345\n'
      for q in r0 r1 r2 r3; do printf 'UPLOAD %s 262144\n' "$q"; cat "$TMP/fill.bin"; done
      printf 'QUIT\n'; } > "$TMP/req"
    exchange "$TMP/req"
    check "P7 quota rebuilt from disk: with 30000 bytes already used only 3 x 256 KB fit" \
          $'OK logged in\nOK uploaded\nOK uploaded\nOK uploaded\nERR QUOTA\nOK bye' "$(cat "$TMP/out")"
    shutdown_check "P8 shutdown of the restarted server" INT "$PROMPT"
}

# =====================================================================================================
# S-SIGNALS: other signal situations
# =====================================================================================================
scenario_signals() {
    local rp rc
    echo "--- SIGTERM, repeated SIGINT, SIGINT right after start"
    start_server 2 2 || return
    exec 10<>/dev/tcp/127.0.0.1/$PORT
    timeout "$RT" cat <&10 > "$TMP/term.out" & rp=$!
    sleep 0.3
    shutdown_check "G1 SIGTERM with an idle connection (extra, the manual only requires SIGINT)" TERM "$PROMPT"
    wait $rp; rc=$?
    closed_ok $rc; check "G2 the idle connection was closed" 0 $?
    exec 10>&-

    start_server 2 2 || return
    shutdown_check "G3 SIGINT delivered twice in a row" INT "$PROMPT" twice

    start_server 1 1 || return
    shutdown_check "G4 SIGINT straight after startup (1 client thread, 1 worker)" INT "$PROMPT"
}

# =====================================================================================================
# S-FLOOD: client queue full. 1 client thread is held by an idle client, FLOOD connections wait.
# main is then blocked in queue_push(); SIGINT must still end the server.
# =====================================================================================================
scenario_flood() {
    local fd last=$((19 + FLOOD))
    echo "--- full client queue at SIGINT (1 client thread, $FLOOD idle connections)"
    start_server 1 1 || return
    for ((fd = 20; fd <= last; fd++)); do eval "exec $fd<>/dev/tcp/127.0.0.1/$PORT"; done
    sleep 1         # the first connection is served; the queue fills up; main blocks on the next push
    shutdown_check "Q1 shutdown while the client queue is full" INT "$PROMPT"
    for ((fd = 20; fd <= last; fd++)); do eval "exec $fd>&-"; done
}

# =====================================================================================================
# S-LOAD: SIGINT in the middle of real traffic. 20 uploads + 10 downloads per client, M clients, 4 threads.
# Whatever was acknowledged must be on disk; whatever is on disk must be complete.
# =====================================================================================================
load_client() {   # load_client <i> <round>
    trap '' PIPE
    local i=$1 r=$2 rp
    exec 3<>/dev/tcp/127.0.0.1/$PORT || { echo CONNFAIL > "$TMP/r$r.$i.rc"; return; }
    timeout "$RT" cat <&3 > "$TMP/r$r.$i.resp" & rp=$!
    cat "$TMP/lreq$i" >&3 2>/dev/null
    wait $rp; echo $? > "$TMP/r$r.$i.rc"
    exec 3>&-
}

resp_bad() {   # resp_bad <i> <resp file> <acked uploads>: prints problems; nothing if the response is sane
    local ch=${LET:$1-1:1} f=$2 n=$3 first stray
    [ -s "$f" ] || return 0
    first=$(head -n 1 "$f")
    [ "$first" = "OK logged in" ] || echo -n "first-line:'$first' "
    [ "$(grep -a -c '^ERR' "$f")" = 0 ] || echo -n "ERR-reply "
    stray=$(tail -n +$((n + 2)) "$f" | tr -d "$ch" | tr -d 'OK 0-9\nbye' | wc -c | tr -d ' ')
    [ "$stray" = 0 ] || echo -n "foreign-bytes:$stray "
}

user_disk_bad() {   # user_disk_bad <i> <acked uploads>: prints problems; nothing if the disk is sane
    local i=$1 n=$2 u=lu$1 ch=${LET:$1-1:1} k f
    for ((k = 1; k <= n; k++)); do
        [ -f "storage/$u/c_$k" ] || echo -n "acked-but-missing:c_$k "
    done
    for f in "storage/$u"/*; do
        [ -e "$f" ] || continue
        case ${f##*/} in c_[0-9]*) ;; *) echo -n "stray:${f##*/} "; continue ;; esac
        [ "$(wc -c < "$f" | tr -d ' ')" = 50000 ] || echo -n "size:${f##*/} "
        [ "$(tr -d "$ch" < "$f" | wc -c | tr -d ' ')" = 0 ] || echo -n "content:${f##*/} "
    done
}

load_round() {   # load_round <delay seconds> <round number>
    local d=$1 r=$2 i p n_ok rc resp cut=0 acked=0 e sum pids=()
    local bad_rc="" bad_resp="" bad_disk="" bad_q=""
    start_server 4 2 || return
    for ((i = 1; i <= M; i++)); do talk "SIGNUP lu$i pw12345"$'\nQUIT\n' > /dev/null; done
    for ((i = 1; i <= M; i++)); do load_client "$i" "$r" & pids+=($!); done
    sleep "$d"
    shutdown_check "L$r SIGINT ${d}s into the load" INT "$LOAD_MAX"
    for p in "${pids[@]}"; do wait "$p"; done

    for ((i = 1; i <= M; i++)); do
        resp=$TMP/r$r.$i.resp
        rc=$(cat "$TMP/r$r.$i.rc" 2>/dev/null)
        n_ok=0; [ -f "$resp" ] && n_ok=$(grep -a -c -x 'OK uploaded' "$resp")
        case $rc in 0 | 1 | CONNFAIL) ;; *) bad_rc+="lu$i:status=$rc " ;; esac
        grep -a -q -x 'OK bye' "$resp" 2>/dev/null || cut=$((cut + 1))
        acked=$((acked + n_ok))
        e=$(resp_bad "$i" "$resp" "$n_ok");     [ -n "$e" ] && bad_resp+="lu$i:$e"
        e=$(user_disk_bad "$i" "$n_ok");        [ -n "$e" ] && bad_disk+="lu$i:$e"
        sum=$(cat "storage/lu$i"/* 2>/dev/null | wc -c | tr -d ' ')
        [ "$sum" -le "$QUOTA" ] || bad_q+="lu$i:$sum "
    done
    TOTAL_CUT=$((TOTAL_CUT + cut)); TOTAL_ACK=$((TOTAL_ACK + acked))
    echo "info: L$r $cut of $M clients were cut off by the shutdown, $acked uploads were acknowledged"
    check "L$r every client connection ended by the server (none left hanging)" "" "$bad_rc"
    check "L$r no ERR reply and no foreign bytes in any response" "" "$bad_resp"
    check "L$r every acknowledged upload is on disk; every file on disk is complete" "" "$bad_disk"
    check "L$r no user is over the quota" "" "$bad_q"
    check "L$r no temp files left" "" "$(find storage -name '~*')"
}

# ---------------------------------------------------------------------------------------------
LOADOK=yes
for ((i = 1; i <= M; i++)); do
    ch=${LET:i-1:1}
    head -c 50000 /dev/zero | tr '\0' "$ch" > "$TMP/ld$i"
    {
        printf 'LOGIN lu%s pw12345\n' "$i"
        for ((k = 1; k <= 20; k++)); do printf 'UPLOAD c_%s 50000\n' "$k"; cat "$TMP/ld$i"; done
        for ((k = 1; k <= 10; k++)); do printf 'DOWNLOAD c_1\n'; done
        printf 'QUIT\n'
    } > "$TMP/lreq$i"
done

scenario_idle
scenario_stall
scenario_persist
scenario_signals
scenario_flood

echo "--- SIGINT during traffic ($M clients, delays: $DELAYS)"
round=0
for d in $DELAYS; do
    round=$((round + 1))
    load_round "$d" "$round"
done
if [ "$TOTAL_CUT" -eq 0 ]; then
    echo "WARN: no client was ever cut off, so SIGINT never overlapped the load; use shorter DELAYS or a larger M"
else
    echo "info: over all rounds $TOTAL_CUT client sessions were interrupted mid-flight and $TOTAL_ACK uploads were acknowledged"
fi

[ $fail -eq 0 ] && echo "SHUTDOWN: ALL PASSED" || echo "SHUTDOWN: FAILED"
exit $fail