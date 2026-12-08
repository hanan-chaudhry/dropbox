#!/bin/bash
# tests/01_single_client.sh - one client does every operation; results compared byte-for-byte with cmp
# Usage (project root, after building bin/server):  tests/01_single_client.sh
# Env overrides: PORT (default 5601), SRV (default ./bin/server; may be a wrapper like "valgrind ... ./bin/server")
export LC_ALL=C
PORT=${PORT:-5601}
SRV=${SRV:-./bin/server}
fail=0
PID=""
TMP=$(mktemp -d)

cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; exec 3>&- 2>/dev/null; rm -rf "$TMP"; }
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

# talk <payload>: short text session on a fresh connection, reads until the server closes it
talk() {
    exec 3<>/dev/tcp/127.0.0.1/$PORT || return 1
    printf '%s' "$1" >&3
    timeout 10 cat <&3
    exec 3>&-
}

size_of() { wc -c < "$1" | tr -d ' '; }

# ---------- test data ----------
# small.txt contains command text on purpose: payload bytes must never be parsed as commands
printf 'DELETE small.txt\nQUIT\nno trailing newline' > "$TMP/small.txt"
head -c 100000 /dev/urandom > "$TMP/rand.bin"
head -c 262144 /dev/urandom > "$TMP/max.bin"          # exactly MAX_FILE_BYTES
S_SMALL=$(size_of "$TMP/small.txt")
S_RAND=$(size_of "$TMP/rand.bin")
S_MAX=$(size_of "$TMP/max.bin")

# ---------- what we send ----------
{
    printf 'SIGNUP alice pw12345\n'
    printf 'LOGIN alice pw12345\n'
    printf 'UPLOAD small.txt %s\n' "$S_SMALL"; cat "$TMP/small.txt"
    printf 'UPLOAD rand.bin %s\n'  "$S_RAND";  cat "$TMP/rand.bin"
    printf 'UPLOAD max.bin %s\n'   "$S_MAX";   cat "$TMP/max.bin"
    printf 'DOWNLOAD small.txt\n'
    printf 'DOWNLOAD rand.bin\n'
    printf 'DOWNLOAD max.bin\n'
    printf 'UPLOAD small.txt %s\n' "$S_SMALL"; cat "$TMP/small.txt"     # duplicate name
    printf 'DELETE rand.bin\n'
    printf 'DOWNLOAD rand.bin\n'                                         # now gone
    printf 'DELETE rand.bin\n'                                           # already gone
    printf 'QUIT\n'
} > "$TMP/req"

# ---------- what the server must answer, byte for byte ----------
{
    printf 'OK signed up\n'
    printf 'OK logged in\n'
    printf 'OK uploaded\nOK uploaded\nOK uploaded\n'
    printf 'OK %s\n' "$S_SMALL"; cat "$TMP/small.txt"
    printf 'OK %s\n' "$S_RAND";  cat "$TMP/rand.bin"
    printf 'OK %s\n' "$S_MAX";   cat "$TMP/max.bin"
    printf 'ERR EXISTS\n'
    printf 'OK deleted\n'
    printf 'ERR NOTFOUND\n'
    printf 'ERR NOTFOUND\n'
    printf 'OK bye\n'
} > "$TMP/expected"

# ---------- start server ----------
rm -rf storage
$SRV $PORT 4 2 & PID=$!
for i in $(seq 300); do
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break
    kill -0 $PID 2>/dev/null || break
    sleep 0.1
done
kill -0 $PID 2>/dev/null || { echo "FAIL server did not start"; PID=""; exit 1; }

# ---------- main session ----------
# Read in the background while writing, so a big download can never deadlock against our upload.
exec 3<>/dev/tcp/127.0.0.1/$PORT
timeout 60 cat <&3 > "$TMP/resp" & RPID=$!
cat "$TMP/req" >&3
wait $RPID
exec 3>&-

if cmp -s "$TMP/resp" "$TMP/expected"; then
    echo "PASS full session response identical (protocol lines + downloaded bytes)"
else
    echo "FAIL full session response differs: $(cmp "$TMP/resp" "$TMP/expected" 2>&1)"
    echo "  response bytes: $(size_of "$TMP/resp"), expected bytes: $(size_of "$TMP/expected")"
    fail=1
fi

# ---------- disk state ----------
cmp -s "$TMP/small.txt" storage/alice/small.txt; check "small.txt on disk matches" 0 $?
cmp -s "$TMP/max.bin"   storage/alice/max.bin;   check "max.bin on disk matches"   0 $?
[ ! -e storage/alice/rand.bin ];                 check "deleted file gone from disk" 0 $?
check "no leftover temp files" "" "$(ls -A storage/alice | grep '~')"
disk=$(cat storage/alice/* | wc -c | tr -d ' ')
check "bytes on disk = sum of remaining files" $((S_SMALL + S_MAX)) "$disk"

# ---------- LIST (order not assumed, so the file lines are sorted before comparing) ----------
out=$(talk $'LOGIN alice pw12345\nLIST\nQUIT\n')
check "list header" $'OK logged in\nOK 2' "$(printf '%s\n' "$out" | sed -n 1,2p)"
check "list body" "$(printf 'max.bin 262144\nsmall.txt %s\n' "$S_SMALL" | sort)" \
                  "$(printf '%s\n' "$out" | sed -n 3,4p | sort)"
check "list end" "OK bye" "$(printf '%s\n' "$out" | sed -n 5p)"

# ---------- login checks on a new connection ----------
out=$(talk $'LOGIN alice wrongpw\nLOGIN nobody pw12345\nSIGNUP alice other99\nQUIT\n')
check "bad login / duplicate signup" $'ERR AUTH\nERR AUTH\nERR EXISTS\nOK bye' "$out"

# ---------- shutdown ----------
kill -INT $PID
for i in $(seq 200); do kill -0 $PID 2>/dev/null || break; sleep 0.1; done
if kill -0 $PID 2>/dev/null; then
    echo "FAIL shutdown: still running after 20 s"; fail=1
else
    wait $PID; check "exit code after SIGINT" 0 $?
    PID=""
fi

[ $fail -eq 0 ] && echo "SINGLE CLIENT: ALL PASSED" || echo "SINGLE CLIENT: FAILED"
exit $fail