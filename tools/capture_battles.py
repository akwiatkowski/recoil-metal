#!/usr/bin/env python3
"""Run `make test-battle-captures` with a built renderer and Pillow.

Each contact-sheet row is the opening volley and follow-through, east then west.
The camera stays fixed; only the units rotate, not the terrain or lighting.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageChops

import hud_contact_sheet

# SCMP_009's start centroid. Yaw puts the trial's (1, 0.6) axis across the screen.
WIDTH, HEIGHT = 1280, 720
TRIALS = {
    "UEL0201": 116,  # single turret, both ends of the shot
    "UEL0303": 42,   # close view of the two plasma arms
    "URL0402": 130,  # experimental with independent laser turrets
}
OPENING, FOLLOW_THROUGH = 0.1, 0.6
MAX_ERROR_DEG = 4.0
# At 720p clear hulls cover >150 blue pixels. Shield glare also beats red
# by 36, but never beats green by 12 in the washed-out centre.
MIN_HULL_PIXELS = 40
MIN_BLUE_OVER_RED = 36
MIN_BLUE_OVER_GREEN = 12
MIN_CONTRAST = 32


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("map", type=Path)
    parser.add_argument("gamedata", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.map.stem.upper() != "SCMP_009":
        parser.error("the fixed cameras require SCMP_009")
    if not args.binary.is_file():
        parser.error(f"build {args.binary} first")
    args.output.mkdir(parents=True, exist_ok=True)
    sheet = args.output / "contact-sheet.jpg"
    sheet.unlink(missing_ok=True)
    command = [str(args.binary.resolve()), str(args.map), "--gamedata", str(args.gamedata),
               "--skirmish", "--observer", "--armies", "2", "--factions", "uef,aeon",
               "--mute", "--no-interpolate", "--tick-rate", "10", "--log-level", "info",
               "--trial-count", "1", "--trial-foes", "1", "--camera", "36", "-31"]
    images = []
    failures = []
    for unit, distance in TRIALS.items():
        frames = {}
        for side, gap in (("east", 90), ("west", -90)):
            for seconds in (OPENING, FOLLOW_THROUGH):
                png = args.output / f"{unit}-{side}-{seconds}s.png"
                log = png.with_suffix(".log")
                png.unlink(missing_ok=True)
                trial = ["--trial", unit, "--trial-gap", str(gap), "--play", str(seconds),
                         "--look", "4120", "4080", str(distance),
                         "--screenshot", str(png), str(WIDTH), str(HEIGHT)]
                try:
                    world = capture(command + trial, png, log)
                    images.append(str(png))
                    frames[side, seconds] = world
                    aim = check_alignment(log.read_text(), unit, seconds)
                    hull_pixels = check_subject(world)
                    print(f"{png.stem}: {hull_pixels} hull pixels, {aim}", flush=True)
                except (OSError, ValueError, subprocess.SubprocessError) as error:
                    failures.append(f"{png.stem}: {error} (see {log})")
        for (side, seconds), frame in frames.items():
            if seconds == FOLLOW_THROUGH and (side, OPENING) in frames:
                if not changed(frames[side, OPENING], frame):
                    failures.append(f"{unit} {side}: frozen battle")
            if side == "west" and ("east", seconds) in frames:
                if not changed(frames["east", seconds], frame):
                    failures.append(f"{unit} {seconds}s: identical east and west views")

    if images:
        hud_contact_sheet.main(["hud_contact_sheet.py", str(sheet), "512", *images])
    for failure in failures:
        print(failure, file=sys.stderr)
    return int(bool(failures))


def capture(command: list[str], png: Path, log: Path) -> Image.Image:
    with log.open("w") as output:
        subprocess.run(command, stdout=output, stderr=subprocess.STDOUT, check=True, timeout=60)
    with Image.open(png, formats=["PNG"]) as image:
        if image.size != (WIDTH, HEIGHT):
            raise ValueError(f"wrong size: {image.size}")
        # Keep the firing lane, excluding water, minimap and clock that can animate alone.
        return image.crop((0, HEIGHT // 2 - 130, WIDTH, HEIGHT // 2 + 130)).convert("RGB")


def check_subject(world: Image.Image) -> int:
    # Army zero's blue hull, below its health bar. Terrain alone isn't a battle.
    x, y = world.width // 2, world.height // 2
    centre = world.crop((x - 40, y - 24, x + 40, y + 16))
    darkest, brightest = centre.convert("L").getextrema()
    pixels = centre.load()
    hull_pixels = 0
    for row in range(centre.height):
        for column in range(centre.width):
            red, green, blue = pixels[column, row]
            if blue - red >= MIN_BLUE_OVER_RED and blue - green >= MIN_BLUE_OVER_GREEN:
                hull_pixels += 1
    contrast = brightest - darkest
    if contrast < MIN_CONTRAST or hull_pixels < MIN_HULL_PIXELS:
        raise ValueError(f"no visible trial hull: {hull_pixels} blue pixels, contrast {contrast}")
    return hull_pixels


def check_alignment(log: str, unit: str, seconds: float) -> str:
    if f"trial: 1 {unit} for army 0, 3 foes for army 1 at (4120, 4080)" not in log:
        raise ValueError("trial not staged at the expected location")
    if not re.search(r"units: [1-9]\d* instance\(s\) drawn", log):
        raise ValueError("no units drawn")
    # Only the trial unit counts: the scouts can return fire even if its turret is stuck.
    shots = re.findall(rf"\[trial-aim\] unit=\d+:\d+ weapon={unit}:(\S+) .*?error_deg=(\S+)([^\n]*)", log)
    errors = []
    for weapon, degrees, details in shots:
        # A fixed launcher has no physical slew axis. Both lasers must be measured.
        if degrees == "unavailable":
            if " reason=fixed " in details:
                continue
            raise ValueError(f"{weapon}: missing bore or launch direction")
        error = float(degrees)
        if not 0 <= error <= MAX_ERROR_DEG:
            raise ValueError(f"{weapon}: rig vs launch {degrees} deg exceeds {MAX_ERROR_DEG}")
        errors.append(error)
    if seconds == FOLLOW_THROUGH:
        if unit == "URL0402":
            weapons = {weapon for weapon, degrees, _ in shots if degrees != "unavailable"}
            if not {"LeftLaserTurret", "RightLaserTurret"} <= weapons:
                raise ValueError("missing left or right laser fire")
        elif not errors:
            raise ValueError("no measurable shot from the trial gun")
    peak = f"{max(errors):.3f} deg" if errors else "unavailable"
    return f"{len(shots)} shots, peak rig vs launch: {peak}"


def changed(first: Image.Image, second: Image.Image) -> bool:
    # Reject isolated texel noise without requiring a broad change from a thin bolt.
    difference = ImageChops.difference(first, second).convert("L")
    return sum(difference.histogram()[24:]) >= 24


if __name__ == "__main__":
    sys.exit(main())
