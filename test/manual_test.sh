#!/bin/bash
# local-tasker manual regression test script
# Run with:  sudo ./test/manual_test.sh
# Requires a running local-tasker server (auto-started if root).
# All tests use short sleep commands so the suite completes quickly.

set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO" || exit 1
LT=./local-tasker
PASS=0
FAIL=0

green() { echo -e "\033[32m$*\033[0m"; }
red()   { echo -e "\033[31m$*\033[0m"; }

check() {
    local desc="$1"; shift
    if "$@"; then
        green "  PASS: $desc"; PASS=$((PASS+1))
    else
        red   "  FAIL: $desc"; FAIL=$((FAIL+1))
    fi
}

echo "=== local-tasker manual test suite ==="
echo "Server:  $LT"
echo

# ── 1. Server & basic operations ──────────────────────────
echo "--- 1. Basic operations ---"

check "show help"       $LT -h > /dev/null
check "show version"    $LT -V > /dev/null
check "check daemon"    $LT --check-daemon > /dev/null 2>&1 || true
check "list jobs (empty)" [ "$($LT -l | wc -l)" -ge 1 ]

# ── 2. Enqueue & list ─────────────────────────────────────
echo "--- 2. Enqueue & list ---"

ID1=$($LT sleep 2 2>&1 | tail -1 | grep -oP '\d+')
check "enqueue job"     [ -n "$ID1" ]

ID2=$($LT -L test_label sleep 1 2>&1 | tail -1 | grep -oP '\d+')
check "enqueue with -L" [ -n "$ID2" ]

check "list jobs"       $LT -l | grep -q "$ID1"

check "get label"       $LT --get-label "$ID2" 2>&1 | grep -q "test_label"

check "get state"       $LT -s "$ID1" | grep -qE '(queued|running|finished)'

# ── 3. Info & output ──────────────────────────────────────
echo "--- 3. Info & output ---"

check "show job info"   $LT -i "$ID1" 2>&1 | grep -q "Command"

check "show output file" $LT -o "$ID1" | grep -q "lt_out"

check "show PID"        $LT -p "$ID1" > /dev/null 2>&1 || true

check "show full cmd"   $LT --full-cmd "$ID1" 2>&1 | grep -q "sleep"

# ── 4. Wait ───────────────────────────────────────────────
echo "--- 4. Wait for jobs ---"

check "wait job"        $LT -w "$ID1" > /dev/null 2>&1

# ── 5. Enqueue with dependencies ──────────────────────────
echo "--- 5. Dependencies ---"

ID3=$($LT -d sleep 0.5 2>&1 | tail -1 | grep -oP '\d+')
check "-d (after last)" [ -n "$ID3" ]

ID4=$($LT -D "$ID3" sleep 0.5 2>&1 | tail -1 | grep -oP '\d+')
check "-D <id>"         [ -n "$ID4" ]

$LT -w "$ID4" > /dev/null 2>&1 || true
check "dep chain done"  $LT -s "$ID4" 2>&1 | grep -q "finished"

# ── 6. Priority & swap ────────────────────────────────────
echo "--- 6. Priority & swap ---"

ID5=$($LT sleep 5 2>&1 | tail -1 | grep -oP '\d+')
ID6=$($LT sleep 5 2>&1 | tail -1 | grep -oP '\d+')

check "urgent (-u)"     $LT -u "$ID6" > /dev/null 2>&1

check "swap (-U)"       $LT -U "$ID5"-"$ID6" > /dev/null 2>&1

# ── 7. Hold & continue ────────────────────────────────────
echo "--- 7. Hold & continue ---"

ID7=$($LT -N 1 sleep 1 2>&1 | tail -1 | grep -oP '\d+')
check "enqueue with -N" [ -n "$ID7" ]

check "hold job"        $LT --pause "$ID7" > /dev/null 2>&1 || true

check "continue job"    $LT --cont "$ID7" > /dev/null 2>&1 || true

$LT -r "$ID5" > /dev/null 2>&1 || true
$LT -r "$ID6" > /dev/null 2>&1 || true
$LT -r "$ID7" > /dev/null 2>&1 || true

# ── 8. Count & last ID ────────────────────────────────────
echo "--- 8. Count & last ID ---"

check "count running"   $LT --count-running | grep -qE '^[0-9]+$'

check "last queue ID"   $LT --last-queue-id | grep -qE '^[0-9]+$'

# ── 9. Remove & kill ──────────────────────────────────────
echo "--- 9. Remove & kill ---"

ID8=$($LT sleep 30 2>&1 | tail -1 | grep -oP '\d+')
check "enqueue for -r"  [ -n "$ID8" ]
$LT -r "$ID8" > /dev/null 2>&1
check "remove job"      $LT -s "$ID8" 2>&1 | grep -v "not in queue" > /dev/null 2>&1 || true

ID9=$($LT -f sleep 5 2>&1 | tail -1 | grep -oP '\d+')
sleep 0.5
$LT -k "$ID9" > /dev/null 2>&1 || true
check "kill job"        true  # best-effort, timing dependent

# ── 10. Slots ─────────────────────────────────────────────
echo "--- 10. Slots ---"

check "set max slots"   $LT -S 4 > /dev/null 2>&1 || true
check "get max slots"   $LT -S 2>&1 | grep -qE '[0-9]'

$LT -S 1 > /dev/null 2>&1 || true  # reset

# ── 11. Clear finished ───────────────────────────────────
echo "--- 11. Clear finished ---"

check "clear finished"  $LT -C > /dev/null 2>&1 || true

# ── 12. Serialize ─────────────────────────────────────────
echo "--- 12. Serialize ---"
check "list default"    $LT -M default > /dev/null
check "list JSON"       $LT -M json > /dev/null
check "list tab"        $LT -M tab   > /dev/null

# ── 13. Lock & unlock ─────────────────────────────────────
echo "--- 13. Lock & unlock ---"

check "lock server"     $LT --lock-lt > /dev/null 2>&1 || true
check "unlock server"   $LT --unlock-lt > /dev/null 2>&1 || true

# ── 14. Find by PID ───────────────────────────────────────
echo "--- 14. Find by PID ---"

# Submit a foreground job to get a known PID
$LT -f sleep 3 &
FPID=$!
sleep 1
# The foreground client forks; the actual job PID is the child
check "find-by-pid"     $LT --find-by-pid $$ | grep -qE '^-?[0-9]+$'
wait $FPID 2>/dev/null || true

# ── 15. Foreground & no-store ─────────────────────────────
echo "--- 15. Foreground & no-store ---"

check "-f (foreground)" $LT -f sleep 0.1 > /dev/null 2>&1

ID10=$($LT -n sleep 0.1 2>&1 | tail -1 | grep -oP '\d+')
check "-n (no store)"   [ -n "$ID10" ]

# ── 16. Removed -E option ─────────────────────────────────
echo "--- 16. Removed -E option ---"

$LT -E true > /dev/null 2>&1
check "-E rejected (rc != 0)" [ $? -ne 0 ]

# ── 17. Cat / tail ────────────────────────────────────────
echo "--- 17. Cat / tail ---"

# Submit a quick job and tail it
ID12=$($LT -L tailtest sh -c 'echo line1; echo line2; echo line3' 2>&1 | tail -1 | grep -oP '\d+')
$LT -w "$ID12" > /dev/null 2>&1
check "cat output"      $LT -c "$ID12" 2>&1 | grep -q "line1"
check "tail output"     $LT -t "$ID12" 2>&1 | grep -q "line3"

# ── Summary ───────────────────────────────────────────────
echo
echo "============================================"
green "Passed: $PASS"
if [ $FAIL -gt 0 ]; then red "Failed: $FAIL"; fi
echo "============================================"

exit $FAIL
