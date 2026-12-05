#pragma once

// One sanity contract per shipped unit — one TEST CASE per unit FILE.
//
// WHY A FILE PER UNIT. `tests/test_unit_behaviors.cpp` runs the whole corpus as
// one DYNAMIC_SECTION loop inside the fast suite: cheap to gate every change,
// but a failure names a section, not a unit, and the contracts there share one
// flat tick budget across all 568 blueprints. This matrix is the SLOW suite —
// `make test` excludes its label and `make test-sanity` runs it alone — so it
// can afford per-unit test cases (every blueprint its own name and failure
// isolation in the report) and budgets DERIVED from each weapon's own numbers.
//
// The contract itself lives in `UnitSanity.cpp` and compiles once; every
// generated `tests/sanity/<ID>.cpp` is a few lines that instantiate it.
// Regenerate the corpus files with `tools/gen_unit_sanity.py` — never hand-edit
// a generated file.

#include <catch2/catch_test_macros.hpp>

namespace rm::sanity {

/// Run both contracts against `<corpus>/<unitId>/<unitId>_unit.bp` — the corpus
/// root is `$RM_UNIT_CORPUS`, else `$HOME/projects/llm/input/faf/units`:
///
///   SHOOT.  Every layer a gun of this unit reaches: a synthetic prey built
///           from the weapon's own TargetPriorities/TargetRestrict contract
///           DIES to it, within a budget derived from the weapon's damage and
///           rate of fire. Every layer no gun reaches: the prey stands
///           untouched and the unit stays silent.
///   TURRET. The unit's first slewable turret gun: the mount slews to a
///           bearing inside its authored traverse BEFORE the first firing
///           event, and parks at its traverse stop — silent — at a bearing
///           the traverse cannot reach.
///
/// Skips (does not fail) when the blueprint corpus is not mounted; fails when
/// a file the generator itself read from the corpus will not parse.
void runUnit(const char* unitId);

} // namespace rm::sanity

#define RM_UNIT_SANITY_CASE(ID)                                       \
    TEST_CASE("unit sanity: " ID, "[corpus][sanity][unit]") {         \
        rm::sanity::runUnit(ID);                                      \
    }