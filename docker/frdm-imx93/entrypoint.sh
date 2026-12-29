#!/bin/sh
# Chép chương trình từ image vào thư mục dữ liệu (mount từ host) rồi chạy tại đó:
# dronebridge tìm .drone_secret cạnh file thực thi.
set -e
APP=/opt/app
DATA=/opt/dronebridge
CONFIG=/opt/uavlink/config.yaml   # repo trên host, mount trong docker-compose.yml

cp -r --remove-destination "$APP/." "$DATA/"
[ -f "$CONFIG" ] || { echo "Thiếu $CONFIG (config.yaml ở thư mục gốc repo)"; exit 1; }

cd "$DATA"
exec ./dronebridge --config "$CONFIG" "$@"
