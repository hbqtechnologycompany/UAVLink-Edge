#!/bin/sh
# Chờ tối đa 25s cho tới khi có route mặc định (Wi-Fi mlan0 đã nhận DHCP). Luôn thoát 0.
i=0
while [ "$i" -lt 25 ]; do
    awk '$2 == "00000000" { f = 1 } END { exit !f }' /proc/net/route && exit 0
    sleep 1
    i=$((i + 1))
done
exit 0
