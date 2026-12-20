# Unit capability evidence

**Retail audit, 2026-12-19:** 568 unit blueprints, **4 starting commanders +
370 potential build products**, 194 outside that build graph. The independent
T1 land and air roster test covers **40 distinct products** (44 factory/product
pairs, four shared engineers). That leaves **330 products outside that roster
contract**, not 330 known broken units. Only the 23 T1 land products have the
systematic movement + primary-role scenario below. Other focused tests count
for what they assert, not for the rest of the unit. This is not a parity score
or a new acceptance run. See the [M2 gate](milestones-acceptance.md).

## Reproduce the per-unit inventory

With `RM_FA_ROOT` set to the owned retail installation, run from the repo root:

```sh
mise exec -- python3 tools/audit_unit_capabilities.py > /tmp/fa-units.csv
awk -F, 'NR > 1 {n[$2]++} END {for (s in n) print s, n[s]}' /tmp/fa-units.csv
awk -F, '$2 != "outside" && $8 ~ /WeaponToggle/ {print $1, $3, $10}' /tmp/fa-units.csv
```

The [audit](../tools/audit_unit_capabilities.py) reads only `gamedata/units.scd`
and writes one CSV row per `units/<ID>/<ID>_unit.bp`. It reports scope, one
possible immediate builder (`via`), tier, kind, description, enabled command and
toggle caps, display ability keys, weapon labels, installable enhancement names,
upgrade metadata and category tags. Follow `via` back to a start for one static
path. Blank `via` means **start** or **outside** as marked, not a free build.
This is a reader for stock flat tables, not a Lua evaluator or a mod loader.

- Start at `UEL0001`, `UAL0001`, `URL0001`, `XSL0001`. Follow
  `Economy.BuildableCategory` to closure: AND within a term, OR between terms,
  lowercase IDs as literal edges. Strip comments; e.g. `UEB5103`'s engineer tag
  is commented out. The eight `BuildableCategoryAdds` entries repeat existing
  terms; advanced ACU construction still requires installed engineering. No
  claim about affordability, legal terrain, bans, unlocks or actual tray access.
- Cross-check: 105 declarations, 104 resolve; `URL0111` itself is buildable but
  no product has `CYBRANMOBILEMISSILE`. See [BuildTree](../src/core/unit/BuildTree.hpp)
  and [the corpus test](../tests/test_build_tree.cpp). A `BUILTBY` tag search
  misses 11 products: `URB4204`–`URB4207`, `XEB0204`, `XRB0204`, `XRB0304`
  and four `XRL0002`–`XRL0005` eggs.
- Do not use `General.UpgradesTo` alone: 56 of 61 entries are also outgoing
  build options. The four `*B1104` fabricators have no build expression
  (`XSB1104` even names Aeon's `UAB1303`); `XSB3202` names absent `XSB0305`.
  Check the retail menu before treating any of these five as a missing order.

| Scope | Land mobile | Air mobile | Naval mobile | Other mobile | Structures | IDs | IDs with display abilities | IDs with a true toggle |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Starting ACUs | 4 | 0 | 0 | 0 | 0 | 4 | 4 | 0 |
| T1 | 23 | 17 | 9 | 0 | 56 | 105 | 77 | 15 |
| T2 | 27 | 17 | 13 | 0 | 77 | 134 | 113 | 40 |
| T3 | 23 | 17 | 13 | 3 | 60 | 116 | 84 | 28 |
| Experimental | 6 | 3 | 2 | 0 | 4 | 15 | 13 | 2 |
| **Total** | **83** | **54** | **37** | **3** | **197** | **374** | **291** | **85** |

Faction totals including starts: UEF 95, Aeon 94, Cybran 103, Seraphim 82.
Tier and kind come from tags, **not** ID digits. Structures take precedence
over their factory domain. `UAS0305`, `UES0305`, `URS0305` are mobile sonar
platforms with `RULEUMT_Water` but none of the three domain tags.

Across those 374 IDs there are 121 distinct descriptions, 594 display-ability
entries (37 keys), 1,776 true command entries (21 keys on 317 IDs), 85 true
toggles and 75 installable enhancements (44 ACU + 31 support commander,
excluding `Slots` and removals). Toggles: intel 25, production 23, shield 20,
stealth 10, jamming 3, weapon 3, cloak 1. Count these separately: a description
is not an independent role test, display text is not a command, and scripts can
add abilities. The 486 weapon labels on 240 IDs include death effects, manual
and gated weapons, and repeated labels. `UEA0107` has only `DeathImpact`;
`XEB2402` has none and launches a satellite.

### Outside the graph is not synonymous with scenery

| Disjoint bucket | IDs | What to do with them |
|---|---:|---|
| `CIVILIAN` or `CIVILLIAN` | 151 | 149 plus two jammer crystals `XSC9010/11` with the second spelling. Count `OPC1002` here even though it also has `OPERATION`. |
| Remaining `OPERATION` | 12 | Mission objects, vehicles and remains, e.g. `OPE6002`, `XRO4001`; not skirmish production. |
| Map walls, concrete, test | 15 | `XEC9001`–`XEC9011`, `UAB5204`, `UEB5204`, `URB5204`, `UXL0021`. Do not exclude the four buildable `*B5101` wall sections. |
| Beacons and devices | 10 | Four `*B5102` ferry beacons, three `UAB/UEB/URB5103` gate beacons, `UEB5208`, `URB3103`, `URB5206`. Verify creation separately from lifetime. |
| Drones, effects and dependent combat units | 6 | `UEA0001`, `UEA0003`, `XEA3204`, `URA0001`, `XEA0002`, `XSL0402`. Test under the parent action, not as ordinary player builds. |

For example, `UEL0001_script.lua` creates `UEA0001`, `XEB0104` names
`PodUnitID = XEA3204`, `XEB2402_Script.lua:49` creates `XEA0002` and
`XSL0401_Script.lua:128` creates `XSL0402`. `[unit-script]` exercises the
**already spawned** `UEB5208` and `URB5206` timers and slot reuse. That does
not establish which real player action deploys each device.

## Evidence levels

- **BP**: `tests/test_unit_capabilities.cpp`, `[corpus][capability]`, checks
  roster membership, role, movement speed, vision, build time and role-specific
  blueprint fields. It does not execute those abilities.
- **Behavior**: `tests/test_unit_scenarios.cpp`, the case named
  `every retail T1 land factory product performs its role through the match runner`,
  executes movement and one primary-role job using real definitions.
- **UI model**: that same per-unit scenario checks the named command exists in
  the rack descriptors and is enabled for this unit. It does not click a widget.
- **UI reachable**: end-to-end native input/selection/command execution for each unit.
  **Native common** below means real factory-tray production, world selection,
  Move, queued Move, Stop and Guard, plus generator construction for engineers.
  All 23 land products passed on `aw04.smf` with the extracted FA tree, across
  compact/standard/wide layouts and simulated 1x/2x backing. See
  [native acceptance](native-input-acceptance.md) for the recorded results,
  artifact-retention limits and reproduction command, and
  for the subsequent Attack extension and its verification. Air-factory input
  remains unverified. Direct `issueBuild` calls are not UI evidence.

Behavior abbreviations: **M** = reaches a movement goal; **S** = reveals a new
location through vision and radar; **B** = finishes its faction's real T1 power
generator; **G** = damages an enemy ground structure; **A** = damages a patrolling
enemy scout aircraft. Damage proves a usable weapon, not exact damage, cadence,
range, projectile scripting, or performance against all eligible target layers.

The Behavior column inventories executable contracts, not current PASS results.
The [generated combat matrix](../tests/test_unit_behaviors.cpp) visits 568 IDs
but uses synthetic prey and tests only applicable weapons/layers. It can skip
a layer without a satisfiable target, reposition a bomber at release, and omit
damage against a mover for non-converging shots. The separate [per-unit sanity
cases](../tests/sanity/UnitSanity.hpp) test shooting and traverse where applicable.
Neither establishes that a player can produce, order, sustain or counter a unit.

[Recorded M1 retests](m1-assessment.md#wave-1-retests-not-a-three-run-certification)
add narrower native evidence: the UEF opening, funding recovery, scouting,
queue reorder, `UEL0201` chasing and destroying `UAB1101`, and engineer
assist/repair/reclaim with measured work, HP and mass. Do not extrapolate
these from UEF to every faction or to every tier.

## T1 land matrix

| Factory | Product | BP | Behavior | UI model | UI reachable |
|---|---|---|---|---|---|
| UEB0101 | UEL0101 | Checked | M, S | Move | Native common |
| UEB0101 | UEL0103 | Checked | M, G | Move, Attack | Native common |
| UEB0101 | UEL0104 | Checked | M, A | Move, Attack | Native common |
| UEB0101 | UEL0105 | Checked | M, B | Move | Native common |
| UEB0101 | UEL0106 | Checked | M, G | Move, Attack | Native common |
| UEB0101 | UEL0201 | Checked | M, G | Move, Attack | Native common |
| UAB0101 | UAL0101 | Checked | M, S | Move | Native common |
| UAB0101 | UAL0103 | Checked | M, G | Move, Attack | Native common |
| UAB0101 | UAL0104 | Checked | M, A | Move, Attack | Native common |
| UAB0101 | UAL0105 | Checked | M, B | Move | Native common |
| UAB0101 | UAL0106 | Checked | M, G | Move, Attack | Native common |
| UAB0101 | UAL0201 | Checked | M, G | Move, Attack | Native common |
| URB0101 | URL0101 | Checked | M, S | Move | Native common |
| URB0101 | URL0103 | Checked | M, G | Move, Attack | Native common |
| URB0101 | URL0104 | Checked | M, A | Move, Attack | Native common |
| URB0101 | URL0105 | Checked | M, B | Move | Native common |
| URB0101 | URL0106 | Checked | M, G | Move, Attack | Native common |
| URB0101 | URL0107 | Checked | M, G | Move, Attack | Native common |
| XSB0101 | XSL0101 | Checked | M, S | Move | Native common |
| XSB0101 | XSL0103 | Checked | M, G | Move, Attack | Native common |
| XSB0101 | XSL0104 | Checked | M, A | Move, Attack | Native common |
| XSB0101 | XSL0105 | Checked | M, B | Move | Native common |
| XSB0101 | XSL0201 | Checked | M, G | Move, Attack | Native common |

## T1 air-factory matrix

The independent roster contract checks all 21 pairs, including the Cybran
XRA0105 gunship. Air scouts need vision; radar is not assumed. Interceptors
need an air-targeting weapon, bombers/gunships a ground-targeting weapon, and
transports the authored Transport cap. Those are blueprint checks, not flight,
bombing or cargo execution. The four engineers share the land behavior evidence
above; producing them through an air-factory tray remains unverified.

UEA0102 additionally has a bounded flight contract: real authored tuning, planar
combat turns/breakoff/recovery, and fresh-scene save continuation with matching
per-tick hashes. A 900-tick app pursuit capture was inspected during the session,
and its replay compared against the saved hashes; those temporary artifacts
were not durably archived. The headless `[air-combat]` tests retain executable
controller checks. The inspected scenario uses an
allied moving target to isolate pursuit; it does not prove interceptor weapon
parity, three-axis banking, or air-factory input. See ADR-091.

| Factory | Product | Role | BP | Behavior | UI reachable |
|---|---|---|---|---|---|
| UEB0102 | UEL0105 | Engineer | Checked | M, B (land scenario) | Unverified |
| UEB0102 | UEA0101 | Scout | Checked | Unverified | Unverified |
| UEB0102 | UEA0102 | Interceptor | Checked | Planar pursuit and save continuation | Air-factory production unverified |
| UEB0102 | UEA0103 | Bomber | Checked | Unverified | Unverified |
| UEB0102 | UEA0107 | Transport | Checked | Retail boarding and capacity | Unverified |
| UAB0102 | UAL0105 | Engineer | Checked | M, B (land scenario) | Unverified |
| UAB0102 | UAA0101 | Scout | Checked | Unverified | Unverified |
| UAB0102 | UAA0102 | Interceptor | Checked | Unverified | Unverified |
| UAB0102 | UAA0103 | Bomber | Checked | Unverified | Unverified |
| UAB0102 | UAA0107 | Transport | Checked | Unverified | Unverified |
| URB0102 | URL0105 | Engineer | Checked | M, B (land scenario) | Unverified |
| URB0102 | URA0101 | Scout | Checked | Unverified | Unverified |
| URB0102 | URA0102 | Interceptor | Checked | Unverified | Unverified |
| URB0102 | URA0103 | Bomber | Checked | Unverified | Unverified |
| URB0102 | URA0107 | Transport | Checked | Unverified | Unverified |
| URB0102 | XRA0105 | Gunship | Checked | Unverified | Unverified |
| XSB0102 | XSL0105 | Engineer | Checked | M, B (land scenario) | Unverified |
| XSB0102 | XSA0101 | Scout | Checked | Unverified | Unverified |
| XSB0102 | XSA0102 | Interceptor | Checked | Unverified | Unverified |
| XSB0102 | XSA0103 | Bomber | Checked | Unverified | Unverified |
| XSB0102 | XSA0107 | Transport | Checked | Unverified | Unverified |

## T1 naval roster and existing progression evidence

These are the **computed options**, not an independent Catch roster or proof of
native play. Each yard has a land engineer, a T2 upgrade and two or three hulls:
13 mobile pairs, nine distinct hulls. The four engineers already appear above.

| Yard | Engineer | Surface | Sub | Upgrade |
|---|---|---|---|---|
| UEB0103 | UEL0105 | UES0103 | UES0203 | UEB0203 |
| UAB0103 | UAL0105 | UAS0102, UAS0103 | UAS0203 | UAB0203 |
| URB0103 | URL0105 | URS0103 | URS0203 | URB0203 |
| XSB0103 | XSL0105 | XSS0103 | XSS0203 | XSB0203 |

- [Match scenarios](../tests/test_unit_scenarios.cpp): `[naval-placement]`
  and `[retail-workflows]` cover yard construction; `[submarine]` exercises
  `UES0203` Dive/Surface, depth, plasma gating and continuation. `[naval-progression]`
  upgrades all four yards in place and finishes `UES0202/0302`, `UAS0202/0302`,
  `URS0202/0302`, `XSS0202/0302` with replenished storage. That proves neither
  ship handling nor naval combat. `[upgrade-chain]` also exercises all four land
  factory chains. `[factory-tiers]` and `[engineer-tiers]` in the
  [tray tests](../tests/test_initial_economy_ui.cpp) sample UEF unlocks,
  including `UEL0202`, `UEL0303`, `UEB4202` and `UEB1301`; not all higher tiers.
- [Retail transport](../tests/test_transport.cpp) `[transport][retail]` checks
  `UEA0107`'s ten slots, class costs and overflow with real cargo. The broader
  [ferry/staging rules](../tests/test_fa_transport.cpp) do not replace a real
  lift from each air tray. `[aircraft-stealth]` covers `URA0303` and `URA0304`
  at spawn, first-tick override, radar visibility, maintenance and stored state,
  not their strike roles or every stealth unit.
- `[exceptional]` checks `UAL0201` crosses water at surface height and returns,
  and `URL0107` repairs an ally, spends resources and cannot reclaim.
  `[assist-upgrade]` and `[station]` cover real upgrade assistance and nearby
  allied `XEB0104` build contribution, not drone deployment. See also
  [headless UI limits](headless-ui-acceptance.md).

## Next probes, highest player impact first

**Known mismatch:** [the rack](../src/core/ui/CommandPanel.hpp) has no script
bit for WeaponToggle. [Its tests](../tests/test_command_panel.cpp) explicitly
expect the weapon toggle never to light or split. The base unit's empty handler
is not the whole game: **all three units with this toggle** override bit 1. This is
stronger evidence than a missing test. Other entries below describe unproved
outcomes unless a specific implementation gap is named.

Use the real definitions and scripts in `units.scd` under `units/<ID>/` and the
corresponding `projectiles.scd` entries. For each probe record the selected
builder, accepted order or refusal, target, tick and observable result. Start
with the listed cases, then repeat through ordinary player input. A hit,
a command descriptor or an AI order alone cannot close a row.

| Rank | Probe and why | Existing evidence → required discriminator |
|---:|---|---|
| 1 | **Weapon mode changes** — affects T1 AA, a cruiser and a sniper | Extend `[ui][toggles]`, [script bits](../tests/test_script_bits.cpp) and `[exceptional]`. `URL0104_script.lua:28–45` and `URS0202_script.lua:27–44` start with `GroundGun` off. Against simultaneous land and air prey, switch `AAGun` ↔ `GroundGun`, isolate those labels, and verify only the selected gun fires. `XSL0305_script.lua:29–53` swaps `MainGun` ↔ `SniperGun` and changes the speed multiplier to 0.75 of normal and back. Check the rack, mixed selection and resumed mode. |
| 2 | **Air production and combat** — 17 air IDs at each of T1, T2 and T3 | Extend `[capability][scenario]` and `[air-combat]` through each `*B0102 → *B0202 → *B0302` tray. Scout `UEA0101` must reveal and lose a contact; pit `UEA0102` against a hostile mover, not an ally. Fly `UEA0103` into release range from outside it; require impact, egress and another pass. Contrast sustained `XRA0105` fire with single-use `DAA0206`. Repeat by role for all four factions, including T2 fighter/bombers and T3 air superiority. |
| 3 | **Transport, staging and ferry** — 21 Transport, 10 Ferry and 41 Dock caps; these are not the same set | Build `UEA0107`, `UAA0107`, `URA0107`, `XSA0107`; board a real mixed load plus overflow, cross impassable terrain, unload and issue a new land order. Extend `[transport][retail]` and `[fa-transport]` with `UEB5102` return trips, emergency refuel at `UEB5202`, carrier loss and save while attached. Probe `XEA0306` separately for shield and capacity. |
| 4 | **Contested water** — 37 naval products, three additional mobile sonar platforms, 13 Dive caps | Add the independent roster above and extend `[submarine]`/`[naval-progression]`. Test `UAS0102` vs aircraft, `UES0103` jamming, `UAS0103` torpedo defence, all four subs against a sonar contact and after contact loss, `XSS0201` surfaced vs submerged, and `UEB3202 → UES0305` movement and intel. Require illegal shore orders to fail. For `UAL0201` and `XSL0103` fire from water; check the latter's shell pattern against retail (`ProjectilesPerOnFire=5`, `MuzzleSalvoSize=1`), not just one damage event. |
| 5 | **Base growth, upgrades and engineering** — 197 structures, 24 Capture and three base Sacrifice caps | Extend `[engineer-tiers]`, `[upgrade-chain]`, [capture](../tests/test_capture.cpp) and [C-192](../tests/test_fa_econ.cpp). Build `UEL0105 → UEB0101 → UEB0201 → UEB0301 → UEL0309`, repeat by faction and verify a higher-tier product actually completes. Exercise hydro siting `UEB1102`, storage adjacency `UEB1106`, fab pause `UEB1104`, an enemy capture with ownership change, and `UAL0105/0208/0309` sacrificing once to an allied job with no wreck. Distinguish `UAL0303` repair **and** reclaim from repair-only `URL0107`. |
| 6 | **Commanders and support commanders** — 75 install choices, six Teleporter branches, four base Overcharge caps | Extend [retail enhancement](../tests/test_real_unit_blueprints.cpp), [task](../tests/test_script_task.cpp) and [Overcharge](../tests/test_overcharge.cpp) cases. Produce `UEL0301`, `UAL0301`, `URL0301`, `XSL0301` via their `*B0304` gates. Verify spend, cancellation, prerequisite and removal on real units. Check `UEL0001` Overcharge, pods and missile exclusivity; `URL0001` stealth → cloak; `XSL0001` allied regen radius. [Enhancement.cpp](../src/core/sim/Enhancement.cpp) grants Teleport but [CommandKind](../src/core/sim/Command.hpp) has no teleport order: test paid relocation and interruption, not just cap presence. |
| 7 | **Scouting and deception** — hidden units and stale contacts change targeting | `[fa-intel]` covers individual filters. `XSL0101_Script.lua:17–73` waits `Intel.StealthWaitTime` (1 s), then enables cloak and radar stealth. Check enemy sight, radar and omni before/after stopping, moving and firing; compare `URL0101`'s manual cloak. Test `URL0306` field coverage, `XEL0209` jamming and loss of power on `XRB3301`'s expanding vision. `XAB3301` has a top-level `Abilities.TargetLocation`, not a display label: `lua.scd/lua/RemoteViewing.lua:50–83` rejects exactly 10,000 energy, debits 10,000 above that and moves remote vision. |
| 8 | **Shields, special damage and counters** — 20 Shield toggles; death effects are not ordinary shots | Pair `[shield]` and `[ui][toggles]` with `UEB4202` upkeep, edge/inside hits, collapse and recharge, `UEL0307` moving cover, `URB4202 → URB4204 → … → URB4207` and `DAL0310` shield disruption. For `URL0103`/`UAA0103` measure STUN onset, blocked actions and recovery against an unaffected control. `XRL0302` must not double-count suicide and death damage. |
| 9 | **Missile exchange** — nine Nuke, four Tactical and eight SiloBuildTactical caps | [Retail silo](../tests/test_real_silo.cpp) proves `UEB4302` ammo production; [launch](../tests/test_missile_launch.cpp) and [redirect](../tests/test_fa_missiles.cpp) isolate rules. Pay for `UEB2108` fire at `URL0303` and observe redirection, then compare `UEB2305` with/without a charged `UEB4302`. Include `UES0304`, `XSS0302` and `XSB2401`; count ammunition, interceptions and surviving inner/outer targets. Resume in flight and compare hashes. |
| 10 | **Experimental lifecycle** — 11 mobile units and four structures | Use the groups below. Synthetic effects do not establish that the real producer, child, animation-triggered weapon or death callback was reached. |

### Experimental checks by product

| Products | Distinct real action still to prove |
|---|---|
| `UEL0401`, `UAA0310`, `UES0401`, `UAS0401` | Moving production, attachment, launch and legal layer changes; for `UEL0401` enter water mid-build and check cancellation against its script. Compare [mobile factory and carrier fixtures](../tests/test_fa_transport.cpp). |
| `XRL0403`, `XSL0401`, `XEB2402` | Test all four egg IDs in order → `URL0309`, `XRL0305`, `URL0205`, `URL0304` from `Economy.BuildUnit`. Check `XSL0402` emergence, attack and expiry, and `XEA0002` attachment, release, orbital attack and parent loss. [C-261/C-265](../tests/test_fa_progress.cpp) use constructed definitions, not these full lifecycles. |
| `UAL0401`, `URL0402`, `URA0401`, `XSA0402` | [Tractor fixture](../tests/test_fa_weapons.cpp) → actual claw vs valid/invalid targets; isolate spiderbot beam and torpedo by layer, gunship banks against simultaneous threats, and experimental bomb vs crash damage. |
| `URL0401`, `UEB2401`, `XSB2401`, `XAB1401` | Mobile deployment vs stationary artillery cadence and range, single-slot nuclear reload and impact, Paragon output under changing demand and its death blast. `[paragon]` tests a synthetic deficit producer. |

## Extending and verifying the inventory

For a focused check with the extracted units at
`$HOME/projects/llm/input/faf/units` and `$RM_FA_ROOT/gamedata` containing the
retail archives (including `projectiles.scd`):

```sh
mise exec -- ./build/p0-release/rm_tests '[corpus][capability],[exceptional],[air-combat],[transport][retail],[naval-progression],[submarine],[unit-script]'
```

Confirm the independent roster case and the 23-product MatchRunner case
actually execute. A green run with skipped content is not evidence. The
CSV is a denominator, never a PASS list. Add independent roster expectations
to [test_unit_capabilities.cpp](../tests/test_unit_capabilities.cpp), role and
exception cases to [test_unit_scenarios.cpp](../tests/test_unit_scenarios.cpp),
and separate native evidence for factory access, command selection and results.
Record revision, content, test, outcome and artifact per action; keep untouched
rows UNKNOWN. The [T1 guidance notes](t1-headless-contracts.md) explain why a
moving-target hit alone does not establish exact nanodart flight or lifetime.
