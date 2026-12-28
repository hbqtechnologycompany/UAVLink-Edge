#!/bin/sh
# Cài DroneBridge lên FRDM-IMX93 (Yocto, build tại chỗ bằng Go trong ~/.local/go).
# Chạy bằng root từ thư mục repo:  sh install/frdm-imx93/install.sh
set -e
[ "$(id -u)" -eq 0 ] || { echo "Cần root (su -)"; exit 1; }
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
GO="${GO:-/home/imx93frdm/.local/go/bin/go}"
DEST=/opt/dronebridge

[ -x "$GO" ] || { echo "Không thấy Go tại $GO (đặt biến GO=...)"; exit 1; }
cd "$REPO"
echo "== Build (mất vài phút lần đầu) =="
"$GO" build -buildvcs=false -mod=vendor -o dronebridge .

mkdir -p "$DEST"
install -m 755 dronebridge "$DEST/dronebridge"
# Không ghi đè config đang dùng (có secret/đăng ký)
if [ ! -f "$DEST/config.yaml" ]; then
  install -m 600 config.frdm-imx93.yaml "$DEST/config.yaml"
else
  echo "Giữ nguyên $DEST/config.yaml (mẫu mới: config.frdm-imx93.yaml)"
fi
install -m 644 install/frdm-imx93/dronebridge.service /etc/systemd/system/dronebridge.service
install -m 755 install/frdm-imx93/wait-route.sh "$DEST/wait-route.sh"
# dronebridge gọi Find_landing/camera_streamer.py; trên IMX93 đó là bản V4L2
mkdir -p "$DEST/Find_landing"
install -m 755 Find_landing/camera_streamer_imx93.py "$DEST/Find_landing/camera_streamer.py"
install -m 644 Find_landing/camera_registry.json "$DEST/Find_landing/"
mkdir -p "$DEST/Find_landing/stream"
install -m 644 Find_landing/stream/*.py "$DEST/Find_landing/stream/"
install -m 755 install/frdm-imx93/hdmi_dashboard.py "$DEST/hdmi_dashboard.py"
install -m 644 install/frdm-imx93/hdmi-dashboard.service /etc/systemd/system/hdmi-dashboard.service
systemctl daemon-reload
systemctl enable dronebridge.service hdmi-dashboard.service
echo "Xong. Khởi động:  systemctl start dronebridge hdmi-dashboard ; xem log: journalctl -u dronebridge -f"
echo "Lần đầu cần đăng ký:  cd $DEST && ./dronebridge --config config.yaml --register"
