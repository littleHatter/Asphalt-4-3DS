#!/usr/bin/env python3
"""Check the R9 scripted Los Angeles steering and audio replay."""
import re
import sys
from pathlib import Path


def check(log):
    if re.search(r"^(?:STOP |UNRESOLVED |MUSIC DSP unavailable)", log, re.M):
        raise ValueError("The guest stopped or an audio dependency failed")

    samples = [tuple(map(int, groups)) for groups in re.findall(
        r"^DRIVE held=(\d+) effective=(\d+) blue=(\d+) turn=(-?\d+) angle=(-?\d+) present=(\d+)$",
        log, re.M)]
    if not samples:
        raise ValueError("No player car physics samples")
    for direction in (1, 2):
        turns = [angle for held, effective, _, turn, angle, _ in samples
                 if held == effective == direction and turn == (1 if direction == 2 else -1)]
        if not any(angle < 0 if direction == 2 else angle > 0 for angle in turns):
            raise ValueError(f"Car physics did not produce an angle for direction {direction}")

    right = [(effective, blue) for held, effective, blue, _, _, _ in samples if held == 2]
    if right != [(2, 0), (2, 1), (2, 0), (2, 1), (2, 0)]:
        raise ValueError(f"Expected two blue pulses during one Right hold, got {right}")
    first_right = next(i for i, row in enumerate(samples) if row[0] == 2)
    if any(row[0] != 2 for row in samples[first_right:first_right + len(right)]):
        raise ValueError("Right was interrupted before the physical release")
    if not any(held == effective == 0 for held, effective, *_ in samples[first_right + len(right):]):
        raise ValueError("Expected neutral steering input after releasing the D-pad")

    pause_release = re.search(r"^TOUCH release .*?\(present (\d+), mode \d+, id 5\)$", log, re.M)
    pause = re.findall(r"^INPUT game state 11 -> 25 at present (\d+)", log, re.M)
    if not pause_release or not any(0 <= int(frame) - int(pause_release[1]) <= 5 for frame in pause):
        raise ValueError("The Start touch did not lead to the in-game menu")

    audio = re.search(r"^AUDIO frontend blocks=(\d+) nonzero=([1-9]\d*)$", log, re.M)
    if not audio or not re.search(r"^MUSIC start m_title ", log, re.M) or not re.search(
            r"^MUSIC start m_bgm[1-6] ", log, re.M):
        raise ValueError("Expected title and race track starts and nonzero audio output")
    print("PASS player car physics produced a turn angle in each direction")
    print("PASS continuous Right through two blue pulses, neutral after release, and Start-to-pause")
    print(f"PASS title and race playback, {audio[2]} nonzero of {audio[1]} audio blocks")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(f"Usage: {sys.argv[0]} physics-steering.log")
    try:
        check(Path(sys.argv[1]).read_text())
    except ValueError as error:
        sys.exit(f"FAIL {error}")
