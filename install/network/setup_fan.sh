#!/bin/bash
# Quạt CM5/Pi 5 (pwm-fan): bật từ 40°C, tăng dần theo nhiệt độ.
#   40°C → 100/255, 50°C → 150, 60°C → 200, 65°C → 255 (hysteresis 2°C)
# - Ghi dtparam fan_temp* vào config.txt (có hiệu lực từ lần boot sau, idempotent).
# - Áp dụng ngay vào thermal trip point (không cần reboot).
# Gọi từ docker/setup.sh, install/install.sh, install/service/sync-runtime.sh.
set -euo pipefail

BOOT_CONFIG="/boot/firmware/config.txt"
[ -f "$BOOT_CONFIG" ] || BOOT_CONFIG="/boot/config.txt"
BLOCK_MARK="# DroneBridge: fan curve (start 40C)"
TEMPS=(40000 50000 60000 65000)   # milli-°C, trip point 1..4 của thermal_zone0
SPEEDS=(100 150 200 255)
HYST=2000

if [ "$EUID" -ne 0 ]; then
    echo "❌ Chạy với sudo: sudo bash $0"
    exit 1
fi

if [ -f "$BOOT_CONFIG" ]; then
    python3 - "$BOOT_CONFIG" "$BLOCK_MARK" "$HYST" "${TEMPS[*]}" "${SPEEDS[*]}" <<'PY'
import re, shutil, sys
path, mark, hyst, temps, speeds = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4].split(), sys.argv[5].split()
lines = open(path).read().splitlines()
block = [mark]
for i, (t, sp) in enumerate(zip(temps, speeds)):
    block += [f"dtparam=fan_temp{i}={t}", f"dtparam=fan_temp{i}_hyst={hyst}", f"dtparam=fan_temp{i}_speed={sp}"]
# bỏ cấu hình quạt cũ (của mình hoặc dòng fan_temp* rời rạc) rồi thêm lại ở cuối
kept = [l for l in lines if l.strip() != mark and not re.match(r"\s*dtparam=fan_temp\d", l)]
while kept and (not kept[-1].strip() or kept[-1].strip() == "[all]"):
    kept.pop()
new = kept + ["", "[all]"] + block
if new == lines:
    print("   fan: config.txt đã đúng")
else:
    shutil.copy2(path, path + ".bak-fan")
    open(path, "w").write("\n".join(new) + "\n")
    print("   fan: đã ghi cấu hình quạt vào", path, "(bản sao: .bak-fan)")
PY
else
    echo "   fan: không thấy boot config — chỉ áp dụng runtime"
fi

# Áp dụng ngay không cần reboot
zone=/sys/class/thermal/thermal_zone0
applied=0
for i in 0 1 2 3; do
    trip=$((i + 1))
    if [ -w "$zone/trip_point_${trip}_temp" ]; then
        echo "${TEMPS[$i]}" > "$zone/trip_point_${trip}_temp" 2>/dev/null && applied=1 || true
        # hysteresis là file chỉ đọc trên kernel này; dùng giá trị dtparam sau reboot
        { echo "$HYST" > "$zone/trip_point_${trip}_hyst"; } 2>/dev/null || true
    fi
done
if [ "$applied" = 1 ]; then
    echo "   fan: đã áp dụng ngay — trip $(cat $zone/trip_point_1_temp) milli-°C"
else
    echo "   fan: không ghi được thermal trip runtime, sẽ có hiệu lực sau reboot"
fi
