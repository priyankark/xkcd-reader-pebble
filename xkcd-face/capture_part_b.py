#!/usr/bin/env python3
"""Capture part B (#1313 horizontal scroll) and splice with _part_a.gif."""
import subprocess
import time
from pathlib import Path
from PIL import Image

TMP = Path("preview_frames")
TMP.mkdir(exist_ok=True)
PER_FRAME_MS = 500

def shot(name):
    p = TMP / f"{name}.png"
    subprocess.run(
        ["pebble", "screenshot", "--no-open", "--emulator", "emery", str(p)],
        check=True, capture_output=True,
    )
    return Image.open(p).copy().convert("P", palette=Image.ADAPTIVE, colors=64)

frames_b = []
for i in range(5):
    frames_b.append(shot(f"b_{i}"))
    if i < 4:
        time.sleep(1.6)

# Load part A
a = Image.open("_part_a.gif")
frames_a = []
for i in range(a.n_frames):
    a.seek(i)
    frames_a.append(a.copy().convert("P", palette=Image.ADAPTIVE, colors=64))

all_frames = frames_a + frames_b
all_frames[0].save(
    "preview_emery.gif",
    save_all=True, append_images=all_frames[1:],
    duration=PER_FRAME_MS, loop=0,
)
print(f"wrote preview_emery.gif ({len(all_frames)} frames)")

for f in TMP.glob("*.png"): f.unlink()
TMP.rmdir()
Path("_part_a.gif").unlink()
