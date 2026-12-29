#!/bin/sh
# Danh sách DUY NHẤT các file dronebridge cần khi chạy trên IMX93.
# Dùng chung cho install.sh (native) và Dockerfile.   sh stage-app.sh <binary> <đích>
set -e
BIN="$1"; DEST="$2"
[ -f "$BIN" ] && [ -n "$DEST" ] || { echo "Dùng: stage-app.sh <binary> <đích>"; exit 1; }
SRC="$(cd "$(dirname "$0")/../.." && pwd)/Find_landing"
mkdir -p "$DEST/Find_landing/stream"
install -m 755 "$BIN" "$DEST/dronebridge"
install -m 755 "$SRC/camera_streamer_imx93.py" "$DEST/Find_landing/"
install -m 644 "$SRC/camera_registry.json" "$DEST/Find_landing/"
install -m 644 "$SRC"/stream/*.py "$DEST/Find_landing/stream/"
