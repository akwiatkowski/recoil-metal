# Next wave — finish a human skirmish

W1–W5 implemented; see [retest evidence](m1-assessment.md#wave-1-retests-not-a-three-run-certification).
Next: investigate the separate native product timeouts before extending N
for W6. Keep W7 independent. The table retains the original acceptance criteria.

Start with one ticket. Read its rows in the [assessment](m1-assessment.md), [workflow contract](m1-workflows.md) and [evidence map](m1-evidence.md). IDs refer to M1. Use the [gate rules](milestones-acceptance.md). W1–W2 fix observed harness problems. W3–W9 address missing proof: reproduce before changing gameplay. Keep the existing golden. No new runner or dashboard needed.

| Order | Priority / owner | IDs | Start here → done when |
|---|---|---|---|
| W1 | Blocker · tooling | 04, 11–13 | `tools/capture_hud_scenarios.sh:33` uses `rg` without checking availability. Use a standard ERE matcher or fail clearly at preflight. Run G and U without an exported shell function; missing tools must not report wrong game state. Track pixel failures separately. |
| W2 | Blocker · rendering | 11, 13 | Reproduce both extractor captures with retained PNGs and hashes. Isolate byte encoding versus decoded pixels, localize the varying draw, and fix its source. Require three fresh U and full HUD sequences with identical images and hashes. No threshold change. |
| W3 | High · native opening | 06, 08 | Extend the existing native input driver, starting without the supplied factory. Click invalid and free deposits, measure spending and income, then build/select a land factory. Trace each mouse action to its command and completion. Keep N green for 03, 07, 09. |
| W4 | High · economy | 11, 13 | Start from `hud-production.commands`; restore supply during partial funding and track the same job ID to completion. Separately click the extractor upgrade, observe selection follow replacement without `--select-type`, and compare production rates. |
| W5 | High · player input | 05, 14 | In `src/app/WindowedSession.mm`, exercise minimap navigation through real responders. Scout and retreat; compare player contacts to target movement behind fog. Verify landing coordinates and absence of hidden live tracking. |
| W6 | High · combat | 15 | Extend N beyond Attack cancellation in a separate case. Keep the enemy alive until an ordered shot lands; verify target identity, HP change, destruction and command retirement. Preserve cancellation checks. |
| W7 | High · playtest | 16–18, 20 | Run as soon as a human is available, independent of W1–W6. Use the card below; turn the first observed blocker into a focused regression. |
| W8 | Medium · production | 10 | Inspect `src/app/Interface.cpp` and queue controls. Establish whether reorder is reachable. Queue three distinct jobs, move the last ahead of the second, cancel by ID and verify completion order. If unsupported, implement the smallest replayable reorder path. |
| W9 | Medium · engineering | 12 | Extend N to measure assisted versus unassisted progress, repair after combat and reclaim with spare storage. Verify HP, resource credit and order completion via ordinary clicks. |
| W10 | Release · integrator | 01–20 | Recheck every row on the same candidate including 01/02 setup and 19 loss. Keep separate evidence directories for three clean runs. Update verdicts only where observed. |

## W7 playtest card

Question: can a player finish without instructions? Give the player only the launch command from the contract and the objective. Do not narrate controls. During play ask which resource is limiting production, which unit is damaged, and which order comes next. Record answers before checking state. After a verdict, request a second match; obtain a win and a loss across sessions. If blocked, record the first action, not an assumed cause.

Record: revision / map / seats / layout / run ID / time / intended action / observed response / prompt or help / waiting or confusion / enjoyable decision / verdict / restart state / artifact path. Choose one change for the next run. Do not mark the human rows from AI results.

**Handoff format:** ticket, first failing observation, exact command, changed files, new evidence, remaining gaps, next ticket. If simulation changed, include `make test-replay` and `make verify` via `mise exec --` with the same Release build.
