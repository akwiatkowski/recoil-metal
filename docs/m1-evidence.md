# M1 evidence map

Use with the [workflow contracts](m1-workflows.md). Run from the repo root. Set `RM_FA_ROOT` to an owned FA install. Preserve `$out` for this candidate; never reuse an old output directory.

```bash
b=build/p0-release
out=$(mktemp -d build/m1.XXXXXX)
map="$RM_FA_ROOT/maps/SCMP_009/SCMP_009.scmap"
mise exec -- make check-fa build BUILD="$b"
# C: narrow to one suite with -# '[#test_minimap]' etc.
mise exec -- "$b/rm_tests" -# '[#test_cli],[#test_army],[#test_minimap],[#test_orbit_camera],[#test_fa_ui],[#test_unit_scenarios],[#test_command_queue],[#test_economy],[#test_hud],[#test_fa_match],[#test_fa_intel],[#test_match],[#test_reclaim],[#test_assist]' -r junit -o "$out/cases.xml"
# N: one focused native run, not the full layout or faction matrix.
mise exec -- python3 tools/input_acceptance.py --binary "$b/recoil-metal" --map "$map" \
  --gamedata "$RM_FA_ROOT/gamedata" --output "$out/native" --profiles standard --backings 1 --factories UEB0101
# O: ACU opening without a supplied factory.
mise exec -- make test-opening-ui BUILD="$b"
# E: native upgrade and recovery after independent replay setups.
mise exec -- make test-economy-ui BUILD="$b"
# S: use a real scout and an unarmed enemy fixture.
mise exec -- make test-scout-ui BUILD="$b"
# Q: queue four products, advance the third, cancel the last and observe completion.
mise exec -- make test-queue-ui BUILD="$b"
# E9: compare same-job progress, repair combat damage, reclaim the attacker's wreck.
mise exec -- make test-engineering-ui BUILD="$b"
# A: native Attack through destruction, separate from N's cancellation checks.
mise exec -- make test-attack-ui BUILD="$b"
# P, U, G, V respectively. Save each result separately; HUD checks use grep -E.
for t in test-build-preview test-upgrade-ui test-guard-ui verify; do
  mise exec -- make "$t" BUILD="$b" GOLDEN_SHOT="$out/verdict.png" >"$out/$t.log" 2>&1
  echo "$t: $?"
done
# R: isolate a later fixture after an earlier capture stops the HUD script.
# Set fixture, seconds and unit to a triple from the table.
mise exec -- "$b/recoil-metal" "$map" --gamedata "$RM_FA_ROOT/gamedata" --skirmish --armies 2 \
  --play "$seconds" --replay-commands "tests/fixtures/hud-$fixture.commands" --focus \
  --select-type "$unit" --screenshot "$out/$fixture-$seconds.png" 1600 900
```

C names below abbreviate `tests/test_NAME.cpp`. N = native log; P = preview; U/G = upgrade/guard captures; V = `verify.log` in the build directory plus verdict PNG; R = isolated replay, not an input test. H = human run from the workflow contract. A dash means no automated proof of the required action.

| ID | Check first | Boundary to inspect |
|---|---|---|
| 01 | N + V archive count, starts, HUD | Real map startup, not asset-free fallback |
| 02 | C cli, army; V seat lines | Explicit alternate configuration needs its own launch |
| 03 | N `UEL0001` Move | Spawned player, not injected factory |
| 04 | N per-product lines; G; C command_queue | Guard target and cancellation, not combat |
| 05 | S Shift-pan, wheel, minimap jump and orders | Both landings must match the requested world coordinates |
| 06 | O `--opening-acceptance`; N AUTO MEX | O checks refusal without spending, second marker, foundation and increased mass income |
| 07 | N `UEL0105 placed and completed UEB1101` | Completion, not just intake |
| 08 | O `--opening-acceptance` | Verify valid ghost, matching accepted order and foundation, selection and engineer tray |
| 09 | N `UEL0105`, `UEL0201` | Supplied factory only |
| 10 | Q reorder; N production pagination; C `[factory-advance]` | Stable IDs, cancel and completion order; replay and save/load |
| 11 | N T2 factory; E extractor; U | Native selection transfer and income after upgrade |
| 12 | E9 engineering; N Assist; C assist, match, reclaim | Check work per tick, HP restoration, net stored mass minus generation and empty orders |
| 13 | E recovery from `hud-production.commands` at 405 s | Observe HUD shortage, pause the same job, build power, resume, finish original batch |
| 14 | S `--scout-acceptance` | Check contacts, world draws and minimap before sight, on arrival and during hidden movement |
| 15 | A `--attack-acceptance`; N cancellation | A verifies target, attributed HP loss, kill and empty queue; compare `attack.png.hit.png` with `attack.png` |
| 16 | H; V attacker wave | Idle defeat is not defense |
| 17 | H; C hud, fa_ui; R `construction 12 UEL0001` | Capture cannot answer for a player |
| 18 | H; C fa_match | No automated human victory evidence |
| 19 | V commander loss, team verdict and PNG; C fa_match | Require both correct team and visible verdict |
| 20 | H — | Separate test launches cannot demonstrate user exit and clean restart |
