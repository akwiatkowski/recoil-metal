#!/usr/bin/env python3
"""Compare two capture_battles.py directories, one firing lane at a time.

Write report.json and 4x amplified absolute RGB differences to OUTPUT.
Exit 0 for a match, 1 for visual changes, 2 for invalid captures or arguments.
"""
from __future__ import annotations

import argparse
import json
import sys
from itertools import product
from pathlib import Path

from PIL import Image, ImageChops, ImageStat

from capture_battles import FOLLOW_THROUGH, HEIGHT, OPENING, TRIALS, WIDTH, changed, check_subject

# Same crop as capture_battles: no clock, minimap or animated water.
LANE = (0, HEIGHT // 2 - 130, WIDTH, HEIGHT // 2 + 130)
VIEWS = tuple(product(("east", "west"), (OPENING, FOLLOW_THROUGH)))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("current", type=Path)
    parser.add_argument("output", type=Path)
    # Like capture_battles.changed, catch a thin bolt but tolerate isolated noisy texels.
    parser.add_argument("--min-delta", type=int, default=24,
                        help="count pixels changing by this much in any RGB channel")
    parser.add_argument("--max-changed-pixels", type=int, default=23, help="allowed count per lane")
    parser.add_argument("--max-mae", type=float, default=1.0, help="allowed mean absolute RGB error per lane (0-255)")
    args = parser.parse_args(argv)
    if not 1 <= args.min_delta <= 255 or args.max_changed_pixels < 0 or not 0 <= args.max_mae <= 255:
        parser.error("require min-delta in 1..255, nonnegative max-changed-pixels and max-mae in 0..255")
    if args.output.resolve() in (args.baseline.resolve(), args.current.resolve()):
        parser.error("use a separate output directory")

    args.output.mkdir(parents=True, exist_ok=True)
    report = args.output / "report.json"
    report.unlink(missing_ok=True)
    errors = []
    pairs = []
    for unit in TRIALS:
        baseline = read_unit(args.baseline, unit, errors)
        current = read_unit(args.current, unit, errors)
        for side, seconds in VIEWS:
            name = f"{unit}-{side}-{seconds}s"
            diff = args.output / f"{name}-diff.png"
            view = (side, seconds)
            if view not in baseline or view not in current:
                diff.unlink(missing_ok=True)
                continue
            delta = ImageChops.difference(baseline[view], current[view])
            red, green, blue = delta.split()
            peak = ImageChops.lighter(ImageChops.lighter(red, green), blue)
            count = sum(peak.histogram()[args.min_delta:])
            mae = sum(ImageStat.Stat(delta).mean) / 3
            passed = count <= args.max_changed_pixels and mae <= args.max_mae
            delta.point(lambda value: value * 4).save(diff)
            pairs.append({"capture": f"{name}.png", "diff": diff.name, "changed_pixels": count,
                          "mae": mae, "passed": passed})
            print(f"{'PASS' if passed else 'FAIL'} {name}: {count} changed pixels, RGB MAE {mae:.5f}")

    failed = sum(not pair["passed"] for pair in pairs)
    status = "regression" if failed else "match"
    if errors:
        status = "invalid"
    report.write_text(json.dumps({
        "baseline": str(args.baseline), "current": str(args.current), "lane": LANE,
        "min_delta": args.min_delta, "max_changed_pixels": args.max_changed_pixels, "max_mae": args.max_mae,
        "status": status, "errors": errors, "pairs": pairs,
    }, indent=2) + "\n")
    for error in errors:
        print(error, file=sys.stderr)
    print(f"{status}: {failed}/{len(pairs)} pairs over threshold; see {report}")
    return 2 if errors else int(bool(failed))


def read_unit(directory: Path, unit: str, errors: list[str]) -> dict[tuple[str, float], Image.Image]:
    frames = {}
    for side, seconds in VIEWS:
        path = directory / f"{unit}-{side}-{seconds}s.png"
        try:
            with Image.open(path, formats=["PNG"]) as image:
                if image.size != (WIDTH, HEIGHT):
                    raise ValueError(f"wrong size: {image.size}")
                if image.mode != "RGB" or "transparency" in image.info:
                    raise ValueError(f"expected an opaque RGB screenshot, got {image.mode}")
                lane = image.crop(LANE)
            # Keep decoded frames for the diff even when the subject has disappeared.
            frames[side, seconds] = lane
            check_subject(lane)
            if seconds == FOLLOW_THROUGH and (side, OPENING) in frames:
                if not changed(frames[side, OPENING], lane):
                    raise ValueError("frozen battle")
            if side == "west" and ("east", seconds) in frames:
                if not changed(frames["east", seconds], lane):
                    raise ValueError("identical east and west views")
        except (OSError, ValueError, Image.DecompressionBombError) as error:
            errors.append(f"{path}: {error}")
    return frames


if __name__ == "__main__":
    sys.exit(main())
