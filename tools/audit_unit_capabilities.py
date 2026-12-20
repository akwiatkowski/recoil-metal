#!/usr/bin/env python3
"""Write the stock FA blueprint inventory to stdout as CSV; never execute Lua."""

from __future__ import annotations

import csv
import os
import re
import sys
from collections import defaultdict, deque
from pathlib import Path
from zipfile import ZipFile


# These stock tables have flat, single-quoted lists or literal boolean fields.
# Do not read the nested, top-level Abilities.TargetLocation as Display.Abilities.
def table(source: str, key: str) -> str:
    match = re.search(rf"(?m)^ +{key} = \{{([^{{}}]*)\}}", source)
    return match[1] if match else ""


def strings(source: str, key: str) -> list[str]:
    return re.findall(r"'([^']+)'", table(source, key))


def enabled(source: str, key: str) -> str:
    return " ".join(re.findall(r"RULE\w+_(\w+) = true", table(source, key)))


def enhancements(source: str) -> str:
    block = re.search(r"(?ms)^    Enhancements = \{(.*?)^    \}", source)
    if not block:
        return ""
    names = re.findall(r"(?m)^        (\w+) = \{", block[1])
    return " ".join(name for name in names if name != "Slots" and not name.endswith("Remove"))


def main() -> None:
    path = Path(os.environ["RM_FA_ROOT"]) / "gamedata/units.scd"
    sources = {}
    with ZipFile(path) as archive:
        for name in archive.namelist():
            if name.endswith("_unit.bp"):
                unit = Path(name).parent.name.upper()
                text = archive.read(name).decode("latin-1")
                sources[unit] = re.sub(r"(?m)^[ \t]*(?:#|--).*", "", text)

    categories = {unit: set(strings(bp, "Categories")) for unit, bp in sources.items()}
    by_tag: dict[str, set[str]] = defaultdict(set)
    for unit, tags in categories.items():
        for tag in tags:
            by_tag[tag].add(unit)

    options = {}
    for unit, bp in sources.items():
        terms = strings(bp, "BuildableCategory")
        assert set(re.findall(r"BuildableCategoryAdds = '([^']+)'", bp)).issubset(terms)
        if not terms:
            continue
        products = set()
        for term in terms:
            if term.islower():
                products.add(term.upper())  # literal upgrade or egg ID
            else:
                products.update(set.intersection(*(by_tag[tag] for tag in term.split())))
        options[unit] = products

    # One shortest witness per ID. An ACU's advanced options are potential,
    # not initially unlocked; the stock enhancement additions repeat its terms.
    starts = sorted(by_tag["COMMAND"])
    via = dict.fromkeys(starts, "")
    pending = deque(starts)
    while pending:
        builder = pending.popleft()
        for unit in sorted(options.get(builder, ())):
            if unit not in via:
                via[unit] = builder
                pending.append(unit)

    assert len(sources) == 568 and len(options) == 105 and via.keys() <= sources.keys()
    assert {unit for unit in options if not options[unit]} == {"URL0111"}
    assert via["URB4207"] == "URB4206" and "UEB5103" not in via  # commented-out tag

    rows = csv.writer(sys.stdout)
    rows.writerow(["id", "scope", "via", "tier", "kind", "role", "commands", "toggles",
                   "abilities", "weapons", "enhancements", "upgrades_to", "categories"])
    for unit in sorted(sources):
        bp = sources[unit]
        tags = categories[unit]
        scope = "product" if unit in via else "outside"
        tier = tags & {"TECH1", "TECH2", "TECH3", "EXPERIMENTAL", "COMMAND"}
        kind = "STRUCTURE" if "STRUCTURE" in tags else " ".join(sorted(tags & {"LAND", "AIR", "NAVAL"}))
        description = re.search(r"(?m)^    Description = '([^']*)'", bp)
        role = description[1].split(">")[-1] if description else ""
        abilities = re.findall(r"<LOC ability_(\w+)>", table(bp, "Abilities"))
        weapons = re.findall(r"(?m)^            Label = '(\w+)'", bp)
        upgrades = re.findall(r"(?m)^        UpgradesTo = '(\w+)'", bp)
        rows.writerow([unit, "start" if unit in starts else scope, via.get(unit, ""),
                       " ".join(sorted(tier)), kind, role, enabled(bp, "CommandCaps"),
                       enabled(bp, "ToggleCaps"), " ".join(abilities), " ".join(weapons),
                       enhancements(bp), " ".join(upgrades).upper(), " ".join(sorted(tags))])


if __name__ == "__main__":
    main()
