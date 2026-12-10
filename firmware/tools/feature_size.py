#!/usr/bin/env python3
"""Attribute linked libmain bytes (flash + RAM) to main/ feature folders.

Usage: tools/feature_size.py build-bsides/minino.map [top_n]

Counts each object's string literals before the linker merges them, so the
figures are an upper bound on what removing a feature saves.
"""
import collections
import os
import re
import sys

MAIN_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "main")
MAP_LINE = re.compile(
    r"^\s*(?:\S+)?\s+0x([0-9a-f]{8})\s+0x([0-9a-f]+)\s+(\S+\.a)\((\S+)\)", re.M
)

if len(sys.argv) < 2:
    sys.exit(__doc__)

with open(sys.argv[1]) as f:
    text = f.read()

# Object name -> feature folder (main/<a>/<b>/<c>).
folders = {}
for root, _, files in os.walk(MAIN_DIR):
    rel = os.path.relpath(root, os.path.dirname(MAIN_DIR))
    for name in files:
        if name.endswith(".c"):
            folders.setdefault(name + ".obj", "/".join(rel.split(os.sep)[:4]))

sizes = collections.Counter()
for m in MAP_LINE.finditer(text):
    addr, size = int(m.group(1), 16), int(m.group(2), 16)
    in_flash = 0x42000000 <= addr < 0x43000000
    in_ram = 0x40800000 <= addr < 0x40880000
    if m.group(3).endswith("libmain.a") and (in_flash or in_ram):
        sizes[folders.get(m.group(4), "?")] += size

print("libmain linked total", sum(sizes.values()))
for folder, size in sizes.most_common(int(sys.argv[2]) if len(sys.argv) > 2 else 40):
    print(size, folder)
