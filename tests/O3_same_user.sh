#!/bin/bash
# tests/03_same_user.sh - several sessions of ONE user hammer the same file names at the same time
# Usage (project root, after building bin/server):  tests/03_same_user.sh
# Env overrides: PORT (5603), SRV (./bin/server, may be a wrapper), K (6 sessions, must be >= 5),
#                ROUNDS (40 ops per session), CT (8 client threads), WT (3 workers),
#                TO (10 s per reply; use 60 under TSan/Valgrind), SEED (1)
#
# The scheduler decides the interleaving, so exact replies are not known in advance and a
# whole-session cmp is impossible. Each check below must hold for EVERY interleaving:
#   1. every reply is legal for its command, and every body is complete (no torn or mixed data)
#   2. each DOWNLOAD returns bytes that a successful UPLOAD of that same name wrote
#   3. per name: successful uploads - successful deletes = 1 if the file is on disk, else 0
#   4. a fresh LIST equals the disk exactly, and the bytes on disk fit the quota
#   5. after the load, the quota is fully reusable: 4 x 256 KB fit, one more byte is refused
export LC_ALL=C
PORT=${PORT:-5603}
SRV=${SRV:-./bin/server}
K=${K:-6}
ROUNDS=${ROUNDS:-40}
CT=${CT:-8}
WT=${WT:-3}
TO=${TO:-10}
SEED=${SEED:-1}
U=hammer
NAMES=(f0 f1 f2 f3 f4 f5)
# self-describing upload body: "s<session>r<round>n<size>", then spaces, then "\n".
# Its total length must equal <size>, so a torn or mixed body fails the match.
re='^(s[0-9]+r[0-9]+n([0-9]+))[ ]*$'
lre='^f[0-9]+ [0-9]+$'      # one LIST line: "<name> <size>"
fail=0
PID=""
TMP=$(mktemp -d)

cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; rm -rf "$TMP"; }
trap cleanup EXIT

if [ "$K" -lt 5 ]; then echo "K must be >= 5"; exit 2; fi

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

# One session. Every outcome is appended to its own log, so sessions never share a file.
hammer() {
    local i=$1 k j r name size tok tn pad sp n line body b log=$TMP/s$1.log
    RANDOM=$((SEED * 100 + i))     # reproducible op mix per session (replies still depend on scheduling)
    exec 3<>/dev/tcp/127.0.0.1/$PORT || { echo "BAD connect" >> "$log"; return; }
    printf 'LOGIN %s pw12345\n' "$U" >&3
    IFS= read -r -t "$TO" line <&3
    if [ "$line" != "OK logged in" ]; then echo "BAD login: $line" >> "$log"; exec 3>&-; return; fi

    for ((k = 0; k < ROUNDS; k++)); do
        r=$((RANDOM % 10))
        name=${NAMES[RANDOM % ${#NAMES[@]}]}

        if [ "$r" -lt 4 ]; then                                     # UPLOAD (40%)
            size=$((32 + RANDOM * 8 % 200000))
            tok="s${i}r${k}n${size}"
            pad=$((size - ${#tok} - 1))
            printf -v sp '%*s' "$pad" ''
            printf 'UPLOAD %s %s\n%s%s\n' "$name" "$size" "$tok" "$sp" >&3
            IFS= read -r -t "$TO" line <&3 || { echo "BAD upload: no reply" >> "$log"; break; }
            case $line in
                "OK uploaded")               echo "UPOK $name $tok" >> "$log" ;;
                "ERR EXISTS" | "ERR QUOTA")  echo "UPFAIL $name ${line#ERR }" >> "$log" ;;
                *)                           echo "BAD upload reply: $line" >> "$log"; break ;;
            esac

        elif [ "$r" -lt 7 ]; then                                   # DOWNLOAD (30%)
            printf 'DOWNLOAD %s\n' "$name" >&3
            IFS= read -r -t "$TO" line <&3 || { echo "BAD download: no reply" >> "$log"; break; }
            case $line in
                "OK "*)
                    n=${line#OK }
                    case $n in ''|*[!0-9]*) echo "BAD download header: $line" >> "$log"; break ;; esac
                    if [ "$n" -lt 1 ] || [ "$n" -gt 262144 ]; then
                        echo "BAD download size: $n" >> "$log"; break
                    fi
                    # bash read -N reads exactly n bytes and never reads ahead (head -c would eat the next reply)
                    IFS= read -r -t $((TO * 2)) -N "$n" body <&3 || { echo "BAD download: short body" >> "$log"; break; }
                    b=${body%$'\n'}
                    tn=-1
                    if [[ $b =~ $re ]]; then tok=${BASH_REMATCH[1]}; tn=${BASH_REMATCH[2]}; fi
                    if [ "$tn" = "$n" ] && [ "${#body}" -eq "$n" ]; then
                        echo "DLOK $name $tok" >> "$log"
                    else
                        echo "BAD download body for $name: declared $n, got ${#body} bytes" >> "$log"; break
                    fi ;;
                "ERR NOTFOUND")  echo "DLNF $name" >> "$log" ;;
                *)               echo "BAD download reply: $line" >> "$log"; break ;;
            esac

        elif [ "$r" -lt 9 ]; then                                   # DELETE (20%)
            printf 'DELETE %s\n' "$name" >&3
            IFS= read -r -t "$TO" line <&3 || { echo "BAD delete: no reply" >> "$log"; break; }
            case $line in
                "OK deleted")    echo "DELOK $name" >> "$log" ;;
                "ERR NOTFOUND")  echo "DELNF $name" >> "$log" ;;
                *)               echo "BAD delete reply: $line" >> "$log"; break ;;
            esac

        else                                                        # LIST (10%)
            printf 'LIST\n' >&3
            IFS= read -r -t "$TO" line <&3 || { echo "BAD list: no reply" >> "$log"; break; }
            case $line in
                "OK "*)  n=${line#OK } ;;
                *)       echo "BAD list reply: $line" >> "$log"; break ;;
            esac
            case $n in ''|*[!0-9]*) echo "BAD list count: $n" >> "$log"; break ;; esac
            for ((j = 0; j < n; j++)); do
                IFS= read -r -t "$TO" line <&3 || {
                    echo "BAD list: missing entry $((j + 1)) of $n" >> "$log"
                    break 2
                }
                [[ $line =~ $lre ]] || {
                    echo "BAD list line: $line" >> "$log"
                    break 2
                }
            done
        fi
    done

    printf 'QUIT\n' >&3
    IFS= read -r -t "$TO" line <&3
    if [ "$line" = "OK bye" ]; then echo "END" >> "$log"; else echo "BAD quit: $line" >> "$log"; fi
    exec 3>&-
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

# ---------- setup: create the shared user ----------
out=$(talk $'SIGNUP hammer pw12345\nQUIT\n')
check "setup: signup" $'OK signed up\nOK bye' "$out"

# ---------- load: K sessions of the same user, all at once ----------
echo "running $K sessions of user $U, $ROUNDS ops each ($CT client threads, $WT workers)"
pids=()
for ((i = 1; i <= K; i++)); do
    hammer "$i" & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done

# ---------- check 1: every session finished, and no reply was malformed ----------
LOGS=("$TMP"/s[0-9]*.log)
check "all $K sessions reached a clean QUIT" "$K" "$(grep -lx 'END' "${LOGS[@]}" | wc -l | tr -d ' ')"
check "no malformed reply in any session" "" "$(grep -h '^BAD' "${LOGS[@]}" | head -5)"

UPOK=$(grep -h '^UPOK '    "${LOGS[@]}" | wc -l | tr -d ' ')
UPFAIL=$(grep -h '^UPFAIL' "${LOGS[@]}" | wc -l | tr -d ' ')
DLOK=$(grep -h '^DLOK '    "${LOGS[@]}" | wc -l | tr -d ' ')
DELOK=$(grep -h '^DELOK '  "${LOGS[@]}" | wc -l | tr -d ' ')
echo "info: uploads ok=$UPOK refused=$UPFAIL, downloads ok=$DLOK, deletes ok=$DELOK"
check "the load used uploads, downloads and deletes" "yes" \
      "$([ "$UPOK" -gt 0 ] && [ "$DLOK" -gt 0 ] && [ "$DELOK" -gt 0 ] && echo yes)"

# ---------- check 2: per name, successful uploads - successful deletes = presence on disk ----------
for name in "${NAMES[@]}"; do
    ups=$(grep -h "^UPOK $name " "${LOGS[@]}" | wc -l | tr -d ' ')
    dels=$(grep -h "^DELOK $name\$" "${LOGS[@]}" | wc -l | tr -d ' ')
    if [ -e "storage/$U/$name" ]; then want=1; else want=0; fi
    check "$name: uploads($ups) - deletes($dels) = $want (on disk)" "$want" "$((ups - dels))"
done

# ---------- check 3: every download returned bytes that a successful upload of that name wrote ----------
ALL=$TMP/all.log
cat "${LOGS[@]}" > "$ALL"
orphans=$(awk 'FNR == NR { if ($1 == "UPOK") seen[$2 " " $3] = 1; next }
               $1 == "DLOK" && !(($2 " " $3) in seen) { print }' "$ALL" "$ALL" | head -5)
check "every download matches a successful upload of that name" "" "$orphans"

# ---------- check 4: a fresh LIST equals the disk, and the bytes fit the quota ----------
disk=$(find "storage/$U" -mindepth 1 -maxdepth 1 -printf '%f %s\n' 2>/dev/null | sort)
ndisk=$(printf '%s' "$disk" | grep -c .)
out=$(talk $'LOGIN hammer pw12345\nLIST\nQUIT\n')
check "LIST header counts the files on disk" "OK $ndisk" "$(printf '%s\n' "$out" | sed -n 2p)"
check "LIST body equals the disk (names and sizes)" "$disk" "$(printf '%s\n' "$out" | sed '1,2d;$d' | sort)"

sum=$(printf '%s\n' "$disk" | awk '{ s += $2 } END { print s + 0 }')
check "bytes on disk within the quota" "yes" "$([ "$sum" -le 1048576 ] && echo yes)"

bad=""
for f in "storage/$U"/*; do
    [ -e "$f" ] || continue
    body=$(cat "$f"; printf x); body=${body%x}; b=${body%$'\n'}
    if [[ $b =~ $re ]] && [ "$(size_of "$f")" -eq "${BASH_REMATCH[2]}" ]; then :; else bad+="$f "; fi
done
check "every file left on disk is one complete upload" "" "$bad"

# ---------- check 5: the quota is fully reusable after the load ----------
head -c 262144 /dev/zero | tr '\0' x > "$TMP/fill.bin"
{
    printf 'LOGIN %s pw12345\n' "$U"
    for n in "${NAMES[@]}"; do printf 'DELETE %s\n' "$n"; done
    printf 'LIST\n'
    for q in q0 q1 q2 q3; do printf 'UPLOAD %s 262144\n' "$q"; cat "$TMP/fill.bin"; done
    printf 'UPLOAD q4 1\ny'
    for q in q0 q1 q2 q3; do printf 'DELETE %s\n' "$q"; done
    printf 'LIST\nQUIT\n'
} > "$TMP/q_req"
{
    printf 'OK logged in\n'
    for n in "${NAMES[@]}"; do
        if [ -e "storage/$U/$n" ]; then printf 'OK deleted\n'; else printf 'ERR NOTFOUND\n'; fi
    done
    printf 'OK 0\n'
    for q in q0 q1 q2 q3; do printf 'OK uploaded\n'; done
    printf 'ERR QUOTA\n'
    for q in q0 q1 q2 q3; do printf 'OK deleted\n'; done
    printf 'OK 0\nOK bye\n'
} > "$TMP/q_exp"

exec 3<>/dev/tcp/127.0.0.1/$PORT
timeout 60 cat <&3 > "$TMP/q_resp" & RPID=$!
cat "$TMP/q_req" >&3
wait $RPID
exec 3>&-
if cmp -s "$TMP/q_resp" "$TMP/q_exp"; then
    echo "PASS quota reusable: 4 x 256 KB fit, 1 more byte refused, all freed"
else
    echo "FAIL quota reuse differs: $(cmp "$TMP/q_resp" "$TMP/q_exp" 2>&1)"
    fail=1
fi
check "no files left on disk after cleanup" "0" "$(find "storage/$U" -mindepth 1 2>/dev/null | wc -l | tr -d ' ')"

# ---------- shutdown ----------
kill -INT $PID
for i in $(seq 200); do kill -0 $PID 2>/dev/null || break; sleep 0.1; done
if kill -0 $PID 2>/dev/null; then
    echo "FAIL shutdown: still running after 20 s"; fail=1
else
    wait $PID; check "exit code after SIGINT" 0 $?
    PID=""
fi

[ $fail -eq 0 ] && echo "SAME USER: ALL PASSED" || echo "SAME USER: FAILED"
exit $fail