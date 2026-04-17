#!/usr/bin/env python3
"""Preview GIF for xkcd-app: current comic -> press SELECT -> random loads."""
import subprocess, time
from pathlib import Path
from PIL import Image

OUT = Path("emery_preview.gif")
TMP = Path("preview_frames")
TMP.mkdir(exist_ok=True)

def shot(name):
    p = TMP / f"{name}.png"
    subprocess.run(
        ["pebble", "screenshot", "--no-open", "--emulator", "emery", str(p)],
        check=True, capture_output=True,
    )
    # Keep RGB; let PIL quantize at save time. Previous P/adaptive pass was
    # putting RED at palette index 1 on these near-monochrome frames, so the
    # "black" pixels ended up encoded as red on the App Store listing.
    return Image.open(p).copy().convert("RGB")

def press_select():
    subprocess.run(
        ["pebble", "emu-button", "click", "select", "--emulator", "emery"],
        check=True, capture_output=True,
    )

frames = []

# 2 frames of the currently-loaded comic
for i in range(2):
    frames.append(shot(f"a_{i}"))
    time.sleep(1.4)

# Press SELECT — request a random comic
press_select()
time.sleep(0.8)
frames.append(shot("loading"))

# Wait for fetch + stream (~22s), then 3 frames of the new comic
time.sleep(22)
for i in range(3):
    frames.append(shot(f"b_{i}"))
    time.sleep(1.4)

frames[0].save(
    OUT,
    save_all=True,
    append_images=frames[1:],
    duration=600, loop=0,
)
print(f"wrote {OUT} ({len(frames)} frames)")

for f in TMP.glob("*.png"): f.unlink()
TMP.rmdir()
