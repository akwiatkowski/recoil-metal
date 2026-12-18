#!/usr/bin/env python3
"""Capture two moving SCMP_009 skirmishes as looping GIFs and per-tick PNGs/logs.

Use --unit UEL0303 --frames 6 for a short check. Each renderer invocation starts
from the same trial and advances one tick further, independent of render speed.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

from PIL import Image

from capture_battles import HEIGHT, WIDTH

TICK_RATE = 10
DISTANCES = {"UEL0303": 76, "URL0402": 130}
# --no-hud removes particles too. Keep the firing lane between the HUD and minimap.
TOP, BOTTOM = 100, HEIGHT - 200


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("map", type=Path)
    parser.add_argument("gamedata", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--unit", choices=DISTANCES, help="default: both trials")
    parser.add_argument("--frames", type=int, default=16, help="consecutive ticks, starting at 1")
    args = parser.parse_args()
    if args.frames < 2:
        parser.error("--frames must be at least 2")
    if args.map.stem.upper() != "SCMP_009":
        parser.error("the fixed cameras require SCMP_009")
    if not args.binary.is_file():
        parser.error(f"build {args.binary} first")

    # Both sides converge off the line of fire, so the hulls turn under the guns.
    command = [str(args.binary.resolve()), str(args.map), "--gamedata", str(args.gamedata),
               "--skirmish", "--observer", "--armies", "2", "--factions", "uef,aeon",
               "--mute", "--no-interpolate", "--tick-rate", str(TICK_RATE), "--log-level", "info",
               "--trial-count", "1", "--trial-foes", "3", "--trial-gap", "60", "--camera", "36", "-31"]
    for unit in [args.unit] if args.unit else DISTANCES:
        trial = command + ["--trial", unit, "--look", "4146", "4116", str(DISTANCES[unit])]
        try:
            capture_sequence(trial, args.output, unit, args.frames)
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            print(f"{unit}: {error} (see {args.output / unit})", file=sys.stderr)
            return 1
    return 0


def capture_sequence(command: list[str], output: Path, unit: str, count: int) -> None:
    folder = output / unit
    folder.mkdir(parents=True, exist_ok=True)
    gif = output / f"{unit}.gif"
    gif.unlink(missing_ok=True)
    # A shorter rerun must not leave the motion checker a tail from a previous battle.
    for path in folder.iterdir():
        if re.fullmatch(r"\d{4,}\.(png|log)", path.name):
            path.unlink()

    height = BOTTOM - TOP
    strip = Image.new("RGB", (WIDTH, height * count))
    for tick in range(1, count + 1):
        png = folder / f"{tick:04d}.png"
        log = png.with_suffix(".log")
        seconds = str(tick / TICK_RATE)
        frame = ["--march", "4142", "4150", seconds, "--time", seconds,
                 "--screenshot", str(png), str(WIDTH), str(HEIGHT)]
        with log.open("w") as stream:
            subprocess.run(command + frame, stdout=stream, stderr=subprocess.STDOUT,
                           env={**os.environ, "RM_MOTION_TRACE": "1"}, check=True, timeout=60)
        text = log.read_text()
        if f"trial: 1 {unit} for army 0, 5 foes for army 1 at (4120, 4080)" not in text:
            raise ValueError(f"{log}: trial not staged at the expected location")
        if not re.search(rf"march: [1-9]\d* of \d+ units routed .*, {tick} ticks simulated,", text):
            raise ValueError(f"{log}: missing movement orders or incorrect tick")
        if tick == count and f"weapon={unit}:" not in text:
            raise ValueError(f"{log}: no shot from the trial unit")
        with Image.open(png, formats=["PNG"]) as image:
            if image.size != (WIDTH, HEIGHT):
                raise ValueError(f"{png}: wrong size {image.size}")
            strip.paste(image.crop((0, TOP, WIDTH, BOTTOM)), (0, (tick - 1) * height))
        print(f"{png}: tick {tick}/{count}", flush=True)

    # Quantize once across the whole fight: static terrain must not shimmer when a gun fires.
    indexed = strip.quantize()
    frames = [indexed.crop((0, y, WIDTH, y + height)) for y in range(0, indexed.height, height)]
    frames[0].save(gif, save_all=True, append_images=frames[1:], loop=0, duration=1000 // TICK_RATE)
    with Image.open(gif) as animation:
        if animation.n_frames != count:
            raise ValueError(f"{gif}: only {animation.n_frames} distinct steps for {count} ticks")
    print(f"{gif}: {count} frames at {TICK_RATE} fps")


if __name__ == "__main__":
    sys.exit(main())
