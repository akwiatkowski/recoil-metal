# Generated and maintained by Claude
#
# Shortcuts for the commands this project is actually driven by. Everything here is a wrapper
# around the same `./build/recoil-metal` invocations the README documents — nothing is only
# possible through make, and nothing here hides a flag you would want to know about. Every
# target echoes the command it runs, so a target is also documentation of the command.
#
# WHY THIS EXISTS: the two content families live at absolute paths on two different volumes,
# one of them removable, and a session of testing means retyping them dozens of times.
#
# WHERE THE PATHS COME FROM, in order — first one that is set wins:
#
#   1. the command line          make skirmish FA_ROOT=/Volumes/Other/FA
#   2. local.mk, if present      a gitignored file of `FA_ROOT = ...` lines
#   3. the environment           export RM_FA_ROOT=... (see below)
#   4. the defaults below
#
# local.mk beats the environment because it is the more specific of the two: an export is
# shell-wide while local.mk belongs to one checkout, and a checkout pointed at a particular
# install should keep pointing there whatever the shell says. That is also just what the code
# does — `-include` runs before the `?=` below, so an assignment in local.mk makes it a no-op —
# and the two agreeing is the point of saying so.
#
# The environment is the one worth setting up once. This machine keeps its shell config
# modular under ~/projects/llm/shell/, and `topics/recoil-metal.zsh` exports the roots as
# RM_FA_ROOT, RM_BAR_ROOT and RM_BAR_MAPS — prefixed so a bare FA_ROOT belonging to some other
# project cannot collide with them, and picked up here. On a machine without that config the
# defaults still work.
#
# Tools go through `mise exec --`, per this machine's convention.

# A gitignored file for machine-specific paths, for anyone who would rather not export them.
# `-include` so its absence is silent rather than an error.
-include local.mk

# --- Where the content lives -------------------------------------------------
#
# Supreme Commander: a retail Forged Alliance install. `gamedata/` holds the `.scd` archives
# the engine mounts and `maps/` the `.scmap` directories. An external drive here, so the
# targets that need it check first and say so rather than failing inside the engine.
FA_ROOT ?= $(if $(RM_FA_ROOT),$(RM_FA_ROOT),/Volumes/Samsung_T5/faf/Supreme Commander Forged Alliance)

# Beyond All Reason: FAR's reference tree for models and unit definitions, and a separate
# directory of extracted maps (see the README for how they were fetched).
BAR_ROOT  ?= $(if $(RM_BAR_ROOT),$(RM_BAR_ROOT),$(HOME)/projects/llm/games/faf/forged-alliance-reborn/reference/BAR)
BAR_MAPS  ?= $(if $(RM_BAR_MAPS),$(RM_BAR_MAPS),$(HOME)/projects/llm/input/recoil/maps)

# Full BAR uses an archive and its own Recoil runtime, not the extracted Metal preview map.
BAR_RUNTIME_MAP ?= $(BAR_MAPS)/angel_crossing_1.4.sd7
BAR_DATA ?= $(BUILD)/bar
BAR_ENGINE ?=
BAR_MESA ?=
# The full game may differ from the partial asset corpus used by view-bar.
BAR_GAME ?= $(RM_BAR_GAME)

# The defaults each family is exercised with. SCMP_009 because it is the map every screenshot
# in the README was taken on; aw04 because it is the Recoil map the benchmarks are calibrated
# against.
FA_MAP  ?= $(FA_ROOT)/maps/SCMP_009/SCMP_009.scmap
BAR_MAP ?= $(BAR_MAPS)/aw04.smf

# A unit from each family, by the path each family names its content with: Supreme Commander
# by VFS path inside the mounted archives, Recoil by a real file on disk.
FA_UNIT  ?= /units/UEL0201/UEL0201_unit.bp
# The UEF T1 engineer. `make shot-engineer` needs a BUILDER on the map and a scripted match
# never produces one — see that target.
FA_ENGINEER ?= /units/UEL0105/UEL0105_unit.bp
BAR_UNIT ?= $(BAR_ROOT)/units/ArmVehicles/armstump.lua

# --- Knobs -------------------------------------------------------------------
BUILD     ?= build
BIN       := ./$(BUILD)/recoil-metal
UNITS     ?= 40
SECONDS   ?= 30
# How many units the capture rings, which is also what the BUILD PANEL is drawn for: a headless
# run has no clicks, so `--select` is the only way an interface that appears on selection can be
# screenshotted at all. `make shot-fa SELECT=1` captures a commander's build list.
SELECT    ?= 0
SELECT_FLAG = $(if $(filter-out 0,$(SELECT)),--select $(SELECT),)
SHOT      ?= /tmp/recoil-metal.png
SHOT_SIZE ?= 1400 900
MARCH     ?= 4096 4096

# Whether terrain blocks sight (ADR-037): `recoil` or `fa`. Empty leaves the binary's own
# default, which is FA's — flat discs, no terrain and no trees, exactly as `vision.fx` stamps
# them. `recoil` is the advanced model: sight raycast against the ground, from each unit's own
# sensor height rather than from its feet.
VISION    ?=
VISION_FLAG = $(if $(VISION),--vision-style $(VISION),)

# Requested multiplier on automatic HUD size, clamped to 0.5..3. Available fit wins; enlargement
# uses spare viewport room and stops before Compact would overlap itself.
UI_SCALE  ?=
UI_FLAG   = $(if $(UI_SCALE),--ui-scale $(UI_SCALE),)
LOG_LEVEL ?= info
LOG_FILE  ?=
LOG_FLAGS = --log-level $(LOG_LEVEL) $(if $(LOG_FILE),--log-file "$(LOG_FILE)",)

FA_FLAGS  = --gamedata "$(FA_ROOT)/gamedata"
BAR_FLAGS = $(if $(BAR_GAME),--game "$(BAR_GAME)",) --map "$(BAR_RUNTIME_MAP)" --data-dir "$(BAR_DATA)" \
            $(if $(BAR_ENGINE),--engine "$(BAR_ENGINE)",) $(if $(BAR_MESA),--mesa "$(BAR_MESA)",)

.DEFAULT_GOAL := help
.PHONY: help build configure test test-sanity verify golden play play-from watch run run-fa \
        view-bar skirmish battle match shot-fa shot-bar bench bench-fa bench-gl clean check-fa \
        check-bar check-ai ai ai-play ai-report ai-sanity ai-matrix ai-matrix-report shot-ui \
        shot-engineer test-battle-captures bench-battle demo all-units unit-icons

help:
	@echo 'recoil-metal — make targets'
	@echo
	@echo '  build           configure and build'
	@echo '  test            the fast suite — everything except the per-unit sanity matrix'
	@echo '  test-sanity     the per-unit sanity matrix — one file per blueprint (slow)'
	@echo '  test-content    strict content acceptance — no skips allowed'
	@echo '  baseline        strict content, unit sanity, sim guards, replay and golden (use -k)'
	@echo '  test-replay     short live/recorded match and one deliberately omitted order'
	@echo '  verify          replay the golden match — MATCH, or the tick it broke'
	@echo '  golden          re-record it (only when the change was meant to alter the match)'
	@echo '  ai              fetch the vendored AI corpora at their pins (FORCE=1 to re-fetch)'
	@echo
	@echo '  PLAY IT'
	@echo '  play            a duel you drive — army 0 is yours (ARMIES=8 for a free-for-all)'
	@echo '  all-units       manual 1v1: every mobile unit, opposing fleets in one ocean, Paragons'
	@echo '  play-from       the same, joining SECONDS in, so a base already stands'
	@echo '  watch           every side scripted, nothing selectable (and no fog)'
	@echo '  ai-play         bots vs bots, with the FAF AI sandbox report on the console'
	@echo '  unit-icons      render every wiki-icon unit/building and compare beside it'
	@echo '  ai-sanity       headless skirmish + the AI sanity report: built what, called what'
	@echo '  ai-matrix       offline personality x faction 1v1s, live scoreboard + result cards'
	@echo '  ai-matrix-report  re-render a finished job: MATRIX_REPORT=<job dir name>'
	@echo '  demo            a live 4v4 of FAF tech brains, random factions, watched at real speed'
	@echo
	@echo '  run             procedural terrain, no content needed'
	@echo '  run-fa          a Supreme Commander map, its own units, read from the archives'
	@echo '  view-bar        preview BAR assets with the native Metal renderer (not BAR gameplay)'
	@echo '  prepare-bar     verify pinned Recoil/Mesa/BAR inputs and prepare an isolated skirmish'
	@echo '  play-bar        full BAR: human Armada vs Recoil SimpleAI, through the macOS GL stack'
	@echo '  smoke-bar       exercise a real BAR skirmish and retain acceptance evidence'
	@echo '  skirmish        default duel: you are army 0, FAF drives army 1'
	@echo '  battle          the same, marched to the middle and fought to a finish'
	@echo
	@echo '  shot-fa         one frame of the above, to $$SHOT'
	@echo '  shot-bar        the same for the Recoil path'
	@echo '  shot-ui         a commander selected: the build panel and minimap in frame'
	@echo '  shot-engineer   the same for an engineer, which a scripted match never builds'
	@echo '  test-battle-captures  check mirrored SCMP_009 fights and write a contact sheet'
	@echo
	@echo '  bench-fa        offscreen benchmark on the Supreme Commander map'
	@echo '  bench-battle    measure shielded combat, GPU frame time and CPU unit gathering'
	@echo '  bench-4v4       live eight-army battle, 1920 tanks, display-paced timings'
	@echo '  bench           offscreen benchmark on the Recoil map'
	@echo '  bench-gl        the Recoil OpenGL baseline, for comparison'
	@echo
	@echo '  clean           remove the build directory'
	@echo
	@echo 'Override anything: make play ARMIES=8 ALLIANCES=2 FACTIONS=uef,seraphim FA_MAP=...'
	@echo '                   make watch FAF=1       (the FAF AI plays, decisions narrated)'
	@echo '                   make play VISION=recoil (terrain blocks sight; fa discs are the default)'
	@echo '                   make play UI_SCALE=1.4 (use spare room for a larger interface)'
	@echo '                   make skirmish FACTIONS=uef,cybran'
	@echo
	@echo 'Content:'
	@echo '  FA_ROOT   $(FA_ROOT)'
	@echo '  BAR_ROOT  $(BAR_ROOT)'
	@echo '  BAR_MAPS  $(BAR_MAPS)'
	@echo
	@echo 'Where those could have come from — local.mk first, then the environment:'
	@echo '  local.mk     $(if $(wildcard local.mk),present,absent)'
	@echo '  RM_FA_ROOT   $(if $(RM_FA_ROOT),$(RM_FA_ROOT),unset)'
	@echo '  RM_BAR_ROOT  $(if $(RM_BAR_ROOT),$(RM_BAR_ROOT),unset)'
	@echo '  RM_BAR_MAPS  $(if $(RM_BAR_MAPS),$(RM_BAR_MAPS),unset)'

# --- Build -------------------------------------------------------------------

configure:
	mise exec -- cmake -S . -B $(BUILD) -DCMAKE_BUILD_TYPE=Release

# Configures on first use and then just builds: cmake re-runs itself when CMakeLists.txt
# changes, so configuring every time would only cost seconds for nothing.
build:
	@test -f $(BUILD)/CMakeCache.txt || $(MAKE) configure
	mise exec -- cmake --build $(BUILD) -- -j $$(($(shell sysctl -n hw.ncpu) - 2))

# Pass the same install to Catch, including a local.mk or command-line override.
test test-content: export RM_FA_ROOT := $(FA_ROOT)

.PHONY: baseline test-replay test-sim-guards test-sanity-strict
baseline: test-sim-guards test-content test-sanity-strict test-replay verify

test-sim-guards:
	@set -e; for check in sim_boundary no_sim_globals fx_optimisation no_tick_literals \
	    no_sim_floats one_order_path sim_is_headless; do tools/check_$$check.sh; done

# CTest can report success when the entire blueprint corpus was skipped.
test-sanity-strict: build
	mise exec -- python3 tools/content_acceptance.py --binary $(BUILD)/rm_unit_sanity

test-replay: build check-fa
	mise exec -- bash tools/check_replay.sh "$(BIN)" "$(FA_MAP)" "$(FA_ROOT)/gamedata"

test: build
	mise exec -- ctest --test-dir $(BUILD) --output-on-failure -LE sanity

# The slow suite: tests/sanity/<ID>.cpp — one test case per shipped blueprint,
# kill-and-turret contracts with per-weapon derived budgets. Excluded from
# `make test` by its ctest label; run it when the sim's combat or turret paths
# changed, or on a schedule.
.PHONY: test-sanity
test-sanity: build
	mise exec -- ctest --test-dir $(BUILD) --output-on-failure -L sanity

# M1 responder-driven workflows start without an injected factory.
.PHONY: test-opening-ui
test-opening-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --backing 1 --mute --opening-acceptance $(BUILD)/opening.png

# The factory finishes at 36.9 s; stop before the fixture's production order.
.PHONY: test-queue-ui
test-queue-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --ui-scale 1 --backing 1 --mute --play 45 \
	  --replay-commands tests/fixtures/hud-production.commands --queue-acceptance $(BUILD)/queue.png

.PHONY: test-orders-ui
test-orders-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --ui-scale 1 --backing 1 --mute --play 45 \
	  --replay-commands tests/fixtures/hud-production.commands --orders-acceptance $(BUILD)/orders.png

.PHONY: test-engineering-ui
test-engineering-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --ui-scale 1 --backing 1 --mute --engineering-acceptance $(BUILD)/engineering.png

.PHONY: test-attack-ui
test-attack-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --ui-scale 1 --backing 1 --mute --attack-acceptance $(BUILD)/attack.png

.PHONY: test-scout-ui
test-scout-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --ui-scale 1 --backing 1 --mute --scout-acceptance $(BUILD)/scout.png

.PHONY: test-economy-ui
test-economy-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --backing 1 --mute --play 10 --replay-commands tests/fixtures/hud-toggle.commands \
	  --extractor-acceptance $(BUILD)/extractor.png
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef,aeon \
	  --window 1600 900 --backing 1 --mute --play 405 --replay-commands tests/fixtures/hud-production.commands \
	  --recovery-acceptance $(BUILD)/recovery.png

.PHONY: test-upgrade-ui
.PHONY: test-build-preview
test-build-preview: build check-fa
	mise exec -- ./$(BUILD)/rm_tests '[array]'
	mise exec -- $(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --factions uef \
	  --mute --build-preview-acceptance $(BUILD)/build-preview.png

test-upgrade-ui: build check-fa
	mise exec -- ./$(BUILD)/rm_tests '[headless-ui]'
	FA_INSTALL="$(FA_ROOT)" CAPTURE_BINARY="$(BIN)" CAPTURE_SCENARIOS=upgrade \
	  mise exec -- bash tools/capture_hud_scenarios.sh $(BUILD)/upgrade-ui

# Guard on the retail map: a tank guards a scout that walks across SCMP_009 terrain, replayed
# from a command log twice with matching pixels and hashes, and the guard order still standing.
.PHONY: test-guard-ui
test-guard-ui: build check-fa
	FA_INSTALL="$(FA_ROOT)" CAPTURE_BINARY="$(BIN)" CAPTURE_SCENARIOS=guard \
	  mise exec -- bash tools/capture_hud_scenarios.sh $(BUILD)/guard-ui

.PHONY: test-content
test-content: build
	mise exec -- python3 -m unittest discover -s tools -p test_content_acceptance.py
	mise exec -- python3 tools/content_acceptance.py --binary $(BUILD)/rm_tests

# --- The AI corpora ----------------------------------------------------------
#
# The FAF and Circuit trees the adapters are written against (ADR-039), fetched at pinned
# commits into vendor/ai/, which is gitignored. Not needed to build or to play — only to work
# on an adapter — so this is a target rather than a CMake check.
#
# The pins, the path lists and the reasoning all live in the script; this is a shortcut, not a
# second place to look.
ai:
	tools/fetch_ai.sh $(if $(FORCE),--force,) $(if $(YES),--yes,)

# --- Content checks ----------------------------------------------------------
#
# Named targets rather than a check inside each run target, so the message is about the
# content being missing rather than about a map failing to parse. The Supreme Commander
# install is on a removable drive and being unplugged is the ordinary case, not an error.

check-fa:
	@test -d "$(FA_ROOT)/gamedata" || { \
	  echo 'No Forged Alliance install at:'; \
	  echo '  $(FA_ROOT)'; \
	  echo 'Plug the drive in, or point it somewhere else — any of:'; \
	  echo '  make $(MAKECMDGOALS) FA_ROOT=/path/to/install    once'; \
	  echo '  export RM_FA_ROOT=/path/to/install               for good'; \
	  echo '  echo "FA_ROOT = /path/to/install" >> local.mk    for good, per checkout'; \
	  exit 1; }
	@test -f "$(FA_MAP)" || { echo 'No map at $(FA_MAP)'; exit 1; }

check-bar:
	@test -f "$(BAR_MAP)" || { \
	  echo 'No Recoil map at $(BAR_MAP)'; \
	  echo 'See the README for fetching Beyond All Reason maps, or set BAR_MAP.'; \
	  exit 1; }

# --- Running -----------------------------------------------------------------

# No content at all: procedural terrain. The one target that works on any machine, which makes
# it the first thing to try when something is wrong.
run: build
	$(BIN)

# Supreme Commander, read straight out of the `.scd` archives — nothing extracted.
run-fa: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --units $(FA_UNIT) $(UNITS)

view-bar: build check-bar
	$(BIN) "$(BAR_MAP)" --units "$(BAR_UNIT)" $(UNITS)

# The full game stays in Recoil; the native Metal content preview above is separate.
.PHONY: prepare-bar play-bar smoke-bar
prepare-bar: build
	mise exec -- ./$(BUILD)/recoil-bar $(BAR_FLAGS) --prepare-only
play-bar: build
	mise exec -- ./$(BUILD)/recoil-bar $(BAR_FLAGS)
smoke-bar: build
	mise exec -- ./$(BUILD)/recoil-bar $(BAR_FLAGS) --smoke
	mise exec -- python3 tools/check_bar_smoke.py --data-dir "$(BAR_DATA)"

# --- Playing it -------------------------------------------------------------
#
# `make play` is the one to run. Everything else in this file exercises a slice; this opens
# the game.
#
# ARMIES defaults to 2 because a duel is what the scripted opponent plays well — it builds an
# opening, masses a wave and attacks once. Raise it for a free-for-all: the map declares eight
# start positions, so `make play ARMIES=8` fills them and `ALLIANCES=2` makes it 4v4.
#
# You drive ARMY 0 — `--skirmish` seats a human there and gives every other army a script
# (`onePlayerPerArmy(.., humanArmy=0)`), so your units are the only ones a left click selects.
ARMIES    ?= 2

# FAF=1 seats FAF's own AI (--ai-faf) with its decision log; empty keeps the scripted one.
FAF ?=
FAF_AI_FLAG = $(if $(FAF),--ai-faf --ai-log,)
ALLIANCES ?= 0
ALLIANCE_FLAG = $(if $(filter-out 0,$(ALLIANCES)),--alliances $(ALLIANCES),)
# Which faction each seat plays, comma-separated and cycled — `FACTIONS=seraphim` is a mirror
# match, `FACTIONS=uef,seraphim ARMIES=8` an even 4v4 of the two. Empty keeps the round-robin.
FACTIONS  ?=
FACTION_FLAG = $(if $(FACTIONS),--factions $(FACTIONS),)

play: build check-fa
	@echo
	@echo '  You are army 0. WASD pans, left-click selects, right-click orders.'
	@echo '  Select your commander to get a build tray: click a cell, then click the ground.'
	@echo '  The ghost is cyan where it fits and red where it does not; right-click cancels.'
	@echo '  Shift + right-click queues an order; hold space and drag to swing the camera.'
	@echo '  Scroll zooms. Losing your commander loses the match.'
	@echo
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies $(ARMIES) $(ALLIANCE_FLAG) $(FACTION_FLAG) \
	  $(FAF_AI_FLAG) $(VISION_FLAG) $(UI_FLAG)

# A sandbox for manually selecting and ordering every mobile blueprint of each faction.
# Army 0 is yours; army 1 stays idle until its units auto-engage. Opposing fleets
# share one connected side-map ocean and have room to manoeuvre. No fog.
all-units: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 $(FACTION_FLAG) \
	  --all-units $(UI_FLAG)

# The same match with the first SECONDS already played out, so you arrive at a base rather
# than at two commanders on empty ground. 60 is about when the factory is up; 320 is just
# before the attack wave leaves.
play-from: build check-fa
	@echo
	@echo '  You are army 0, joining at $(SECONDS)s. WASD pans, right-click orders.'
	@echo
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies $(ARMIES) $(ALLIANCE_FLAG) $(FACTION_FLAG) \
	  $(FAF_AI_FLAG) $(VISION_FLAG) $(UI_FLAG) --play $(SECONDS)

# Watch instead of play: no army is yours, so nothing is selectable and every side is scripted.
# Useful for seeing what the opponent actually does.
watch: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --observer --armies $(ARMIES) \
	  $(ALLIANCE_FLAG) $(FACTION_FLAG) $(FAF_AI_FLAG) --play $(SECONDS)

# --- Bots playing each other ------------------------------------------------
#
# `make ai-play` prints the sandbox report — what loaded, what failed and why, what the corpus
# called — and then requests FAF opponents in a bots-vs-bots match with nobody driving. It starts
# live at tick zero: pre-running and then opening a window creates a fresh MatchRunner and would
# reset the brains while keeping the progressed scene. The terminal shows both integration state
# and the decisions driving the match.
#
# The whole output is meant to be PASTED. That is why the report is one block with its own
# banner, why failures are deduplicated to distinct causes, and why module loading is traced
# line by line: the failure being chased is often a hang, and a summary printed at the end never
# arrives.
AI_SECONDS ?= 400

check-ai:
	@test -d vendor/ai/faf || { echo 'No FAF AI corpus at vendor/ai/faf — run `make ai`.'; exit 1; }

ai-play: build check-fa check-ai
	@echo
	@echo "  Bots vs bots on $$(basename "$(FA_MAP)"), $(ARMIES) armies, live from tick zero."
	@echo '  The FAF sandbox report prints first — paste the whole block when reporting an issue.'
	@echo
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --ai-debug --ai-faf --ai-log \
	  --skirmish --observer --armies $(ARMIES) $(ALLIANCE_FLAG) $(FACTION_FLAG)

# --- The demo: a 4v4 of FAF brains, watched live -------------------------------
#
# Eight seats on the map (SCMP_009 declares eight), split into two alliances by seat parity —
# `--alliances 2` assigns `index % 2`, so armies 0,2,4,6 face 1,3,5,7 — every seat a FAF brain
# on one personality (`tech` by default), factions drawn at random for each run, and nobody
# driving: observer mode shows no fog, so the camera is free to follow the fighting. Live from
# tick zero at wall-clock speed — the headed loop paces the sim to real time — which is what
# a screen recording should show. Record with macOS's recorder (Shift-Cmd-5) over the window;
# `FULLSCREEN=1` takes the display's native size. The AI narration stays off the console so
# the terminal is quiet beside the recording.
#
# Knobs: `make demo DEMO_PERSONALITY=adaptive`, `DEMO_ARMIES=4 DEMO_ALLIANCES=2` for a 2v2,
# `DEMO_SEED=7` to repeat one faction draw, `FACTIONS=uef,cybran` to skip the draw entirely.
DEMO_ARMIES      ?= 8
DEMO_ALLIANCES   ?= 2
DEMO_PERSONALITY ?= tech
DEMO_SEED        ?=
FULLSCREEN       ?=
FULLSCREEN_FLAG   = $(if $(FULLSCREEN),--fullscreen,)
# One faction name per seat, drawn uniformly from the four; a seed makes the draw repeatable.
DEMO_FACTIONS     = $(if $(FACTIONS),$(FACTIONS),$$(mise exec -- python3 -c 'import random; \
  random.seed($(if $(DEMO_SEED),$(DEMO_SEED),None)); \
  print(",".join(random.choice(["uef", "aeon", "cybran", "seraphim"]) for _ in range($(DEMO_ARMIES))))'))

demo: build check-fa check-ai
	@factions="$(DEMO_FACTIONS)"; \
	echo; \
	echo "  Demo: $(DEMO_ARMIES) FAF '$(DEMO_PERSONALITY)' brains in $(DEMO_ALLIANCES) alliances on $$(basename "$(FA_MAP)")."; \
	echo "  Factions by seat: $$factions (even seats vs odd seats). Observer camera: WASD pans, wheel zooms."; \
	echo; \
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --observer --armies $(DEMO_ARMIES) \
	  --alliances $(DEMO_ALLIANCES) --factions "$$factions" --ai-personality $(DEMO_PERSONALITY) \
	  $(FULLSCREEN_FLAG) $(VISION_FLAG) $(UI_FLAG) $(LOG_FLAGS) $(DEMO_EXTRA)

# The same report with no match afterwards, for a fast loop while fixing a binding. Runs the
# test binary rather than the game because it needs no map, no drive and no window.
ai-report: build check-ai
	./$(BUILD)/rm_tests '[faf]'

# The measuring half of "is the AI integrated": a headless skirmish with the FAF sandbox
# pumped beside it, closed by the sanity report — what the armies BUILT (by blueprint,
# counted), which ENGINE BINDINGS the corpus called, and which of the CORPUS'S OWN functions
# ran and how often. This target always seats FAF opponents; otherwise the opponent bridge's
# missing-method and condition-error ledgers stay empty. Deterministic, so the numbers are
# comparable run to run: change an adapter, run this again, diff the report. The tiny screenshot
# is how the pre-run exits without opening a window.
ai-sanity: build check-fa check-ai
	@echo
	@echo "  Headless sanity: $(ARMIES) armies on $$(basename "$(FA_MAP)"), $(AI_SECONDS)s, profiler on."
	@echo
	@output="$$( $(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --observer --armies $(ARMIES) \
	  $(ALLIANCE_FLAG) $(FACTION_FLAG) --ai-faf $(if $(FAF),--ai-log,) \
	  --play $(AI_SECONDS) --ai-sanity \
	  --screenshot /tmp/rm-ai-sanity.png 320 180 2>&1 )" || { printf '%s\n' "$$output" | tail -80; exit 1; }; \
	  printf '%s\n' "$$output" | tail -80; \
	  if printf '%s\n' "$$output" | grep -Fq 'instruction budget exhausted'; then \
	    echo 'AI sanity failed: instruction budget exhausted' >&2; exit 1; \
	  fi; \
	  echo 'AI sanity: no instruction-budget overruns'

# Offline AI matrix: slow headless personality x faction 1v1s, one JSON per run.
#
# NOT a test — a manual harness for long-term comparison. Six runs by default (mirrors
# plus one game per cross pair of easy/turtle/tech, all UEF-vs-UEF on SCMP_009), each up
# to an hour of sim at headless speed. The console keeps a live scoreboard — sim clock,
# both armies' standing units and income, the front line, the latest attack wave, and two
# rosters (what walks, what was built) dearest unit first with a count per side — and
# closes with one card per run and a results grid; the binary's full narration goes to
# each run's `stdout.log` instead of the terminal. Knobs pass through:
# `make ai-matrix PERSONALITIES=easy,tech MATRIX_FACTIONS=uef,cybran MATRIX_SECONDS=1800`.
PERSONALITIES ?= easy,turtle,tech
MATRIX_FACTIONS ?= uef,uef
MATRIX_SECONDS ?= 3600
# Wall seconds between progress reports. Headless play runs roughly a hundred times real
# time, so five wall seconds is about eight sim minutes a report.
MATRIX_INTERVAL ?= 5
# Name the job dir under build/ai-matrix; empty takes `matrix-<timestamp>`.
MATRIX_NAME ?=
# Each run's last frame, as LOGICAL points times a backing scale — the same contract a
# Retina window gives the renderer, so the interface lays out for a 1920x1080 screen and
# rasterises at 2x. The default is 4K (3840x2160). `MATRIX_SHOT=1280 720` is 1440p,
# `MATRIX_SHOT=1350 760` is 2.7K, `MATRIX_SHOT_BACKING=1` turns the doubling off.
# A 4K frame is a few megabytes, so a six-run job leaves tens of them under build/.
MATRIX_SHOT ?= 1920 1080
MATRIX_SHOT_BACKING ?= 2
# Pictures of the fighting, on top of that last frame: the busiest moments of dying, each
# one a REPLAY of the match stopped there with the camera on the battle. The sim is
# deterministic, so a replay is the same match — but it is a whole extra match per
# picture, so five frames make a job several times slower. `MATRIX_ACTION_SHOTS=0` off.
MATRIX_ACTION_SHOTS ?= 5
MATRIX_ARGS = --personalities $(PERSONALITIES) --factions $(MATRIX_FACTIONS)
ai-matrix: build check-fa check-ai
	mise exec -- python3 tools/ai_matrix.py $(MATRIX_ARGS) --seconds $(MATRIX_SECONDS) \
	  --interval $(MATRIX_INTERVAL) --shot-size $(MATRIX_SHOT) \
	  --shot-backing $(MATRIX_SHOT_BACKING) --action-shots $(MATRIX_ACTION_SHOTS) \
	  $(if $(MATRIX_NAME),--name $(MATRIX_NAME),) $(MATRIX_EXTRA)

# The cards and the grid of a job that already ran — no build, no map, no play. Pass the
# job dir's name: `make ai-matrix-report MATRIX_REPORT=matrix-20260910-142724`. The
# personality list must match the one that job played, since it names the grid's axes.
ai-matrix-report:
	@test -n "$(MATRIX_REPORT)" || { echo 'Pass MATRIX_REPORT=<job dir under build/ai-matrix>.'; \
	  echo 'Jobs present:'; ls -1 $(BUILD)/ai-matrix 2>/dev/null | sed 's/^/  /' || true; exit 1; }
	mise exec -- python3 tools/ai_matrix.py $(MATRIX_ARGS) --report $(MATRIX_REPORT)

# The default playable duel: army 0 is the human, army 1 runs FAF's AI, and the responsive HUD
# chooses its profile from the logical window size. Use `play` for other army counts and knobs.
skirmish: build check-fa check-ai
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --ai-faf $(FACTION_FLAG) $(VISION_FLAG) $(UI_FLAG) $(LOG_FLAGS)

# The same, fought. `--march` sends everything at one point and pre-runs the sim, so the
# result is the same every run — which is what makes a screenshot of it worth comparing.
battle: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --march $(MARCH) $(SECONDS)

# --- Determinism -------------------------------------------------------------
#
# The refactor gate. `docs/golden-p1.log` is a per-tick fingerprint of one whole match —
# 7000 ticks from spawn through the decided match, covering movement, collisions, targeting,
# firing, projectiles, damage, deaths, defeats, economy, construction and the spawning of
# what gets built. `make verify` says whether the code still plays that match.
#
# WHY IT EXISTS: PLAN2.md's P1 changes how units are stored and identified, which touches
# every sim pass. Without this the only way to know a refactor changed behaviour was to
# play the game and squint. With it, a step either reports MATCH or names the tick it
# broke — which is the difference between a phase you can do in steps and one you cannot.
#
# `golden` re-records it. Only run that when the change was MEANT to alter the match, and
# say so in the commit: re-baselining silently is how a gate stops being one.
GOLDEN      ?= docs/golden-p1.log
# SCMP_009: team 1 wins at 608.8 s. Keep the 700 s window for the
# post-victory state too; a stalemate must never become the reference.
GOLDEN_SECS ?= 700
# A screenshot is how the app stays headless — without one it opens a window and waits.
# Small and thrown away; the run is here for the hashes, not the picture.
GOLDEN_SHOT ?= $(if $(TMPDIR),$(TMPDIR),/tmp)/rm-golden.png
GOLDEN_RUN   = "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --play $(GOLDEN_SECS) \
               --screenshot $(GOLDEN_SHOT) 320 240

verify: build check-fa
	@$(BIN) $(GOLDEN_RUN) --check-hash-log "$(GOLDEN)" >"$(BUILD)/verify.log"
	@awk '/^determinism:/ {print} /^determinism: MATCH / {ok=1} END {exit !ok}' "$(BUILD)/verify.log"

golden: build check-fa
	@set -eu; out=$$(mktemp -d "$(BUILD)/golden.XXXXXX"); \
	  echo "Golden evidence: $$out"; \
	  $(BIN) $(GOLDEN_RUN) --hash-log "$$out/live.hash" --command-log "$$out/orders" >"$$out/live.log"; \
	  grep -E '^combat: [1-9][0-9]* shots fired' "$$out/live.log" && \
	    grep -E ' team [0-9]+ WINS$$' "$$out/live.log" || \
	    { echo 'Refusing a golden without combat and victory' >&2; exit 1; }; \
	  $(BIN) $(GOLDEN_RUN) --replay-commands "$$out/orders" --check-hash-log "$$out/live.hash" >"$$out/replay.log"; \
	  grep '^determinism: MATCH ' "$$out/replay.log"; \
	  mv "$$out/live.hash" "$(GOLDEN)"

# Milestone 20's match: a duel against the scripted opponent, played from spawn.
# Deterministic, so SECONDS picks the stage of the SAME match: 12 the first
# extractor, 60 the base, 68 the first tank, 432 the attack, 594 the banner.
match: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --play $(SECONDS)

# --- Screenshots -------------------------------------------------------------
#
# Headless, so they work whichever Space is in front — the reason `--screenshot` exists.

shot-fa: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --march $(MARCH) $(SECONDS) $(SELECT_FLAG) \
	  --screenshot $(SHOT) $(SHOT_SIZE)

# The interface, captured: a commander selected, so the build panel and the minimap are both in
# frame. The one command that shows what `core/ui/BuildPanel.hpp` actually renders.
shot-ui: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --play $(SECONDS) --select 1 \
	  --screenshot $(SHOT) $(SHOT_SIZE)
	@echo "  wrote $(SHOT)"

# Every unit and building with a wiki build-button icon, rendered headless and
# compared beside it — docs/unit-render-acceptance.md has the rig and verdicts.
unit-icons: build
	mise exec -- python3 tools/render_units.py

# The same, for an ENGINEER — the unit a player actually selects to build something.
#
# `--units` is how one reaches a match at all: `data/opening.lua` builds four structures and
# then tanks, so nothing in a scripted match ever produces an engineer. The crowd spawns before
# the armies do and is adopted by the seated player once there is one (`adoptOwnerlessUnits`),
# which is what makes it selectable rather than scenery.
shot-engineer: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --units $(FA_ENGINEER) 4 \
	  --play $(SECONDS) --select-type UEL0105 --look $(MARCH) 400 --screenshot $(SHOT) $(SHOT_SIZE)
	@echo "  wrote $(SHOT)"

# A unit trial: the named blueprint for you at the middle, a crowd of enemy T1
# scouts and engineers a gap away, commanders untouched in their corners. The
# window STAYS OPEN — this is a playable stage, not a capture: the trial unit
# comes preselected, the camera starts on the middle, and you drive. The binary
# prints the exact middle it used, so point TRIAL_LOOK there on other maps.
#
#   make trial TRIAL=UEL0303 TRIAL_N=2 TRIAL_FOES=6 TRIAL_GAP=120
# Negative gaps stage the crowd the other way (west), for mirror checks.
# Each firing event logs rig-vs-launch angular error in degrees (red on a terminal).
# SECONDS applies to trial-shot; interactive trial stays open until you close it.
TRIAL ?= UEL0303
TRIAL_N ?= 2
TRIAL_FOES ?= 6
TRIAL_GAP ?= 120
TRIAL_LOOK ?= 4096 4096 300
trial: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --trial $(TRIAL) \
	  --trial-count $(TRIAL_N) --trial-foes $(TRIAL_FOES) --trial-gap $(TRIAL_GAP) \
	  --select-type $(TRIAL) --look $(TRIAL_LOOK)

# The same stage as a capture: plays SECONDS scripted, then screenshots. For
# checking a unit hands-off, or when the interactive window misbehaves.
#
#   make trial-shot TRIAL=UEL0303 SECONDS=20 SHOT=/tmp/trial.png
trial-shot: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --trial $(TRIAL) \
	  --trial-count $(TRIAL_N) --trial-foes $(TRIAL_FOES) --trial-gap $(TRIAL_GAP) \
	  --play $(SECONDS) --select-type $(TRIAL) --look $(TRIAL_LOOK) --screenshot $(SHOT) $(SHOT_SIZE)
	@echo "  wrote $(SHOT)"

# Uses the existing binary so the same check can inspect different builds.
# Keep the previous binary's captures outside the directory regenerated below.
BATTLE_BASELINE ?= $(BUILD)/presentation-baseline
.PHONY: compare-battles
compare-battles:
	mise exec -- python3 tools/compare_battles.py "$(BATTLE_BASELINE)" \
	    "$(BUILD)/battle-captures" "$(BUILD)/battle-diffs"

.PHONY: battle-sequences
battle-sequences: check-fa
	mise exec -- python3 tools/capture_sequence.py "$(BIN)" "$(FA_MAP)" \
	    "$(FA_ROOT)/gamedata" "$(BUILD)/battle-sequences" $(SEQUENCE_OPTIONS)

.PHONY: check-motion
check-motion: battle-sequences
	mise exec -- python3 tools/check_motion.py "$(BUILD)/battle-sequences"

test-battle-captures: check-fa
	mise exec -- python3 tools/capture_battles.py "$(BIN)" "$(FA_MAP)" \
	  "$(FA_ROOT)/gamedata" "$(BUILD)/battle-captures"

# Moments of ONE battle, captured. The match is deterministic, so re-running to a later
# second is scrubbing the same fight forward — which is what makes this retry-friendly by
# construction: tweak the AI, run the same command, compare the same moments. LOOK aims the
# camera (X Z RADIUS, world elmos); empty frames the whole map.
#
#   make battle-shots ARMIES=8 ALLIANCES=2 SHOT_TIMES="300 600 900" LOOK="4096 4096 600"
SHOT_TIMES ?= 300 600 900 1200
SHOT_DIR   ?= /tmp/rm-battle
LOOK       ?=
LOOK_FLAG   = $(if $(LOOK),--look $(LOOK),)
battle-shots: build check-fa
	@mkdir -p $(SHOT_DIR)
	@for t in $(SHOT_TIMES); do \
	  echo "=== $$t s ==="; \
	  $(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --observer --armies $(ARMIES) \
	    $(ALLIANCE_FLAG) $(FACTION_FLAG) $(FAF_AI_FLAG) --play $$t $(LOOK_FLAG) \
	    --screenshot $(SHOT_DIR)/battle-$$t.png $(SHOT_SIZE) | tail -1; \
	done
	@echo 'wrote $(SHOT_DIR)/battle-<seconds>.png'

shot-bar: build check-bar
	$(BIN) "$(BAR_MAP)" --units "$(BAR_UNIT)" $(UNITS) --march $(MARCH) $(SECONDS) --focus \
	  --screenshot $(SHOT) $(SHOT_SIZE)

# --- Benchmarks --------------------------------------------------------------
#
# `--bench-offscreen` is the comparable number: the windowed `--bench` is vsync-limited and
# only useful for eyeballing GPU milliseconds. Note the README's warning — alternate
# configurations rather than running all of A then all of B, because a batch drifts as the GPU
# warms.
FRAMES ?= 2060

bench: build check-bar
	$(BIN) "$(BAR_MAP)" --bench-offscreen $(FRAMES) docs/bench.csv

# SCMP_009 trial centre, shielded heavy vehicles (16 per side requested).
# 96 frames leaves 36 measured frames after the renderer's 60-frame warmup.
bench-battle: check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 2 --observer --mute \
	  --trial UEL0401 --trial-count 16 --trial-foes 16 --trial-gap 150 \
	  --play 0.6 --look 4120 4080 460 --bench-offscreen 96 "$(BUILD)/battle.csv" \
	  --bench-size 960 540 --bench-gather

# Live 4v4 with the HUD and real simulation; not the offscreen static upload.
.PHONY: bench-4v4
# Keep the sampled interval within the initial high-population battle.
bench-4v4: FRAMES = 240
bench-4v4: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --skirmish --armies 8 --alliances 2 \
	  --observer --factions aeon --stress-4v4 --look 4096 4096 950 --mute \
	  --window 1600 900 --bench $(FRAMES) "$(BUILD)/4v4.csv"

bench-fa: build check-fa
	$(BIN) "$(FA_MAP)" $(FA_FLAGS) --bench-offscreen $(FRAMES) docs/bench-fa.csv

bench-gl:
	tools/bench_recoil_gl.sh docs/bench-recoil-gl.csv

clean:
	rm -rf $(BUILD)
