#!/usr/bin/env bash
# Step 3 determinism check: record live, replay the recording, and require the
# state machine output to be byte-for-byte identical.
#
# Usage: scripts/check_replay.sh [SECONDS] [COIN ...]
#   SECONDS   how long to record (default 60); halfway through, the connection
#             is dropped on purpose so the reconnect path is covered too
#   COIN      coins to subscribe to (default: BTC ETH)
# Environment:
#   POLICY    state machine policy for the recording (default: dry-once)
#
# Exit status: 0 if live and replay match and no logged action differs from
# the replayed decision, 1 otherwise.

set -euo pipefail

cd "$(dirname "$0")/.."
secs="${1:-60}"
shift || true
coins=("$@")
if [ ${#coins[@]} -eq 0 ]; then coins=(BTC ETH); fi
policy="${POLICY:-dry-once}"

cmake --build build >/dev/null

dir="$(mktemp -d)"
log="$dir/session.blog"
echo "recording ${secs}s of ${coins[*]}, policy ${policy} (forced reconnect at $((secs / 2))s) into $dir"

./build/babobot --log "$log" --policy "$policy" --debug-disconnect-after "$((secs / 2))" "${coins[@]}" \
    >"$dir/live.txt" 2>"$dir/live.err" &
pid=$!
sleep "$secs"
kill -INT "$pid"
wait "$pid"

./build/babobot --replay "$log" >"$dir/replay.txt" 2>"$dir/replay.err"

echo "live:   $(wc -l <"$dir/live.txt" | tr -d ' ') lines, $(grep -c ' bid=' "$dir/live.txt" || true) book updates"
grep -E 'disconnect|reconnect|warning' "$dir/live.err" | sed 's/^/        /' || true
grep -E ' decide |_logged |session_end' "$dir/live.txt" | sed 's/^/        /'
cat "$dir/replay.err" | sed 's/^/replay: /;s/^replay: replay: /replay: /'

if grep -q 'action_mismatch' "$dir/live.txt" "$dir/replay.txt"; then
    echo "RESULT: ACTION MISMATCH - a logged action differs from the decision:"
    grep -h 'action_mismatch' "$dir/live.txt" "$dir/replay.txt" | head -5
    echo "files kept in $dir"
    exit 1
elif cmp -s "$dir/live.txt" "$dir/replay.txt"; then
    echo "RESULT: identical - deterministic"
    exit 0
else
    echo "RESULT: DIFFERENT - first differences:"
    diff "$dir/live.txt" "$dir/replay.txt" | head -20
    echo "files kept in $dir"
    exit 1
fi
