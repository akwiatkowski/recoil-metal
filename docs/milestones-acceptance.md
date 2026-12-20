# FA milestone acceptance

## Release gates

Freeze the scenario list, build, assets, settings and expected outcomes before running. All listed scenarios are mandatory. Pass a milestone only after three independent clean runs on the same candidate, all required human checks, zero mandatory skips, critical bugs or unexplained divergences. If optional cases are designated before testing, require at least 95% of them; no optional cases means not applicable. A regression reopens the gate. This is separate from the [retail package score](fa-gameplay-progress.md).

L1 = rule test, L2 = simulated workflow, L3 = end-to-end app automation, L4 = unaided human observation. Higher numbers do not replace missing evidence of another kind. Record revision, configuration, commands, observed outcome, artifacts and first failure per run. FAIL means observed contradiction; PARTIAL means only part proved; BLOCKED names a prerequisite; UNKNOWN means no relevant run. Only PASS counts.

| Gate | Mandatory demonstration | Proof |
|---|---|---|
| M0 Stable foundation | Clean Release build, no skipped content, every simulation guard, identical replay through combat and victory, dropped input detected on its tick | Baseline logs, hashes and negative control |
| M1 Playable | Complete all twenty M1 workflows including human win, loss and second launch | Input logs, screenshots, command trace and playtest notes |
| M2 Complete skirmish | M1 plus each faction through T1–T3 and experimentals on land and water. Enumerate buildable units and special abilities before testing. Exercise air, naval, cargo, intel, shields, missiles, resource stalls, alliances, caps, victory modes and combat resume. | Per-unit role and ability matrix, mode outcomes, continued hashes and player review; parsing alone fails |
| M3 Compatible | M2 plus a pinned stock map roster and named mod/version manifest. Exercise stock scripts, blueprint changes, two ordered hooks, UI-only isolation and clean mod removal. | Compare actual behavior with shipped evidence; no unreported missing methods, errors or fallback. No compatibility claim outside manifest. |
| M4 Multiplayer | Start after M0, independently of M2/M3. Exercise local peers, then 2/4/8 players across machines and supported architectures, including an hour-long match. Reject mismatched inputs before start; inject latency, loss, reordering, duplicate packets, disconnect and deliberate state corruption. | Retain per-peer logs and network settings; identical committed ticks, controlled disconnect, first divergent tick and subsystem on forced fault. Offline replay alone cannot pass. |
| M5 Community release | M0–M4 green on release build. Fresh users install, locate owned assets, play, save, reload, join and uninstall on each supported platform. Sustain 4v4 above 20 fps at 1,000+ units on declared reference hardware. | Independent install notes, package/license manifest, crash and frame-time reports, versioned compatibility list and known exceptions |

See [M2 cases](m2-workflows.md) and the [4v4 assessment](performance-4v4.md).
The live benchmark is a workload sample, not release certification.

## Evidence audit

Run from the repo root with `mise exec --`. Use a Release build, `RM_FA_ROOT` pointing at an owned install, and the extracted corpus described in the README. Keep logs, replays and captures under a fresh ignored build directory. Never commit game data.

| Instrument | Evidence it supplies | What it cannot establish |
|---|---|---|
| `make -k baseline BUILD=build/p0-release` | Seven sim guards, strict Catch and blueprint suites, replay including a dropped order, golden comparison | A playable human match. Debug skips the performance gate; ordinary CTest allows skips. |
| `rm_tests -# '[#test_match]' -r junit -o FILE` | Repeatable rules and match-runner checks. Use filename tags to narrow failures. | A click reaching the engine. Count JUnit case elements, not the assertion count in `tests`. |
| [Native input](native-input-acceptance.md), `tools/input_acceptance.py` | Real window responder actions, logged product checks and capture dimensions. Can isolate one factory/profile/backing. | Physical device delivery, normal economy opening or defense. Starts with a factory, disables opponents, stops at first failure. |
| `make test-build-preview` | Placement preview and array contracts | Full ACU-to-factory construction sequence |
| `make test-upgrade-ui` and `make test-guard-ui` | HUD state, deterministic screenshots and hashes from replay fixtures | Physical selection, discovery of buttons, or legibility. The upgrade target also runs assist. |
| `make verify` and `tools/check_replay.sh` | Stable match outcome and first-tick mismatch detection. `--hash-subsystems` narrows differences. | Retail correctness, human victory, cross-machine agreement or packet handling |
| [Unit matrix](unit-capability-matrix.md), [economy records](skirmish-economy-acceptance.md) | Historical roster, scenario and AI evidence | Current acceptance without rerunning the applicable case |

**Missing evidence:** a first-time human session, a complete no-fixture build-to-victory trace, repeat launch, and a single record connecting failures to implementation work. Reuse these tools; no new runner or HTML generator is required for this pass.
