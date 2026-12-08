#!/bin/bash
# tests/05_bad_input.sh - malformed, hostile and abandoned input; the server must answer correctly or drop the
# session, never crash, never leak a thread or quota, and never touch a path outside storage/<user>/
# Usage (project root, after building bin/server):  tests/05_bad_input.sh
# Env overrides: PORT (5605), SRV (./bin/server, may be a wrapper), CT (2 client threads), WT (2 workers),
#                XT (10 s per exchange; use 60 under TSan/Valgrind), STALL_XT (20 s for the stalled-upload test),
#                REPS (4 repetitions of the disconnect set)
#
# Assumed behaviour (design decisions D2-D7; each group below says which one it depends on):
#   D2 a known command that needs login, sent before login      -> ERR NOAUTH (payload is NOT consumed, so none is sent)
#   D3 strict parsing: single spaces, case-sensitive, CR is data -> ERR BADCMD, session continues
#   D4 wrong UPLOAD arg count -> ERR BADCMD, continues;  bad/zero/oversize size -> ERR SIZE, session ENDS;
#      bad name after a valid size -> payload consumed, ERR BADCMD, continues
#   D7 SIGNUP/LOGIN while logged in                              -> ERR BADCMD
#   line longer than the buffer -> ERR BADCMD, session ends;  NUL byte in a line -> session ends silently
export LC_ALL=C
PORT=${PORT:-5605}
SRV=${SRV:-./bin/server}
CT=${CT:-2}
WT=${WT:-2}
XT=${XT:-10}
STALL_XT=${STALL_XT:-20}
REPS=${REPS:-4}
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

# exchange <reqfile>: send the file on a fresh connection and read the reply into $TMP/out.
# Returns the status of `timeout`: 0 = the server closed the connection, 124 = it was still open after $XT s.
exchange() {
    local r rc
    exec 3<>/dev/tcp/127.0.0.1/$PORT || return 125
    timeout "$XT" cat <&3 > "$TMP/out" & r=$!       # read while writing: no deadlock on big transfers
    cat "$1" >&3 2>/dev/null
    wait $r; rc=$?
    exec 3>&-
    return $rc
}

# run_req <name> <expected reply, no trailing newline>; the request is already in $TMP/req.
# The session must also END (the server closes), so a session that should have been dropped but wasn't fails here.
run_req() {
    local rc out
    exchange "$TMP/req"; rc=$?
    out=$(cat "$TMP/out")
    if [ $rc -ne 0 ] && [ $rc -ne 1 ]; then
        echo "FAIL $1: the server kept the connection open for ${XT}s (status $rc)"
        echo "  response so far: $(printf '%q' "$out")"
        fail=1
        return
    fi
    check "$1" "$2" "$out"
}

# session <name> <request as printf %b text> <expected reply>
session() { printf '%b' "$2" > "$TMP/req"; run_req "$1" "$3"; }

# hang_up <reqfile>: send the file, then close the socket without reading anything
hang_up() {
    exec 3<>/dev/tcp/127.0.0.1/$PORT || return 1
    cat "$1" >&3 2>/dev/null
    exec 3>&-
}

alive() { kill -0 "$PID" 2>/dev/null; check "$1" 0 $?; }
probe() {   # are BOTH client threads still serving?
    local l1 l2
    exec 7<>/dev/tcp/127.0.0.1/$PORT; exec 8<>/dev/tcp/127.0.0.1/$PORT
    printf 'LOGIN bob pw12345\n' >&7; printf 'LOGIN bob pw12345\n' >&8
    IFS= read -r -t 5 l1 <&7; IFS= read -r -t 5 l2 <&8
    printf 'QUIT\n' >&7 2>/dev/null; printf 'QUIT\n' >&8 2>/dev/null
    exec 7>&- 8>&-
    if [ "$l1" = "OK logged in" ] && [ "$l2" = "OK logged in" ]; then echo "probe ok   after $1"
    else echo "PROBE DEAD after $1 (got '$l1' / '$l2')"; fail=1; fi
}

N63=$(printf '%063d' 0 | tr 0 n)      # 63 chars: the longest legal name
N64=$(printf '%064d' 0 | tr 0 n)      # 64 chars: one too long
L40=$(head -c 40 /dev/zero | tr '\0' a)
L500=$(head -c 500 /dev/zero | tr '\0' A)
L600=$(head -c 600 /dev/zero | tr '\0' A)

# ---------- start server ----------
rm -rf storage
$SRV $PORT $CT $WT & PID=$!
for i in $(seq 300); do
    (exec 3<>/dev/tcp/127.0.0.1/$PORT) 2>/dev/null && break
    kill -0 $PID 2>/dev/null || break
    sleep 0.1
done
kill -0 $PID 2>/dev/null || { echo "FAIL server did not start"; PID=""; exit 1; }
echo "server: $CT client threads, $WT workers"

session "setup: signup bob"  'SIGNUP bob pw12345\nQUIT\n'  $'OK signed up\nOK bye'
session "setup: signup dave" 'SIGNUP dave pw12345\nQUIT\n' $'OK signed up\nOK bye'

# ===== A. before login (D2, D3) =====
session "A1 before login: NOAUTH for known commands, BADCMD for unknown ones" \
    'LIST\nUPLOAD f 3\nDOWNLOAD f\nDELETE f\nFOO\nlist\nQUIT\n' \
    $'ERR NOAUTH\nERR NOAUTH\nERR NOAUTH\nERR NOAUTH\nERR BADCMD\nERR BADCMD\nOK bye'
session "A2 a failed login does not authenticate" \
    'LOGIN bob wrongpw\nLIST\nQUIT\n' $'ERR AUTH\nERR NOAUTH\nOK bye'
session "A3 wrong argument counts before login" \
    'LOGIN bob\nSIGNUP\nSIGNUP a b c\nQUIT\n' $'ERR BADCMD\nERR BADCMD\nERR BADCMD\nOK bye'

# invalid usernames: the exact ERR text for SIGNUP is not fixed by the manual, so only "starts with ERR" is
# required; what matters is that no account is created (LOGIN afterwards must say ERR AUTH)
printf '%b' "SIGNUP ab pw12345\nSIGNUP bad*name pw12345\nSIGNUP $L40 pw12345\nLOGIN ab pw12345\nLOGIN bad*name pw12345\nLOGIN $L40 pw12345\nQUIT\n" > "$TMP/req"
exchange "$TMP/req"
verdict=$(awk 'NR<=3 && substr($0,1,4)!="ERR " {bad=1}
               NR>=4 && NR<=6 && $0!="ERR AUTH" {bad=1}
               NR==7 && $0!="OK bye" {bad=1}
               END {print (bad ? "bad" : "ok") " " NR}' "$TMP/out")
check "A4 invalid usernames: SIGNUP refused, no account created" "ok 7" "$verdict"

# ===== B. syntax errors while logged in (D4, D7) =====
exp='OK logged in'
for _ in 1 2 3 4 5 6 7 8 9; do exp+=$'\nERR BADCMD'; done
exp+=$'\nOK 0\nOK bye'
session "B1 wrong arg counts, unknown command, SIGNUP/LOGIN while logged in; session stays in sync" \
    'LOGIN bob pw12345\nDOWNLOAD\nDELETE\nDOWNLOAD a b\nLIST extra\nUPLOAD f\nUPLOAD f 3 4\nFOO bar\nSIGNUP carol pw12345\nLOGIN bob pw12345\nLIST\nQUIT\n' \
    "$exp"

# ===== C. strict parsing (D3) =====
session "C1 lower case, CR, empty line and a double space are all BADCMD" \
    'LOGIN bob pw12345\nlist\nLIST\r\n\nDOWNLOAD  f\nLIST\nQUIT\n' \
    $'OK logged in\nERR BADCMD\nERR BADCMD\nERR BADCMD\nERR BADCMD\nOK 0\nOK bye'

# ===== D. illegal filenames on every command (D4: the payload of a bad-name UPLOAD is consumed) =====
badnames=('../x' '..' 'a/b' '/etc/passwd' '~x' '../bob/ok.txt' "$N64")
req='LOGIN bob pw12345\n'
exp='OK logged in'
for n in "${badnames[@]}"; do
    req+="UPLOAD $n 3\nabc"
    req+="DOWNLOAD $n\n"
    req+="DELETE $n\n"
    exp+=$'\nERR BADCMD\nERR BADCMD\nERR BADCMD'
done
req+='UPLOAD ok.txt 3\nabcLIST\nQUIT\n'
exp+=$'\nOK uploaded\nOK 1\nok.txt 3\nOK bye'
session "D1 bad names rejected by UPLOAD/DOWNLOAD/DELETE; payloads consumed; a valid upload after them works" "$req" "$exp"

# ===== E. boundary names that ARE legal =====
session "E1 63-char name and a name with . _ - are accepted" \
    "LOGIN bob pw12345\nUPLOAD $N63 3\nabcUPLOAD a.b_c-d 3\nxyzDOWNLOAD $N63\nQUIT\n" \
    $'OK logged in\nOK uploaded\nOK uploaded\nOK 3\nabcOK bye'

# ===== F. bad sizes: ERR SIZE and the session ends (D4) =====
for s in 0 -1 abc 3x 262145 99999999999999999999; do
    session "F  UPLOAD size '$s': ERR SIZE, then the server closes" \
        "LOGIN bob pw12345\nUPLOAD f $s\n" $'OK logged in\nERR SIZE'
done

# ===== G. over-long line =====
session "G1 a 500-char unknown command is just BADCMD; the session continues" \
    "LOGIN bob pw12345\n${L500}\nQUIT\n" $'OK logged in\nERR BADCMD\nOK bye'
session "G2 a 600-char line (longer than the buffer): ERR BADCMD, then the server closes" \
    "LOGIN bob pw12345\n${L600}\n" $'OK logged in\nERR BADCMD'

# ===== H. NUL byte and garbage =====
session "H1 a NUL byte inside a line ends the session silently" \
    'LOGIN bob pw12345\nLI\0ST\n' $'OK logged in'
{ printf 'LOGIN bob pw12345\n'; head -c 600 /dev/urandom | tr -d '\n\0' | head -c 300; printf '\nQUIT\n'; } > "$TMP/req"
run_req "H2 300 random bytes as a command line: BADCMD, the session continues" $'OK logged in\nERR BADCMD\nOK bye'

# ===== disk state after everything above: bad input must have created nothing =====
want=$(printf '%s\n' "storage/bob/a.b_c-d" "storage/bob/$N63" "storage/bob/ok.txt" | sort)
check "disk: exactly the three legal files exist" "$want" "$(find storage -type f | sort)"
check "disk: only bob has a directory" "bob" "$(ls -A storage)"
check "disk: no temp files left" "" "$(find storage -name '~*')"
[ ! -e storage/x ] && [ ! -e x ];                    check "disk: ../x did not escape" 0 $?
printf abc | cmp -s - storage/bob/ok.txt;            check "disk: ok.txt content" 0 $?
printf abc | cmp -s - "storage/bob/$N63";            check "disk: 63-char file content" 0 $?
printf xyz | cmp -s - storage/bob/a.b_c-d;           check "disk: a.b_c-d content" 0 $?
alive "server alive after sections A-H"

# ===== I. abrupt disconnects: with $CT client threads, a leaked thread would hang the later sessions =====
mk_disc() {   # mk_disc <variant> <file>
    case $1 in
        0) printf 'LOGIN dave pw12345\nUPLOAD big.bin 100000\n' ;;
        1) printf 'LOGIN dave pw12345\nUPLOAD big.bin 100000\n'; head -c 1 /dev/zero ;;
        2) printf 'LOGIN dave pw12345\nUPLOAD big.bin 100000\n'; head -c 40000 /dev/zero ;;
        3) printf 'LOGIN dave pw12345\nUPLOAD big.bin 100000\n'; head -c 99999 /dev/zero ;;
        4) printf 'LOGIN dave pw12345\nUPLOAD big.bi' ;;
        5) printf 'LOGIN dav' ;;
        6) : ;;
    esac > "$2"
}
count=0
for ((rep = 1; rep <= REPS; rep++)); do
    for v in 0 1 2 3 4 5 6; do
        mk_disc "$v" "$TMP/disc"
        hang_up "$TMP/disc"
        count=$((count + 1))
    done
done
echo "info: $count abrupt disconnects sent (mid-upload at 0, 1, 40000, 99999 of 100000 bytes; mid-line; no data)"
sleep 1
alive "I1 server alive after the disconnects"
check "I2 no file and no temp file left by half-finished uploads" 0 "$(ls -A storage/dave 2>/dev/null | wc -l | tr -d ' ')"

# ===== J. stalled upload: header + 10 of 100000 bytes, connection kept open; the server's receive timeout must drop it =====
printf 'LOGIN dave pw12345\nUPLOAD big.bin 100000\n0123456789' > "$TMP/req"
t0=$SECONDS
XT=$STALL_XT exchange "$TMP/req"; rc=$?
echo "info: stalled upload was dropped after about $((SECONDS - t0)) s"
check "J1 stalled upload: the server closes the connection by itself (status 0, not 124)" 0 $rc
check "J2 stalled upload: nothing but the login reply was sent" "OK logged in" "$(cat "$TMP/out")"
check "J3 stalled upload left no file" 0 "$(ls -A storage/dave 2>/dev/null | wc -l | tr -d ' ')"

# ===== K. after all of that the quota is intact and the server still works =====
head -c 262144 /dev/zero | tr '\0' x > "$TMP/fill.bin"
{
    printf 'LOGIN dave pw12345\n'
    for q in q0 q1 q2 q3; do printf 'UPLOAD %s 262144\n' "$q"; cat "$TMP/fill.bin"; done
    printf 'UPLOAD q4 1\ny'
    for q in q0 q1 q2 q3; do printf 'DELETE %s\n' "$q"; done
    printf 'LIST\nQUIT\n'
} > "$TMP/req"
exp='OK logged in'
for _ in 1 2 3 4; do exp+=$'\nOK uploaded'; done
exp+=$'\nERR QUOTA'
for _ in 1 2 3 4; do exp+=$'\nOK deleted'; done
exp+=$'\nOK 0\nOK bye'
run_req "K1 quota intact: 4 x 256 KB fit, 1 more byte refused, all freed" "$exp"
check "K2 disk empty for dave again" 0 "$(ls -A storage/dave 2>/dev/null | wc -l | tr -d ' ')"

# ---------- shutdown ----------
alive "L1 server alive at the end"
kill -INT $PID
for i in $(seq 200); do kill -0 $PID 2>/dev/null || break; sleep 0.1; done
if kill -0 $PID 2>/dev/null; then
    echo "FAIL shutdown: still running after 20 s"; fail=1
else
    wait $PID; check "L2 exit code after SIGINT" 0 $?
    PID=""
fi

[ $fail -eq 0 ] && echo "BAD INPUT: ALL PASSED" || echo "BAD INPUT: FAILED"
exit $fail