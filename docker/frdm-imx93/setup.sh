#!/bin/sh
# Một lệnh: cài Docker (nếu thiếu), build image, bật camera, chạy DroneBridge.
#   sudo sh docker/frdm-imx93/setup.sh
set -e
[ "$(id -u)" -eq 0 ] || { echo "Chạy với sudo"; exit 1; }
DIR="$(cd "$(dirname "$0")" && pwd)"
DATA=/opt/dronebridge

# Dừng dronebridge sẽ gỡ VPN/eth1 do nó cấu hình: không làm nếu SSH đang đi qua đó.
for ip in $(ss -tnH state established '( sport = :22 )' | awk '{print $3}' | sed 's/:[0-9]*$//; s/^\[//; s/\]$//; s/^::ffff://; s/%.*//'); do
    dev=$(ip -o addr show | awk -v ip="$ip" '{split($4, a, "/"); if (a[1] == ip) print $2}')
    case "$dev" in
        eth1|tun*|wg*)
            echo "SSH đang đi qua $dev, dừng dronebridge có thể làm rớt kết nối."
            echo "Hãy SSH qua Wi-Fi rồi chạy lại."
            exit 1 ;;
    esac
done

if ! command -v docker >/dev/null || ! docker compose version >/dev/null 2>&1; then
    # Ghi cấu hình TRƯỚC khi cài: dockerd không tạo bridge, không sửa firewall.
    mkdir -p /etc/docker
    [ -f /etc/docker/daemon.json ] || cat > /etc/docker/daemon.json <<'JSON'
{ "bridge": "none", "iptables": false, "ip6tables": false }
JSON
    apt-get update
    apt-get install -y --no-install-recommends docker.io docker-cli docker-compose docker-buildx
fi
systemctl enable --now docker

# Build xong mới dừng bản native, để lỗi build không làm mất dịch vụ.
docker compose -f "$DIR/docker-compose.yml" build

mkdir -p "$DATA"
[ -f "$DATA/config.yaml" ] || install -m 600 "$DIR/../../config.frdm-imx93.yaml" "$DATA/config.yaml"
python3 -I "$DIR/enable_camera.py" "$DATA/config.yaml"

systemctl disable --now dronebridge.service 2>/dev/null || true
docker compose -f "$DIR/docker-compose.yml" up -d --force-recreate

echo "Xong. Xem log:  sudo docker logs -f dronebridge"
echo "Đăng ký lần đầu:  sudo docker compose -f $DIR/docker-compose.yml run --rm dronebridge --register"
