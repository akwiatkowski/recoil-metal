#!/usr/bin/env bash
# Run from the repository root. Assets and generated images never enter git.
set -euo pipefail

capture_dir=${1:-build/hud-acceptance}
fa_install=${FA_INSTALL:-/Volumes/Samsung_T5/faf/Supreme Commander Forged Alliance}
capture_binary=${CAPTURE_BINARY:-./build/recoil-metal}
capture_width=${CAPTURE_WIDTH:-1600}
capture_height=${CAPTURE_HEIGHT:-900}
capture_backing=${CAPTURE_BACKING:-1}
test -f "$fa_install/maps/SCMP_009/SCMP_009.scmap"
test -x "$capture_binary"
mkdir -p "$capture_dir"

capture() {
    local name=$1 seconds=$2 fixture=$3 expected=$4
    shift 4
    local pass
    for pass in first repeat; do
        local hashes=(--hash-log "$capture_dir/$name.hashes")
        if [[ $pass == repeat ]]; then
            hashes=(--check-hash-log "$capture_dir/$name.hashes")
        fi
        if ! mise exec -- "$capture_binary" "$fa_install/maps/SCMP_009/SCMP_009.scmap" \
            --gamedata "$fa_install/gamedata" --skirmish --armies 2 \
            --play "$seconds" --replay-commands "$fixture" \
            --focus --backing "$capture_backing" "$@" "${hashes[@]}" \
            --screenshot "$capture_dir/$name.$pass.png" "$capture_width" "$capture_height" \
            >"$capture_dir/$name.$pass.log" 2>&1; then
            tail -30 "$capture_dir/$name.$pass.log" >&2
            return 1
        fi
        if ! grep -Eq "$expected" "$capture_dir/$name.$pass.log"; then
            echo "Unexpected HUD state: $name ($pass)" >&2
            tail -20 "$capture_dir/$name.$pass.log" >&2
            return 1
        fi
    done
    grep -Eq 'determinism: MATCH' "$capture_dir/$name.repeat.log"
    cmp "$capture_dir/$name.first.png" "$capture_dir/$name.repeat.png"
    echo "$name: matching pixels and simulation hashes"
}

if [[ ${CAPTURE_SCENARIOS:-all} == guard ]]; then
    # Guard on the retail map: the factory trains a tank (unit 5) and a mortar (unit 6);
    # the mortar guards the tank, the tank walks 250 elmos east across SCMP_009 terrain.
    # Fifty seconds later the guard order still stands and the guard has left the factory
    # apron, so the escort followed rather than sat. Two runs must agree to the pixel.
    capture guard 520 tests/fixtures/hud-guard.commands \
        'hud-order: unit=6:1 kind=guard target=5:1 at=5[5-9][0-9][0-9],' \
        --select-type UEL0103 --look 5520 2772 220
    for pass in first repeat; do
        grep -Eq 'hud-state: selected=1 types=1' "$capture_dir/guard.$pass.log"
    done
    echo "HUD guard artifacts: $capture_dir"
    exit 0
fi

capture extractor-upgrade 10 tests/fixtures/hud-extractor-upgrade.commands \
    'hud-state: selected=1 types=1 work=UPGRADING progress=[1-9][0-9]* flow=ACTIVE queued=1' \
    --select-type UEB1103 --look 5410 2772 450
for pass in first repeat; do
    grep -Eq 'hud-build-option: id=UEB1302 upgrade=1 queued-upgrade=1' \
        "$capture_dir/extractor-upgrade.$pass.log"
    test -s "$capture_dir/extractor-upgrade.$pass.png"
done
capture extractor-queue 10 tests/fixtures/hud-extractor-queue.commands \
    'hud-state: selected=1 types=1 work=UPGRADING progress=[1-9][0-9]* flow=ACTIVE queued=2' \
    --select-type UEB1103 --look 5410 2772 450
for pass in first repeat; do
    grep -Eq 'production panel: 2 rows, repeat=off' "$capture_dir/extractor-queue.$pass.log"
done
# The assist order a right-click submits: the ACU builds the factory, the factory starts a
# tank, and the ACU is told to assist it. Mid-production the ACU's order reads assist and
# the shot carries the helper's stream into the pad and the panel's ASSIST line. Selecting
# the ACU is what puts the assist order on the hud-order line.
capture assist 46 tests/fixtures/hud-assist.commands \
    'hud-order: unit=0:1 kind=assist target=4:1' \
    --select-type UEL0001 --look 5410 2772 450
# No mex-upgrade-assist capture: the same fixture runs, but that camera's forest frame hit a
# ±1-LSB texel flake on one of four identical runs — pre-existing renderer noise, not the
# scenario — and a byte-exact gate cannot afford it. test_assist.cpp covers the sim side.
if [[ ${CAPTURE_SCENARIOS:-all} == upgrade ]]; then
    echo "HUD upgrade artifacts: $capture_dir"
    exit 0
fi
if [[ ${CAPTURE_SCENARIOS:-all} == toggle ]]; then
    # The extractor's authored Production toggle fills its dead Repair slot at the
    # retail preferred position, rendered visibly disabled: the hovered inspector
    # reads NOT IMPLEMENTED rather than an order card. Two runs must agree to the
    # pixel and the hash.
    capture toggle 10 tests/fixtures/hud-toggle.commands \
        'hud-state: selected=1 types=1 work=NONE' \
        --select-type UEB1103 --hover-command 9 --look 5410 2772 450
    for pass in first repeat; do
        grep -Eq 'command inspector: NOT IMPLEMENTED' "$capture_dir/toggle.$pass.log"
    done
    echo "HUD toggle artifacts: $capture_dir"
    exit 0
fi
if [[ ${CAPTURE_SCENARIOS:-all} == vivid ]]; then
    # The end-to-end skirmish climax, no orders needed: the scripted Aeon column
    # reaches the UEF base around 560s and the commander bleeds out at 593.9s. At
    # 588s the rack, build palette, commander card, melee, scorch and dust are all
    # live. Two runs must agree to the pixel and the hash.
    capture vivid 588 tests/fixtures/hud-vivid.commands \
        'hud-state: selected=1 types=1 work=NONE' \
        --select-type UEL0001 --look 5520 2772 300
    for pass in first repeat; do
        grep -Eq 'combat: [1-9][0-9]* shots fired, [1-9] in flight' \
            "$capture_dir/vivid.$pass.log"
        grep -Eq 'army 0 commander: [1-9][0-9]* of 12000 hp' "$capture_dir/vivid.$pass.log"
        grep -Eq 'roster: 1 type\(s\) selected' "$capture_dir/vivid.$pass.log"
        test -s "$capture_dir/vivid.$pass.png"
    done
    echo "HUD vivid artifacts: $capture_dir"
    exit 0
fi

capture construction 12 tests/fixtures/hud-construction.commands \
    'hud-state: selected=1 types=1 work=BUILDING progress=[1-9][0-9] flow=ACTIVE queued=0' \
    --select-type UEL0001
capture mixed 22 tests/fixtures/hud-construction.commands \
    'hud-state: selected=3 types=3 work=NONE' --select 3 --look 5400 2772 160
capture production 405 tests/fixtures/hud-production.commands \
    'hud-state: selected=1 types=1 work=BUILDING .*queued=30' --select-type UEB0101 --look 5410 2772 160
# The stall now lands far later than the 410s the scenario was tuned to: eabd939 tied
# Construction rows to the queue's active head, so the funded% denominator is the build
# actually worked (~20 energy/s), not 30 queued tanks' ~500 energy/s — a <1% readout
# cannot occur, steady state is ~24%. The army also banks ~3600 energy before the queue
# goes in, so the buffer only empties once ~20 tanks are through (~700s). The scenario's
# job is unchanged: prove the partial-funding display while the buffer sits at zero.
capture starved 700 tests/fixtures/hud-production.commands \
    'hud-state: selected=1 types=1 work=BUILDING .*flow=[0-9]{1,2}% FUNDED queued=[0-9]+' --select-type UEB0101 --look 5410 2772 160
# Income still trickles in: this is an energy stall, not a claim of zero progress.
grep -Eq 'economy: .* / 0 energy,.* [0-9]{1,2}% funded' "$capture_dir/starved.first.log"
for scenario in production starved; do
    for pass in first repeat; do
        grep -Eq 'production panel: 1 rows, repeat=off' "$capture_dir/$scenario.$pass.log"
    done
done
for scenario in construction production starved; do
    grep -Eq 'construction bars: 1' "$capture_dir/$scenario.first.log"
done
echo "HUD artifacts: $capture_dir"
