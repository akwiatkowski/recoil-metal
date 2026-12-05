<!-- Generated and maintained by Claude -->
# AGENT.md — working rules for recoil-metal

Read this before touching anything. [`README.md`](README.md) explains *what
and why*; this file is *how to work here* and *what's already decided*.

**Project in one line:** a Metal-only, Mac-native renderer for Recoil content
formats, built test-first in modern C++, as both research and a C++ showcase.

---

## Hard rules

1. **Recoil source is read-only reference.** It lives at
   `../faf/forged-alliance-reborn/reference/RecoilEngine` (owned by the FAR
   project — never edit it, never re-clone it from here). Adapting its loader
   code into this repo is allowed and expected; Recoil's "v2 or any later"
   terms allow that inside this repo's GPL-3.0-or-later licence (see `LICENSE`).

   **Read the analysis before the source.** `../faf/forged-alliance-reborn/docs/`
   holds a ten-agent study of that tree and of the Supreme Commander content
   corpus — `recoil-engine-map.md` for orientation (unit conventions, hard
   caps, verified gotchas) and `engine-analysis/01..16` for the detail, 16
   reports and ~20k lines, every claim cited to a file and line. It answers
   most questions faster than the source does, and several it answers *better*
   — measured facts, not inferences.

   This rule exists because the reports went unopened for the project's first
   twenty milestones while their conclusions were re-derived by hand. Start
   here for anything structural:

   | Question | Report |
   |---|---|
   | What is this engine, and what should it become? | `16-new-engine-feasibility.md` |
   | How does a unit's lifecycle work; engine vs script? | `11-fa-sim-layer.md` |
   | What content exists, and what is the minimum playable set? | `14-blueprint-census.md` |
   | Unitdef/movedef tags, factories, categories, armour | `01-unitdefs-movedefs.md` |
   | Weapons, projectiles, damage, shields | `02-weapons-projectiles.md`, `13-projectiles-effects.md` |
   | What an AI needs from content; start scripts | `07-ai-and-gamesetup.md` |
   | VFS, load order, determinism, build variants | `08-engine-infra.md` |

   **Never edit anything under `../faf/forged-alliance-reborn/`** — reference and
   docs alike are the FAR project's.
2. **Use `mise exec --` for every tool invocation** (`mise exec -- cmake …`,
   `mise exec -- ctest …`). Never call tools directly.
3. **Never commit game assets or `third_party/` content.** Converted or
   loaded game data stays in gitignored build directories.
4. **TDD is not optional for anything pure.** If it doesn't touch the GPU,
   it gets a failing test first. Rendering itself is verified on screen —
   "parses" is not "animates", same rule as FAR.
5. **Don't re-litigate settled decisions** (below) without a concrete new fact.

## Settled decisions

| Decision | Value | Why |
|---|---|---|
| Language | **C++23** (clang) | Showcase goal; downgrade to C++20 only if a feature breaks the build |
| GPU API | **Metal via metal-cpp**, Apple's official zero-overhead C++ binding | The whole point; also the only way around Apple's GL 4.1 cap |
| Portability | **macOS-only, deliberately** | No abstraction layers "just in case" — YAGNI, documented |
| Shader toolchain | **Runtime compilation from source** | No Xcode on this machine → no offline `metal` compiler; also enables hot-reload later |
| Windowing | **AppKit + CAMetalDisplayLink**, no SDL/GLFW | Mac-native means Mac-native; dependencies stay near zero |
| Test framework | **Catch2 v3**, FetchContent at configure time | Standard, BDD-friendly, good matchers |
| Strategy | **Vertical slices through data formats** | See README — horizontal port of Recoil is ~250k lines before a pixel |
| Licence | **GPL-3.0-or-later** | Own code; adapted Recoil loader code keeps upstream's "v2 or, at your option, any later" terms, which permit GPL-3.0-or-later distribution (ADR in `ADR_DECISIONS.md`) |

## C++ style — this repo is a showcase

- **RAII for every resource.** Metal objects are released in destructors in
  reverse acquisition order. No raw `new`, no leaks-by-convention.
- **Rule of five, explicitly.** Every owning class either defines or
  `= delete`s all five special members. No silent accidental copies of GPU
  resources.
- **pImpl at platform boundaries.** Public headers never expose Objective-C
  or Metal types, so `core/` compiles (and tests) without a single framework.
- **`[[nodiscard]]`, `noexcept`, `constexpr`** — used correctly, not
  sprinkled. `noexcept` only where a throw would be a bug (e.g. per-frame
  draw calls); startup failures *do* throw.
- **Specific exception types** (`core/Error.hpp`) with actionable messages.
  No catch-alls, no swallowed errors.
- **No magic numbers.** Every constant carries a comment with its source or
  rationale — same rule as FAR.
- **Comments are a learning tool here.** Explain *why*, cite sources for
  format details and API behaviour (header file, Apple doc, Recoil file:line).

## Verifying work

- `make test` (the fast suite — `ctest --output-on-failure -LE sanity`) must be
  green before any task is called done. `make test-sanity` runs the per-unit
  sanity matrix (`tests/sanity/`, one generated file per shipped blueprint,
  kill-and-turret contracts) — it is excluded from the fast suite by its ctest
  label; run it when the sim's combat or turret paths changed.
- Parsers are tested against **real files** from the FAR reference tree —
  never hand-crafted fixtures when the real thing is on disk.
- Anything visual must run in the app. A screenshot or it didn't happen.

### The three instruments, and what each one can prove

Confusing these is the fastest way to report parity that does not exist.

| Instrument | Question it answers | Ground truth |
|---|---|---|
| Focused test | Is this value, order or edge case what retail does? | An `EXE` address, or a `LUA-R`/`BP-R` locator |
| `make verify` | Did this edit change simulation behaviour, and from which tick? | Our own previous run |
| `OBS` experiment | What does retail actually do when you run it? | The retail game, recorded |

`docs/golden-p1.log` is **7000 hashes of our own sim**, not of retail's — `C-154`
found retail's replay checksum is a bounded change-set ring, so the two digests
are not comparable even in principle. The golden log is therefore a change
detector with a blast radius, never a parity oracle.

**An unexplained golden diff is a bug.** Re-blessing one requires a sentence
naming the first divergent tick and the mechanism that moved it ("tick 4312,
because construction now settles at dispatch — `ADR-067`"). "Re-ran golden" is
not a bless. And a worktree's `make verify` compares against *that worktree's*
log, so a branch can bless away its own regression: whoever merges re-runs
`verify` against `main`'s log.

## Working as a fleet — subagents and worktrees

Parallel agents are welcome on analysis and dangerous on the sim. The split:

- **Analysis agents parallelise freely.** Ghidra, `objdump`, `tools/re/*`, the
  retail Lua and blueprint corpus, FAF source. They edit nothing under `src/`.
  Output is claims, counterevidence and narrowed possibility envelopes in
  `docs/fa-exe-analysis-plan.md`. Fan out one per open `PE-nn` or work package.
- **Implementer agents are serialised on shared sim state.** `src/core/sim/`
  is one fixed-point machine with one tick order; two writers in `UnitStore`,
  `Command`, `Movement`, `SaveState` or `StateHash` is a merge conflict at best
  and a silent determinism change at worst. At most one agent per wave touches
  any shared sim file; the rest own leaf systems.
- **One integrator merges.** It is the only role that changes tick order, the
  `SaveState` version, or `StateHash` coverage, and it re-runs `make test` and
  `make verify` against `main`'s golden log after every merge.

**Worktree setup.** `git worktree` materialises tracked files only, and this
repo tracks no game content — but it also does not materialise the three things
a build needs. Symlink the two that are read-only, give each worktree its own
`build/` (CMake bakes absolute source paths, so it cannot be shared):

```sh
git worktree add ../rm-wt-<name> -b wt/<name>
ln -s "$PWD/third_party" ../rm-wt-<name>/third_party        # metal-cpp + miniz
mkdir -p ../rm-wt-<name>/vendor
ln -s "$PWD/vendor/ai" ../rm-wt-<name>/vendor/ai            # pinned AI corpora, never edited
cp local.mk ../rm-wt-<name>/ 2>/dev/null || true            # content paths
```

Budget ~560 MB of `build/` per worktree and share a `ccache`; the retail content
itself lives outside the repo behind `$FA`, so every worktree inherits it free.

**What a merge is: a finished feature, not a step toward one.** The unit of
delivery is a difference you can *see in a match* — aircraft that fly, a shield
that blocks, a silo that fires. A parser with no caller, a refactor with no
behavioural change, or slice 2 of 4 is not a merge; it waits and lands with the
visible thing it serves. This is why the fleet exists: several agents each
finishing something beats one agent advancing everything.

The test suite is run **per merge, not per edit** — measured 2026-09-03 on an
M4 Pro: incremental build 9 s, all 1305 tests 6.2 s, `make verify` 19 s, so the
whole gate is about 35 seconds. It is cheap enough that skipping it only ever
buys a longer bisect later. TDD still applies per change; it is the *suite* that
batches, not the failing test that starts the work.

**Critics.** Two of them, and they must stay separate:

- The **parity critic** gates. It writes no code, assumes the builder is wrong,
  spot-checks that each cited locator actually says what the builder claims,
  and passes only on the confirmation gate in `docs/fa-exe-analysis-plan.md`.
- The **feel critic** (`FA-FEEL`) advises. It scores battle legibility, scale,
  spectacle and headroom at 1000+ units from fixed screenshots of a fixed
  match. It may never propose a change to a simulation constant, and its score
  never enters the parity dashboard — an advisory critic that can move the gate
  stops being advisory.

## Gotchas (grow this list)

- **metal-cpp is not ARC.** C++ objects from `alloc()->init()` and
  `newXxx()` are +1 and must be `->release()`d; `nextDrawable()` and
  `commandBuffer()` are autoreleased. Get this wrong and you leak GPU memory
  per frame.
- The `NS_PRIVATE_IMPLEMENTATION` / `CA_PRIVATE_IMPLEMENTATION` /
  `MTL_PRIVATE_IMPLEMENTATION` defines may appear in **exactly one**
  translation unit (currently `src/render/Renderer.mm`).
- metal-cpp types are layout-compatible with their Objective-C twins by
  design, so `reinterpret_cast<CA::MetalLayer*>(aCAMetalLayer)` is sanctioned
  — but say so in a comment wherever it happens.
- `CAMetalDisplayLink` requires macOS 14+. Fine (target machine is current),
  but don't let anyone "fix" it back to CVDisplayLink without a reason.
- **With `CAMetalDisplayLink`, never call `nextDrawable()` yourself** — the
  link owns the drawable pool and throws `CAMetalLayerInvalidOperation`.
  Take the drawable from the `CAMetalDisplayLinkUpdate` instead. (Learned
  the hard way at milestone 1: it compiles fine and crashes at runtime.)
- **The `.smf` binary header is NOT the authority on vertical scale.**
  `mapinfo.lua`'s `smf.minheight`/`smf.maxheight` override it entirely
  (`MapInfo.cpp:405-418` → `SMFReadMap.cpp:133-158`). BAR's Angel Crossing 1.4
  ships a header saying `minHeight=850, maxHeight=-150` — inverted — and fixes
  it in Lua. Honour only the header and the map renders **upside down**: every
  hill becomes a pit, silently and plausibly. Found at milestone 2 by testing
  against a real map; no synthetic fixture would ever have shown it.
- **Height decode divides by 65536, not 65535.** `0xFFFF` never quite reaches
  `maxHeight`. Getting this wrong is a fraction of a percent of error — small
  enough to look fine and never be noticed.
- **`std::from_chars` for floating point is still deleted in Apple's libc++.**
  Use `strtof`. The integer overloads are fine.
- **BC1/DXT1 is native on Apple Silicon** (`MTLDevice::supportsBCTextureCompression`
  is true on an M4 Pro), so `.smt` tiles go to the GPU verbatim. Recoil's ETC1
  transcode pass for drivers without S3TC (`SMFGroundTextures.cpp:290-317`) has
  no counterpart here — do not port it.
- **A map has far more tiles than Metal allows array layers** (65 536 vs 2 048),
  so the ground texture is an *atlas*, not a texture array. It works out because
  tiles tile the map exactly at 1 texel per elmo.
- **`Nil` and `Boolean` are taken by system headers** (`<objc/objc.h>`,
  `<MacTypes.h>`). Even scoped enumerators lose to the preprocessor, so any
  header that might be included from a `.mm` must avoid those spellings.
- **Do not test binary payloads by counting a sentinel byte.** `0xAA` is the
  engine's missing-tile fill *and* an entirely ordinary DXT1 selector byte
  (`0b10101010`) — it occurs in ~2.8% of real tile data. Assert exact placement
  against the source bytes instead.
- **A unit's facing is `atan2(dx, dz)`, not `atan2(dz, dx)`.** The vertex shader
  maps a model's local +Z to `(sin yaw, cos yaw)`, so yaw is measured from +Z
  toward +X. Swapping the arguments compiles, runs, and renders every unit
  walking sideways — which reads as a model-orientation bug, not a maths one.
- **`setUnits` reorders batches by texture pair**, so the caller's batch index
  is NOT the renderer's slot index, and empty batches are skipped entirely.
  Anything addressing a batch after upload (`setInstances`) must go through the
  mapping the renderer keeps, or it silently drives the wrong model.
- **Instance data is `StorageModeShared`, so per-frame writes need a ring AND a
  fence.** Overwriting the buffer while the GPU may still be reading last
  frame's copy tears the transform of whatever unit is being written — it shows
  up as a single unit at the origin for one frame, which looks exactly like a
  fluke worth ignoring. `beginFrame` waits on a `kMaxFramesInFlight` semaphore
  released by the command buffer's completion handler. Every path that opens a
  frame must close it, including the one where there is no drawable: leak the
  permit three times and the app stops rendering with no error anywhere.
- **Nearest-corner ground sampling is fine until something moves.** It is exact
  at every corner and wrong everywhere between, so a moving unit holds its
  height for four elmos and then jumps the full height difference of the square.
  Placement and the sim must share ONE sampler, or a unit jumps on its first
  tick because the two disagreed about where the ground was.
- **A missing texture's fallback alpha is not free.** The neutral shading
  texture defaulted to alpha 1, which is harmless for Recoil (its mask is in
  tex1) and catastrophic for Supreme Commander, where alpha IS the team mask: a
  model with no `_SpecTeam` rendered painted entirely in its team's colour with
  no albedo at all. When two families read the same slot differently, a fallback
  has to be neutral for BOTH.
- **Do not verify anything by capturing the app window while it has focus.** The
  app calls `activateIgnoringOtherApps`, so a stray trackpad touch orbits or
  zooms the camera between two captures and the whole frame differs. Two runs
  gave contradictory answers this way. Prefer `--screenshot`, which is offscreen
  and deterministic — a terrain-only capture is byte-identical across frames, so
  any real difference shows up as a pixel diff you can trust.
- **Screenshots: capture the window by ID, not the screen.** With two displays
  and Spaces, `screencapture -x out.png` repeatedly grabbed bare wallpaper
  while the app was demonstrably presenting frames. Get the id from
  `CGWindowListCopyWindowInfo` and use `screencapture -o -l <id>`. Note also
  that AppleScript/`osascript` has no Accessibility permission here, so
  `System Events` window queries fail — use CoreGraphics directly.
- **Assert the invariants an optimisation depends on; you cannot see them.**
  Per-chunk LOD silently killed the cull-and-merge for a whole milestone by
  interleaving each chunk's levels, so no two chunks were ever adjacent at the
  level they were drawn at. A renderer issuing 256 draws where one would do
  renders an identical image. Culling, merging, batching and instancing all
  fail this way — the test to write is the structural one (are these ranges
  adjacent?), not a visual one.
- **A `float3` is 16 bytes AND 16-aligned in MSL**, so a trailing `float` does
  not pack into its tail — it starts a fresh slot and the next `float3`
  realigns past it. Every uniform struct here pins its offsets with
  `static_assert(offsetof(...))` for exactly this reason. When adding a field,
  add it at the END and check `sizeof` against a scratch program rather than
  reasoning about the padding.
- **Shader work that samples a texture array should skip absent and
  zero-weight slots.** The stratum normal blend cost +41% GPU naively and +6.2%
  with two `continue`s, for a bit-identical image: absent slots are bound to a
  fallback texture whose contents are multiplied away, and a stratum's mask
  weight is zero across most of a map. The uniform skip is free; the
  per-fragment one is spatially coherent because strata cover regions rather
  than speckle.
- **Some conventions the reference shaders genuinely do not state.** SupCom's
  `terrain.fx` never says which channel of a stratum normal map points up. When
  a port needs a fact the source does not carry, measure it against the real
  corpus and write the measurement as a test (`test_real_stratum_normals.cpp`)
  — inferring it is how bumps end up lit as dents.
- **`MTL::TextureDescriptor::texture2DDescriptor` is a CLASS FACTORY, so its result
  is autoreleased.** Releasing it is an over-release that segfaults a frame or two
  later, in `objc_msgSend` and nowhere near the mistake. The rule from the top of
  this list — `alloc()->init()` and `newXxx()` are +1, everything else is not —
  covers it, but the name reads like a constructor and the crash does not point
  back here.
- **A render pipeline needs the shader library alive.** `library->release()` runs
  as soon as the pipelines that existed at the time are built, so a new pipeline
  added *below* that line calls `newFunction` on a dead object. Same crash
  signature as above, and the same lesson: EXC_BAD_ACCESS inside `objc_msgSend`
  means a released object, not a bad pointer of ours.
- **Anything depth-tested that sits ON the ground loses to the terrain.** It fails
  totally and silently: the draw is issued, the count is right, and nothing
  appears — which reads as the feature not working at all. Selection rings hit it
  first, particles hit it again; both need `LessEqual` and an elmo of lift. When a
  new pass draws nothing, check this before checking the shader.
- **A radial falloff of `f²` is much smaller than it looks.** A particle's visible
  core shrank to a fraction of its quad, so a 17-elmo puff read as a speck with
  most of the sprite spent on a gradient too faint to see. Linear falloff, and
  judge sprite sizes on screen rather than in elmos.
- **A `.scm`'s vertices are NOT in ogrids.** The blueprint's
  `Display.UniformScale` takes them to ogrids and an ogrid is 8 elmos — the same
  two-step conversion the props need, and the same trap. Raw mesh extents across
  the unit corpus run from 10 to 262 units, so reading them as ogrids makes one
  experimental 2096 elmos long and a medium tank 65 elmos instead of 4.5. Both
  steps live in one stored factor (`UnitDef::meshToElmos`) so there is no longer a
  way to apply half of it.
- **Supreme Commander's `.bp` blueprints use `#` as a line comment**, which is not
  Lua — real Lua allows it only on a first line and otherwise reads it as the
  length operator. So the game's own reader must accept it and so does `core/lua`:
  **anywhere except directly after `=`**. The exception is the whole point. A `#`
  where a value is due would be Lua's length operator, and treating it as a
  comment there swallows the rest of the line and quietly drops the *next* field —
  `count = #items, scale = 2` would lose `scale` instead of erroring. Measured
  across all 4065 shipped `.bp` files: 209 mid-line `#` comments (208 of them the
  trailing `# R,G,B,A` notes in effects.scd, one in `XSS0302_unit.bp`) against
  **zero** length operators. The line-start-only rule this started with read all
  335 prop blueprints and choked on exactly one unit.
- **A prop's normal maps are not a stratum's.** Endpoint means come out near 148
  with red exactly equal to blue, against a stratum map's near-255 blue. Two
  conventions under one directory tree, which is why the stratum corpus test
  selects on the `/layers/` directory rather than on "normal" appearing in a file
  name — extracting the props broke it, usefully.
- **A prop's size is TWO conversions away from its mesh.** The blueprint's
  `UniformScale` takes the mesh to ogrids, and an ogrid is 8 elmos. Applying only
  the first leaves a pine 1.2 elmos tall, which renders as a scatter of dark specks
  and reads as a texture problem. `SizeY` in the same blueprint is the collision
  height in ogrids and is the independent check.
- **Draw-call count is not where the terrain's time goes.** Six draws against one
  measured *slower* when the six drew 80% fewer triangles: a whole-map framing is
  vertex-bound and a handful of draw calls does not register. Measure before
  optimising a draw count — and see ADR-022 for the error budget that said the
  opposite of what the screenshots said.
- **Alternate configurations when benchmarking, never all of A then all of B.** A
  batch of back-to-back `--bench-offscreen` runs drifts as the GPU warms: the first
  readings in a batch came out 2.6x faster than the last, which read as props being
  *cheaper* to draw than not to draw. Three alternating rounds settled it in
  minutes. Any A/B where the difference is under a millisecond needs this.
- **A pass can be deleted by an edit that never mentions it.** Rewriting the prop
  draw by replacing everything between two anchors swallowed the ground-decal draw
  that happened to sit between them: `decalPipeline_` was still created and still
  released, and nothing drew with it. Nothing failed, 374 tests stayed green, and the
  screenshots taken afterwards were of props. When replacing a RANGE of a render
  function, check what else lived in that range — `grep` the pass headers and count
  them before and after.
- **An off-by-one before a C string hides itself.** The skybox block's mid colour is
  THREE bytes and the walk read four; the extra byte was swallowed by the cirrus
  texture path that follows, which still terminates at the same NUL — so the parse
  landed exactly on EOF for four milestones while every field in between was one byte
  out. `endsExactlyAtEof` proves the total, not the parts. What exposed it was
  reading the values and finding them absurd (colours of 1e23), which is the argument
  for decoding a block rather than walking it whenever anything in it is wanted.
