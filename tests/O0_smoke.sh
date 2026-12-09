#!/bin/bash
# tests/00_smoke.sh - server start, protocol over a real socket, SIGINT with an idle client
# Usage (from the project root, after building bin/server):  tests/00_smoke.sh
# Env overrides: PORT (default 5599), SRV (default ./bin/server)
PORT=${PORT:-5599}
SRV=${SRV:-./bin/server}
fail=0
PID=""

cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; exec 3>&- 4>&- 2>/dev/null; }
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

# talk <payload>: send it on a fresh connection, read until the server closes it
talk() {
    exec 3<>/dev/tcp/127.0.0.1/$PORT || return 1
    printf '%s' "$1" >&3
    timeout 5 cat <&3
    exec 3>&-
}

rm -rf storage
$SRV $PORT 4 2 & PID=$!
for i in $(seq 100); do
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && { exec 3>&-; break; }
    kill -0 $PID 2>/dev/null || break
    sleep 0.1
done
kill -0 $PID 2>/dev/null || { echo "FAIL server did not start"; PID=""; exit 1; }

# 1. signup / login / list / quit
out=$(talk $'SIGNUP bob pw12345\nLOGIN bob pw12345\nLIST\nQUIT\n')
check "basic session" $'OK signed up\nOK logged in\nOK 0\nOK bye' "$out"

# 2. error paths
out=$(talk $'LIST\nFOO\nQUIT\n')
check "noauth/badcmd" $'ERR NOAUTH\nERR BADCMD\nOK bye' "$out"

# 3. upload, download, list; then compare the file on disk
#    (payload has no trailing newline: the server must read exactly 5 bytes, then parse the next line)
out=$(talk $'LOGIN bob pw12345\nUPLOAD f.txt 5\nhelloDOWNLOAD f.txt\nLIST\nQUIT\n')
check "upload/download/list" $'OK logged in\nOK uploaded\nOK 5\nhelloOK 1\nf.txt 5\nOK bye' "$out"
printf 'hello' | cmp - storage/bob/f.txt
check "file on disk matches" 0 $?

# 4. path traversal must be rejected, and its payload consumed so the session stays in sync
out=$(talk $'LOGIN bob pw12345\nUPLOAD ../x 3\nabcQUIT\n')
check "bad name rejected" $'OK logged in\nERR BADCMD\nOK bye' "$out"
[ ! -e storage/x ] && [ ! -e x ]
check "no file escaped" 0 $?

# 5. SIGINT while an idle connection is open: server must exit promptly with code 0
exec 4<>/dev/tcp/127.0.0.1/$PORT
sleep 0.2
kill -INT $PID
for i in $(seq 50); do kill -0 $PID 2>/dev/null || break; sleep 0.1; done
if kill -0 $PID 2>/dev/null; then
    echo "FAIL shutdown: still running after 5 s"; fail=1
else
    wait $PID; check "exit code after SIGINT" 0 $?
    PID=""
fi
exec 4>&-

[ $fail -eq 0 ] && echo "SMOKE: ALL PASSED" || echo "SMOKE: FAILED"
exit $fail