#!/bin/bash
# tests/04_quota_race.sh - K sessions of ONE user upload at the same instant; exactly the uploads that fit must succeed
# Usage (project root, after building bin/server):  tests/04_quota_race.sh
# Env overrides: PORT (5604), SRV (./bin/server, may be a wrapper), K (8 sessions, must be >= 7, <= 26),
#                WT (3 workers), REPEAT (3 repetitions of every round), TO (15 s per reply; use 60 under TSan/Valgrind)
#
# Quota = 1 MB = 1048576 bytes. All uploads in one round have the same size, so the number that fit is fixed:
#   round A: K x 262144 bytes, distinct names -> exactly 4 succeed (4 x 256 KB = the whole quota), the rest ERR QUOTA
#   round B: K x 150000 bytes, distinct names -> exactly 6 succeed (7 x 150000 > quota),          the rest ERR QUOTA
#   round C: K x 100000 bytes, ONE shared name -> exactly 1 succeeds,                             the rest ERR EXISTS
# After each round: disk, LIST and the sum of sizes must agree with the replies, and every surviving file
# must be byte-identical to the data of a session that was told "OK uploaded".
#
# Barrier: every session connects, logs in and WAITS; only when all K are ready is the go-file created,
# so the K uploads really overlap. This needs K client threads, so the server gets CT = K + 2.
export LC_ALL=C
PORT=${PORT:-5604}
SRV=${SRV:-./bin/server}
K=${K:-8}
WT=${WT:-3}
REPEAT=${REPEAT:-3}
TO=${TO:-15}
CT=$((K + 2))
U=racer
QUOTA=1048576
L=abcdefghijklmnopqrstuvwxyz
fail=0
PID=""
TMP=$(mktemp -d)
FIRST_WIN=""

cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; rm -rf "$TMP"; }
trap cleanup EXIT

if [ "$K" -lt 7 ] || [ "$K" -gt 26 ]; then echo "K must be between 7 and 26"; exit 2; fi

check() {   # name expected actual
    if [ "$2" = "$3" ]; then echo "PASS $1"
    else
        echo "FAIL $1"
        echo "  expected: $(printf '%q' "$2")"
        echo "  actual:   $(printf '%q' "$3")"
        fail=1
    fi
}

size_of() { wc -c < "$1" | tr -d ' '; }

# talk <payload>: short text session on a fresh connection, reads until the server closes it
talk() {
    exec 3<>/dev/tcp/127.0.0.1/$PORT || return 1
    printf '%s' "$1" >&3
    timeout 10 cat <&3
    exec 3>&-
}

name_for() {   # name_for <tag> <i> <mode>
    if [ "$3" = same ]; then echo "same"; else echo "f_$1_$2"; fi
}

# One racing session: log in, announce "ready", wait for the go-file, upload, record the single reply line.
racer() {   # racer <tag> <i> <name> <datafile>
    trap '' PIPE                      # a server that closes early must not kill this subshell silently
    local tag=$1 i=$2 name=$3 f=$4 size line
    size=$(size_of "$f")
    exec 3<>/dev/tcp/127.0.0.1/$PORT || { echo "CONNFAIL" > "$TMP/$tag.$i.reply"; return; }
    printf 'LOGIN %s pw12345\n' "$U" >&3
    IFS= read -r -t 20 line <&3
    if [ "$line" != "OK logged in" ]; then echo "LOGINFAIL $line" > "$TMP/$tag.$i.reply"; exec 3>&-; return; fi
    : > "$TMP/$tag.$i.ready"
    while [ ! -e "$TMP/$tag.go" ]; do sleep 0.01; done
    { printf 'UPLOAD %s %s\n' "$name" "$size"; cat "$f"; } >&3
    IFS= read -r -t "$TO" line <&3 || line="NOREPLY"
    echo "$line" > "$TMP/$tag.$i.reply"
    printf 'QUIT\n' >&3
    IFS= read -r -t 10 line <&3
    exec 3>&-
}

# run_round <tag> <size> <distinct|same>
run_round() {
    local tag=$1 size=$2 mode=$3 i n ch r fit want_ok want_fail nok=0 nfail=0 other="" bad="" pids=() winners=()
    local disk ndisk out sum

    if [ "$mode" = same ]; then
        want_ok=1; want_fail="ERR EXISTS"
    else
        fit=$((QUOTA / size))
        if [ "$K" -lt "$fit" ]; then want_ok=$K; else want_ok=$fit; fi
        want_fail="ERR QUOTA"
    fi
    echo "--- round $tag: $K x $size bytes ($mode names): expecting $want_ok x OK, $((K - want_ok)) x $want_fail"

    for ((i = 1; i <= K; i++)); do                       # each session's data is a different letter
        ch=${L:i-1:1}
        head -c "$size" /dev/zero | tr '\0' "$ch" > "$TMP/$tag.$i.data"
    done
    for ((i = 1; i <= K; i++)); do
        racer "$tag" "$i" "$(name_for "$tag" "$i" "$mode")" "$TMP/$tag.$i.data" & pids+=($!)
    done

    for ((i = 0; i < 600; i++)); do                      # wait (max 30 s) until all K sessions are logged in
        n=$(ls "$TMP"/$tag.*.ready 2>/dev/null | wc -l | tr -d ' ')
        [ "$n" -eq "$K" ] && break
        sleep 0.05
    done
    check "$tag: all $K sessions ready at the barrier" "$K" "$n"
    : > "$TMP/$tag.go"                                   # release everybody at once
    for p in "${pids[@]}"; do wait "$p"; done

    # ---- replies ----
    FIRST_WIN=""
    for ((i = 1; i <= K; i++)); do
        r=$(cat "$TMP/$tag.$i.reply" 2>/dev/null)
        if [ "$r" = "OK uploaded" ]; then
            nok=$((nok + 1)); winners+=("$i")
            [ -z "$FIRST_WIN" ] && FIRST_WIN=$(name_for "$tag" "$i" "$mode")
        elif [ "$r" = "$want_fail" ]; then
            nfail=$((nfail + 1))
        else
            other+="session$i='$r' "
        fi
    done
    check "$tag: exactly $want_ok uploads succeeded" "$want_ok" "$nok"
    check "$tag: every other upload got $want_fail" "$((K - want_ok))" "$nfail"
    check "$tag: no unexpected reply" "" "$other"

    # ---- disk ----
    check "$tag: files on disk = successful uploads" "$want_ok" "$(ls -A "storage/$U" 2>/dev/null | wc -l | tr -d ' ')"
    check "$tag: no leftover temp files" "" "$(ls -A "storage/$U" 2>/dev/null | grep '~')"
    sum=$(cat "storage/$U"/* 2>/dev/null | wc -c | tr -d ' ')
    check "$tag: bytes on disk = successes x size" "$((want_ok * size))" "$sum"
    check "$tag: bytes on disk within the quota" "yes" "$([ "$sum" -le "$QUOTA" ] && echo yes)"
    for i in "${winners[@]}"; do                         # a winner's file must be exactly that session's data
        n=$(name_for "$tag" "$i" "$mode")
        cmp -s "$TMP/$tag.$i.data" "storage/$U/$n" || bad+="$n "
    done
    if [ "$mode" = same ]; then                          # only one winner exists, but a file that matches nobody is a failure
        check "$tag: the surviving file is one session's complete data" "" "$bad"
    else
        check "$tag: every surviving file equals its uploader's data" "" "$bad"
    fi

    # ---- LIST must agree with the disk ----
    disk=$(find "storage/$U" -mindepth 1 -maxdepth 1 -printf '%f %s\n' 2>/dev/null | sort)
    ndisk=$(printf '%s\n' "$disk" | grep -c .)
    out=$(talk $'LOGIN racer pw12345\nLIST\nQUIT\n')
    check "$tag: LIST header counts the files on disk" "OK $ndisk" "$(printf '%s\n' "$out" | sed -n 2p)"
    check "$tag: LIST body equals the disk" "$disk" "$(printf '%s\n' "$out" | sed '1,2d;$d' | sort)"
}

# After round A the quota is used EXACTLY (1048576 bytes). One more byte must be refused; freeing one file must
# make room for exactly one new 256 KB file; then it is full again.
followup_full_quota() {   # followup_full_quota <tag>
    local tag=$1 d=$TMP/fu$1
    {
        printf 'LOGIN %s pw12345\n' "$U"
        printf 'UPLOAD x1 1\ny'
        printf 'DELETE %s\n' "$FIRST_WIN"
        printf 'UPLOAD x2 262144\n'; cat "$TMP/$tag.1.data"
        printf 'UPLOAD x3 1\ny'
        printf 'QUIT\n'
    } > "$d.req"
    printf 'OK logged in\nERR QUOTA\nOK deleted\nOK uploaded\nERR QUOTA\nOK bye\n' > "$d.exp"
    exec 3<>/dev/tcp/127.0.0.1/$PORT
    timeout 60 cat <&3 > "$d.resp" & local rp=$!
    cat "$d.req" >&3
    wait $rp
    exec 3>&-
    if cmp -s "$d.resp" "$d.exp"; then
        echo "PASS $tag: full quota: +1 byte refused, freed space reusable, full again"
    else
        echo "FAIL $tag: full-quota follow-up differs: $(cmp "$d.resp" "$d.exp" 2>&1)"
        fail=1
    fi
}

# Delete everything that is on disk through the protocol; the user must end with 0 files and a free quota.
cleanup_files() {   # cleanup_files <tag>
    local req exp n
    req=$'LOGIN racer pw12345\n'; exp=$'OK logged in\n'
    for n in $(ls -A "storage/$U" 2>/dev/null); do
        req+="DELETE $n"$'\n'; exp+=$'OK deleted\n'
    done
    req+=$'LIST\nQUIT\n'; exp+=$'OK 0\nOK bye'
    check "$1: cleanup deletes every file, LIST shows 0" "$exp" "$(talk "$req")"
}

# ---------- start server ----------
rm -rf storage
$SRV $PORT $CT $WT & PID=$!
for i in $(seq 300); do
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break
    kill -0 $PID 2>/dev/null || break
    sleep 0.1
done
kill -0 $PID 2>/dev/null || { echo "FAIL server did not start"; PID=""; exit 1; }

out=$(talk $'SIGNUP racer pw12345\nQUIT\n')
check "setup: signup" $'OK signed up\nOK bye' "$out"

echo "$K racing sessions, $CT client threads, $WT workers, $REPEAT repetitions"
for ((rep = 1; rep <= REPEAT; rep++)); do
    run_round "A$rep" 262144 distinct
    followup_full_quota "A$rep"
    cleanup_files "A$rep"

    run_round "B$rep" 150000 distinct
    cleanup_files "B$rep"

    run_round "C$rep" 100000 same
    cleanup_files "C$rep"
done

# ---------- shutdown ----------
kill -INT $PID
for i in $(seq 200); do kill -0 $PID 2>/dev/null || break; sleep 0.1; done
if kill -0 $PID 2>/dev/null; then
    echo "FAIL shutdown: still running after 20 s"; fail=1
else
    wait $PID; check "exit code after SIGINT" 0 $?
    PID=""
fi

[ $fail -eq 0 ] && echo "QUOTA RACE: ALL PASSED" || echo "QUOTA RACE: FAILED"
exit $fail