#!/usr/bin/env bash
# tests/O7_encoding.sh - opt-in Base64 encoding: upload/download, raw fallback, edge cases
#
# Usage (project root, after building bin/server):  tests/O7_encoding.sh
# Env overrides: PORT (5607), SRV (./bin/server, may be a wrapper),
#                XT (30 s: per-session reader timeout)
#
# The wire protocol is unchanged for raw clients.  A request may add the exact
# lowercase token "base64" to UPLOAD or DOWNLOAD; then the declared wire size is
# the encoded length and the redirect body is ASCII Base64 (RFC 4648, padded).
# Detection is per request, so raw and Base64 sessions can be mixed freely.
#
# Covered here:
#   - raw UPLOAD/DOWNLOAD still works, including the "OK <n>\n" raw reply
#   - Base64 upload decodes to the original bytes on disk
#   - Base64 download encodes the stored bytes, with an exact "OK <n>\n" header
#   - raw download and LIST still report the RAW size
#   - invalid Base64 returns ERR BADCMD, consumes the declared payload, and the
#     session continues
#   - a Base64 payload that decodes larger than MAX_FILE_BYTES returns ERR SIZE,
#     closes the connection, and leaves no file
#   - the maximum raw file (262144 bytes / 349528 encoded bytes) round-trips
#   - a NUL byte survives upload and Base64 download
#   - shutdown leaves no temp/partial files and exits with code 0
#
# No external base64 utility is used: all expected payloads are generated here.
export LC_ALL=C
PORT=${PORT:-5607}
SRV=${SRV:-./bin/server}
XT=${XT:-30}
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

# exchange <request-file> <response-file>: send the whole request, read until the
# server closes.  0/1 = closed (1 is a reset after unread request data), 124 =
# still open after $XT seconds, 125 = could not connect.
exchange() {
    local req=$1 out=$2 r rc
    exec 3<>/dev/tcp/127.0.0.1/"$PORT" || return 125
    timeout "$XT" cat <&3 > "$out" & r=$!
    cat "$req" >&3 2>/dev/null
    wait "$r"; rc=$?
    exec 3>&-
    return $rc
}

# run_exact <name> <request-file> <expected-file>
run_exact() {
    local name=$1 req=$2 exp=$3 rc asz esz
    exchange "$req" "$TMP/resp"; rc=$?
    case $rc in
        0|1) ;;
        124) check "$name: server closed the connection" closed left-open; return ;;
        125) check "$name: connected to the server" connected refused; return ;;
        *)   check "$name: session ended normally" closed "status=$rc"; return ;;
    esac
    if cmp -s "$TMP/resp" "$exp"; then
        echo "PASS $name"
    else
        asz=$(wc -c < "$TMP/resp" | tr -d ' ')
        esz=$(wc -c < "$exp" | tr -d ' ')
        echo "FAIL $name: response differs (expected $esz bytes, got $asz)"
        if [ "$asz" -le 512 ] && [ "$esz" -le 512 ]; then
            echo "  expected: $(od -An -c "$exp" | head -20)"
            echo "  actual:   $(od -An -c "$TMP/resp" | head -20)"
        fi
        fail=1
    fi
}

# run_text <name> <request printf-%b string> <expected printf-%b string>
run_text() {
    local name=$1
    printf '%b' "$2" > "$TMP/req"
    printf '%b' "$3" > "$TMP/exp"
    run_exact "$name" "$TMP/req" "$TMP/exp"
}

rm -rf storage
$SRV "$PORT" 2 2 & PID=$!
for i in $(seq 300); do
    (exec 9<>/dev/tcp/127.0.0.1/"$PORT") 2>/dev/null && break
    kill -0 "$PID" 2>/dev/null || break
    sleep 0.1
done
if ! kill -0 "$PID" 2>/dev/null; then
    echo "FAIL server did not start"
    exit 1
fi

# ---- accounts -----------------------------------------------------------------
run_text "setup: signup b64"  'SIGNUP b64 pw12345\nQUIT\n'    'OK signed up\nOK bye\n'
run_text "setup: signup dl"   'SIGNUP dluser pw12345\nQUIT\n' 'OK signed up\nOK bye\n'
run_text "setup: signup ibad" 'SIGNUP ibad pw12345\nQUIT\n'   'OK signed up\nOK bye\n'

# ---- 1: raw fallback ----------------------------------------------------------
run_text "raw UPLOAD/DOWNLOAD fallback" \
    'LOGIN b64 pw12345\nUPLOAD raw 3\nabcDOWNLOAD raw\nQUIT\n' \
    'OK logged in\nOK uploaded\nOK 3\nabcOK bye\n'

# ---- 2: Base64 upload ---------------------------------------------------------
run_text "Base64 upload" \
    'LOGIN dluser pw12345\nUPLOAD abc.txt 4 base64\nYWJjQUIT\n' \
    'OK logged in\nOK uploaded\nOK bye\n'
printf 'abc' > "$TMP/abc.raw"
cmp -s storage/dluser/abc.txt "$TMP/abc.raw"
check "Base64 upload decodes to the original bytes on disk" 0 $?

# ---- 3-5: Base64 download, raw download, LIST --------------------------------
run_text "Base64 download, raw download and LIST" \
    'LOGIN dluser pw12345\nDOWNLOAD abc.txt base64\nDOWNLOAD abc.txt\nLIST\nQUIT\n' \
    'OK logged in\nOK 4\nYWJjOK 3\nabcOK 1\nabc.txt 3\nOK bye\n'

# ---- 6: invalid Base64 --------------------------------------------------------
run_text "invalid Base64 is rejected and the session continues" \
    'LOGIN ibad pw12345\nUPLOAD bad.txt 4 base64\n!!!!LIST\nQUIT\n' \
    'OK logged in\nERR BADCMD\nOK 0\nOK bye\n'
[ ! -e storage/ibad/bad.txt ]
check "invalid Base64 leaves no file" 0 $?

# ---- 7: decoded oversize ------------------------------------------------------
head -c 349528 /dev/zero | tr '\0' A > "$TMP/huge.b64"
{ printf 'LOGIN b64 pw12345\nUPLOAD huge 349528 base64\n'; cat "$TMP/huge.b64"; } > "$TMP/req"
printf 'OK logged in\nERR SIZE\n' > "$TMP/exp"
run_exact "decoded oversize returns ERR SIZE and closes" "$TMP/req" "$TMP/exp"
[ ! -e storage/b64/huge ]
check "decoded oversize leaves no file" 0 $?

# ---- 8: maximum valid file ----------------------------------------------------
head -c 262144 /dev/zero | tr '\0' x > "$TMP/max.raw"
{ yes eHh4 | head -n 87381 | tr -d '\n'; printf 'eA=='; } > "$TMP/max.b64"
check "maximum wire payload is 349528 bytes" 349528 "$(wc -c < "$TMP/max.b64" | tr -d ' ')"

{ printf 'LOGIN b64 pw12345\nUPLOAD max.bin 349528 base64\n'; cat "$TMP/max.b64"; printf 'QUIT\n'; } > "$TMP/req"
printf 'OK logged in\nOK uploaded\nOK bye\n' > "$TMP/exp"
run_exact "maximum Base64 upload" "$TMP/req" "$TMP/exp"
cmp -s storage/b64/max.bin "$TMP/max.raw"
check "maximum upload decodes to 262144 original bytes" 0 $?

printf 'LOGIN b64 pw12345\nDOWNLOAD max.bin base64\nQUIT\n' > "$TMP/req"
{ printf 'OK logged in\nOK 349528\n'; cat "$TMP/max.b64"; printf 'OK bye\n'; } > "$TMP/exp"
run_exact "maximum Base64 download" "$TMP/req" "$TMP/exp"

# ---- 9: NUL byte --------------------------------------------------------------
run_text "Base64 upload of a NUL byte" \
    'LOGIN b64 pw12345\nUPLOAD nul 4 base64\nAA==QUIT\n' \
    'OK logged in\nOK uploaded\nOK bye\n'
printf '\0' > "$TMP/nul.raw"
cmp -s storage/b64/nul "$TMP/nul.raw"
check "NUL upload is exactly one NUL byte on disk" 0 $?

run_text "Base64 download of a NUL byte" \
    'LOGIN b64 pw12345\nDOWNLOAD nul base64\nQUIT\n' \
    'OK logged in\nOK 4\nAA==OK bye\n'

# ---- 10: cleanup and graceful shutdown ---------------------------------------
check "no temp or partial files remain in storage" "" \
      "$(find storage \( -name '~*' -o -name '*.part*' \) -print 2>/dev/null)"

if [ -n "$PID" ]; then
    kill -INT "$PID" 2>/dev/null
    for ((i = 0; i < 200; i++)); do
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.05
    done
    if kill -0 "$PID" 2>/dev/null; then
        check "SIGINT shutdown" exited hang
        kill -9 "$PID" 2>/dev/null
        wait "$PID" 2>/dev/null
        PID=""
    else
        wait "$PID"; rc=$?; PID=""
        check "SIGINT shutdown exits with code 0" 0 "$rc"
    fi
fi

[ "$fail" -eq 0 ] && echo "ENCODING: ALL PASSED" || echo "ENCODING: FAILED"
exit "$fail"
