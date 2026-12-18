#!/usr/bin/env python3
"""Check consecutive 10 Hz battle frames from capture_sequence.py, including negative controls."""
from __future__ import annotations

import argparse
import math
import sys
from pathlib import Path
from typing import NamedTuple


class Anchor(NamedTuple):
    barrel: str
    tip: tuple[float, ...]
    origin: tuple[float, ...]


class Frame(NamedTuple):
    tick: int
    owner: str
    yaw: float
    pitch: float
    sim_yaw: float
    sim_pitch: float
    x: float
    z: float
    phase: float
    speed_per_tick: float
    cycles_per_tick: float
    anchors: list[Anchor]
    mounts: dict[str, tuple[float, ...]]


class FrozenTurret(ValueError):
    pass


class DetachedEffect(ValueError):
    pass


class AnimationJump(ValueError):
    pass


def read_frame(log: Path, tick: int) -> Frame:
    lines = log.read_text().splitlines()
    poses = [line.split() for line in lines if line.startswith("motion-pose ")]
    subjects = [pose for pose in poses if len(pose) >= 4 and pose[2].upper() == log.parent.name.upper()]
    if len(subjects) != 1:
        raise ValueError(f"{log}: expected one trial walker, got {len(subjects)}")
    _, recorded_tick, _, owner, *fields = subjects[0]
    if int(recorded_tick) != tick or log.stem != f"{tick:04d}":
        raise ValueError(f"{log}: expected tick {tick}, recorded {recorded_tick}")
    pose = list(map(float, fields))
    if len(pose) != 9 or not all(map(math.isfinite, pose)):
        raise ValueError(f"{log}: invalid pose")
    anchors = []
    for line in lines:
        if line.startswith(f"motion-effect {owner} "):
            _, _, barrel, *fields = line.split()
            points = tuple(map(float, fields))
            if len(points) != 6 or not all(map(math.isfinite, points)):
                raise ValueError(f"{log}: invalid effect position")
            anchors.append(Anchor(barrel, points[:3], points[3:]))
    mounts = {"primary": tuple(pose[:4])}
    for line in lines:
        if line.startswith(f"motion-mount {owner} "):
            _, _, index, *values = line.split()
            angles = tuple(map(float, values))
            if len(angles) != 4 or not all(map(math.isfinite, angles)) or index in mounts:
                raise ValueError(f"{log}: invalid secondary pose")
            mounts[index] = angles
    return Frame(tick, owner, *pose, anchors, mounts)


def check(frames: list[Frame]) -> None:
    if len(frames) < 3:
        raise ValueError("need at least three consecutive frames")
    travel = turn = 0.0
    for frame in frames:
        for anchor in frame.anchors:
            gap = math.dist(anchor.tip, anchor.origin)
            if gap > 0.01:  # world elmos, after removing authored scatter
                raise DetachedEffect(f"tick {frame.tick}: detached effect on weapon:muzzle "
                                     f"{anchor.barrel}, {gap:.3f} elmos from tip")
    for index in range(1, len(frames)):
        prev, frame = frames[index - 1], frames[index]
        if frame.owner != prev.owner:
            raise ValueError(f"tick {frame.tick}: trial slot or generation changed")
        # Use hull-relative angles, never the hull's own turn. Wrap through north.
        if prev.mounts.keys() != frame.mounts.keys():
            raise ValueError(f"tick {frame.tick}: turret disappeared")
        for mount, angles in frame.mounts.items():
            previous = prev.mounts[mount]
            for i, axis in enumerate(("yaw", "pitch")):
                step = math.remainder(angles[i] - previous[i], math.tau)
                slew = math.remainder(angles[i + 2] - previous[i + 2], math.tau)
                turn += abs(step)
                if abs(slew) > 0.0001 and abs(step) < 0.00001:
                    raise FrozenTurret(f"tick {frame.tick}: frozen turret {mount} {axis} during "
                                       f"{math.degrees(slew):.2f} degree slew")
                if abs(math.remainder(step - slew, math.tau)) > 0.0001:
                    raise AnimationJump(f"tick {frame.tick}: turret {mount} {axis} jumped "
                                        f"{math.degrees(step - slew):.2f} degrees relative to controller")
        # The renderer consumes unwrapped cycles. A phase reset at the loop seam
        # is a jump too; a pivot in place should contribute no walking at all.
        distance = math.hypot(frame.x - prev.x, frame.z - prev.z)
        travel += distance
        if frame.speed_per_tick <= 0 or frame.cycles_per_tick <= 0:
            raise ValueError(f"tick {frame.tick}: missing walk rate")
        expected_step = distance * frame.cycles_per_tick / frame.speed_per_tick
        step = frame.phase - prev.phase
        if distance > frame.speed_per_tick + 0.01 or abs(step - expected_step) > 0.01:
            raise AnimationJump(f"tick {frame.tick}: animation jump, {distance:.3f} elmos, "
                                f"{step:.4f} cycles instead of {expected_step:.4f}")
    if turn < math.radians(1):
        raise FrozenTurret("frozen turret or insufficient slew (<1 degree)")
    if travel < 0.1 or frames[-1].phase <= frames[0].phase:
        raise ValueError("no walk cycle in motion")
    if not any(frame.anchors for frame in frames):
        raise ValueError("no attached muzzle flash or beam sampled")


def negative_controls(frames: list[Frame]) -> None:
    # Corrupt copies of the real capture, not special cases inside the detector.
    frozen = [frame._replace(mounts={
        key: frames[0].mounts[key][:2] + values[2:]
        for key, values in frame.mounts.items()
    }) for frame in frames]
    detached = frames.copy()
    index = next(i for i, frame in enumerate(frames) if frame.anchors)
    anchor, *others = frames[index].anchors
    x, y, z = anchor.origin
    detached[index] = frames[index]._replace(anchors=[anchor._replace(origin=(x + 1, y, z)), *others])
    jumped = frames.copy()
    jumped[1] = frames[1]._replace(phase=frames[1].phase + 0.5)
    for broken, fault in ((frozen, FrozenTurret), (detached, DetachedEffect), (jumped, AnimationJump)):
        try:
            check(broken)
        except fault:
            continue
        raise ValueError(f"negative control escaped: {fault.__name__}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--unit", choices=("UEL0303", "URL0402"))
    args = parser.parse_args()
    failed = False
    for unit in ([args.unit] if args.unit else ["UEL0303", "URL0402"]):
        logs = sorted((args.output / unit).glob("[0-9]*.log"))
        try:
            frames = [read_frame(log, tick) for tick, log in enumerate(logs, 1)]
            check(frames)
            negative_controls(frames)
            print(f"{unit}: {len(frames)} ticks, {sum(len(f.anchors) for f in frames)} anchors, "
                  "frozen/detached/jump controls rejected")
        except (OSError, ValueError) as error:
            print(f"{unit}: {error}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
