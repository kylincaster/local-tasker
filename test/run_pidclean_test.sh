#!/bin/bash
# One-shot MPI PID Cleaner test: starts the root LocalTasker hub (if not
# already running), runs tools/pidclean-selftest.sh, saves logs, and stops the
# hub again when this script started it.
#
# Usage (sudo is used automatically when not already root):
#   ./test/run_pidclean_test.sh
#
# Results (owned by the invoking user, so they can be removed without sudo):
#   /tmp/pidclean-result.txt   test output
#   /tmp/lt-service.log        server stdout/stderr (contains [pidclean] lines)

set -u

SELF=$(readlink -f "$0")
if [ "$(id -u)" -ne 0 ]; then
    if command -v sudo >/dev/null 2>&1; then
        exec sudo -- "$SELF" "$@"
    fi
    echo "Error: run this script as root (or install sudo)." >&2
    exit 2
fi

REPO=$(cd "$(dirname "$0")/.." && pwd)
OWNER_UID=${SUDO_UID:-$(stat -c %u "$REPO")}
OWNER_GID=${SUDO_GID:-$(stat -c %g "$REPO")}
HUB="$REPO/local-taskerhub"
CLIENT="$REPO/local-tasker"
CONFIG="$REPO/config.ini"
SOCKET="${LT_SOCKET:-/tmp/socket-lt.root}"
SERVICE_LOG="/tmp/lt-service.log"
RESULT_LOG="/tmp/pidclean-result.txt"

for f in "$HUB" "$CLIENT" "$CONFIG" "$REPO/tools/pidclean-selftest.sh"; do
    if [ ! -e "$f" ]; then
        echo "Error: missing required file: $f" >&2
        exit 2
    fi
done
chmod +x "$REPO/tools/pidclean-selftest.sh" 2>/dev/null || true

export LT_SOCKET="$SOCKET"
STARTED_HUB=0
HUB_BG=""

cleanup() {
    if [ "$STARTED_HUB" = "1" ]; then
        echo
        echo "Stopping LocalTasker hub..."
        "$HUB" -k >/dev/null 2>&1 || true
        for _ in 1 2 3 4 5; do
            "$CLIENT" -l >/dev/null 2>&1 || break
            sleep 0.5
        done
        if [ -n "$HUB_BG" ] && kill -0 "$HUB_BG" 2>/dev/null; then
            kill "$HUB_BG" 2>/dev/null || true
        fi
    fi
    # Hand the generated logs back to the invoking user so no sudo is needed
    # to inspect or delete them later.
    for f in "$SERVICE_LOG" "$RESULT_LOG"; do
        [ -e "$f" ] || continue
        chown "$OWNER_UID:$OWNER_GID" "$f" 2>/dev/null || true
        chmod u+rw,go+r "$f" 2>/dev/null || true
    done
}
trap cleanup EXIT INT TERM

if "$CLIENT" -l >/dev/null 2>&1; then
    echo "LocalTasker hub already running; using it."
else
    echo "Starting LocalTasker hub: $HUB --daemon --config $CONFIG"
    : > "$SERVICE_LOG"
    setsid "$HUB" --daemon --config "$CONFIG" </dev/null > "$SERVICE_LOG" 2>&1 &
    HUB_BG=$!
    STARTED_HUB=1
    ready=0
    for _ in $(seq 1 40); do
        if "$CLIENT" -l >/dev/null 2>&1; then
            ready=1
            break
        fi
        sleep 0.25
    done
    if [ "$ready" != "1" ]; then
        echo "Error: hub failed to start. Service log:" >&2
        tail -n 40 "$SERVICE_LOG" >&2
        exit 2
    fi
    sleep 0.5
fi

echo "Running MPI PID Cleaner self-test..."
echo
"$REPO/tools/pidclean-selftest.sh" 2>&1 | tee "$RESULT_LOG"
TEST_RC=${PIPESTATUS[0]}

echo
echo "Saved result:  $RESULT_LOG"
echo "Saved log:     $SERVICE_LOG"
if [ "$TEST_RC" -ne 0 ]; then
    echo "Test FAILED (exit $TEST_RC)."
else
    echo "Test PASSED."
fi
exit "$TEST_RC"
