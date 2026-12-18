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
# At 720p the smallest unobscured hull covers >150 blue pixels. The Gauss
# flash and an incoming plasma hit can hide the entire hull for one sample.
MIN_HULL_PIXELS = 40
MIN_BLUE_EXCESS = 36
MIN_CONTRAST = 32
# SCMP_009 trial: clear hulls have at most one pixel this bright in the
# central patch, while the two occluding flashes cover over 1,000 pixels.
FLASH_LUMA = 210
MIN_FLASH_PIXELS = 500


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
            hull_seen = False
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
                    visible = check_subject(world)
                    hull_seen |= visible
                    subject = "hull" if visible else "flash obscures hull"
                    print(f"{png.stem}: {subject}, {aim}", flush=True)
                except (OSError, ValueError, subprocess.SubprocessError) as error:
                    failures.append(f"{png.stem}: {error} (see {log})")
            if not hull_seen:
                failures.append(f"{unit} {side}: no unobscured trial unit in the sequence")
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


def check_subject(world: Image.Image) -> bool:
    # Army zero's blue hull, below its health bar. Terrain alone isn't a battle.
    x, y = world.width // 2, world.height // 2
    centre = world.crop((x - 40, y - 24, x + 40, y + 16))
    darkest, brightest = centre.convert("L").getextrema()
    blue = ImageChops.subtract(centre.getchannel("B"), centre.getchannel("R"))
    if brightest - darkest >= MIN_CONTRAST and sum(blue.histogram()[MIN_BLUE_EXCESS:]) >= MIN_HULL_PIXELS:
        return True
    # A flash can wash out the centre, but not the surrounding firing lane.
    low, high = world.convert("L").getextrema()
    if high - low >= MIN_CONTRAST and sum(centre.convert("L").histogram()[FLASH_LUMA:]) >= MIN_FLASH_PIXELS:
        return False
    raise ValueError("no trial hull or localized flash at the camera centre")


def check_alignment(log: str, unit: str, seconds: float) -> str:
    if f"trial: 1 {unit} for army 0, 3 foes for army 1 at (4120, 4080)" not in log:
        raise ValueError("trial not staged at the expected location")
    if not re.search(r"units: [1-9]\d* instance\(s\) drawn", log):
        raise ValueError("no units drawn")
    # Only the trial unit counts: the scouts can return fire even if its turret is stuck.
    shots = re.findall(rf"\[trial-aim\] unit=\d+:\d+ weapon={unit}:(\S+) .*?error_deg=(\S+)", log)
    errors = []
    for weapon, degrees in shots:
        # Beams and secondary weapons without a bore have no angle to compare.
        if degrees == "unavailable":
            if unit == "URL0402":
                continue
            raise ValueError(f"{weapon}: missing bore or launch direction")
        error = float(degrees)
        if not 0 <= error <= MAX_ERROR_DEG:
            raise ValueError(f"{weapon}: rig vs launch {degrees} deg exceeds {MAX_ERROR_DEG}")
        errors.append(error)
    if seconds == FOLLOW_THROUGH:
        if unit == "URL0402":
            weapons = {weapon for weapon, _ in shots}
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
