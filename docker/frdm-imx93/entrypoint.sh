#!/bin/sh
# Chép chương trình từ image vào thư mục dữ liệu (mount từ host) rồi chạy tại đó:
# dronebridge tìm .drone_secret cạnh file thực thi.
set -e
APP=/opt/app
DATA=/opt/dronebridge

mkdir -p "$DATA/Find_landing"
install -m 755 "$APP/dronebridge" "$DATA/dronebridge"
cp -r "$APP/Find_landing/camera_streamer.py" "$APP/Find_landing/camera_registry.json" \
    "$APP/Find_landing/stream" "$DATA/Find_landing/"
[ -f "$DATA/config.yaml" ] || install -m 600 "$APP/config.yaml.example" "$DATA/config.yaml"

cd "$DATA"
exec ./dronebridge --config config.yaml "$@"
