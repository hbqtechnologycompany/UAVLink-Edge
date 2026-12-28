#!/usr/bin/env python3
"""Bật camera cam0 trong config.yaml của IMX93, sửa từng dòng để giữ chú thích."""
import re
import shutil
import sys

path = sys.argv[1]
lines = open(path).read().split("\n")
section = stream = None
changed = False
for i, line in enumerate(lines):
    if re.match(r"\S", line) and not line.startswith("#"):
        section = line.split(":")[0]
    if section != "camera":
        continue
    name = re.match(r"\s+- name:\s*(\w+)", line)
    if name:
        stream = name.group(1)
    new = line
    if stream is None and re.match(r"    enabled:", line):
        new = "    enabled: true"
    elif re.match(r"    skip_missing_sensors:", line):
        new = "    skip_missing_sensors: false"  # board không có rpicam-hello để dò
    elif stream == "cam1" and re.match(r"\s+enabled:", line):
        new = re.sub(r"enabled:.*", "enabled: false", line)
    changed |= new != line
    lines[i] = new

if changed:
    shutil.copy2(path, path + ".bak")
    with open(path, "w") as f:
        f.write("\n".join(lines))
    print(f"Đã bật camera trong {path} (bản cũ: {path}.bak)")
