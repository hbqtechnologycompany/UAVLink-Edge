#!/bin/bash
# SSD1306 trên GPIO22=SDA, GPIO23=SCL, /dev/i2c-3.
# Dùng I2C PHẦN MỀM (dtoverlay=i2c-gpio): controller phần cứng I2C3 của CM5 bị khóa
# cứng (SDA kéo thấp, chỉ reboot mới hết) khi PX4 reboot gây nhiễu. Bus bit-bang
# không có controller để khóa nên màn hình tự hồi phục.
# lcd.overlay: i2c-gpio (mặc định; i2c3-pi5 cũ cũng được chuyển sang i2c-gpio)
# Gọi: setup_lcd_i2c.sh [/opt/dronebridge/config.yaml]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
# shellcheck source=../lib/root.sh
source "$SCRIPT_DIR/../lib/root.sh"
INSTALL_DIR="$(dronebridge_root)"
CONFIG="${1:-$INSTALL_DIR/config.yaml}"
BOOT_CONFIG="/boot/firmware/config.txt"
[ -f "$BOOT_CONFIG" ] || BOOT_CONFIG="/boot/config.txt"
MARKER="$INSTALL_DIR/.need_lcd_reboot"
DELAY_US=2   # nửa chu kỳ SCL ≈ 200 kHz
TMP="${INSTALL_DIR}/.lcd_boot_config.tmp"

enable_i2c_dev() {
    local bus="$1"
    mkdir -p /etc/modules-load.d
    echo "i2c-dev" > /etc/modules-load.d/dronebridge-i2c.conf
    modprobe i2c-dev 2>/dev/null || true
    sleep 0.3
    if [ -e "/dev/i2c-${bus}" ]; then
        echo "✅ /dev/i2c-${bus} sẵn sàng"
        return 0
    fi
    if [ -d "/sys/bus/i2c/devices/i2c-${bus}" ]; then
        echo "⚠️  i2c-${bus} trong sysfs — đã load i2c-dev, chờ udev..."
        udevadm settle 2>/dev/null || sleep 1
        [ -e "/dev/i2c-${bus}" ] && echo "✅ /dev/i2c-${bus} sẵn sàng" && return 0
        echo "⚠️  Chưa có /dev/i2c-${bus} sau modprobe i2c-dev"
        return 1
    fi
    echo "⚠️  Chưa thấy i2c-${bus} trong sysfs — cần reboot sau dtoverlay"
    return 1
}

read -r AUTO_SETUP OVERLAY PINS BUS <<< "$(python3 - "$CONFIG" <<'PY'
import sys, yaml
with open(sys.argv[1]) as f:
    cfg = yaml.safe_load(f) or {}
lcd = cfg.get("lcd") or {}
ov = lcd.get("overlay") or "i2c3-pi5"
pins = lcd.get("pins") or "pins_22_23"
bus = int(lcd.get("bus") or 3)
auto = lcd.get("auto_setup", True) and lcd.get("enabled", True)
print("1" if auto else "0", ov, pins, bus)
PY
)"

if [ "$AUTO_SETUP" != "1" ]; then
    echo "LCD I2C auto_setup tắt — bỏ qua"
    rm -f "$MARKER"
    exit 0
fi

# Luôn load i2c-dev trước (không phụ thuộc ghi config.txt)
enable_i2c_dev "$BUS" || true

if [ ! -f "$BOOT_CONFIG" ]; then
    echo "Không tìm thấy boot config — bỏ qua overlay"
    exit 0
fi

# pins_22_23 -> SDA=22, SCL=23
SDA="${PINS#pins_}"; SDA="${SDA%%_*}"
SCL="${PINS##*_}"
case "$OVERLAY" in
    i2c-gpio|i2c3-pi5|i2c3) ;;
    *) echo "⚠️  lcd.overlay=$OVERLAY không hỗ trợ — dùng i2c-gpio"; ;;
esac
OVERLAY_LINE="dtoverlay=i2c-gpio,bus=${BUS},i2c_gpio_sda=${SDA},i2c_gpio_scl=${SCL},i2c_gpio_delay_us=${DELAY_US}"
if grep -qxF "$OVERLAY_LINE" "$BOOT_CONFIG" 2>/dev/null \
    && grep -q "# DroneBridge: LCD I2C" "$BOOT_CONFIG" 2>/dev/null; then
    echo "✅ LCD I2C boot config đã đúng — không đổi"
    rm -f "$MARKER" "$TMP"
    if [ -f "$INSTALL_DIR/.need_host_reboot" ]; then
        grep -v '^lcd$' "$INSTALL_DIR/.need_host_reboot" > "${INSTALL_DIR}/.need_host_reboot.tmp" 2>/dev/null || true
        mv "${INSTALL_DIR}/.need_host_reboot.tmp" "$INSTALL_DIR/.need_host_reboot" 2>/dev/null || rm -f "$INSTALL_DIR/.need_host_reboot"
        [ ! -s "$INSTALL_DIR/.need_host_reboot" ] && rm -f "$INSTALL_DIR/.need_host_reboot"
    fi
    exit 0
fi

python3 - "$BOOT_CONFIG" "$TMP" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
marker = "# DroneBridge: LCD I2C"
out = []
skip = False
with open(src) as f:
    for line in f:
        s = line.rstrip("\n")
        if s.startswith(marker):
            skip = True
            continue
        if skip:
            if s.startswith("dtoverlay=i2c3") or s.startswith("dtoverlay=i2c-gpio"):
                continue
            skip = False
        if s.startswith("dtoverlay=i2c3-pi5,pins_22_23") or s.startswith("dtoverlay=i2c3,pins_22_23") \
                or (s.startswith("dtoverlay=i2c-gpio") and "i2c_gpio_sda=22" in s):
            continue
        out.append(s)
while out and out[-1] == "":
    out.pop()
with open(dst, "w") as f:
    f.write("\n".join(out) + "\n")
PY

cp "$BOOT_CONFIG" "${BOOT_CONFIG}.bak.$(date +%Y%m%d_%H%M%S)"
mv "$TMP" "$BOOT_CONFIG"
{
    echo ""
    echo "# DroneBridge: LCD I2C software (i2c-gpio) GPIO${SDA}(SDA) GPIO${SCL}(SCL) -> /dev/i2c-${BUS}"
    echo "$OVERLAY_LINE"
} >> "$BOOT_CONFIG"

touch "$MARKER"
echo "lcd" >> "$INSTALL_DIR/.need_host_reboot"
sort -u "$INSTALL_DIR/.need_host_reboot" -o "$INSTALL_DIR/.need_host_reboot" 2>/dev/null || true
echo "✅ LCD I2C (i2c-gpio) đã cập nhật — reboot để áp dụng"
grep -n 'LCD I2C\|i2c-gpio\|i2c3-pi5' "$BOOT_CONFIG" | tail -4 || true
