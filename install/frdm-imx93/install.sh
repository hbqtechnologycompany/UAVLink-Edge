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

sh install/frdm-imx93/stage-app.sh dronebridge "$DEST"
sh install/frdm-imx93/link-config.sh "$DEST"
install -m 644 install/frdm-imx93/dronebridge.service /etc/systemd/system/dronebridge.service
install -m 755 install/frdm-imx93/wait-route.sh "$DEST/wait-route.sh"
install -m 755 install/frdm-imx93/hdmi_dashboard.py "$DEST/hdmi_dashboard.py"
install -m 644 install/frdm-imx93/hdmi-dashboard.service /etc/systemd/system/hdmi-dashboard.service
systemctl daemon-reload
systemctl enable dronebridge.service hdmi-dashboard.service
echo "Xong. Khởi động:  systemctl start dronebridge hdmi-dashboard ; xem log: journalctl -u dronebridge -f"
echo "Lần đầu cần đăng ký:  cd $DEST && ./dronebridge --config config.yaml --register"
