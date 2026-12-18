# M1 assessment 01 — not achieved

2026-12-18 · main `5bca38f` engine · Release on Apple Silicon · SCMP_009 · UEF vs Aeon · [contracts](m1-workflows.md) · [commands and evidence keys](m1-evidence.md)

**7 PASS in this sample, 9 PARTIAL, 4 UNKNOWN.** No player playtest or three-run certification. Counts describe evidence, not percent implemented. All 20 scenarios assessed; absent input coverage is not a finding that a feature is missing.

Local artifacts under `build/m1.9ieLKB/` (not tracked). C: `cases.xml`, 524 entries, no skipped or failed cases. N: `native/standard-1x-UEB0101.log` and 1600×900 PNG, 16,228 simulated ticks. P passed. V matched 7,000 ticks; `verdict.png` inspected. R logs named `<fixture>-<seconds>.log`. Setup: same executable and map as N, no injected units, `--skirmish --armies 2 --factions uef,aeon --play 10 --screenshot "$out/setup.png" 1600 900` with the same `--gamedata`.

| ID | Result | Observed → outstanding proof |
|---|---|---|
| 01 | PASS | N loaded 17 archives, 23,011 files, eight starts and a responsive HUD. |
| 02 | PASS | Setup log: SCMP_009, UEL0001 vs UAL0001, scripted army 1 orders UAB1101 at 7.1 s. CLI/default opponent only. |
| 03 | PASS | N selected spawned UEL0001 and passed native right-click movement. |
| 04 | PASS | N all six products passed Move, Shift queue, Stop and Guard; G repeat matched. |
| 05 | PARTIAL | C camera and map coordinate tests passed; no combined minimap gesture → movement trace. |
| 06 | PARTIAL | N AUTO MEX completed three deposits; manual valid/refused placement and bank comparison absent. |
| 07 | PASS | N UEL0105 placed and completed UEB1101. |
| 08 | PARTIAL | P showed 17 packed and eight spaced silhouettes; R factory completed at 36.9 s. N starts with one, bypassing ACU placement. |
| 09 | PASS | N produced and selected all six products including UEL0105 and UEL0201. |
| 10 | PARTIAL | N pagination, pending/active cancellation and clear passed. No proof of reordered execution. |
| 11 | PARTIAL | N factory T2/T3 passed. R extractor completed at 375.4 s, handle 2:2. Selection by type is not automatic selection transfer. U failed pixel comparison. |
| 12 | PARTIAL | N native Assist passed; R showed 0:1 assisting 4:1. C covers repair and reclaim separately, not full player feedback. |
| 13 | PARTIAL | R production at 405 s: 100% funded. At 700 s: zero energy, ledger 24%, selected work 23%. No supply restoration tested; do not assume both percentages have the same denominator. |
| 14 | PARTIAL | N scout movement and C contact transitions passed separately. Missing player-view scouting and retreat. |
| 15 | PARTIAL | N five armed products accepted Attack then Stop. V recorded 331 shots and 32 losses, not a player-directed kill. |
| 16 | UNKNOWN | No human defended against the wave. |
| 17 | UNKNOWN | HUD rendered; no independent player interpreted it. |
| 18 | UNKNOWN | No human victory attempt. |
| 19 | PASS | V army 0 commander lost at 593.9 s; team 1 won at 608.8 s. Banner agrees. |
| 20 | UNKNOWN | No player exited after verdict and started a second game. |

## Wave 1 retests (not a three-run certification)

- W1/W2: HUD matching uses system `grep -E`. Before the renderer fix, the
  guard pair passed but extractor pixels still diverged. The HDR resolve
  varied despite identical MSAA samples. With explicit on-tile averaging,
  three upgrade and three full HUD sequences passed all 30 byte-exact PNG
  and replay comparisons on Apple Silicon. No image tolerance was added.

- W3: `test-opening-ui` adds direct evidence for 06 and 08. Occupied marker
  refused; ACU placed a second extractor and land factory. Foundation IDs 1
  and 2; increased mass income and the selected factory tray verified. The
  Standard 1× workflow passed at tick 454 without an injected factory.
- W4: `test-economy-ui` covers extractor selection 2:1 → 2:2 with mass/s
  2.50 → 3.83 (11). The factory held job 2 at 40% progress during shortage,
  then resumed at full funding after a native ACU generator raised energy/s
  from 5 to 25. All 18 remaining tanks completed without reissue (13).
- W5: `test-scout-ui` passed Shift-drag, zoom, minimap jump and both
  right-click landings (05). The enemy became visible, disappeared on
  retreat and moved unseen without a contact, world mesh or minimap pip (14).
- N initially timed out at stage 4 (UEL0201 ordered back across the pad)
  and stage 0 (AppKit focus). With a non-key acceptance window and outward
  product movement, three consecutive standard 1× UEF runs passed all six
  products, including the inactive-window and Attack cancellation gates.

- W6: `test-attack-ui` (15) selected UEL0201 and ordered Attack on UAB1101
  through the rack and world. First attributed hit at tick 20 (600 → 576 HP),
  destruction at tick 260 and empty queue by tick 262. The target starts
  inside vision but beyond gun range. N still tests Attack cancellation.

- W8: `test-queue-ui` advanced the scout ahead of the engineer without
  interrupting the tank. After cancelling artillery, products finished in
  command order 2, 4, 3. `UP` moves a pending product one row earlier,
  including across pages, but cannot displace the active job.

- W9: `test-engineering-ui` measured 10.00 solo versus 12.50 assisted work
  over five ticks each on the same funded factory job. After combat the
  engineer repaired the tank from 279 to 300 HP. Reclaim added 30.600 mass
  net of 2.000 generated mass, with spare storage and no concurrent spending.
  Assist stopped explicitly; Repair and Reclaim retired on completion.

## Harness failures, separate from gameplay

Both stock HUD make targets stopped at `tools/capture_hud_scenarios.sh:33` because `rg` was absent from the child shell. The reported “Unexpected HUD state” was misleading. For diagnosis only, ran the unchanged script in Bash with `rg() { grep -E "$@"; }; export -f rg` (only `-q` ERE checks), `FA_INSTALL="$RM_FA_ROOT"`, `CAPTURE_BINARY=./build/p0-release/recoil-metal`, `CAPTURE_SCENARIOS=upgrade`, `guard` and `all` separately, each with its own `$out/<scenario>` directory. This does not turn the original targets green.

Guard matched pixels and hashes. Upgrade stopped at `extractor-queue`, full sequence at `extractor-upgrade`. Both had identical 100-tick hashes and correct HUD states. Decoded RGB differences: five pixels and one pixel respectively, maximum channel delta one. A separate extractor-upgrade pair matched exactly. Do not infer a simulation desync, relax the check, or count skipped later script stages as failures. Isolated R captures are single runs, not repeat-image passes.
