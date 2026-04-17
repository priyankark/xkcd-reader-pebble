#!/usr/bin/env python3
"""Capture a two-comic preview GIF: today (vertical scroll) then #1313 (horizontal)."""
import subprocess
import time
from pathlib import Path
from PIL import Image

OUT = Path("preview_emery.gif")
TMP = Path("preview_frames")
TMP.mkdir(exist_ok=True)

def shot(name):
    p = TMP / f"{name}.png"
    subprocess.run(
        ["pebble", "screenshot", "--no-open", "--emulator", "emery", str(p)],
        check=True, capture_output=True,
    )
    return Image.open(p).copy().convert("P", palette=Image.ADAPTIVE, colors=64)

def capture_sequence(prefix, count, interval):
    out = []
    for i in range(count):
        out.append(shot(f"{prefix}_{i}"))
        if i < count - 1:
            time.sleep(interval)
    return out

PER_FRAME_MS = 500

# Capture from whichever comic is currently loaded.
frames = capture_sequence("a", 5, 1.4)
for f in TMP.glob("a_*.png"): f.unlink()

# Hold a pointer to splice later; caller will run the rebuild step.
frames[0].save(
    "_part_a.gif",
    save_all=True, append_images=frames[1:],
    duration=PER_FRAME_MS, loop=0,
)
print(f"wrote _part_a.gif ({len(frames)} frames)")
TMP.rmdir() if not any(TMP.iterdir()) else None
