# FA milestone acceptance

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
