#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The screenshots (docs/screenshots/) and the FM-1 Firmware Hub card (docs/fmhub-card.png: the boot logo and three
pages, 988 x 988, as LOOPHEADS', SWELL's, TELLTALE's and the other cards), from the host build's screens:

  sh tests/run_host.sh tests/scripts/manual.txt && python3 tools/make_card.py"""
from pathlib import Path

from PIL import Image

root = Path(__file__).resolve().parent.parent
host = root / "build/host"
shots = {"boot": 300, "home-freeze": 6000, "engine": 8000, "volume-envelope": 10000, "bright-envelope": 12000,
         "lfo": 14000, "effects": 16000, "staircase": 18000, "arpeggio": 20000, "global": 22000}
out = root / "docs/screenshots"
out.mkdir(parents=True, exist_ok=True)
for name, t in shots.items():
    Image.open(host / f"endless-{t}.png").convert("RGB").save(out / f"{name}.png")
    print("docs/screenshots/" + name + ".png")

card = Image.new("RGB", (988, 988), (14, 19, 27))
for i, name in enumerate(["boot", "home-freeze", "staircase", "engine"]):
    card.paste(Image.open(out / f"{name}.png").resize((480, 480), Image.NEAREST), (8 + (i % 2) * 492, 8 + (i // 2) * 492))
card.save(root / "docs/fmhub-card.png")
print("docs/fmhub-card.png")
