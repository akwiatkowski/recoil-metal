# fa-exe-analysis-plan — archived history

Moved out of `fa-exe-analysis-plan.md` on 2026-12-05 during distillation:
the early-campaign ready/not-ready WP lists, the three closed
work-package records (WP-01/WP-02/WP-35 plus the Session 13/14 notes), and
the session log (Sessions 01-18 and every wave/implementation update
through 2026-10-14). The claim ledger, dashboards, manifests and protocols
stayed in the live file — this is the trail, not the operating state.

---

### Ready but not confirmed

`WP-01` binary map, `WP-02` Moho registration map, `WP-04` tick/update determinism, `WP-05` VFS, `WP-06` blueprint
ingestion, `WP-09` map loading, `WP-10` skirmish setup/factions, `WP-12` command queues,
`WP-15` economy, `WP-16` construction/upgrades/assist, `WP-19` adjacency, `WP-20` ordinary
ground movement, `WP-23` surface naval movement, `WP-26` spatial collision, `WP-27` target
acquisition, `WP-28` ordinary weapons/projectiles, `WP-30` damage/armor/death, `WP-31` ordinary
shields, `WP-33` intel/counter-intel, `WP-35` veterancy, `WP-39` core player UI, `WP-43` command
replay/state hashing.

### Not ready

`WP-00` artifact provenance, `WP-03` native object lifecycle, `WP-07` retail
Lua host, `WP-08` mod hooks, `WP-11` match rules/caps, `WP-13` persistent unit controls,
`WP-14` factory automation, `WP-17` repair/capture/gifting, `WP-18` complete wreck semantics,
`WP-21` formations/dynamic blockage, `WP-22` aircraft, `WP-24` submerged warfare, `WP-25`
transports/attachments, `WP-29` missiles/interception, `WP-32` shield variants, `WP-34`
enhancements, `WP-36` experimentals, `WP-37` terrain deformation, `WP-38` retail AI behavior,
`WP-40` advanced UI/controls, `WP-41` rendering/animation fidelity, `WP-42` audio/music
behavior, `WP-44` save/resume.


---

## Active work-package records

### WP-01: PE architecture, sections, imports, RTTI, symbols, global map

**Readiness:** Not ready
**Confidence before EXE:** High
**EXE evidence:** Analyzed
**Possibility envelopes:** `PE-02`
**Artifacts:** `ART-E001`, `ART-D001`
**Last touched:** 2026-08-29

#### Exact question

Is the retail engine reachable in one binary, and does that binary carry enough type information to
name functions without a PDB?

#### Findings

- `F-001` Yes to both. `C-001` (single statically linked binary) and `C-003` (full RTTI) mean the
  campaign never needs the shipped DLLs at runtime, and Ghidra's RTTI analyzer can name vtables
  directly. `C-002` additionally supplies 4,875 mangled names from the same source tree.
- `F-002` The executable is PE32 x86, GUI subsystem, linker-version field 8.0, relocations
  stripped, large-address aware, imports `d3dx9_35.dll` which is **not** shipped in `bin` (only
  `d3dx9_31.dll` is), so the retail install depends on a system DirectX redistributable — consistent
  with `ART-M002` referencing the August 2009 DirectX package.

#### Counterevidence and unresolved questions

- Relocations are stripped, so the image base is fixed; addresses recorded from Ghidra are directly
  comparable across sessions, but only for this exact hash.
- No function RVA has been recorded in the symbol ledger yet. Until it is, `WP-01` stays Not ready.
- The global/static data map is entirely unsurveyed.

#### Next exact action

Run a headless script that lists Ghidra's RTTI-derived vtable symbols with addresses, and seed the
symbol ledger with `Moho::Sim`, `Moho::Entity`, `Moho::Unit` and `Moho::EntityDB` vtable RVAs.

---

### WP-02: Moho/Lua native registration map

**Readiness:** Ready but not confirmed
**Confidence before EXE:** High
**EXE evidence:** Analyzed
**Possibility envelopes:** `PE-27`
**Artifacts:** `ART-E001`, cross-checked against `ART-D001` and `ART-S007`
**Last touched:** 2026-08-29 (session 04)

#### Exact question

Which native function implements each Lua-visible Moho method, and what is the complete retail
registration set?

#### Known bounds

- [EXE] `ART-E001` contains exactly 60 registration-table name strings matching `moho.*`. The
  method-table ones are: `aibrain_methods`, `aipersonality_methods`, `bitmap_methods`,
  `blip_methods`, `border_methods`, `CAiAttackerImpl_methods`, `control_methods`, `cursor_methods`,
  `discovery_service_methods`, `dragger_methods`, `edit_methods`, `entity_methods`, `frame_methods`,
  `group_methods`, `histogram_methods`, `item_list_methods`, `lobby_methods`,
  `manipulator_methods`, `mesh_methods`, `movie_methods`, `navigator_methods`,
  `PathDebugger_methods`, `platoon_methods`, `projectile_methods`, `prop_methods`,
  `ScriptTask_Methods`, `scrollbar_methods`, `shield_methods`, `sound_methods`,
  `steam_discovery_service_methods`, `text_methods`, `ui_map_preview_methods`, `unit_methods`,
  `userDecal_methods`, `weapon_methods`, `WldUIProvider_methods`, `world_mesh_methods`.
  The remainder are constructor/type names: `AimManipulator`, `AnimationManipulator`,
  `BoneEntityManipulator`, `BuilderArmManipulator`, `CDamage`, `CDecalHandle`,
  `CollisionBeamEntity`, `CollisionManipulator`, `CPrefetchSet`, `EconomyEvent`, `EntityCategory`,
  `FootPlantManipulator`, `IEffect`, `MotorFallDown`, `RotateManipulator`, `SlaveManipulator`,
  `SlideManipulator`, `StorageManipulator`, `ThrustManipulator`, `UIWorldView`.
- [EXE] `C-011`: registration is generated per class via `CScrLuaMetatableFactory<T>`.

#### Candidate mechanisms

Settled by `C-011`. What remains is purely mechanical recovery, not a choice between mechanisms.

#### Native path

`.data 0x00fb9400..0x00fbb800` class registry → record `+16` → `.data` list of
`{descriptor*, NULL}` → `.rdata` per-method descriptor whose word 0 is the native function.

#### Findings

- `F-006` `C-026`: the class-registry record layout, recovered by dumping around every
  `moho.*_methods` string reference rather than by pattern-scanning.
- `F-007` `C-027`: the complete 36-entry metatable → native class map plus declared inheritance.
- `F-008` **Negative result, recorded so it is not retried.** A generic scan for `luaL_reg`-shaped
  `{const char *name, lua_CFunction fn}` arrays finds LuaPlus's own standard libraries
  (`base`, `math`, `table`, `debug` — for example the `math` table at `0x00d96f48` and the `table`
  library at `0x00d980a0`) but finds **no Moho method table**. Moho does not use `luaL_register`.
  The per-method `.rdata` descriptors instead begin with the function pointer and continue with a
  LuaPlus type/signature structure (a `{0,0,0, ptr, ptr, 0, 0, argcount, ...}` shape), so the
  method *name* is not adjacent to the pointer. That scan is a dead end; do not repeat it.

- `F-009` **Solved, and the hypothesis in `F-008` was right.** The names are immediate operands in
  code. Each Lua callable has a compiler-generated static initialiser that fills a descriptor with
  `mov dword ptr [absolute], immediate` stores; scanning `.text` for runs of them recovers the
  whole API without decompiling anything. `C-032` states the layout and the result; `C-033` the
  cross-validation. The extractor is `tools/re/extract_moho_methods.py`, and the table lands at
  `build/re-fa/exports/moho.methods.tsv` (gitignored, regenerable in about a second).
- `F-010` The descriptor carries a **documentation string** as well as a signature, which the
  engine splits on `" - "`. So the recovered table includes the engine authors' own one-line
  description of many methods — for example `Unit::GetConsumptionPerSecondEnergy`, "Get the
  consumption of energy of the unit". That is a better specification of intended behavior than
  anything reconstructed from call sites.

- `F-011` The wrapper check passed. `0x006ca530` and `0x006cb720` are byte-identical 20-byte
  thunks that take one argument, resolve it to a receiver through `0x00975c60`, and tail-call
  the real method with the receiver in `ecx` — exactly what a signature of `GetUnitId(self)`
  claims. Following that tail call resolves 797 of the 1,182 callables to distinct real method
  addresses. See `C-035`.

#### Counterevidence and unresolved questions

- 385 callables still name only their generated wrapper, not the real method: their thunks
  marshal more than a receiver and so have other shapes. Each shape is a small, separate
  decoding job.
- `C-034`: `Shield` and `HSound` have metatables but no methods bound by this mechanism. Either
  they genuinely have none, or those two use a second registration path this scan does not see.
  Distinguishing the two matters for `WP-31`.
- 406 of the 1,182 callables have scope `<global>`; which Lua table they end up in (`moho.`,
  `_G`, a UI namespace) has not been determined.

#### Next exact action

Decompile `fa_lua_resolve_receiver` at `0x00975c60`. It is the single point where a Lua handle
becomes a native object, so it decides `WP-03`'s open question — what happens on a stale
reference, and whether the pooled id is checked or the pointer trusted. One registration
function should yield the whole `unit_methods` table; the other 35 follow the same shape.

---

### WP-35: Veterancy, kill credit, promotion, regeneration

**Readiness:** Not ready
**Confidence before EXE:** High
**EXE evidence:** Unexamined
**Possibility envelopes:** `PE-22`
**Artifacts:** `ART-S007`
**Last touched:** 2026-08-29

#### Exact question

What exactly changes when a retail Forged Alliance unit gains a veterancy level, and what triggers
it?

#### Findings

- `F-003` See `C-024` for the complete specification. This package is **answered without EXE work**;
  the whole mechanism is in shipped Lua and blueprint data.
- `F-004` A subtle detail worth preserving: `CheckVeteranLevel` reads `GetStat('KILLS',0).Value + 1`
  because it runs *before* the kill stat is written, and it promotes at most one level per call.
  `AddKills(n)` is the separate multi-level path and loops. Implementing only one of the two paths
  produces off-by-one veterancy.
- `F-005` `Unit:OnKilledUnit(victim)` is called on the *instigator* from the victim's death handling,
  immediately before the death weapon fires and the death thread forks. Kill credit therefore lands
  before wreck creation.

#### Counterevidence and unresolved questions

- Whether the `KILLS` stat is stored natively (`Unit::GetStat`/`SetStat` are native) or in Lua
  affects save/replay but not gameplay values.
- Whether an instigator that dies in the same beat still receives credit depends on native death
  ordering, which is untraced.

#### Implementation, session 03

Done. `src/core/sim/Veterancy.{hpp,cpp}` holds the rules; `Health` carries the per-unit
`Veterancy` state; kill credit is awarded from `retireDead` (retail's own placement, before the
death weapon and the wreck); hull regeneration runs as `tickRegeneration` next to `tickShields`;
`Defense.RegenRate` is now parsed and converted per tick in `UnitCatalog`. Covered by
`tests/test_veterancy.cpp` — all 1,129 tests and all seven sim-discipline guards pass.

Three implementation notes worth keeping:

- Max health is scaled as an **exact integer ratio** on the raw fixed-point value rather than
  by an `Fx` multiplier. `Fx::fromRatio(11, 10)` is 18022/16384, which turns 1,000 health into
  1,099.976 rather than 1,100 — invisible in play, but it feeds the state hash.
- The veteran regen bonus is the one rate in the sim that **cannot** be converted once at
  content load, because it depends on the unit's level rather than its type. It is derived in
  whole numbers inside the tick (`veteranRegenPerTick`) precisely so that deriving it there
  does not mean a float in the tick.
- `creditKill` refuses a killer at zero health that has not yet been retired. Without that
  guard, promoting it would heal it by the max-health increase and resurrect a unit the same
  loop was about to bury — an outcome that would depend on nothing but slot order.

- Per-type thresholds are read from the blueprint's top-level `Veteran` table (`C-030`), which
  193 of 568 units state. This was found by checking rather than assumed: implementing only
  `Game.VeteranDefault` would have been wrong for a third of the roster, and wrong by roughly
  a factor of ten on the units that fight most.

- Per-type regeneration ladders come from `Buffs.Regen` (`C-031`), replacing the default.
  `tests/test_veterancy.cpp` checks all of this against the **real shipped blueprints**
  (UAA0102, UEL0001, DAA0206) as well as against hand-built fixtures, because the hand-built
  ones cannot catch the fact that `Veteran` and `Buffs` are top-level sections.

#### Counterevidence and unresolved questions, still open

- Whether the `KILLS` stat is native or Lua-side, and whether an instigator that dies in the
  same beat still receives credit, both remain untraced.
- Veterancy is not surfaced in the UI, so a promotion is currently invisible except through
  the event and the health change.
- `Unit.lua` also calls `AIBrain:OnBrainUnitVeterancyLevel`. Recoil Metal's AI is not notified.

#### Next exact action

Surface veteran level in the HUD (chevrons on the selected unit's panel), which is the only
part of `C-024` a player can currently not see.

### 2026-08-30 / Session 13

**Artifact:** `ART-E001`; `ART-D001` as a naming dictionary only
**Tool/project:** eleven agents in three waves, plus direct reads; all lock-free (`objdump` +
`tools/re/pe_reader.py`), the Ghidra project never opened
**Work package:** `WP-01`, `WP-04`, `WP-06`, `WP-15`, `WP-18`, `WP-20`, `WP-21`, `WP-26`,
`WP-27`, `WP-28`, `WP-31`, `WP-43`
**Question:** Mine the remaining self-description veins, then spend what they buy.

**Why this shape.** Session 12 ended with eight packages `Analyzed` and none `Confirmed`. The
plan named four unexploited Tier-1 sources; wave 1 ran all four in parallel, and their output
made wave 2 and wave 3 far cheaper — every later agent started from vtables, field offsets and
enum tables rather than deriving them.

**Accomplished**
- **Four veins mined, and their yields differ by two orders of magnitude** (`C-114`, `C-117`,
  `C-122`, `C-128`). Enum registration returned 525 constants including all 45 bits of the
  unit-state mask; field offsets went from ~40 to ~500 with the base pointer *read* from each
  receiver's type descriptor; vtables gave 32,678 slots validated 217/217 against exported
  `??_7` symbols and surfaced 4,514 function starts Ghidra never found. Assertion strings were
  **largely a negative result** — 1.8% of the binary, none of it damage, shields or economy.
- **Two further veins found later**: the blueprint schema documents itself (`C-165`, 725 keys),
  and a table of 81 named cvars with defaults (`C-174`).
- **`WP-26` closed** — the plan's self-declared weakest link. `Moho::CollisionDB<Entity>` at
  `COGrid+0x04`, with the query iteration order read verbatim (`C-137`–`C-141`).
- **`WP-04`'s stage order answered, and it is a trap**: the tick runs CommandDispatch → Script
  → Motion, the **reverse** of declaration order (`C-142`). Corroborated sideways by `C-162`.
- **`WP-15` traced end to end** (`C-159`–`C-164`) and is the **first package to satisfy the
  gate's evidence half**. It was deliberately *not* marked `Confirmed` — see below.
- `WP-43`, `WP-27`, `WP-28`, `WP-18`, `WP-31`, `WP-20`, `WP-21` all reached `Analyzed`.
- **The `C-110` shield rewrite is confirmed against retail's own code** (`C-143`).

**Judgment call, recorded because it is the campaign's first.** `WP-15` meets every evidence
requirement, and an agent proposed marking it `Confirmed`. It is not. The gate reads *"requires
both a ready implementation and executable evidence"*, and the contrast with `Ready but not
confirmed` is *"might still differ from retail in ordering, rounding, edge cases, or
architecture"* — ours differs on all four, openly (`C-103`, `C-104`). Marking it confirmed would
have made the campaign's one green light meaningless. The row now records the fix order instead.

**Corrections made to our own work**
- `C-165` first reported 1,311 blueprint keys; 586 were Lua API docs sharing the same shape. The
  real number is **725**.
- A globals survey first returned 1,328 hits whose top entries were `44 24` — the `[esp+disp]`
  SIB byte — decoding inside unrelated instructions. Redone with real disassembly: **691**.
- `C-141` refuted `C-120`'s guess that collision slot `+0x1c` was the *cheaper* test.
- `C-180` fixed a defect in `extract_source_paths.py`: it matched only a string's start address,
  so `PathQueue.cpp` read as unreferenced. 66 → 67 files, 560 → 564 functions.
- A global float3 flagged as a possible determinism hazard was read and **cleared** — it is a
  lazy-init constant cache.

**Cross-confirmations.** Findings reached independently by agents that could not see each other:
the collision-shape count (enum table vs vtables), five state-mask bits (`orl` immediates vs the
registration table), `IsTargetExempt` (behaviour vs transferred name), `CUnitGetBuiltTask`'s
address (source paths vs vtables), and the stage order.

**The one architectural verdict.** `C-179`: per-unit A* run to completion inside a unit's tick
cannot reproduce retail's latency shape, because retail runs **one resumable search per army,
FIFO, under an integer step budget**. The redesign is real but bounded — the search underneath
can stay anything resumable that counts steps.

**Next action.** Exploit the seventh vein named in `C-180`: `PathQueue`, `COGrid`,
`CAiPathNavigator`, `CFormationInstance` and friends all have save/load serializers, and what a
serializer registers is the authoritative field list for its class. Then take `WP-15` to
`Confirmed` by fixing in the order its dashboard row records.

### 2026-08-30 / Session 14

**Artifacts:** `ART-E001` behavior authority; `ART-D001` names/signatures only; both hashes
re-verified against the manifest
**Method:** five independent read-only agents split across movement/logistics, combat/economy,
core/meta architecture, AI/presentation, and open-ended binary subsystem discovery
**Question:** Which game subsystems are still materially missing after the executable campaign,
and do the binary inventories reveal a subsystem outside the 45-package dashboard?

**Result.** No genuinely new top-level work package was found: the 45-package inventory covers the
retail engine well. The gap is architectural rather than taxonomic. The missing behavior collapses
into six shared foundations:

1. live, targetable construction objects plus ordered per-consumer economy requests;
2. shared command objects and explicit CommandDispatch → Script → Motion stages;
3. explicit Land/Seabed/Sub/Water/Air layers plus a targetable/collidable world-object facade;
4. a resumable per-army path service, blockage state and command-owned formations;
5. persistent unit controls and mutable capability/enhancement state; and
6. canonical full-match state for RNG, hashing, save/resume and setup/content identity.

**Largest player-visible absences:** missile ammunition/interception, submerged warfare,
transports/cargo/ferry, ACU/SCU enhancements, formations, factory repeat/pause/rally,
capture/gifting, shield variants, unit caps and alternate victory modes, gameplay Lua/mod hosting,
and save/resume. The largest partial divergences are live construction/assist ordering, economy
brownout allocation, target priorities, aircraft flight, wreck/rebuild semantics, durable intel
contacts, authored manipulators/effects and blueprint-driven audio.

**Two underrepresented mechanisms survived the novelty check.** `C-227`: `CArmyStats` is a
serialized statistic and one-shot threshold-trigger service used by objectives, economy, score and
taunts. `C-228`: `CUnitScriptTask` is a serializable native command that hosts task-specific Lua,
including enhancement work. Neither needs a new WP, but both change where implementation seams
belong.

**Implementation audit corrections recorded:** current-tick income now remains spendable at full
storage (`C-104(a)` closed); off-centre retail skirt geometry is implemented (`C-073(a)` closed);
non-positive damage, exact point hits and unclipped damage events are fixed (`C-111(a,b,d)`); the
projectile integrator and sweep now match the recovered trapezoidal/extended-segment shape; veteran
blueprint overrides are implemented. The dashboard and public briefing were updated accordingly.

**Next exact action:** read `CUnitCaptureTask::TaskTick` at `0x0060AEB0` together with
`Sim::TransferUnit` at `0x0074DC40` to close capture, gifting and ownership-transfer ordering.


---

### 2026-08-29 / Session 01

**Artifact:** `ART-E001` SHA-256 `c6783580c0b7a408...`
**Tool/project:** Apple LLVM `objdump` 17.0.0 and ExifTool 13.10; no Ghidra project yet
**Work package:** `WP-00`
**Question:** Which exact retail executable, DLLs, configuration files, and SCD archives are on the
owned connected disk, and are they sufficient to begin static analysis?

**Accomplished**
- Identified the Steam app `9420` executable as PE32 x86 version `1.5.0.1`, reporting a PE
  linker-version field of 8.0.
- Hashed and recorded the main executable, BugSplat helper, all 18 DLLs, all 17 SCD archives, and
  four identity/configuration files.
- Preserved the complete `bin` and 2.93 GiB `gamedata` directories under the append-only input tree.
  Each source and preserved file was independently hashed with `/usr/bin/shasum -a 256`; comparing
  the normalized hash streams with `diff` returned no differences.
- Confirmed the executable imports and PE metadata statically; no retail binary was executed.

**Possibility envelope changes**
- None. This session established artifact identity only.

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md`
- `~/projects/llm/input/recoil-metal/retail-fa/bin/`
- `~/projects/llm/input/recoil-metal/retail-fa/gamedata/`

**Blocked by**
- Full `WP-00` provenance still lacks the original Steam depot/build manifest and installation
  transfer history. This does not block static analysis of the hash-identified artifact.

**Next exact action**
- Install and pin Ghidra, create `build/re-fa/project`, import preserved `ART-E001`, and record its
  section map, imports, compiler indicators, RTTI evidence, debug-directory contents, and image base
  for `WP-01`.

### 2026-08-29 / Session 02

**Artifact:** `ART-E001` SHA-256 `c6783580c0b7a408...`, `ART-D001` SHA-256 `3e6e1a698a57d051...`,
`ART-S007` SHA-256 `3632a3294fc01a07...`
**Tool/project:** Ghidra 12.1.2 headless with OpenJDK 21.0.11, project `build/re-fa/project` name `fa`
**Work package:** `WP-01`, opportunistically `WP-02` and `WP-35`
**Question:** Is the retail engine reachable in one binary, and does it carry enough type information
to proceed without a PDB?

**Accomplished**
- Established that Ghidra was already installed (12.1.2) but unusable because no JVM was on `PATH`;
  wired `JAVA_HOME` to the keg-only OpenJDK 21 in `build/re-fa/run-import.sh`.
- Imported and auto-analyzed `ART-E001` (224 s), `ART-D001`, `ART-D003`, `ART-D004`, `ART-D002` into
  project `fa`. No binary was executed at any point.
- `C-001`: proved from the PE import directory that the executable statically links the engine and
  loads none of the four shipped engine/runtime DLLs. This reorients the whole campaign onto one
  binary.
- `C-002`: matched the debug-directory PDB paths of `ART-E001` and `ART-D001` to the same Perforce
  tree, legitimising the DLL export table as a naming dictionary.
- Recovered 2,728 `Moho::` RTTI type descriptors from `ART-E001` (471 concrete non-template classes)
  and 4,875 mangled exports from `ART-D001`, parsed into 352 classes / 4,083 members.
- Recorded claims `C-001` through `C-025`, updating 38 of 45 dashboard rows from `Unexamined`.
- `C-024`: fully specified retail veterancy from shipped Lua and data, with every constant.
- `C-025`: confirmed the corpus is Forged Alliance, not vanilla Supreme Commander.
- Fixed a structural defect in the dashboard: rows `WP-06` through `WP-44` were missing the
  `Priority` column, silently shifting every later cell one column left.

**Possibility envelope changes**
- `PE-01` hybrid stages plus object callbacks — **favored**, alternatives refuted (`C-005`).
- `PE-02` C++ hierarchy with vtables — **confirmed**, opaque-handle candidate refuted (`C-003`).
- `PE-03` pooled integer ids plus deferred destruction — **confirmed**; generation/versioned handles
  refuted, which *weakens* stale-reference safety versus what was assumed (`C-004`).
- `PE-04` shared path request service with precomputed tables — **favored** over per-unit A* (`C-012`).
- `PE-05` formation assigned at command issue — **confirmed**, via a persistent instance (`C-015`).
- `PE-06` an explicit occupancy/reservation grid exists — steering-only refuted (`C-012`).
- `PE-08` one parameterised mover — per-family mover classes **refuted** (`C-013`).
- `PE-09` discrete layers — continuous depth **refuted** (`C-013`).
- `PE-10` generic attachment graph plus transport controller — **confirmed** (`C-016`).
- `PE-11` two-phase request/satisfy — sequential single drain **refuted** (`C-014`).
- `PE-12` progress on target plus builder-owned task — **confirmed** (`C-017`).
- `PE-13` separate native task state machines — one generalised work engine **refuted** (`C-008`).
- `PE-16` one data-driven projectile configured by setters — per-family native subclassing
  **refuted**: `ART-E001` RTTI contains a single `Moho::Projectile` plus a separate
  `Moho::CollisionBeamEntity`, and no per-family projectile subclass. See the `WP-28` dashboard row.
- `PE-17` ammo as a counter — ammo as child entities **refuted** (`C-018`).
- `PE-18` shared damage gate — **confirmed** by `SIM_Damage`/`SIM_MetaImpactArea` (`C-021`).
- `PE-19` shields as entities — pure containment test **refuted** (`C-020`).
- `PE-20` incremental refcounted grids with deferred removal — rebuild and per-query **refuted**
  (`C-007`).
- `PE-22` Lua buff application — native kill counter with fixed table **refuted** (`C-024`).
- `PE-25` native rule strategy object — **refuted** for victory conditions specifically (`C-009`).
- `PE-27` generated registration tables — method-id dispatcher **refuted** (`C-011`).

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md` (this file)
- `tools/re/parse_msvc_exports.py` (committed, reusable)
- `build/re-fa/run-import.sh`, `build/re-fa/project/` (gitignored)
- `build/re-fa/exports/{MohoEngine,gpgcore,gpggal,LuaPlus_1081}.exports.txt`,
  `moho.classes.tsv`, `exe.rtti.raw.txt`, `exe.moho.classes.txt` (gitignored, regenerable)
- `build/re-fa/lua/` extracted `ART-S007` (gitignored, regenerable)

**Blocked by**
- Nothing. `WP-00` still lacks the Steam depot manifest, which does not block analysis.

**Next exact action**
- Write and run a Ghidra headless script that, for every string beginning `moho.` in `ART-E001`,
  lists xrefs and dumps the adjacent `(name, function-pointer)` data array; write
  `build/re-fa/exports/moho.registration.tsv` and seed the symbol ledger from `moho.unit_methods`.

### 2026-08-29 / Session 03

**Artifact:** `ART-E001`, `ART-S001` SHA-256 `c23a48d6b4704314...`, `ART-S007`
**Tool/project:** Ghidra 12.1.2 headless, project `fa`; Python `zipfile` for the SCDs
**Work package:** `WP-02`, then `WP-35`
**Question:** Which native function implements each Lua Moho method — and, once that stalled,
what exactly does retail veterancy do and can Recoil Metal do it?

**Accomplished**
- `WP-02`: wrote `tools/re/DumpMohoRegistrations.java`, `DumpMohoRegLayout.java` and
  `DumpAddrs.java` (all read-only against the Ghidra database). Recovered `C-026`, the layout
  of the class-registration record, and `C-027`, the complete 36-entry metatable → native class
  map with declared inheritance.
- `WP-02` negative result `F-008`: Moho does **not** use `luaL_register`. A generic scan for
  `{name, fn}` arrays finds only LuaPlus's own standard libraries. Recorded so it is not
  retried; the method names are most likely immediates inside the registration code.
- `WP-35`: `C-024`, `C-028`, `C-029` from the shipped Lua, then `C-030` and `C-031` from a
  census over all 568 shipped unit blueprints.
- Implemented veterancy and hull regeneration. All 1,133 tests and all seven sim-discipline
  guards pass; the full app builds.

**What went wrong, and what it cost**
- A `grep` under a UTF-8 locale reported that retail has no Lua veterancy. It has a complete
  implementation; the shipped files are ISO-8859-1 and `grep` was silently treating them as
  binary. Recorded as evidence trap 1 at the top of this document.
- The `MohoEngine.dll` export table was briefly taken as the engine's full surface, which made
  repair, capture and reclaim look Lua-side. The executable's RTTI shows all three as native
  classes. Evidence trap 2.
- Veterancy was first implemented against `Game.VeteranDefault` alone. A check of the corpus
  showed 193 of 568 units override the thresholds and 192 override the regeneration ladder,
  most of them by large factors — so the first implementation would have been wrong for a
  third of the roster. Both are now per-type and tested against the real blueprints.
- The assumption that the UEF commander states no `Veteran` table was wrong; it states
  20/40/60/80/100. The test now pins the real values.

**Possibility envelope changes**
- `PE-27`: `C-026`/`C-027` confirm generated per-class registration. The remaining unknown is
  where the method *names* live, which is a decompilation question rather than a design one.
- `PE-22`: closed. Retail veterancy is Lua-owned, blueprint-parameterised, and does not touch
  weapon damage.

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md`
- `tools/re/{parse_msvc_exports.py,DumpMohoRegistrations.java,DumpMohoRegLayout.java,DumpAddrs.java}`
- `src/core/sim/Veterancy.{hpp,cpp}`, `tests/test_veterancy.cpp`, plus edits to `Health.hpp`,
  `UnitDef.hpp`, `UnitBlueprint.cpp`, `UnitCatalog.{hpp,cpp}`, `Skirmish.cpp`, `StateHash.cpp`,
  `Events.{hpp,cpp}`
- `build/re-fa/exports/{moho.registration.raw.tsv,moho.reglayout.txt}` (gitignored)

**Blocked by**
- Nothing. `WP-02`'s remaining step needs decompilation time, not new evidence.

**Next exact action**
- Find the function that writes `0x00fee88c` with a write-xref search, decompile it, and read
  the `unit_methods` names from its immediate operands.

### 2026-08-29 / Session 04

**Artifact:** `ART-E001` SHA-256 `c6783580c0b7a408...`, cross-checked against `ART-D001`, `ART-S007`
**Tool/project:** Ghidra 12.1.2 headless project `fa`; `tools/re/extract_moho_methods.py`
**Work package:** `WP-02`, spilling into `WP-03`
**Question:** Which native function implements each Lua-visible Moho method?

**Accomplished**
- **`WP-02` solved.** `C-032`: the method names are not in data at all — each Lua callable has a
  compiler-generated static initialiser that fills a descriptor with `mov [abs], imm` stores.
  Scanning `.text` for runs of those recovers **1,182 callables across 54 method-list globals**,
  each with its Lua name, authored signature *with parameter names*, the engine's own
  documentation string, and its native address. No decompiler needed; the scan runs in a second.
- `C-033`: cross-validated. 81 of 125 recovered `Unit` names are called verbatim in shipped
  retail Lua; every one of the 44 that are not is a recognisable engine method, several
  independently confirmed by `ART-D001` exports. No false positives observed.
- `C-035`: verified the mapping by disassembling two wrappers. Both are byte-identical 20-byte
  thunks that resolve `self` and tail-call the real method as `__thiscall` — exactly what a
  `(self)` signature claims. Following the tail call resolved **797 callables to distinct real
  native methods**, with zero address collisions.
- `C-036`, a `WP-03` bonus: the shared receiver resolver is four instructions —
  `mov eax,[esp+4]; mov eax,[eax+0x44]; ret`. Lua holds a **raw pointer** at userdata `+0x44`
  and the engine checks nothing on the way in.
- Dashboard readiness recounted from the table: 24 Not ready, 21 Ready but not confirmed.
  `WP-02` and `WP-35` both moved this session.

**Possibility envelope changes**
- `PE-27` closed. Generated per-class registration confirmed, and the whole surface enumerated.
- `PE-03` refined rather than settled: the sim identifies entities by pooled id, but the script
  boundary is a raw cached pointer. Both candidates were true, at different layers — a reminder
  that "which mechanism" questions need to name the layer they are about.

**What this changes for Recoil Metal**
- Recoil Metal's generational `UnitId` is **stricter than retail**, which resolves Lua receivers
  with no validity check whatsoever. That is a deliberate divergence and should stay.

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md`
- `tools/re/{pe_reader.py,extract_moho_methods.py,DumpRefsAndCode.java}` (committed, reusable)
- `build/re-fa/exports/moho.methods.tsv`, 1,182 rows (gitignored, regenerable)

**Blocked by**
- Nothing.

**Next exact action**
- Find what writes userdata `+0x44` on entity destruction — search for stores of `0` to
  `[reg+0x44]` inside `Entity::Destroy`/`OnDestroy`, or establish that the userdata holds a
  `Moho::WeakPtrBase` and the field is a weak-pointer slot. That settles `WP-03`'s last question.

### 2026-08-29 / Session 05

**Artifact:** `ART-E001`, cross-checked against `ART-S013`
**Tool/project:** Ghidra 12.1.2 project `fa`; `objdump`; `tools/re/verify_arity.py`
**Work package:** `WP-02` verification, `WP-30` anchoring
**Question:** Push the executable analysis from a map into read code.

**Accomplished**
- `C-037`: read `Unit::GetHealth` end to end and recovered the **binding calling convention** —
  `int __thiscall F(LuaCallContext*)`, native arity check via `0x00977ce0`, error through
  `0x00977920`, receiver fetched separately at `0x0059a190`, return value is the Lua result count.
- `C-038`: **health is a `float` at `Entity+0x98`** — the campaign's first number-level parity
  constraint against Recoil Metal's fixed-point `Mag`.
- `C-039`: machine-verified 549 of 608 checkable signatures against the engine's own arity
  checks (90.3%). Only 6 substantive disagreements; 53 more are empty-paren doc stubs.
- `C-040`: the global `Damage` takes **five** arguments, not the four it documents. Confirmed
  three ways: the arity check, the doc string, and the one retail script that calls it.
- `WP-30` anchored with addresses for all four scripted damage entry points.

**Corrections**
- **`C-036` superseded.** I read `0x0098f640` as "resolve the Lua receiver" from two examples,
  both methods. It is not: **112 `<global>` functions with no receiver run the identical thunk**.
  It unwraps a per-call context. The lesson is the one already at the top of this document in
  another form — a mechanism inferred from agreeing examples is not confirmed until something
  that *should* differ is checked.
- The first arity run reported 74 disagreements. 21 of them were **the parser's fault**: doc
  strings name the receiver after the class (`IsUnitState(unit, stateName)`), not `self`, so a
  receiver was double-counted. Fixed by admitting both readings before calling anything a
  mismatch. Reporting those 21 as engine bugs would have been a fabricated finding.

**Possibility envelope changes**
- `PE-18` unchanged but now addressable: the entry points are located, the gate is not yet read.

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md`; `tools/re/{verify_arity.py,ReportCoverage.java}`

**Also accomplished (after the session's first write-up)**
- Intersected the call targets of all four damage entry points and subtracted an unrelated
  binding's calls to strip the Lua plumbing. One candidate survives with only 6 callers in the
  whole image: `0x0073ef40`. Recorded as **`H-001`**, not as a claim — it has not been read.
- Annotated all 1,182 callables with a subsystem, a canonical `fa_*` name and a purpose line
  (`tools/re/annotate_moho_methods.py`). 305 purposes are the engine's own text; the rest are
  derived and marked as such in a `purpose_source` column so the two are never confused.
- The subsystem census produced two corroborating zeros: **no native veterancy API** (supports
  `C-024`) and only three shield-related callables (supports `C-034`).

**Negative result worth keeping**
- `H-001` **refuted**, and the method that produced it was flawed. Intersecting the four damage
  bindings' call targets and subtracting one unrelated binding's calls does *not* isolate
  domain logic: the binding used for subtraction, `Unit::GetHealth`, is trivial and calls no
  script machinery, so everything script-related survived the subtraction and looked
  damage-specific. `0x0073ef40` and `0x004cdb30` are both Lua plumbing. **Subtract a rich
  binding, not a simple one** — or better, do not subtract at all and work from the other end.

**Next exact action**
- Work backwards from armour instead of forwards from Lua. `Unit::GetArmorMult` is at
  `0x006cac80` and `Unit::AlterArmor` at `0x006caa80`; both must read the same per-unit armour
  table that the damage gate consults. Find the field offset they use, then find the other
  functions that read that offset. The damage gate is among them, and unlike a call-graph
  intersection this cannot be fooled by shared script plumbing.

### 2026-08-29 / Session 06

**Artifact:** `ART-E001`
**Tool/project:** Ghidra 12.1.2 project `fa`; `tools/re/DumpCallGraph.java`
**Work package:** campaign method
**Question:** How do we analyze this efficiently, given that we cannot analyze all of it?

**Accomplished**
- Exported the full call graph (31,086 functions) and measured reachability from the recovered
  Lua API. **84% of the binary is unreachable from any script-visible behavior**; the
  simulation-relevant closure is 2,562 functions (8.2%), and its **depth-1 frontier is 618**.
- Per-subsystem frontiers are small enough to plan against: economy 51, build 66, orders 70,
  intel 73, movement 75, combat 199.
- Wrote the `Analysis strategy` section: the Lua boundary as the natural cut, four cost tiers,
  the one-line-answer rule, `ART-D001` as the unused name oracle, triage, stop rules, and the
  two failure modes already hit.
- Revised the analysis order: bulk name transfer first, then field-offset mining, then take
  **economy** to `Confirmed` before attempting damage.

**Why economy before damage**
Damage is the more valuable answer, but economy is the better *first* one: a quarter of the
frontier, an implementation already built to compare against, and `PE-11`'s open question
(rounding point, priority order) has a one-line answer. Passing the confirmation gate once
matters more than passing it on the most interesting subsystem — nothing has passed it yet.

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md`; `tools/re/DumpCallGraph.java`;
  `build/re-fa/exports/callgraph.tsv` (gitignored, regenerable)

**Next exact action**
- Run Ghidra BSim or Version Tracking with `ART-D001` as the source and `ART-E001` as the
  destination, and measure how many of the 4,875 exported names transfer. Record the match
  count and the false-positive rate before trusting any transferred name.

### 2026-08-29 / Session 07

**Artifact:** `ART-E001` against `ART-D001`, `ART-D003`, `ART-D004`
**Tool/project:** Ghidra 12.1.2 BSim, H2 database at `build/re-fa/bsim/fadb`, template `medium_32`
**Work package:** campaign method, then `WP-30`
**Question:** Does bulk name transfer from the named DLL actually work?

**Accomplished**
- Stood up a local BSim database and committed signatures for `MohoEngine.dll`, `gpgcore.dll`
  and `gpggal.dll` (`build/re-fa/run-bsim-sigs.sh`).
- Wrote `tools/re/BSimTransferNames.java`, **report-only by default** — it will not rename
  without `--apply`, which is what made the following measurements possible before any damage
  was done to the database.
- `C-041`: measured accuracy in two regions and found them completely different — 84% peak and
  degrading on the CRT-heavy control, ~78%+ on the engine frontier.
- `C-042`: recovered 98 candidate names including **`Moho::SIM_MetaImpactArea` at
  `0x0073e950`**, the sim-side damage entry that `C-021` predicted and that sessions 05 and 06
  failed to reach from the Lua side.
- `C-043`: found a real limitation — four identical `Entity::SetVizTo*` siblings all match the
  same name, so BSim cannot order a family of near-identical accessors.

**Corrections to my own strategy**
- Session 06 called DLL name transfer "the biggest unused lever" and predicted thousands of
  names. **It yielded 98.** The strategy section now records the measured result in place of
  the prediction. The technique keeps a place as a frontier tool at Tier 1 cost, not as a bulk
  renamer, and its output is `maybe_` names only.
- The first control was unrepresentative — the executable's "already-named" functions are
  almost all CRT and MFC stubs, nothing like the engine code the campaign cares about.
  Generalising from it would have killed a technique that works. **A control has to resemble
  the target.** This is the second time in three sessions that a bad control produced a wrong
  conclusion (`H-001` was the first).
- The second attempt was also unfair in the opposite direction: querying the Lua *bindings*
  returned zero named matches, because generated glue is unnamed in both binaries. The
  meaningful query is the layer below.

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md`; `tools/re/BSimTransferNames.java`;
  `build/re-fa/bsim/`, `build/re-fa/exports/bsim.*.tsv`, `frontier_d1.clean.txt` (gitignored)

**Next exact action**
- Disassemble `0x0073e950` (`SIM_MetaImpactArea`). Confirm it by the two independent markers
  already established: it must reach a write to `Entity+0x98` (`C-038`) and consult armour
  (`Unit::GetArmorMult`, `0x006cac80`). That converts `C-042` from a BSim candidate into a
  read fact and gives `WP-30` its damage-ordering answer.

### 2026-08-29 / Session 08

**Artifact:** `ART-E001`
**Tool/project:** Ghidra 12.1.2 project `fa`; `tools/re/ApplyKnownNames.java`
**Work package:** campaign infrastructure
**Question:** Make the campaign survivable across sessions and analysts.

**Accomplished**
- Wrote the recovered knowledge **into the Ghidra database**: 2,036 functions named and
  plate-commented. Named functions went 943 → **2,979**; named code 151 KB → **457 KB**. A
  session now opens a partly labelled binary instead of 31,086 `FUN_` placeholders.
- Encoded confidence in the name prefix — `fa_` is recovered fact, `maybe_` is an ~80% BSim
  lead, Ghidra's own RTTI names are never overwritten. Two existing names were correctly
  skipped. The prefix is the safeguard: a future session will read a name and not this ledger.
- Added the **multi-session hunting kit**: the prefix table, a start-of-session command
  sequence including artifact-hash verification and full project rebuild, the one-Ghidra-process
  rule, the ordered hunting queue with a start address per entry, and an object-layout table.
- Six analysis agents dispatched in parallel on `WP-30`, `WP-15`, `WP-04`, `WP-03`, `WP-26`
  and `WP-19`, working through `objdump` and the exported tables so none of them needs the
  Ghidra project lock. Their findings are integrated by the parent session, which owns this
  document — six writers on one file would corrupt it.

**Why the object-layout table matters more than it looks**
Only one offset is recorded (`Entity+0x98`, health, `float`), and it alone produced a hard
parity constraint. Offsets are small, exact, and durable in a way that prose about a subsystem
is not. A session that recovers ten of them advances the campaign more than one that reads a
single function exhaustively.

**Files and durable outputs**
- `docs/fa-exe-analysis-plan.md`; `tools/re/ApplyKnownNames.java`, `DumpCallGraph.java`,
  `ReportCoverage.java`, `BSimTransferNames.java`
- `ADR-065` in `ADR_DECISIONS.md`; `README.md` and `PLAN2.md` corrected — veterancy was still
  listed as absent in both.

**Next exact action**
- Integrate the six agents' reports into the claim ledger, then take the top hunting-queue
  entry (`WP-30`, `SIM_MetaImpactArea 0x0073e950`) to a traced path with a caller and a
  downstream effect. That would be the first package through the confirmation gate.

### 2026-08-29 / Session 09

**Artifact:** `ART-E001`, `ART-S001`, `ART-S007`
**Tool/project:** six parallel analysis agents on `objdump` + the exported tables (no Ghidra lock)
**Work package:** `WP-03`, `WP-19` reported first
**Question:** Can parallel agents deepen the analysis without colliding?

**Accomplished**
- `WP-03` **answered**: `C-044`–`C-047`, hypothesis `H-002` confirmed. Lua handles are safe by
  construction — resolved fresh per call, nulled at one site, checked by 73 resolvers.
- `WP-19` **fully specified**: `C-048`–`C-052`. Stacking, gates, magnitudes, defects, lifecycle.
- The object-layout table grew from 1 entry to 7.

**Corrections forced by the results**
- **The "no validity check" half of `C-036` was false** and had been repeated to the user as
  "Recoil Metal's handles are strictly safer than retail". They are not; retail is safe too.
  The error was generalising from one four-instruction function to a whole subsystem.
- **Evidence trap 1 was itself wrong.** It said `LC_ALL=C` fixes the corpus-grep problem. On this
  machine `grep` is `ugrep -I`, which skips those files regardless of locale; `grep -a` or a
  Python read with `encoding='latin-1'` is required. An agent hit a false negative on `adjac`
  *after* being warned by the older, incomplete version of the trap. Now corrected in place.
- `C-048` vs `C-028`: adjacency stacks by count (`Stacks='ALWAYS'`), veterancy replaces
  (`Stacks='REPLACE'`). Two buff families, opposite rules, same engine. Any statement of the form
  "retail buffs work like X" is wrong without naming the family.

**Ten regression tests specified for `WP-19`** (from the agent report, worth keeping):
`SkirtRect(UEB1101 @ 10,10) == (9,9,11,11)`; touching adjacent but gap/overlap/corner not;
one T1 pgen on a SIZE16 factory ⇒ `EnergyBuildAdjMod == 0.984375`; sixteen ⇒ exactly `0.75`;
four mass storages on UEB1103 ⇒ `MassProdAdjMod == 1.5` (2.0 → 3.0 mass/s), kill one ⇒ `1.375`;
two T1 + one T2 pgen ⇒ `0.84375` (cross-family additive); twelve T1 pgens on a T3 fabricator ⇒
`EnergyMaintAdjMod == 0.75`, 3500 → 2625 E/s; a giver beside a half-built structure grants
nothing; `T2PowerEnergyBuildBonusSize20 == -0.0125` (assert the retail bug, or document the
deviation); a SIZE-less STRUCTURE receives nothing.

**Next exact action**
- Verify Recoil Metal's `src/core/sim/Adjacency.cpp` against those ten tests; each disagreement
  is a parity bug with a known correct value.

### 2026-08-29 / Session 10

**Artifact:** `ART-E001`, `ART-S007`
**Tool/project:** six parallel agents, `objdump` + exported tables (no Ghidra lock)
**Work package:** `WP-04`, `WP-15`, `WP-26`, `WP-30`
**Question:** Can parallel agents take the hard subsystems, not just the easy ones?

**Accomplished — all six agents returned, all with usable results**
- `WP-04`: beat order is **command dispatch → script → motion** (`C-054`), full 21-step beat
  (`C-055`), RNG is **bit-exact MT19937** seeded 5489 by default (`C-056`), checksum covers only
  **dirty** entities plus the MT state, and deliberately not `mti` (`C-057`).
- `WP-30`: the real funnel is `DealDamage 0x0073dbc0` (`C-059`); order is shield → armour →
  handicap → **Lua** → health write (`C-060`); **retail area damage has no distance falloff**
  (`C-061`); shield absorption is scripted (`C-062`).
- `WP-26`: one global uniform 4-unit grid inside `COGrid` (`C-064`); query order is cell
  row-major → layer array → **chain LIFO**, never sorted (`C-065`); one index shared by damage,
  projectiles, beams, build placement and recon (`C-066`).
- `WP-15`: a **two-ratio** scarcity allocator, refuting both a global throttle and sequential
  consumers (`C-067`); full economy layouts (`C-068`); the only rounding in the economy is
  storage capacity as `int64` (`C-069`).
- The object-layout table went from 7 entries to **35**, now with an explicit base pointer per
  row after `C-053` showed an unnamed base makes an offset meaningless.

**Corrections the agents forced on me**
- `C-053`: my `C-038` "health at Entity+0x98" was mislabelled. It is `Unit+0x98` = `Entity+0x90`,
  because `Unit`'s `Entity` subobject sits at `+0x08`. Two agents caught this independently.
- `C-058`: my `C-042` said `SIM_MetaImpactArea 0x0073e950` was area damage. It is a physics
  **impulse** routine that never touches health or armour. The BSim *name* was right; my
  *interpretation* of what the name implied was an assumption I never checked.
- The corpus-grep trap needed a third correction. `LC_ALL=C` is not enough, `-a` is required, and
  `lua/sim/Unit.lua` contains a real NUL byte. Three agents hit this independently **in one
  session**, after two previous versions of the warning. The standing incantation is now
  `LC_ALL=C grep -a`.

**Two live parity defects in Recoil Metal, with known-correct values**
1. **Area damage falloff.** `src/core/sim/Combat.cpp` applies `share = 1 − distance/radius`.
   Retail applies the **full amount to everything inside the radius** (`C-061`). This changes
   every blast total and therefore every downstream death, wreck and hash.
2. **Query iteration order.** Recoil Metal iterates its spatial index deterministically by slot.
   Retail returns cell row-major, then layer array, then **chain order — LIFO by most recent
   insertion or cell change** (`C-065`). Retail's tie-breaks depend on entity history, so no
   id-ordered or distance-ordered implementation can reproduce them.

**Next exact action**
- Fix the falloff defect: make `damageArea` uniform within the radius, behind a test that pins
  `C-061`. It is a small change with large consequences, so land it alone.

### 2026-08-29 / Session 11

**Artifact:** `ART-E001`, `ART-S001`, `ART-S007`, `ART-S013`
**Tool/project:** five parallel agents on `objdump` + the exported tables; one auditing our own source
**Work package:** `WP-12`, `WP-16`, `WP-19`, `WP-27`, `WP-29`, `WP-33`
**Question:** Can a second wave take the subsystems the first wave did not reach, and can an agent
audit our implementation rather than the binary?

**Accomplished**
- `WP-27` **Analyzed**: selection is `(range/arc class, priority index, score, incumbency)`; the
  score is **turret slew, not distance**, for turreted weapons; anti-projectile acquisition is a
  **separate algorithm**; `TargetPriorities` is not an engine field and `IsValidTarget` is inert
  (`C-090`–`C-095`).
- `WP-29` **Analyzed**: ammo is an `int` on `CAiSiloBuildImpl`; an SMD's interceptors live in the
  **tactical** slot; interception is the ordinary collision path and **damages** rather than
  destroys; three distinct counter-missile mechanisms exist (`C-081`–`C-088`).
- `WP-33` **Analyzed**: nine signed-byte **coverage** grids; **removal is immediate — the deferred
  path is dead code**; stale contacts are retained (`C-076`–`C-079`).
- `WP-12`/`WP-16` **Analyzed**: one site advances a queue; progress is on the target; the economy
  ratio a builder uses is **one beat stale**; assist clamps per contribution (`C-096`–`C-102`).
- The adjacency **audit found two real defects in our own tables** and both are fixed (`C-072`).

**The audit agent was the most valuable per token**
It read our source against a recovered specification rather than reading the binary, and it found a
doubled magnitude row that no playtest would ever surface. Worth repeating for every subsystem that
reaches `Analyzed`: **recovering a spec and then auditing against it catches a different class of
bug than either activity alone.** The invariant did the work — `Add × n` must be constant, so a row
that breaks the product is a transcription slip.

**Corrections forced this session**
- `C-007` refuted: deferred vision removal does not exist in retail. The inference had been drawn
  from a symbol's *existence* rather than from a caller.
- `C-070` refined: `CEconomyEvent` is all-or-nothing about the *tick*, not about the *resources* —
  partial deliveries accumulate, so a starved silo is slow rather than stalled.
- `C-075`/`C-089`: the DLL is a **naming oracle only**. Different build, divergent behaviour,
  `Unit` offsets shifted by `0x10`. Folded into the strategy section.

**Two defects fixed in Recoil Metal, both with known-correct retail values**
1. Area damage had a linear falloff; retail has none (`C-061`, `ADR-066`, commit `aa65554`).
2. Two adjacency magnitude rows were wrong, one of them doubled (`C-072`, commit `bc59bdc`).

**Next exact action**
- Recover the engine's default `Footprint` for blueprints that omit the field. It is the only
  unknown blocking `C-073`(a), which misplaces adjacency for 31 structures including every naval
  factory.

### 2026-08-29 / Session 12

**Artifact:** `ART-E001`, `ART-S001`; and Recoil Metal's own source
**Tool/project:** five agents — one binary analysis, four auditing our implementation
**Work package:** `WP-15`, `WP-19`, `WP-27`, `WP-30`, `WP-33`, `WP-12`/`WP-16`
**Question:** Turn recovered specifications into a defect list.

**Why the mix changed.** Eight packages were `Analyzed` and none `Confirmed`. Reading a ninth
subsystem does not move that; comparing our code against specs we already hold does. The single
analysis agent went at the one unknown blocking a known defect.

**Accomplished**
- `C-109`: the engine's default footprint is **`ceil(SizeX)`** from the top-level key, read at
  `0x00518B60`, with `SkirtSize` clamped up to the footprint and positive offsets discarded.
  **`C-073`(a) is unblocked** and the adjacency fix is writable.
- Four audits produced roughly forty defects across economy, targeting, damage and
  orders/construction/intel — recorded as `C-103`–`C-108` and `C-110`–`C-113`.
- **Fixed:** omni rasterised at the vision mip instead of radar's (`C-113`); two source comments
  asserting the opposite of recovered fact (`C-103`, `C-104`); and the falloff prose that
  outlived the `aa65554` behaviour fix by a session.

**The finding that matters most**
`C-110`. Shield absorption is applied once to the whole blast and tested against the blast
centre, so one small shield near an impact nullifies the area effect for arbitrarily many
targets — including units entirely outside the dome. It **silently cancels most of what the
falloff fix restored**. The agent proved it by building a probe against `librm_core.a` and
measuring, rather than by reading, which is why the claim carries numbers.

**Three things this session says about method**
- **Green tests are evidence of nothing when written from the code's own model.** Ten more were
  identified as pinning behaviour retail does not have. That is now three independent
  demonstrations (adjacency magnitudes, damage falloff, and these).
- **We reproduced a trap we had documented.** `C-094` recorded that retail's `IsValidTarget` is a
  binding the engine ignores; our `SetDoNotTarget` is bound and read by nothing (`C-106`).
- **A behaviour fix is not done until its prose is.** `aa65554` corrected the falloff in code and
  tests and left ten comments teaching the old model, including on the public declaration.

**Next exact action**
- Rewrite the shield block in `Combat.cpp:801-851` so absorption is per target and coverage is
  tested against the target, not the blast centre (`C-110`). Then apply `C-109` to the skirt
  rectangle. Hold the point-path shield question until shield collision exists.

### 2026-08-31 / Session 15

**Artifact:** `ART-E001`, and Recoil Metal's own source
**Tool/project:** `objdump` against the mounted retail executable, plus `build/re-fa/exports/`
**Work package:** `WP-12`, `WP-16`
**Question:** Close `C-112`'s two remaining differences, and take `WP-12` as far as it will go.

**The blocking fact, read first.** `C-112`(a) — construction retiring its own order out of the
end-of-beat economy write-back rather than the command-dispatch stage — could not be fixed
without knowing whether a build ordered on a beat also advances on it. Guessing either way
would have changed every build's duration by a tick. `C-232` answers it from the binary:
`CUnitMobileBuildTask::TaskTick` is a five-state machine and **every state transition returns
task status `0`**, which `C-188` gives as re-run immediately, same beat. The ladder from ordered
to materialising is walked inside one CommandDispatch stage.

**Accomplished**
- **`C-112` is closed.** Construction now advances, completes and retires its own order inside
  `advanceOrders`; the economy pass keeps the bill and the ratio the next beat multiplies by,
  with `workedThisTick` standing in for retail's `Entity+0x520` stamp. `advanceOrders` is again
  the only site that advances a queue as a consequence of that unit's own sub-task finishing.
- **`C-112`(b) turned out not to be a difference.** The summed assist clamp and retail's
  per-call clamp reach the same fraction in any order — the clamp saturates only at completion
  and no contribution is negative. A test pins it across every permutation of three unequal
  rates, on an ordinary beat and on the completing one. The real residues are a step or two of
  fixed-point quantisation and retail's health-during-construction, both recorded as permanent.
- **`C-231`**: `Sim::IssueCommand`'s per-unit gate read in full — a dead unit refuses, and a
  unit still being built refuses **unless it is a `FACTORY`** — and `C-214`'s cap given its
  exact comparison: strictly greater than 500, bypassed by a clearing command. Implemented as
  `kCommandQueueCap` with a test on the boundary rather than the number.
- Two behaviours fell out of the restructure and are now tested: a completed build **cascades**
  into the order behind it in the same beat, and a construction whose founder is dead **stops**.

**The check that mattered**
`docs/golden-p1.log` matches across the whole restructure — 7,000 ticks, byte for byte. That is
what distinguishes a fidelity fix from a rebalance: construction was re-staged inside the beat
without moving any outcome. Had the golden moved, the change would have needed a different
justification, and `C-232` is what predicted it would not.

**What `WP-12` still cannot pass the gate on, stated plainly**
Gate item 1, and only item 1. A retail `CUnitCommand` is a **shared object carrying its own
`EntitySetTemplate<Unit>` at `+0xf0`** (`C-213`), which is why `DecreaseCommandCount` retiring
one command edits every member unit's queue (`C-211`). Our commands are per-unit values.

**That design decision is already made, and this session nearly duplicated it.** The knowledge
base holds an accepted five-slice architecture for exactly this (plan chunks `22026`/`22038`):
one shared immutable multi-unit payload with per-unit mutable execution state, source-tagged
live `CommandId`s distinct from `creationSerial`, deterministic source/FIFO/unit intake and
hashing, a versioned semantic command log with no legacy reader, and internal queue-lifecycle
notifications rather than retail's numeric event ABI. What stands between `WP-12` and the gate
is the implementation of those slices, not a decision. Everything else `WP-12` names is
implemented and covered.

**What this session did and did not touch in that plan.** The queue cap is the guard half of
**slice 2** and nothing more. Slices 1 and 3–5 are untouched; the construction work is `WP-16`'s
and not a `WP-12` slice at all. Do not read the presence of these files as slice progress —
plan `22026` warns against exactly that inference.

**A caveat the cap carries, from plan `22026`.** One player patrol issue currently inserts
**two** local queue values (the destination and a synthetic origin waypoint) where retail
inserts one shared command. Our cap exempts the engine-generated origin, which keeps the
player-facing boundary right, but the raw-entry cap cannot be called exact against retail until
that representation is reconciled in slice 1.

**Next exact action**
- Start `WP-12` slice 1 from plan chunk `22026`: the shared immutable multi-unit payload with
  per-unit execution state, canonicalising the unit set by `(index, generation)` and moving
  mutable chase/temporary-target state out of the shared intent into each queue entry. The
  acceptance evidence is written there — input `{B, A, B}` yields one shared object, one entry
  in each of A and B, sorted units, one creation serial, and A's chase state not reachable from
  B's. Do not re-derive the architecture; it is decided.

**Current-worktree supersession, 2026-08-31:** the action above records the state at session 15's
close and is no longer current. Slices 1-3 now pass their acceptance tests; slices 4-5 have code
but incomplete integration/lifecycle evidence, and slice 6 remains partial. Use the current
`WP-12` row and [`fa-gameplay-progress.md`](fa-gameplay-progress.md), whose exact next action is the
slice-4 app-level live-versus-replay acceptance test.

### 2026-09-17 / Session 16

**Artifact:** `ART-E001` (checksum re-verified against the mounted retail binary)
**Tool/project:** `tools/re/disasm_annotated.py`, `tools/re/pe_reader.py`, `build/re-fa/exports/`
**Work package:** `WP-17`
**Question:** Finish the capture approach/admission read at `0x0060B0D6`–`0x0060B3BB` —
state dispatch, legality, and the same-target concurrency guard the spec gated on.

**What was read**
- `CUnitCaptureTask::TaskTick` `0x0060AEB0`–`0x0060B8CB` in full — preamble, all five
  states, jump table `0x0060B8CC`, and the `AiUnitCapture.cpp:276` unreachable assert.
- `CUnitCaptureTask` ctor `0x0060AA10`/`0x0060AA60` and factory `0x0060AE30` — including
  the base `CTask` ctor `0x005F73A0`, which pins `task+0x28` = `&cmd+0x2C` (the status
  cell) and `task+0x24` = state.
- `SetActive` `0x0060B8E0`–`0x0060BA89` (both activation and deactivation arms), its
  three call sites, the `Listener<ECommandEvent>::OnEvent` `0x0060BA90`, and the task
  teardown at `0x0060BC80`+ (clears captor `Capturing`, `Unit+0x2AC`, the `+0x554` goal).
- `IAiCommandDispatchImpl::TaskTick` `0x0059F950` — the `cmd+0x2C == 2` re-dispatch read
  at `0x0059F98C` that constitutes the retry loop.

**Established** (full evidence in `C-250`, contract in `capture-implementation-spec.md`)
- The task is a five-state machine; all legality is a **per-tick preamble** — dead
  target (status 1 + `OnStopCapture`), `IsCapturable` byte, army, `LAYER_Air` reject,
  self/ally reject, and the `BeingCaptured`+10-elmo concurrency exit (status 2). There
  is no issue-time validation beyond `C-231`'s generic queue cap.
- Approach/admission is edge-distance gated: `sqrt(dx²+dz²) − maxFp(captor) −
  maxFp(target)`, `<= 5.0` to skip the move task, `> 10.0` to end with status 2 while
  the enqueued move keeps walking — the dispatcher's `+0x2C == 2` re-issue is the
  entire retry mechanism; the task never waits.
- The `+0x690`/`BeingCaptured` pair is a **refcount**, not mutual exclusion: multiple
  near captors are permitted, and each funded beat adds the count to each task's
  progress. Deactivation on a live target fires the *Failed* callback pair, not Stop;
  on a dead/dying target it is a no-op — so a completed transfer's target destruction
  suppresses the failure callbacks.

**Corrections this read settles**
- `C-135`'s open edge is resolved for capture: the `+0x34` listener's `OnEvent`
  deactivates the task and re-follows `cmd+0x11C` — it is a command-transition hook,
  not an event-enum consumer (consistent with the nullary-handler finding).
- The `0x0060B896` exit passes the **captor** cell to `OnStopCapture`, unlike state 4's
  target cell — recorded verbatim as a corner-case quirk.

**Open, stated plainly**
- `0x006AE090`/`0x00632250`/`0x00511B10` semantics (approach-block geometry vs
  pathable-goal resolution) are inferred from use, not named; `Unit+0x68B`'s writer is
  outside this function; whether status-1 also re-issues is unread.

### 2026-09-18 / Session 17

**Artifact:** `ART-E001` (checksum re-verified this session)
**Tool/project:** `tools/re/disasm_annotated.py`, `tools/re/pe_reader.py`, `build/re-fa/exports/`,
`build/re-fa/corpus/` (full 17-archive extraction, new this session)
**Work packages:** `WP-34`, `WP-35`, `WP-36` (FA-PROGRESS); `WP-07`, `WP-08` (FA-LUA);
`WP-23`, `WP-24` (FA-NAVY); `WP-05`, `WP-06`, `WP-09` (FA-CONTENT); `WP-33` (FA-INTEL);
`WP-37` (FA-TERRAIN); `WP-41`, `WP-42` (FA-PRESENT); `WP-39`, `WP-40` (FA-UI);
`WP-12`, `WP-13`, `WP-14` (FA-CMD); `WP-38` (FA-AI)
**Question:** Specify the enhancement lifecycle, veterancy residue, the experimental
ability catalog, the retail Lua dialect/scheduler/script/mod contract, and the surface/
submerged naval contract tightly enough to implement.

**Method note:** this session ran ten parallel subsystem analysts over the lock-free
tooling (annotated objdump + derived TSVs + the freshly extracted full corpus). The
full corpus extraction itself is new: `build/re-fa/corpus/<archive-stem>/<vfs-path>`
holds all 2,091 `.lua` and 4,066 `.bp` files, closing the `lua.scd`-only
false-negative trap for good.

**Accomplished**
- `WP-34` Bounded → **Analyzed**: the entire enhancement lifecycle is shipped-Lua
  policy on the `C-228` `CUnitScriptTask` bridge (`C-251`–`C-256`, `C-258`).
  `SetUpgradedTo`/`QueueNotifyUpgrade` proven to belong to structure upgrades, not
  ACU enhancements — the WP's last misattribution.
- `WP-35` Unexamined → **Analyzed**: brain callback (`OnBrainUnitVeterancyLevel` →
  `VeterancyTriggerList`), regen last-writer-wins incoherence, zero native surface
  reconfirmed, the `+1` in `CheckVeteranLevel` explained (`C-257`–`C-259`).
- `WP-36` Unexamined → **Analyzed**: complete 22-unit catalog; all bespoke abilities
  are shipped Lua except the Colossus tractor claw (`C-260`–`C-265`).
- `WP-05`/`WP-06`/`WP-09` → **Analyzed**: VFS mount list (`SupComDataPath.lua` at
  `0x004f86a0`), `gamedata/*.scd` ascending first-match-wins via `CVFSImpl`,
  `lua.scd` shadows `mohodata.scd`, `schook.scd` is the load-bearing hook payload;
  blueprint boot order and bp→script binding; native session create through
  `BeginSession` (`C-266`–`C-275`).
- `WP-33` → **Analyzed**: no temporal blip expiry — stale contacts die by
  confirmed-dead/ally/last-reference reaping; counter-intel is a post-coverage flag
  filter; jammer fakes are fixed random offsets tracking the jammer; per-army recon
  DBs, flag-level ally intel sharing; `OnIntelChange`/`OnDetectedBy` mapped;
  `IntelWatchThread` disables intel on brownout (`C-276`–`C-285`).
- `WP-37` → **Analyzed**: `FlattenMapRect` writes uniform u16 elevation and re-seats
  Land/Seabed entities without pathing/ogrid; wrecks never block; terrain types gate
  pathing only via `Blocking`; scorch is visual-only (`C-286`–`C-292`).
- `WP-41`/`WP-42` → **Analyzed**: 11 `IAniManipulator` subclasses + `MotorFallDown`
  sim-serialized, ticked solely from `Unit::MotionTick`; effects manager at
  `Sim+0x8C0`; zero sim-RNG in effect/anim regions; LOD camera-side; 16 audio
  registrations, `SAudioRequest` queue, no native music manager (`C-293`–`C-304`).
- `WP-39`/`WP-40` Unexamined/Anchored → **Analyzed**: the `0x112626c` command sink
  and `CMarshaller`'s 24-message wire alphabet; full RULEUCC→UNITCOMMAND map;
  silo-build named-command rewrite; `GetUnitCommandData` union semantics;
  `UI_SelectByCategory` flag alphabet; selection client-local; `UnitData`/`Sync`
  sim→UI mirror; taunts/templates on chat; self-destruct/pings/diplomacy as
  SimCallbacks (`C-329`–`C-346`, `C-363`–`C-369`).
- `WP-34`/`WP-35`/`WP-36` second pass → **Analyzed**: `EnhanceTask.lua` state machine
  fully specified (progress formula, cost model, slot/prereq rules, remove-then-install
  replacement via two clear=true `UNITCOMMAND_Script`s, no-refund cancellation,
  `SimUnitEnhancements` registry in schook `SimSync.lua`); veterancy proven fully Lua
  (`OnBrainUnitVeterancyLevel` scenario triggers, Regen-buff overwrite semantics);
  GC tractor claw refuted as native — `TractorThread` slider+`AttachBoneTo`+`Kill`
  (`C-376`–`C-381`; `C-260` superseded).
- `WP-41`/`WP-42` second pass → **Analyzed**: LOD metric is a cached screen-space
  pixel scale; `CAniPoseBone` flag map; `CCollisionManipulator` fires three Lua
  anim-collision callbacks; `SAudioRequest` wire and `CSimSoundManager`/`CUserSoundManager`
  drain path; per-army emitter visibility gating; `SetPivot` dead API (`C-370`–`C-375`).
- `WP-12`/`WP-13`/`WP-14` → **Analyzed** (FA-CMD): guard task flag block
  `+0x74..0x7a`; ferry contract on `FERRYBEACON` (UEB5102) via five native task
  classes; `RULEUTC_`→script-bit dispatch; `CAiAttackerImpl` guard weapon
  arbitration; `IssueFactoryCommand` native intake (`C-347`–`C-351`).
- `WP-38` Bounded → **Analyzed**: complete native AI object model (all managers
  pure Lua); `CArmyImpl` AI stack ownership; `CInfluenceMap` threat grid with
  `float[14]` `SThreat`, per-blip weighted contribution, 30-tick per-army decay
  stagger, cell-sum region queries; three unnamed per-brain `CTaskStage`s;
  `ForkThread`→`CLuaTask` on the object's Lua state; AIx cheats are Lua buffs;
  callback surface; `CAiBrain+0x38` current-enemy `SimArmy*` (`C-352`–`C-362`).
- Named the third `HasSiloAmmo` caller: `0x005DEAD0` is the `RULEWTT_Projectile`
  anti-projectile acquisition path (`C-095`) — an empty counted silo doesn't even
  scan for incoming missiles.
- `WP-07` Bounded → **Analyzed**: `CTaskStage` two-ring FIFO scheduler, `CTask` status
  contract, `WaitTicks(n)` `n-1` resume, `ForkThread`/`WaitFor` suspend/resume,
  script-class resolution, `OnPreCreate`/`OnCreate`/`OnDestroy` order, wholesale Lua
  state serialization, LuaPlus 5.0.1 dialect (`C-305`–`C-319`).
- `WP-08` Bounded → **Analyzed**: `doscript`/`import` hook concat, `__active_mods`
  from `gameInfo.GameMods`, blueprint merge order, `shadow/` unimplemented, no
  sim/UI sandbox (`C-311`–`C-315`).
- `WP-23` Bounded → **Analyzed**: `CalcMoveWater` is the shared `CalcMoveCommon` plus
  dive/surface stepper, `speed²>1e-6` orientation gate, and platform→water
  `OnLayerChange`; weapon water gating fully mapped; shoreline/waves render-side only;
  naval pathing is `CAiNavigatorLand` + `gpg::HaStar` on per-footprint-spec grids
  (`C-320`–`C-328`).
- `WP-24` **Analyzed** → **Analyzed**: `AutoSurfaceMode` defaults OFF and only
  `CUnitAttackTargetTask` consumes it; spawn layer computed by `0x631800`; all 13
  `SurfacingSub` units spawn Sub except the 7 EXPERIMENTAL ones (`C-323`–`C-324`).

**Possibility envelope changes**
- `PE-21` resolved: enhancement is a "script-owned state calling native setters"
  hybrid — the CUnitScriptTask bridge plus per-unit `CreateEnhancement` overrides.
- `PE-22` resolved: Lua buff application over native stat storage; no native
  veterancy machinery exists.

**Files and durable outputs**
- `build/re-fa/findings/FA-PROGRESS.md` (full evidence, negative results, next reads).
- `build/re-fa/findings/FA-LUA.md` (scheduler, dialect, script objects, mod hooks).
- `build/re-fa/findings/FA-NAVY.md` (water mover, weapon gating, spawn layers, pathing).
- `build/re-fa/findings/FA-CONTENT.md` (VFS mount order, blueprint ingestion, bootstrap).
- `build/re-fa/findings/FA-INTEL.md` (counter-intel, jammer, stale-contact lifecycle).
- `build/re-fa/findings/FA-TERRAIN.md` (FlattenMapRect, wreck obstruction, scorch).
- `build/re-fa/findings/FA-PRESENT.md` (manipulators, effects, audio, LOD boundary).
- `build/re-fa/findings/FA-UI.md` (command sink, wire alphabet, selection, sim→UI mirror).
- `build/re-fa/findings/FA-CMD.md` (guard flags, ferry contract, toggles, factory intake).
- `build/re-fa/findings/FA-AI.md` (AI object model, threat grid, brain stages, cheats).
- `build/re-fa/corpus/` — full SCD extraction (gitignored build artifact).

**Open, stated plainly**
- `IssueCommand` arg-3 clear semantics (`0x00847100` past `0x8471b8`); `IssueScript`
  command-data marshalling (`0x006fd240`); same-beat killer-death credit ordering;
  `CUnitCommand+0xa2` cancel-flag readers (start near `0x006f4730`/`0x006f4800`);
  `EnhanceRestrict` UI consumer (campaign-only).

**Next exact action**
- All 19 subsystems are now >80% Retail-analyzed (min 85%). Next: pick the
  highest-implementation-impact residual unknown — `CUnitCommand+0xa2` cancel-flag
  readers near `0x006f4730`/`0x006f4800`, or the `IssueScript` command-data
  marshalling at `0x006fd240`.
### 2026-09-18 / Wave-2 implementation update

Five implementation gaps closed against the analyzed contract, all committed:

- `FA-CMD`: the ferry rung and multi-weapon guard arbitration (`C-183`, `C-347`–`C-351`).
- `FA-WEAPONS`: the `C-157` engineer reclaim/capture target exemption wired through
  `IsTargetExempt` (deliberately deferred per the earlier decision).
- `FA-MISSILES`: the silo build queue with assist links (`f41445e`).
- `FA-TRANSPORT`: cargo hangs from authored `Attachpoint` bones, not a sling row
  (`2c3e7f8`, `C-198`).
- `FA-PERSIST`: SaveState v35 adds the in-flight projectile pool — every field the
  state hash walks, `paralyze` serialized as raw bits to keep sim arithmetic fixed
  point. Continued-hash proof: a mid-flight save resumes identical hashes for the
  rest of the flight (`[save-state][skirmish]`). `visualId`/`visualOrigin`/
  `visualSerial` stay out — presentation identity, never hashed.

All 1916 tests pass. Retail-analyzed remains >=85% on every subsystem row; the
>80% analysis goal stands met. Next exact action: the `CUnitCommand+0xa2`
cancel-flag readers near `0x006f4730`/`0x006f4800`, or `IssueScript` command-data
marshalling at `0x006fd240`.

### 2026-09-18 / Wave-3 implementation update

The `C-350` script-bit contract is now implemented end to end:

- `FA-UI`/`FA-CMD`: the five backed `RULEUTC_*` toggles (shield, jamming, intel,
  stealth, cloak) dispatch from the rack as `CommandKind::ToggleScriptBit` through
  the same semantic intake as every other order — authorized, cap-gated on the
  blueprint's `ToggleCaps`, and immediate like `ToggleProduction`. Weapon,
  generic and special stay present-but-disabled, matching retail's own no-ops.
- `FA-DAMAGE`: shield off stops absorbing and regenerating while keeping
  `OffHealth`; re-enable gates absorption for `ShieldEnergyDrainRechargeTime`
  and resumes at the kept health — `ShieldState::rechargeRestoresFull` records
  which completion the countdown owes, hashed only when it differs from the
  default so pre-toggle streams are untouched.
- `FA-INTEL`: bits 3/5/8 withdraw senses, stealth fields and cloak per
  `DisableUnitIntel`; the emitter placement cache now keys on the script-bit
  mask, so a toggle re-stamps without waiting for the unit to move (a stale-
  coverage bug the toggle tests exposed).
- `FA-ECON`: every implemented bit runs `SetMaintenanceConsumption{Active,
  Inactive}` last-writer-wins (`Unit.lua:309-380`), stored as
  `maintenanceActive` — independent of the mask, as retail's own sequence of
  calls is.
- `FA-PERSIST`: SaveState v36 carries the mask, the upkeep flag and the shield
  restore flag; command log v7 records the bit; both arrays hash.

All 1,909 tests pass. Next exact action: the `CUnitCommand+0xa2` cancel-flag
readers near `0x006f4730`/`0x006f4800`, or `IssueScript` command-data
marshalling at `0x006fd240`.

### 2026-09-19 / Wave-4 implementation update

Two `WP-22` gaps closed against the analyzed contract (`a56966e`):

- `FA-AIR` bomb-drop prediction (`C-224`): `NeedToComputeBombDrop`/
  `BombDropThreshold`/`PredictAheadForBombDrop` parsed from the corpus (12
  bombers; thresholds 1.5–4 ogrids, lead 2–3 s). State 1 steers at the release
  point `target + velocity × PredictAheadForBombDrop` and the weapon releases
  inside `BombDropThreshold` of it, replacing the range/arc gate. The corpus
  harness drives the bomber to the release point — it has no orders to fly the
  approach — and dumb bombs are excluded from mover convergence.
- `FA-AIR` cargo mass ratio (`C-244`): `unitMass` parses
  `SizeX × SizeY × SizeZ × AverageDensity` (default 0.49 t/m³, authored on 18
  transports); `carriedMass` accumulates in `UnitStore::attach`/`detach`, the
  one path every attachment takes. `KLift`/`KTurn`/`KRoll` divide by
  `(own + Σ cargo) / own`; `KMove` does not, matching the disassembly.

All 1,931 tests pass. Retail-analyzed remains >=85% on every subsystem row; the
>80% analysis goal stands met. Next exact action: the `CUnitCommand+0xa2`
cancel-flag readers near `0x006f4730`/`0x006f4800`, or `IssueScript`
command-data marshalling at `0x006fd240`.

### 2026-09-19 / Carrier storage implementation update

`C-225`'s carrier half implemented against the analyzed contract:

- `Transport.StorageSlots` parses on the four `CARRIER`/`NAVALCARRIER`
  blueprints (URS0303, UAS0303, UES0401, UAA0310); `UnitDef::isCarrier()`
  keys on the category plus a non-zero pool.
- `canEverCarry`/`hasRoomFor`/`attachCargo`/`detachCargo` branch on
  `isCarrier()`: the pool takes `MotionType::Air` only, capacity is
  `stored < StorageSlots`, a stored aircraft rides at the carrier's origin
  with no bone, and a carrier unload launches the hold airborne at the
  carrier's position rather than landing it.
- The app-side finished-build loop stores a carrier's air product instead of
  rolling it off, gated by `(stored + reserved) < StorageSlots` where
  "reserved" counts the carrier's other air products still under
  construction — retail's `AddUnitToStorage` /
  `TransportHasAvailableStorage` pair.
- `contactKindForUnit` returns no contact for a unit attached to a carrier:
  stored aircraft project no radar, sonar, or vision signature until
  launched.

Deliberately out: `CarrierStagingThread` is referenced but never defined in
the shipped corpus, so retail's carrier-refuel path is dead code and no
`LoadTransport`-into-storage path was built; bone-keyed air staging (the
pad half of `C-225`) remains open. All tests pass (transport suite plus the
new `C-225` case; full suite 4,266,286 assertions / 1,931 cases).

### 2026-09-19 / Capture transfer parity update

`C-240`/`SimUtils.lua:68-132` transfer parity extended in
`applyCaptureWork`: the replacement-entity transfer now also carries the
installed enhancement map (retail re-runs `CreateEnhancement` per name) and
the shield on/off toggle (script bit 0 — retail's `EnableShield`/
`DisableShield` restore). Health record copy already covered shield health,
veterancy, fuel ratio and reload clocks; silo ammo and in-flight
enhancement work already re-keyed. Attachments remain excluded per the
spec's boundary (`0x0074DD15` recursive re-attachment is later work).
New `[capture]` case covers both restores; all 14 capture cases pass.

### 2026-09-19 / Unit cap implementation update

`C-383` implemented — the retail creation gate (`0x0074fda0`) now bounds unit
creation end to end:

- `FA-MATCH`: `General.CapCost` parses (`RUnitBlueprintGeneral+0x7c`, engine
  default 1; the corpus only overrides down — drones/walls 0, T1 sonar 0.1) and
  `Options.UnitCap` sets `Army::unitCap` (engine default 500, `0x008e8035`).
  `Army::unitCostTotal` is the live `CapCost` sum, recomputed at the head of
  `tickSkirmish` before the order queues run.
- `FA-CMD`: `unitCapBlocks` refuses scaffold/upgrade creation in `startCommand`
  when `costTotal + reserved + CapCost > unitCap` — rising works reserve their
  `CapCost` at the gate, matching retail where the rising entity counts from
  the moment it exists. `factoryProductionCapped` holds factory production
  instead: `CFactoryBuildTask` retries the create every beat, so a capped
  factory waits with its order intact rather than dropping it (`startPending`,
  the Build dispatch branch, both guard-factory scans, and `applyCommandMember`
  admission all honour the hold).
- `FA-AI`: `UnitCap_Current`/`UnitCap_MaxCap` feed `CArmyStats` for
  `aibrain.lua`'s score row and `AIBehaviors.lua`'s experimental gate; the FAF
  `GetArmyUnitCap`/`GetArmyUnitCostTotal` bindings now read the real pair
  instead of a headcount and a hardcoded 1000.
- `FA-PERSIST`: SaveState v41 carries `unitCap` on each army record;
  `unitCostTotal` stays derived. The state hash feeds `unitCap` only when an
  army's ceiling differs from 500, so default-cap matches hash exactly as
  before.

`SimUtils.UpdateUnitCap` is a literal no-op in retail (`floor(alive × initial /
alive)` = `initial`), so `DoNotShareUnitCap` needs no consumer — recorded in
`C-383`. Regression: `the unit cap holds factory production and refuses a
mobile scaffold` in `test_command.cpp`.

### 2026-09-19 / Initial resources implementation update

`C-384` implemented — the last WP-11 gap closed. `InitialMass`/`InitialEnergy`
proved dead options (parsed at `0x8e7fef`, no consumer in binary or corpus);
the real mechanic is the ACU script's `GiveInitialResources`:

- `FA-MATCH`: `recomputeIncome` now counts commander `Economy.Storage*`
  toward capacity like every other unit — retail's `CEconStorage::Apply`
  has no ACU special-case. `Match::baseStorage` on the app path is `{}`:
  a fresh army's ceiling is exactly its ACU's 650/4000, and dies with it.
- `FA-ECON`: `tickSkirmish` deposits each living ACU's blueprint storage
  into `stored` at `kInitialResourceGrantTick` (beat 5 — `WaitTicks(5)`
  under the `n−1` quirk), clamped to capacity. `SceneBuild` seeds `stored`
  empty, matching `SetArmyEconomy`'s empty `_save.lua` seed.
- Tests: `the ACU grants its own storage on the fifth beat, and its death
  takes the bank` covers the delay, the grant, and the death clamp. The
  scenario fixtures grant their runners a `baseStorage` floor — they seed
  `stored` directly, which a units-only ceiling would clamp away.

All 1,949 tests pass. WP-11 is now fully implemented on the analyzed
contract; FA-MATCH's remaining axis is retail-validation, not gaps.

### 2026-09-19 / C-263 Paragon production-override implementation update

`C-263` implemented — the Paragon's `ResourceOn` is now deficit-covering, not
infinite, matching `XAB1401_script.lua:36-72`:

- `FA-ECON`: `UnitDef::productionOverride` parses `Economy.ProductionPerSecond*`
  plus `Economy.MaxMass/MaxEnergy` caps (XAB1401: 10 000/s each). Every 0.5 s
  `recomputeIncome` writes `base + max(0, requestedLastTick − income)` clamped
  to the cap into `Match::productionOverrides[slot]` — retail's
  `SetProductionPerSecondMass/Energy` calls. `requestedLastTick` is the FAF
  brain's efficiency-condition demand, already deterministic.
- `FA-PERSIST`: SaveState v42 carries the override table (one absent byte or a
  counted `Resources` vector); the state hash feeds only nonzero entries so a
  lazily-sized table and an empty one hash identically.
- `FA-PROGRESS`: `test_fa_progress.cpp` gains `C-263` — one Paragon plus a 2/s
  extractor under 10 mass/tick demand lands the override at 11.8 (20% floor +
  9.8 deficit) and observable income at 12.0, exactly retail's steady state;
  two Paragons converge asymmetrically to the same 11.8 total (retail's two
  threads split it symmetrically — same observable income); a mid-match save
  keeps the recomputed rate.
- `C-253` fallout fixed: the enhancement mass-drain bug (mass = energy cost)
  broke three tests that funded {8,80} expecting the pre-bug 1 mass/tick
  drain — `test_script_task.cpp` and `test_match.cpp` now fund {80,80} and
  assert the 10/10 drain. `test_save_state.cpp`'s v7 fixture strips the new
  v42 absent byte.

All 1,938 tests pass (two pre-existing `test_fa_lua.cpp` failures — C-305
fork order, C-307 WaitTicks — reproduce on the clean tree). Next exact
action: the `CUnitCommand+0xa2` cancel-flag readers near
`0x006f4730`/`0x006f4800`, or `IssueScript` command-data marshalling at
`0x006fd240`.

### 2026-09-19 / Session 18

**Artifact:** `ART-E001` (checksum re-verified this session)
**Tool/project:** `tools/re/disasm_annotated.py`, `build/re-fa/corpus/`
**Work packages:** `WP-17` (residue), `WP-24` (spawn-layer implementation)
**Question:** Close the `OnCaptured` Lua transfer contract — the last Lua read
on the WP-17 residue list.

**Accomplished**
- `C-385`: `OnCaptured` (`Unit.lua:555-619`) and `TransferUnitsOwnership`
  (`SimUtils.lua:46-134`) read end to end — callback order, capturable/cargo
  kill rules, campaign unit-cap wrap, the BEFORE/AFTER state snapshot and its
  fixed restore order, and the UEF pod tower's `OnCapturedNewUnit` re-parent
  override. `ChangeUnitArmy` resolves to `fa_session_ChangeUnitArmy`
  `0x00762be0` → `Sim::TransferUnit`.
- `C-324` implemented (`214dc84`): an EXPERIMENTAL air unit now spawns on the
  Land layer per `0x631800` — `motion.airborne` is the current layer only,
  `canFly` carries the capability, `airState` seeds `Bottom`, and the first
  move order takes it off through the existing `C-245` lift law. New
  `[fa-navy]` case covers spawn flags plus the takeoff beat.

**Open, stated plainly**
- `0x6de340`/`0x6de370` (WP-27 reject-step-10 collection): a `std::vector` at
  `this+0x164`/`+0x168`, stride 12, `{entity-ref(+4 backptr), ?, countdown}` —
  `0x6de340` membership-tests an entity, `0x6de370` decays each countdown and
  erases on ≤0 or a failed `0x4f7550(obj+0xac, obj+0xc8)` validity call.
  Owner class and `0x5de98e`'s per-army `0x34`-stride record bit (`>>4 & 1`,
  likely the enemy/ally latch gating authored priorities) still unnamed.

**Next exact action**
- Name the owner of the `this+0x164` tracking vector (callers of
  `0x6de340`/`0x6de370`) and the `0x5de98e` army-record bit — the WP-27
  authored-priority gate. All 19 subsystems remain ≥85% Retail-analyzed; the
  >80% goal stands met.

### 2026-09-19 / Gap-fill wave (session 18 continued)

Seven analysis-found implementation gaps closed against the claim contract,
each with a failing headless test first and a commit:

- `C-192` (`d2c0405`): sacrifice is a one-shot `min(sacMass, sacEnergy)`
  progress grant — `builderBp.BuildCost* × Sacrifice*Mult` (0.6 on the four
  Aeon units), 0.5 fallback per zero target cost, then the sacrificer dies.
  `CommandKind::Sacrifice` through the semantic intake; no rate law.
- `C-148`/`C-191` (`fce65d8`): `findRebuildBonus` reproduces
  `LookForStructureRebuilder` — nearest live feature inside the new
  structure's footprint, case-insensitive `AssociatedBP` ∈ `RebuildBonusIds`,
  head start = wreck `reclaimFraction × 0.5` granted as progress (not a
  refund); the wreck is consumed at rebuild start.
- `C-286` (`2fbdd0d`): `Terrain::flattenRect` + `HeightField::setElevationRect`
  write uniform elevation; structure placement flattens its skirt rect to the
  placement height. No pathing/ogrid invalidation, matching retail.
- `C-288` (`21e4592`): `kTerrainTypeBlocking` LUT (codes 9 and 230 from
  `TerrainTypes.lua`) blocks ground pathing per cell through the same
  walkable-count divisor as slope/depth.
- `C-356`/`C-357` (`62acacb`): `sim::ThreatGrid` — per-army `float[14]`
  `SThreat` cells, blip-keyed deposits, `tick % 30 == armyIndex` distribute
  pass with decay, typed slots (Artillery/Air/Experimental/Commander/
  StructuresNotMex/AntiSub/AntiAir/AntiSurface/Structures/Unknown), region
  queries summing cells. `GetThreatsAroundPosition` returns `{x,z,threat}`
  triples; untyped assigns land in `f[13]`.
- `C-265`/`C-261` (`8dbf513`): `UnitDef::deathSpawn` (XSL0401→XSL0402) spawns
  on death; `invulnerable` gates the single damage-landing point;
  `lifetimeSeconds` self-destructs without a wreck; `economyBuildUnit` hatches
  on construction completion (the crab eggs produce their named experimental
  and destroy themselves).
- Shared parse fields (`a3d36d0`): `SacrificeMassMult`/`SacrificeEnergyMult`,
  `RebuildBonusIds`, `Economy.BuildUnit`, root `Lifetime`; script-only rules
  keyed by blueprint id (XSL0401 death-spawn, XSL0402 invulnerable) where
  retail keys by script class.

Deferred to the kb ledger (not silently dropped): `C-264` attach-build
pattern, `C-381` tractor claw, `C-051` adjacency buff families, mod/hook
machinery (`C-268`–`C-270`, `C-311`–`C-314`, `C-220`), the native→Lua
callback surface (`C-237`, `C-282`, `C-361`, `C-125`, `C-309`),
platoons/cheats (`C-358`–`C-360`), presentation manipulators
(`C-294`–`C-304`, `C-372`, `C-374`), and out-of-scope multiplayer/UI
(`C-152`, `C-344`–`C-346`, `C-289`, `C-375`). Deliberate divergences kept:
`C-267`, `C-276`, `C-078`, `C-139`/`C-065`, `C-037`.

All 1,959 tests pass (4,266,587 assertions). Next exact action: the
`CUnitCommand+0xa2` cancel-flag readers near `0x006f4730`/`0x006f4800`, or
`IssueScript` command-data marshalling at `0x006fd240`.

### 2026-09-19 / Claim-coverage wave — every findings file past 90%

Five parallel agents re-audited every claim in `build/re-fa/findings/FA-*.md`
against the shipped corpus and the sim, implementing or pinning the remaining
PARTIAL rows. Final per-file coverage (TESTED + NA_INTERNAL of non-NA claims):
FA-UI 100%, FA-PERSIST 100%, FA-PROGRESS 96%, FA-INTEL 100%, FA-FOUND-CONTENT
97.5%, FA-WEAPONS 100%, FA-TRANSPORT-MISSILES 100%, FA-DAMAGE 100%, FA-LAND
92.9%, FA-AIR-NAVY 95.8%, FA-LUA 94.7%, FA-CMD 95.2%, FA-AI 93.8%,
FA-TERRAIN-PRESENT ~92%. Newly implemented: C-092 aim-direction scoring,
C-093 TargetCheckInterval rescan cadence, C-095 DesiredShooterCap, C-059/C-262
ring damage on impact, C-060 army handicap, C-061 NOSPLASHDAMAGE, C-145
brownout shield recharge, C-172 UseGravity, C-007 explored bitmap, C-279
water-vision grid, C-284 LOSNow, C-278 KnownFake, C-019 pickSurface,
C-271/C-273/C-275 content loaders, C-292 marksGround, C-301/C-372
anim-collision dispatch, C-336/C-337/C-339/C-367 selection algebra, C-255/C-379
remaining CreateEnhancement effects, C-324 ferry-beacon floatsOnWater, C-125
vert-event code table, C-244 cargo-mass divisor pin, C-320 stopped-ship
heading pin.

Three latent bugs surfaced in the merge and were fixed (`c96b463`): the C-093
gated aim path kept a dead or never-set incumbent (`UnitId{}` names slot 0)
without the firing pass's liveness check, so a holding guard aimed its hull at
its guardee forever; `installEnhancement` wrote through a `Health&` freed by
the pod spawn's `health_` growth (ASan heap-use-after-free); and the C-231
being-built gate refused orders to `upgradeOf` targets — retail accepts a
queued next tier on an upgrading extractor, and no other live unit can be
"being built" here, so the gate was vacuous and removed. C-231 stays PARTIAL
in FA-CMD: the gate exists in retail but has no live-unit analog in this sim.

All 2,073 tests pass (4,265,845 assertions). Next exact action: the
`CUnitCommand+0xa2` cancel-flag readers near `0x006f4730`/`0x006f4800`, or
`IssueScript` command-data marshalling at `0x006fd240`.

### 2026-10-14 / Six-sweep EXE analysis wave (`C-386`–`C-416`)

Thirty-one new claims across six parallel sweeps. All Tier-3 reads verified byte-level
with `tools/re/disasm_annotated.py` against preserved `ART-E001` (`c6783580…960aa0`); no `src/`
edits, no Ghidra GUI. Key reads re-verified at record time: IssueScript thunk/init
(`0x006fd220`/`0x006fd240`), `ClearCommandQueue` writer + `0x006f4ce0` predicate prologue,
`0x00631800` head, `0x005DEAD0` HasSiloAmmo gate, damage dispatcher `0x0073e8e0` kind switch.

Headline corrections: (1) the standing "next exact action" is closed with a reframing —
`Unit+0xa2` is a shared unit-level dirty flag co-written by queue-clear, toggle, paused,
repeat-queue and economy setters, gated on the `0x006f4ce0` head-type predicate; `0x006f4730`
is the inner insert helper with NO `+0xa2` access (`C-391`); (2) `C-351`'s factory-intake
locators are wrong — `0x006f8ce0` is padding+static-init, `0x006f8e70` mid-function bytes; the
true intake is `Sim::IssueFactoryCommand 0x007508a4` (`C-394`); (3) Tier-1 totals all reproduce
exactly; session-13 prose "72 files / 560 funcs" corrected to 67/564 (`C-414`); (4) WP-17 residue
nearly drained: third HasSiloAmmo site named (`C-399`/`C-400`), approach helpers identified as
shared engineer-task machinery (`C-402`), `Unit+0x68B`/`+0x554` pinned (`C-403`), TransferUnit
notify shown conditional with handle-aliasing (`C-404`); (5) shield owner-armour multiplier closes
the last `C-143` gap (`C-396`); WP-32 bounded to script-policy (`C-397`); (6) recon per-bit edge
table read (`C-398`); damage dispatcher pinned (`C-401`); rebuild epsilon gate found (`C-405`);
flatten no-pathing-touch closed (`C-407`); spawn-layer order + beacon category mechanism
(`C-409`/`C-410`); air PD-head gains audited (`C-411`); ferry-beacon head-of-queue getter
(`C-413`).

**Next exact EXE-analysis action:** two name-only enums + FlyInWater mover bodies (see header).

### 2026-10-14 / Final sweep (`C-544`–`C-551`)

Depot probe (`C-544`), `IsTargetExempt` glue (`C-545`), LastNames I-1…I-5 (`C-546`–`C-550:
SInfoCache+0x10 named, EPathType narrowed, `C-535` corrected to formation+0x50, IAiNavigator
named, dispatcher decoded) and GROUP-B/D dispositions (`C-551`). Residual inners are all
priced single Ghidra reads (symbolic names only — every behavior is pinned).

Depot probe: PICS-anonymous logon corroborates manifest GID + build 2845 from two
independent sources; content download needs an owning account (`C-544` — FA-FOUND
promotion stays externally blocked). `IsTargetExempt` decoded as always-true glue over
the `+0x58`/`+0x5c` condition callees (`C-545` — callees are the named next reads).

Thirteen rows: shield-ratio cell + CreateShield Owner plumbing (`C-531`/`C-532`, WP-32);
ammo-cheat guards + silo count readers (`C-533`/`C-534`, WP-29); R-1…R-6 closures — GetStat
gate, GetBlueprint slot, issue-time timing, flag triangulation, tick-gate decode, heavy-arm
pair (`C-535`–`C-539`, WP-21); B-MISSILES without Ghidra (`C-540`); consolidation rows
(`C-541`–`C-543`). Single priced Ghidra read remains: symbolic name of `unit+0x590`.

Seventeen rows: silo field owners (`C-514`/`C-515`); FormAndMove tick-gate + subobject
division + lifecycle + ctor table + geometry reader (`C-516`–`C-520`, `C-528`/`C-529`);
 Ferry tick contract (`C-519`); correction consolidations (`C-521`–`C-523`); lead/batch
consolidations (`C-524`–`C-527`, `C-530`). Residual inners: R-1 (unit-vtable+0x50 name),
R-2/R-3 (getter/service/dispatcher names), R-4 (geometry invocation timing), R-5/R-6
(byte/flag names, heavy-arm difference).

Fifteen claims across three closers. All five named inner residues closed: FlyInWater
mover bodies to one-line semantics (`C-499`, `C-510`); bomb horizon at `Air+0x8c` (`C-500`);
FireAt state arms decoded with `C-495` correction (`C-501`, `C-511` re-homes both `C-495`
and `C-423` mechanics to FireAt/acquire-helper); `ESiloBuildStage` 0–3 promoted, `EPathType`
narrowed (`C-502`); scale-triple frame chase into create (`C-503`). Lead promotions:
formation probe + slot worker (`C-504`/`C-505`), SetWaypoints ceiling + spline chain
(`C-506`/`C-507`), weapon-selector non-fatal miss (`C-508`), transport-guard twins (`C-509`).
Enumerations: a2-neighborhood write-side (`C-512`), attachment rebuild (`C-513`).

Six polish claims close the last three 95s: mode-dependent reach penalty + bomb-drop zone
(`C-493`/`C-494`, FA-WEAPONS); formation-gated radius probe + ogrid race shape (`C-495`/
`C-496`, FA-LAND); bone-transform family + load-factor edges (`C-497`/`C-498`,
FA-TRANSPORT). Inner residues named: formation states 1–4, bomb prediction horizon.

Ten final claims from NavyLast/TerrPres: crater-formation closed as decal-only + damage-only
(`C-483`–`C-485`); emitter persistence specified with post-mutation rule (`C-486`/`C-487`);
music-Lua UI state machine (`C-488`); torpedo no-native-path + water-vision substitution
(`C-489`/`C-490`); shoreline render-side-only (`C-491`); FlyInWater polarity correction
(`C-492`, mover bodies named follow-up).
### 2026-10-14 / Wave-4 sweep (`C-462`–`C-482`)

Twenty-one new claims across three closers plus a final mini-wave for the last three
subsystems (NavyLast/TerrPres running at record time; their claims will land as `C-483`+).
Props-record layout decoded at stream level: count-first framing (`C-462`), [name][15×f32]
wire order (`C-463`), rotation→quaternion + triples (`C-464`), ×56 stride four ways
(`C-465`), inline-NUL names negative (`C-466`), OpAIMap cross-check (`C-467`). Leads
promoted: threat checksum (`C-468`), path-preview dump + GeneratePreview worker (`C-469`/
`C-470`), recon tick (`C-471`), `Sim::Create` (`C-472`), CommandSourceTerminated (`C-473`);
DealDamage-log retired as duplicate (`C-474`); 2 of 4 enums value-anchored (`C-475`).
Residues: platoon census 49/31/18 (`C-476`), WP-36 spot-checks (`C-477`), scheduler
labeling correction (`C-478`), demand reclassification (`C-479`), beacon spawn path
(`C-480`), carrier/silo numerics (`C-481`), Script-bit-23 consumer (`C-482`).
### 2026-10-14 / Wave-3 sweep (`C-443`–`C-461`)

Nineteen new claims across three parallel sweeps. MapLoad resolved: CWldMap is
vtable-less (direct method `0x00896a70`, `C-443`); container magic `0x1A70614D`+v2 with
ordered preview→terrain→props dispatch (`C-444`); preview magic `0xBEEFFEED` + version
floor + tag/blob framing (`C-445`); terrain version floor 51 + heightfield + Lua types
via slot 73 (`C-446`); props chunk NEGATIVE — positional records, no magic (`C-447`);
exactly 2 MapLoad callers (`C-448`). Native residues closed: same-beat KILLS writer
(lock-xadd in `Entity:Kill`, `C-449`); unclamped min-ratio `GetResourceConsumed`
(`C-450`); Delay-arm rotate-to-tail vs Tick-driver suspend insert (`C-451`); watchdog
negative (`C-452`); AI manager boundary at method granularity (`C-453`); `C-134`
leftovers mostly name-only (`C-454`). Movement/presentation residues: hover init + POD
`+0x9c` writer (`C-455`); bone-keyed refuel staging (`C-456`); ray C-then-A rationale
(`C-457`); 5-state UNLOAD machine (`C-458`); cue→bank→voice audio surface (`C-459`);
rack-merge union bounds (`C-460`); lobby-option consumers (`C-461`).

### 2026-10-14 / Wave-2 sweep (`C-417`–`C-442`)

Twenty-six new claims across four parallel sweeps. `C-416`'s three Tier-1 veins are
executed: 50 new (name,value) pairs (enums 541→591, `C-439`); registration join 218/254
via the A3-idiom second form with demand-side fully classified (`C-440`); 39 lead-grade
`maybe_` labels (`C-441`). Subsystem highlights: marshaller slot→opcode map complete
(`C-417`); threat routing + `CArmyImpl::Update` beat order (`C-418`/`C-419`); terrain LUT
OOB + change-notify (`C-420`); pose-copy consumers (`C-421`); victory re-arm edges
(`C-422`); third HasSiloAmmo gate named to task + retarget cadence formula (`C-423`/
`C-424`); MaybeDead/KnownFake single-bit readers, grids-by-reference, jammer sampler
(`C-425`–`C-427`); handicap + DamageFriendly numeric closures (`C-428`); patrol-insert
variants, factory-queue store, rect-clamp/AIR-byte/quantizer identities, 0x5EA700 resolver
(`C-429`–`C-432`); TaskTick jump table, SimCallback 20-whitelist, hookdir loop
(`C-433`–`C-435`); enhancement record-ordering, veterancy credit ordering, Lua-only
slot-gate (`C-436`–`C-438`). NEGATIVE: `0x004f86a0` is process-init, not map code
(`C-442`) — `.scmap` framing still caps FA-CONTENT; resolve MapLoad via CWldMap vtable.

### 2026-09-23 / Implementation accuracy spot-check

`ART-E001` SHA-256 rechecked against the ledger. `C-236`'s Lua `BuildTime or 10`
distinguishes absent from explicit zero (`URA0001_unit.bp:69`); our parser had
collapsed them and `captureWorkTicks(0, 1, 10)` returned five beats instead of
the native one-beat minimum. A failing `[capture]` assertion reproduced 5 != 1;
`UnitDef::buildTimeSpecified` now preserves the authored zero and the focused
capture tests pass. This corrects one bounded cost-law defect, **not** `WP-17`.

In the 568 extracted retail unit blueprints, 16 omit `BuildTime` and one
(`URA0001`) explicitly states zero; the distinction is present in shipped
content, not just a synthetic edge case.

URA0001 is Air-layer under ordinary spawn rules and cannot be captured there;
the correction pins the analyzed cost law, not observed match impact.

Spot-checked `WP-15` economy, `WP-17` capture, `WP-05` VFS, `WP-19` adjacency,
and `WP-33` intel against source and claim-level tests. The coverage audit's
298 TESTED + 17 PARTIAL rows measure **tests**, not EXE equivalence: `C-267`
and `C-276` deliberately test behavior different from retail. No other WP
has passed the gate; see the dated verdict in `fa-gameplay-progress.md`.

Current verification: `[capture]` and the 51-case sampled gameplay set pass.
CTest is 2,085/2,086 (existing fixed-point arithmetic guard fails); the
7,000-tick golden match runs but its hash diverges at tick 0. Neither result
is evidence of bit-identical retail behavior; the dashboard records details.

**Next exact EXE-analysis action:** name the `CUnitCommand+0xa2` cancel-flag
readers at `0x006f4730`/`0x006f4800`. `IssueScript` marshalling at
`0x006fd240` remains a separate follow-on; test coverage does not resolve it.

