# Bản port NXP FRDM-IMX93

Nhánh `V1.5.0-IMX93` (từ `V1.5.0-cm5`) chạy UAVLink-Edge / DroneBridge trên board
**NXP FRDM-IMX93** (Yocto, aarch64, không có trình duyệt, không có `ip`/`sudo` mặc định).

## Khác biệt so với bản Pi CM5

| Thay đổi | File |
|---|---|
| Helper mạng dùng `ip` nếu có, ngược lại dùng `ifconfig`; chỉ dùng `sudo` khi không phải root | `forwarder/netcmd.go` (mới) |
| `setupInterfaceIP`, `bringInterfaceUp` gọi helper trên | `forwarder/forwarder.go`, `forwarder/listener.go` |
| Cấu hình mẫu cho board | `config.frdm-imx93.yaml` |
| Service systemd, script cài | `install/frdm-imx93/` |
| Bảng điều khiển HDMI (GTK3, chạy trên Weston) | `install/frdm-imx93/hdmi_dashboard.py` + `hdmi-dashboard.service` |

## Cài đặt (root, trên board)

```sh
sh install/frdm-imx93/install.sh
systemctl start dronebridge hdmi-dashboard
journalctl -u dronebridge -f
```

Script cài đặt vào `/opt/dronebridge`, dùng `config.frdm-imx93.yaml` làm `config.yaml`
và bật hai service. Cần Go (aarch64) để build; cần còn trống vài trăm MB ở `/`.

## Bảng điều khiển HDMI

`hdmi_dashboard.py` đọc `http://127.0.0.1:8080/api/status` mỗi giây và dựng lại trang
`dashboard.html#/mavlink` ở kích thước 1:1 theo CSS: thanh trạng thái 9 nhãn (Hệ thống, PX4, Xác thực,
Mạng, MAVLink, IP, Uptime, CM5, Quạt; logic từ `app-shell.js`), rồi các thẻ System Status (lưới 4 cột),
Packet Statistics (đủ 6 cột, mọi dòng), Live Logs (như `mavlink.html` ở chế độ nhúng, `common-nav.css`).
Không có sidebar và 3 nút nguồn (Đăng ký lại/Reboot/Tắt nguồn): sidebar chỉ để điều hướng, còn nút nguồn
nguy hiểm trên màn cảm ứng. Trang dài hơn màn hình nên **vuốt ngón tay để cuộn**.

Theme mặc định `light` như web; đổi bằng `DASH_THEME=light|sky|sand|midnight|graphite` (theme thật của web
lưu trong localStorage của trình duyệt). Font Inter / JetBrains Mono không có trên board nên dùng DejaVu.

Giao diện được vẽ bằng Cairo trong một `Gtk.DrawingArea` đặt trong `ScrolledWindow` kích thước đúng vùng
nhìn thấy. Nếu `mavlink.html` / `app-shell.js` đổi, cập nhật `compute()`, `compute_pills()`, `draw()`.

Chạy thử tay:

```sh
XDG_RUNTIME_DIR=/run WAYLAND_DISPLAY=wayland-0 python3 /opt/dronebridge/hdmi_dashboard.py
```

Giao diện web `http://<ip-board>:8080/dashboard.html` vẫn dùng bình thường qua mạng.

## Khi đẩy lên git

- Làm việc trên nhánh `V1.5.0-IMX93`, không commit vào `V1.5.0-cm5` để tránh lẫn với bản CM5.
- Không commit: binary `dronebridge`, `.drone_secret`, `vpn_config.json` (đã có trong `.gitignore`).
- `config.frdm-imx93.yaml` dùng `shared_secret` mặc định giống `config.yaml` upstream; không thêm secret riêng của thiết bị vào file này.

## Màn hình WaveShare 7" (1024x600) và Weston 1280x720

`/etc/xdg/weston/weston.ini` trên board có khối `fix_display` ép modeline 1280x720. Tấm màn thật là
1024x600 và chỉ hiện góc trên-trái của khung hình, nên phần dưới/phải bị cắt. Đổi modeline sang
1024x600 từ EDID (`mode=49.0 1024 1072 1168 1312 600 603 613 624 -hsync -vsync`) làm Weston bị
`ABRT` và màn hình tắt, **đừng dùng**. Cách đang dùng: giữ Weston, và `hdmi-dashboard.service` đặt
cho dashboard chạy ở chế độ cửa sổ phủ kín màn hình (`maximize`, thử `fullscreen`, rồi `window` nếu
Weston ngắt kết nối) và chỉ vẽ nội dung trong vùng nhìn thấy `DASH_VIEW_W x DASH_VIEW_H` (1024x600) ở
góc trên-trái. Cửa sổ thường bị Weston đặt lệch nên không dùng làm mặc định. `DASH_PANEL_H` (mặc định 32)
là chiều cao thanh panel; `DASH_DEBUG=1` vẽ viền đỏ quanh vùng nội dung để căn chỉnh.

## Thời gian khởi động

Đo bằng `systemd-analyze`: kernel 2.9 s + userspace ~5 s, nhưng toàn bộ máy mất **2 phút 8 giây** vì
`systemd-networkd-wait-online` chờ hết timeout (eth0 không có cáp; eth1 IP tĩnh do dronebridge đặt
nên networkd cứ "configuring" chờ DHCP). `dronebridge` chờ `network-online.target`, và `hdmi-dashboard`
chờ `dronebridge`, nên màn hình chỉ hiện sau 2 phút dù Weston đã lên từ giây ~7.

Đã sửa: `dronebridge` dùng `After=network.target wifi-up.service` + `wait-route.sh` (chờ tối đa 25 s cho
route mặc định của Wi-Fi, luôn thoát 0); `hdmi-dashboard` chỉ chờ `weston`; `systemd-networkd-wait-online`
bị `disable`. Board có RTC chạy đúng giờ nên khởi động sớm không gây sai giờ khi xác thực.
Kiểm tra sau reboot: `systemd-analyze` và `systemd-analyze critical-chain dronebridge.service`.

Tối ưu CPU dashboard: vẽ một lượt, bỏ qua chữ ngoài vùng nhìn thấy, cache font (27% -> ~8% một nhân).

## Camera và Docker

- OV5647 (CAM0) stream 640x480, tối đa 25 fps, H.264 phần mềm (libx264), qua
  `Find_landing/camera_streamer_imx93.py`. Chưa có nhận dạng điểm hạ cánh và overlay.
- Màu do CPU xử lý (board không có ISP), chưa hiệu chuẩn.
- Web dò camera bằng `media-ctl`; nút tắt nguồn/khởi động lại kiểm tra mật khẩu sudo.
- Cài bằng Docker và các lưu ý phần cứng: [docker/frdm-imx93/README.md](../docker/frdm-imx93/README.md).
