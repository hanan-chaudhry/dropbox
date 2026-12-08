#!/bin/bash
# tests/02_many_clients.sh - N clients at once, each with its own user; every response checked byte-for-byte
# Usage (project root, after building bin/server):  tests/02_many_clients.sh
# Env overrides: PORT (5602), SRV (./bin/server, may be a wrapper), N (12, must be >= 10), CT (4 client threads), WT (3 workers)
export LC_ALL=C
PORT=${PORT:-5602}
SRV=${SRV:-./bin/server}
N=${N:-12}
CT=${CT:-4}
WT=${WT:-3}
fail=0
PID=""
TMP=$(mktemp -d)

cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; rm -rf "$TMP"; }
trap cleanup EXIT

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

# Every client uses the SAME file names (a.bin, b.txt) with DIFFERENT contents.
# If the server mixes up users or delivers a response to the wrong client, the bytes differ.
run_client() {   # runs in a background subshell, so its fd 3 is private
    local i=$1 u d sa sb
    u=$(printf 'user%02d' "$i")
    d=$TMP/c$i; mkdir -p "$d"
    head -c $((20000 + i * 7919)) /dev/urandom > "$d/a.bin"
    for k in $(seq 40); do echo "owner=$u line $k"; done > "$d/b.txt"
    sa=$(size_of "$d/a.bin"); sb=$(size_of "$d/b.txt")

    {
        printf 'SIGNUP %s pw12345\n' "$u"
        printf 'LOGIN %s pw12345\n' "$u"
        printf 'UPLOAD a.bin %s\n' "$sa"; cat "$d/a.bin"
        printf 'UPLOAD b.txt %s\n' "$sb"; cat "$d/b.txt"
        printf 'DOWNLOAD a.bin\n'
        printf 'DOWNLOAD b.txt\n'
        printf 'DELETE b.txt\n'
        printf 'LIST\n'
        printf 'DOWNLOAD b.txt\n'
        printf 'QUIT\n'
    } > "$d/req"

    {
        printf 'OK signed up\nOK logged in\nOK uploaded\nOK uploaded\n'
        printf 'OK %s\n' "$sa"; cat "$d/a.bin"
        printf 'OK %s\n' "$sb"; cat "$d/b.txt"
        printf 'OK deleted\n'
        printf 'OK 1\na.bin %s\n' "$sa"
        printf 'ERR NOTFOUND\n'
        printf 'OK bye\n'
    } > "$d/expected"

    exec 3<>/dev/tcp/127.0.0.1/$PORT || exit 1
    timeout 60 cat <&3 > "$d/resp" & local r=$!      # read while writing: no deadlock on big transfers
    cat "$d/req" >&3
    wait $r
    exec 3>&-
}

if [ "$N" -lt 10 ]; then echo "N must be >= 10"; exit 2; fi

# ---------- start server ----------
rm -rf storage
$SRV $PORT $CT $WT & PID=$!
for i in $(seq 300); do
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break
    kill -0 $PID 2>/dev/null || break
    sleep 0.1
done
kill -0 $PID 2>/dev/null || { echo "FAIL server did not start"; PID=""; exit 1; }

# ---------- launch all clients at once ----------
echo "starting $N clients against $CT client threads / $WT workers"
pids=()
for i in $(seq 1 "$N"); do
    run_client "$i" & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done        # wait for clients only, not the server

# ---------- per-client verification ----------
for i in $(seq 1 "$N"); do
    d=$TMP/c$i; u=$(printf 'user%02d' "$i")
    if [ -f "$d/resp" ] && cmp -s "$d/resp" "$d/expected"; then
        echo "PASS client $u response identical"
    else
        echo "FAIL client $u response differs: $(cmp "$d/resp" "$d/expected" 2>&1)"
        echo "  response bytes: $(size_of "$d/resp" 2>/dev/null), expected bytes: $(size_of "$d/expected")"
        fail=1
    fi
    cmp -s "$d/a.bin" "storage/$u/a.bin";            check "$u a.bin on disk matches" 0 $?
    [ ! -e "storage/$u/b.txt" ];                     check "$u b.txt deleted from disk" 0 $?
    check "$u no leftover temp files" "" "$(ls -A "storage/$u" 2>/dev/null | grep '~')"
    check "$u disk bytes = remaining file" "$(size_of "$d/a.bin")" "$(cat storage/$u/* 2>/dev/null | wc -c | tr -d ' ')"
done
check "exactly $N user directories, no strays" "$N" "$(ls -A storage | wc -l | tr -d ' ')"

# ---------- shutdown ----------
kill -INT $PID
for i in $(seq 200); do kill -0 $PID 2>/dev/null || break; sleep 0.1; done
if kill -0 $PID 2>/dev/null; then
    echo "FAIL shutdown: still running after 20 s"; fail=1
else
    wait $PID; check "exit code after SIGINT" 0 $?
    PID=""
fi

[ $fail -eq 0 ] && echo "MANY CLIENTS: ALL PASSED" || echo "MANY CLIENTS: FAILED"
exit $fail