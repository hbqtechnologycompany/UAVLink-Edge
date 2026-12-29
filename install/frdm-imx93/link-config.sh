#!/bin/sh
# Cho <đích>/config.yaml trỏ về config.yaml của repo, để chỉ có một file cấu hình.
#   sh link-config.sh [/opt/dronebridge]
set -e
DEST="${1:-/opt/dronebridge}"
SRC="$(cd "$(dirname "$0")/../.." && pwd)/config.yaml"
[ -f "$SRC" ] || { echo "Thiếu $SRC"; exit 1; }
if [ -e "$DEST/config.yaml" ] && [ ! -L "$DEST/config.yaml" ]; then
    OLD="$DEST/config.yaml.old-$(date +%Y%m%d-%H%M%S)"
    mv "$DEST/config.yaml" "$OLD"
    echo "Bản cấu hình cũ đã chuyển thành $OLD (không còn được dùng)"
fi
ln -sfn "$SRC" "$DEST/config.yaml"
echo "Cấu hình: $SRC"
