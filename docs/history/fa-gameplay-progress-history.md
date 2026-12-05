# fa-gameplay-progress — archived history

Moved out of `fa-gameplay-progress.md` on 2026-12-05 during distillation:
the three 2026-10-16 checkpoints, the pre-distillation "What remains from
100%" register with its wave logs and snapshots, and the 2026-10-16
remaining-work audit. The live dashboard keeps the distilled register and
the goal prompts; this file is the evidence trail, not operating state.

---

## Current verification checkpoint (2026-10-16)

The four failures recorded at restart checkpoint `f6440d8` are fixed in the
test fixtures, without changing their behavioral assertions or production code.
Three factory-product definitions in `tests/test_match.cpp` and the spread-move
definition in `tests/test_unit_scenarios.cpp` had zero HP. With death retirement
correctly based on handle liveness rather than collision radius, those units
died before they could execute their movement orders. The fixtures now give
live movement units explicit positive health.

`mise exec -- nice -n 20 cmake --build build --target rm_tests -j2` succeeds.
`mise exec -- nice -n 20 ctest --test-dir build --output-on-failure -j1` reports
**0 failures across 2,257 registered cases: 2,219 passed, 38 skipped**,
in 589.87 seconds. Skips include the 5,000-unit performance case and
asset-dependent script, archive, map, effect and audio cases; this is not proof
that those paths passed. Earlier verification figures below are historical.

A separate native `recoil-metal` SCMP_009 replay smoke runs 60 ticks with one
self-destruct command: unit `0.1` is destroyed at 4.9 seconds, army 0 is defeated,
and one commander remains. The 640x360 capture visibly displays `TEAM 1 WINS`.
This exercises app command intake, countdown, retirement, defeat and rendering;
it does not establish full retail parity. The runtime still warns about a
24-bit DDS channel layout and the unresolved
`SIFInainoStrategicMissileEffect01` TypeClass.

**Scope:** test repairs, documentation, and a source-backed remaining-work audit
only. No new gameplay features or coverage-score promotion in this checkpoint.

**Audit note (2026-10-16):** the dashboard scores and headline averages in this
file remain engineering navigation estimates, not measurements. The test runs
recorded above prove suite/gate state, not a percentage of retail implemented.
The user goal requires >97% of analyzed retail subsystems implemented, with the
100% gap listed. No current measured denominator supports that completion
claim, so this audit cannot mark the goal achieved.

## Parity push checkpoint (2026-10-16, in progress)

Three bounded slices landed with failing-then-green cover; the full serial
gate is green.

- FA-SIM script-handle routing: `FafOpponent::convertDecision` resolves every
  order handle through the strict script-object seam (`requireAlive`), so a
  unit destroyed this tick issues nothing while live units on the same pass
  still move (`src/app/FafOpponent.cpp`, `tests/test_faf_ai.cpp:"FAF driver
  drops orders from units destroyed this tick"`). The remaining purge-delay
  half is now only the representation question (generation vs deferred kill),
  not order routing.
- FA-INTEL temporal expiry: dead contacts already lingered ten seconds; the
  expiry is now pinned end to end — linger as `maybeDead`, then reaped
  (`tests/test_faf_ai.cpp` C-276 case against the existing `Intel.cpp`
  `deadTicks`/`kRetainedBlipLingerSeconds` path). Remaining recon work is
  non-radar families, not the radar linger/expiry loop.
- FA-CONTENT precedence: the "untraced mount order" gap sentence was stale —
  ascending SCD mount with first-match-wins lookup is implemented and tested
  (`Cli.cpp`, `Vfs.hpp`, C-266/C-267 case). No code changed.

`ctest --test-dir build --output-on-failure -j1`: **2,259 registered cases, 0
failures** (596.57 s; ~38 asset/performance skips unchanged in kind — retail
archives, maps, effects, audio banks, 5,000-unit clock). Native SCMP_009
self-destruct replay still renders `TEAM 1 WINS` (`/tmp/recoil-metal-parity-smoke.png`).

Uncommitted at this checkpoint: `src/app/FafOpponent.cpp`,
`tests/test_faf_ai.cpp`, `tests/test_fa_intel.cpp` (+ this doc).

## Parity push checkpoint 2 (2026-10-16, in progress)

- FA-LAND wide attack ranks: `attackLandSlotRank` transcribes the wider
  `AttackFormation` land rows (formations.lua:200-310) instead of only the
  two-row block, and the intake walks each width's own centre-out column
  order (`src/core/sim/CommandApply.cpp`,
  `tests/test_formation.cpp:"a wide attack-move ranks shields into row
  two"`). Focused `[formation]` green (191 assertions, 17 cases).
- FA-PERSIST recovery ownership: the brownout recovery count's owning unit
  generation now feeds the state hash (`Intel::intelRecoveryUnits`,
  `src/core/sim/StateHash.cpp`,
  `tests/test_state_hash.cpp:"brownout recovery ownership changes the
  hash"`). A recycled slot that reset to powered hashes apart from one still
  banking its predecessor's count — closing a save-covers-it-but-hash-ignored
  gap of the same shape as C-284/C-007. Focused green with formation.
- Correction, not a gap: arrival re-forming is retail-absent
  (`PickBestFinalFormationIndex` returns -1, C-178) — the FA-LAND text no
  longer lists it as deferred work.

Full serial gate: **2,261 registered cases, 0 failures** (610.53 s; same
asset/performance skip kinds as the prior gate).

## What remains from 100% (2026-10-21, audited against code truth)
Gate 2,491/2,491 green on a clean tree; ~240 behavior slices landed since the
printed scores below were written, so every per-row percentage beneath is STALE
and understates the tree. Spot-checks against code (not section prose) confirm
these row texts are already wrong: INTEL water-vision/omni-bypass/sonar-graves
(`Intel.cpp` C-279/C-280 + tests), PRESENT emitter resistance+drag, music
director, Seraphim pool (`WeaponVisuals.cpp:147`, `MusicDirector.hpp`,
`Interface.cpp:1199`), TRANSPORT shield denial, ECON fuel/shield-toggle/silo
transfer, CMD refuel/ferry/staging rungs. Per-row rescore stays with subsystem
owners; what follows is the honest structural gap to 100%, not percentages.

Structural gaps that no slice wave can close (architectural, need design sign-off):
- FA-LUA full scheduler + hosting shipped unit/projectile scripts; general mod
  surface. `BeamType` weapon->beam-class mapping is script-side only and needs
  unit-script hosting (FA-TERRAIN drain stays wired at unmapped=scorches).
- FA-AI native retail brain/platoon architecture beyond the FAF binding surface.
- FA-AIR three-axis solver (quaternion pitch, roll-rate); planar reduction with
  visual banking is the documented boundary (ADR-091).
- FA-PERSIST general mid-combat app save: external input, opponent VM, retail
  replay transport (v64 standing orders, v65 waves, v67 pending input landed).
- FA-NAVY `OnEnterWater`/`OnExitWater` + `OnCollisionCheck` default-deny need a
  script surface the sim lacks.
- FA-LAND HPA*/reservations are deliberate divergences (C-175/C-177/C-496);
  arrival re-forming is retail-absent (C-178), not a gap.
- FA-PROGRESS STUN Duration parsed (authored 6 s payload pinned); full SetStunned
  wiring (stun ticks, fire/regen gates) still open.
- FA-TRANSPORT live-anchor refresh (shelved: regresses ferry route).
- FA-DAMAGE installed-dome shelter (shelved: dome-centre vertical geometry).
- FA-AI IssueDive naval dive (reverted: SIGSEGV in test, needs debug).

Implementable remainder (slice-sized; each wave keeps finding true small gaps):
- FA-ECON live remainder: C-099 increase-side health floor, C-118/C-188/C-250
  task-machine internals (no sim analog), C-160 binary32 artifact, C-218
  explicit-0 family (needs UnitDef fields — deferred).
- FA-PRESENT reload/charge manipulator host (FxChargeEffects burst landed);
  FA-UI split views (documented single-view divergence unless re-decided).

No subsystem is fully absent. The >97% bar needs 20/20 rows at 97%+ or an
equivalent measured denominator; the per-row percentages below are stale and
cannot promote themselves. Gate evidence: full serial ctest 2,491/2,491
green (this turn, clean tree).
Per-row gap texts below are retained as subsystem-owner input, not current truth:
**Accuracy review (2026-09-23, `b845a1a`):** `ART-E001` still hashes to
`c6783580c0b7a408ec2ad3bfe5eb1fdbef31a60d92c1007ff9b90c33bb960aa0`.
The 17 local `build/re-fa/coverage/FA-*.md` files report (2026-10-21 recount):
16 files at 100% of implementable claims; FA-ECON 94.1% (7 PARTIAL:
C-099/C-118/C-160/C-188/C-190/C-239/C-250, of which C-190 chain-upgrade and
C-239 attached-costs are pinned and only the claim notes are stale);
FA-FOUND-CONTENT 97.5% (1 PARTIAL: C-218 explicit-0 family, needs UnitDef
fields — deferred). These are **implementation test classifications, not a
retail accuracy score**: some TESTED rows explicitly pin opposite behavior
(`C-276`'s 10-second blip expiry, `C-267`'s last-mount-wins VFS).

**Decision:** adequate as a tested, bounded gameplay approximation, **not** as
full retail parity or a bit-identical simulator. `WP-15` alone passes the
eight-part EXE confirmation gate (1/45); the 20-subsystem estimates below remain
~70% implemented / ~40% retail-validated / ~88% analyzed, not measurements.
Direct spot checks: `C-233`/`C-234` economy allocation and carry-forward
(`Economy.cpp`, `tests/test_economy.cpp`), `C-236`/`C-243` capture funding and
active-captor count (`Capture.cpp`, `tests/test_capture.cpp`,
`tests/test_fa_econ.cpp`), and `C-266` VFS archive shadowing
(`Cli.cpp`, `tests/test_fa_content.cpp`) have matching bounded tests.

One confirmed `C-236` error was corrected: authored `BuildTime=0`
(`URA0001_unit.bp`) previously took five capture beats at build rate 10/s,
because the parser conflated zero with absence. The failing 5-vs-1 test and
the subsequent one-beat/absent-ten-work integration check are in
`tests/test_capture.cpp`; `UnitDef::buildTimeSpecified` retains the distinction.

URA0001 is an Air unit, and `C-250` rejects an Air-layer target; an ordinary
retail match exposing this edge is **not** established by the synthetic test.

**Material limits:** retail `C-250` validates Capture on every task tick,
whereas `CommandApply.cpp` also refuses inadmissible orders at intake; attached
targets and part of transfer state remain outside `C-239`/`C-240`. `C-267` is
only tested for the `lua.scd`/`mohodata.scd` collision, not arbitrary archive
overrides; `C-276` intentionally expires contacts where retail does not.
`tools/re/moho_contract_coverage.py` currently reports 9 Known, 1 Guessed and
244 Stub fidelity labels across 254 FAF-demanded names (561/4,652 matched
call sites Known). This is a **binding-fidelity diagnostic**, not a percentage
of gameplay implemented. These gaps preclude a general "EXE-accurate" claim.

**Current checks:** `[capture]` passes (119 assertions, 17 cases); the sampled
capture/economy/content/intel/adjacency set passes (340 assertions, 51 cases).
CTest passes 2,085/2,086 cases: its fixed-point guard fails on existing
`Enhancement.hpp/.cpp`, `Combat.cpp` and `CommandAdvance.cpp` float arithmetic.
The 7,000-tick retail-map `make verify` run completes the match but reports
`DIVERGED at tick 0` (`7a236a375cf03442` recorded versus `e0ff943433587651`
current). Neither the arithmetic invariant nor golden replay is green; do
not claim deterministic parity or re-record the baseline without attribution.

**Historical snapshot (2026-09-19):** main through `267ca2d` + coverage-audit fixups. The
2026-09-18 analysis wave closed the retail-analyzed goal — every gameplay
subsystem reads ≥85% (`C-251`–`C-381` across ten subsystem passes). A
re-audit of `build/re-fa/coverage/FA-*.md` (TESTED + 0.5×PARTIAL over
implementable claims) then corrected three stale footers and flipped five
stale PARTIALs the merge had already implemented: C-292 `marksGround`,
C-301/C-372 anim-collision Lua dispatch, C-349's transport toggle block, and
C-231 (gate removed as vacuous — retail accepts queued orders on `upgradeOf`
targets). C-262 ring detonation gained its missing impact test
(nested-disc damage per band). Final per-file coverage: FA-UI, FA-PERSIST,
FA-PROGRESS, FA-INTEL, FA-CMD, FA-WEAPONS, FA-TRANSPORT-MISSILES, FA-DAMAGE,
FA-MATCH at 100%; FA-FOUND-CONTENT 97.5%, FA-AIR-NAVY 97.9%, FA-LAND 96.4%,
FA-LUA 94.7%, FA-AI 93.8%, FA-ECON 93.2%, FA-TERRAIN-PRESENT 92.1% — every
subsystem file above 90%.

**Update:** same day, later wave — the five backed `RULEUTC_*` toggles now drive
the sim (`C-350`): shield, jamming, intel, stealth and cloak issue as
`ToggleScriptBit` commands through the same semantic intake as every other
order, flip the unit's script-bit mask, and run retail's last-writer-wins
`SetMaintenanceConsumption{Active,Inactive}` upkeep. Re-enabling a shield is
`OnState`: absorption gates for the recharge time and resumes at the kept
`OffHealth`, not at maximum — `rechargeRestoresFull` rides SaveState v36 and
the state hash. The intel placement cache now keys on the script-bit mask, so
a toggle withdraws coverage without waiting for the emitter to move. Command
log v7 records the bit. Weapon/generic/special stay present-but-unbacked, as
in retail. CTest passes all 1,909 cases.

**Update:** 2026-09-19 evening — `C-385` closes the `OnCaptured` Lua
transfer contract (WP-17's last Lua read): the old unit fires `OnCaptured`
callbacks, `TransferUnitsOwnership` snapshots kills/enhancements/health/
fuel/silo ammo/shield and restores them on the replacement in a fixed order,
and the UEF pod tower re-parents pods through `OnCapturedNewUnit`. A
spawn-layer fix landed with it: an EXPERIMENTAL air unit now spawns on the
Land layer per `C-324`'s `0x631800` rule (`214dc84`) — `airborne` is the
current layer, `canFly` the capability. CTest passes all 1,941 cases.

**Update:** 2026-09-19 gap-fill wave 2 — the deferred FA-ECON and FA-PRESENT
items landed, all headless-tested and committed: `C-360` AIx cheats as
permanent x2 income/build-rate + commander intel buffs (`1e43861`), `C-052`
under-construction adjacency gate (`f90027c`), `C-070a` deactivation refund
(`311224e`), `C-161` production throttled by consumption ratio (`e8ccaba`),
`C-071` `Economy_Trend_*` stats (`758168c`), `C-017`/`C-098` builder-side
progress mirror (`a7658fb`), `C-102` quarter-crossing progress events
(`5a0398e`), `C-197` 99% cargo kill roll (`d651a2e`), `C-189` guard-chain
rally lookup (`3f34db3`), `C-190` 10-retry cap + auto-upgrade (`9ac5cd5`),
`C-238` gifting via `ChangeUnitArmy` (`379c573`), `C-146` fraction-scaled
wreck + overkill vaporise (`f3c71ce`), `C-249` all-three-BuildBones
precondition (`020da5b`), `C-083` silo assist (`28f2e0c`), `C-051`
`EnergyWeapon` per-shot energy cost (`9772c15`), and the FA-PRESENT
manipulator slice: `C-294`/`C-303` manipulator list + bone visibility
(`36af041`), `C-304` storage-fraction bone slide (`df45a89`), `C-296`/`C-298`
sim-owned emitters (`e46a23c`), `C-301`/`C-372` anim-collision events
(`cabba4c`), `C-374` per-army emitter visibility (`b27760d`). `C-099`
documented as no-analog (construction is a record, not a damageable unit).
Still deferred: `C-264` attach-build, `C-381` tractor claw, platoons
(`C-358`/`C-359`/`C-361`), mod machinery (`C-268`–`C-270`, `C-311`–`C-314`,
`C-220`), and the native→Lua callback surface (`C-237`, `C-282`, `C-125`,
`C-309`, `C-283`). CTest passes all 1,982 cases.

**Update:** 2026-09-19 gap-fill wave 3 — every deferred item from wave 2
landed, all headless-tested and committed: `C-264` carrier/mobile-factory
attach-build (`5d858a7`), `C-381` Colossus tractor claw (`0cdfbcb`), `C-283`
per-type intel enable/disable (`33baaad`), `C-358`/`C-359` real CPlatoon
objects with plan threads (`f12bdc4`), the native→Lua surface `C-309`
WaitFor/EventSignal (`a0ec6e5`), `C-125` motion events + `C-237` capture
callback order (`94ea327`), `C-282` per-bit recon edges (`56c357d`), `C-361`
brain/unit callback dispatch (`748f7be`), `C-257` veterancy brain hook
(`3aff91d`), `C-289` `SetTerrainTypeRect` + tarmac stamps (`a56871c`), the
SimCallbacks channel `C-319`/`C-346`/`C-344` (`e04a38c`), and the mod
machinery `C-268`/`C-312`/`C-313` mounts + `__active_mods` (`04e3ae5`),
`C-311`/`C-313` hook concat (`99fc01f`), `C-314`/`C-270` mod blueprint scan
(`e66bb94`), `C-220` `Merge=true` deep merge (`2a09733`). Two regressions
caught and fixed in-flight: a withdrawn unit's intel never re-stamped
(`c251a56`) and the teamed-victory fixture needed `requestingAlliedVictory`
(`0173018`). Remaining NOT_IMPLEMENTED claims are deliberate divergences
(`C-037`, `C-065`, `C-078`, `C-139`, `C-152`, `C-267`, `C-276`), dead API
(`C-375` `SetPivot`, absent like retail), or animation-signal machinery with
no skeleton to drive it (`C-302`). CTest passes all 2,030 cases.

**Update:** 2026-09-19 gap-fill wave — seven analysis-found gaps implemented
against the claim contract, all headless-tested and committed: `C-192`
sacrifice one-shot `min(mass,energy)` transfer (`d2c0405`), `C-148`/`C-191`
rebuild-over-wreck head start (`fce65d8`), `C-286` build-site flatten
(`2fbdd0d`), `C-288` terrain-type blocking LUT (`21e4592`), `C-356`/`C-357`
per-army threat grid with 30-tick decay stagger (`62acacb`), `C-265` Ythotha
death-spawn + Othuy invulnerability/lifetime and `C-261` crab-egg hatching
(`8dbf513`), plus the shared blueprint fields (`a3d36d0`). Deferred to the
kb ledger, not silently dropped: `C-264` attach-build pattern, `C-381`
tractor claw, `C-051` adjacency buff families, the mod/hook machinery
(`C-268`–`C-270`, `C-311`–`C-314`, `C-220`), the native→Lua callback surface
(`C-237`, `C-282`, `C-361`, `C-125`, `C-309`), platoons/cheats
(`C-358`–`C-360`), and the presentation manipulator set — each needs either
a Lua callback surface or an architectural slice the sim doesn't have yet.
CTest passes all 1,959 cases.

**Snapshot:** 2026-09-14, main through `8fa09ae`. 116 commits since the last
snapshot. The transport stack is complete and now retail-validated: cargo
load/unload, the ferry loop and auto-embark (`fef1913`, `5e9fbba`), staging-pad
refuel for bingo guards (`9768d4f`), draft-based ship routing (`fd3c5a7`), and a
shipped-blueprint capacity suite (`c538105`) — a real C-6 Courier's authored
attach costs drive the tests, which also exposed and fixed a landed flyer
stranded `Down` on a same-tick arrival. Pathfinding finished its P10 run:
deterministic threading (`dabdd2d`, `11b7ea2`), a congestion pass (`b98fee0`),
shared flow fields (`f41f06c`) and the per-cell speed divisor (`a85c690`, golden
re-recorded after the intended tick-4322 route change). Weapons gained universal
leading (`55c31de`, `06390d1`) and manual missile-launch orders (`8d33735`);
a submerged sub routes on its own depth layer (`3d607cd`). Rendering added MSAA,
map-authored bloom, SSAO, fresnel and per-shot-class muzzle effects; the sim-side
god files are split — Command.cpp (`a3a2882`) and the windowed run mode out of
Run.mm (`8fa09ae`, 4,450 → 853 lines). CTest passes all 1,783 entries; the
7,000-tick golden replay matches.

**Previous snapshot:** 2026-09-09, main through `da80f5c`. Selectable FAF personalities,
persistent scouting routes, native enhancement tasks and builder management are
committed. Fresh SCMP_009 duels are decisive with no AI errors: easy ends at
14:08.8, turtle at 30:59.8 and tech at 31:23.8. The easy run independently matches
all 36,000 state hashes. An event-logged tech run records two isolated allied
aircraft losses from authored bomber death blasts among 910 deaths, not the prior
55-loss clustering chain. CTest passes all 1,554 entries with two optional skips;
the unchanged 7,000-tick golden replay matches.

**Historical snapshot:** 2026-09-06, main through `bf0ef56`. This day lands the skirmish
economy correction, engineer construction tiers with per-tier upgrade cancellation
(ADR-095), weapon visuals resolved from the original Lua declarations with authored
emitters, muzzle/impact effects, live beam endpoints, ribbon trails and original
projectile meshes with mesh-blueprint LOD tables (ADR-096 to ADR-099, ADR-101,
ADR-103), the FAF watchdog cascade fix, a native reclaim-grid snapshot and a
dispatched reclaim decision (ADR-100, ADR-102), the script-object lifecycle seam
(ADR-104), unit reclaim as a typed work target with the `C-157` targeting exemption
(ADR-105, SaveState v17, command log v4), a per-process VFS test scratch directory,
and the last two native input cases, completing the 24-case matrix. Strict
retail-content acceptance passes 1,635 cases with no skips. The 1,800-second retail
SCMP_009 duel runs with zero instruction-budget failures and no missing brain
methods; with reclaim decisions active it no longer ends inside 1,800 seconds
([skirmish acceptance](skirmish-economy-acceptance.md)). `make verify` still
diverges at tick 0 against the golden recorded before the economy correction;
reblessing it is a pending decision that also gates the FA-AIR and FA-PERSIST
golden halves. Implementation does not establish whole-WP parity.

**Prior snapshot:** 2026-09-05, main through `76e781b`, plus the native inactive-window
acceptance fix and evidence reconciliation. The selected
batch adds combat Guard, individual factory cancellation, bounded air combat
states 3-7, economy/army save continuation, observed FAF query bindings and wreck
blast damage. Native input and bounded simulation tests are documented below.
The required retail projectile archive and retail-map/golden gates remain blocked
by the disconnected install. Existing subsystem estimates are retained until
that acceptance can be completed; implementation does not establish whole-WP parity.

**Earlier snapshot:** 2026-09-04, Recoil Metal main through HUD slice 7 — the measured interface
baseline (`docs/hud-baseline.md`, `tools/hud_baseline.sh`, `--backing`, `--bench-hud`,
`--bench-size`) — after the `WP-22` controller read and six follow-ups (parked flyers recharge, the look-ahead max pyramid, attached children take their
carrier's tilt, mesh extents and build-effect bones parsed with a bone-to-world helper, the
factory production panel in the deck's command rectangle, UEF construction beams from authored
builder bones to descending build-cube edges, structured runtime logging, a bounded fixed
inspector with paged selection/build instruments and a dispatching 4x3 command rack,
resource/game-profile descriptors plus one aspect-preserving minimap projection for preview, fog,
pips, input, and true-line camera footprint, explicit BAR and neutral vocabulary/material fallbacks,
the exact retail mobile-builder approach-to-range gate, per-instance builder torso/arm/tool aiming from authored
bone rigs, unit `_NormalsTS` maps with retail `.gaa` decoding and UV1, the final HUD
stress/accessibility and real-window performance pass, and README counts at 1391) —
`ComputeAirControl`, `CalcWingedLift`, the damping factor and the terrain look-ahead read and
implemented (`C-244`–`C-246`): authored `KMove`/`KLift` gains with their damping terms, the
vertical lift-off to half elevation that replaces the invented runway roll, the pyramid look-ahead
feeding the altitude reference, followed by the exact ordinary two-stage landing target and descent
clamps (`C-247`); FA-AIR 60/50/95, headline unchanged at 55/25/70. Prior, same day:
the winged-mover foundation `0a555cb` (`C-221`–`C-223`, SaveState v11). Prior: the `WP-29`
redirect follow-up —
a non-strategic enemy MISSILE inside a redirector radius turns back on its live launcher, one
redirect per rate cycle with per-tick cooldown, SaveState v10 (`C-088` MissileRedirect, URL0303
`Defense.AntiMissile{Radius=5, RedirectRateOfFire=1}`); prior: the `C-183` guard-attack slice —
`AI.GuardScanRadius` parses and Assist-capable guards acquire through the ordinary path over
range-overridden weapon copies, pursuing outside weapon reach with Assist preserved (leash
endpoints unread, combat-unit guard orders deferred); the critical path reroutes to `FA-CMD`
because its remaining ladder branches are fully analyzed while `FA-MISSILES` leftovers need
fresh EXE reads. Prior: the `C-243` capture-increment read and the `WP-29` flare follow-up —
hostile category-matching shots inside a flare radius re-aim at the flare owner undamaged
(`C-088` (c), UAB4201 `Flare{Category='MISSILE', Radius=15}`); prior: the restriction follow-up
(TMD/SMD allow-split), the interception follow-up (`Defense.MaxHealth` pools, damage-not-destroy,
the `C-242` zero-ammo gate on both fire branches), the `WP-29` tactical silo ammunition slice
(`SiloAmmo` per unit/slot, `C-241` auto-refill, `C-083`/`C-084` whole-tick funding, `C-085`
launch-then-guarded-consume, SaveState v9) plus the `C-239`/`C-240` capture timing and
transfer-inventory reads, the `C-211` own-queue-before-guardee slice, and the `C-236`–`C-238`
capture/ownership-transfer contract, and prior: the `C-091` automatic-incumbent slice plus
group-move fan-out, 3-D generic attachments, silo weapon metadata, SaveState v8 command
round-tripping, the `C-210` Supremacy category-predicate foundation, generation-safe
retained-radar-contact reaping, and the `C-183`/`C-211` guarded-unit factory-mirroring slice,
retail artifact `ART-E001`
(`c6783580c0b7a408ec2ad3bfe5eb1fdbef31a60d92c1007ff9b90c33bb960aa0`).


---

## Remaining-work audit (2026-10-16, docs/test fixes only)

This is a source-backed register of what is known to remain; it is not a
completion percentage. No gameplay code changed in this audit.

- General Lua gameplay hosting: script scheduler/threading for arbitrary
  unit/projectile scripts, plus the general mod surface. Only the `EnhanceTask`
  adapter and hook/mod-table plumbing are implemented (`FA-LUA`).
- Native AI architecture: the deterministic FAF Lua opening speaks through many
  bindings, but native stand-in managers remain; deeper retail brain/platoon
  architecture and naval combat parity are separate gaps (`FA-AI`).
- Mid-combat save boundary: substantial versioned envelope exists, but general
  mid-combat app saves with external input/opponent VM and retail replay
  transport are outside it (`FA-PERSIST`).
- Formations and flight: wider land blocks, naval/sub/air ranks, HPA*,
  reservations, arrival re-forming; full three-axis flight solver, including
  quaternion pitch and roll-rate state (`FA-LAND`, `FA-AIR`).
- Intel/recon: temporal blip expiry and non-radar recon families beyond the
  implemented slot-reuse reaping (`FA-INTEL`).
- Presentation: reload/charge animation, Seraphim factory build effects, native
  emitter flags, some audio filters/curves and dynamic music (`FA-PRESENT`).
- Verification boundary: 2,219 suite cases pass with 38 asset/performance skips;
  those skipped paths are not proven, and passing tests are not a retail-percentage
  measurement.

No subsystem still lacks every implementation: each dashboard row has analyzed
contracts and at least a bounded slice. The >97% implementation goal therefore
depends on defining a measured denominator and per-subsystem acceptance proof;
this register does not supply either.
