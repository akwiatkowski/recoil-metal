#!/usr/bin/env bash
# Record and replay in separate processes. The golden is a different question:
# does today's simulation still agree with an older build?
set -euo pipefail
binary=$1
map=$2
gamedata=$3
out=$(mktemp -d "$(dirname "$binary")/replay.XXXXXX")
echo "Replay artifacts: $out"

# Include the first factory roll-off (about 68 seconds on SCMP_009).
# Use the same small offscreen surface as Makefile's verify.
match() {
    local name=$1
    shift
    if ! "$binary" "$map" --gamedata "$gamedata" --skirmish --armies 2 --play 90 \
        --screenshot "$out/$name.png" 320 240 "$@" >"$out/$name.log" 2>&1; then
        tail -30 "$out/$name.log" >&2
        return 1
    fi
    grep -E '^(commands|replay|determinism):' "$out/$name.log"
}

match live --command-log "$out/orders" --hash-subsystems --hash-log "$out/live.hash"
grep -q '^[0-9][0-9]* post-spawn ' "$out/orders" || {
    echo 'Opening did not exercise a post-spawn order' >&2
    exit 1
}
match replay --replay-commands "$out/orders" --check-hash-log "$out/live.hash" --hash-subsystems --hash-log "$out/replay.hash"
grep -q '^determinism: MATCH ' "$out/replay.log"
cmp "$out/live.hash" "$out/replay.hash"

# Negative control: omit the final order. The first different tick must be
# the tick of that order, not a header mismatch or an earlier divergence.
last_tick=$(tail -1 "$out/orders" | cut -d' ' -f1)
sed '$d' "$out/orders" | awk '/^issue-count / { $2-- } { print }' >"$out/short.orders"
match changed --replay-commands "$out/short.orders" --check-hash-log "$out/live.hash"
grep -q "^determinism: DIVERGED at tick $last_tick " "$out/changed.log"
grep 'subsystem commands: recorded' "$out/changed.log"
