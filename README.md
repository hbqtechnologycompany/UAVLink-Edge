# UAVLink-Edge (DroneBridge) cho NXP FRDM-IMX93

Phần mềm máy tính đồng hành (companion computer) cho UAV, chạy trên board **NXP FRDM i.MX93** (Yocto, aarch64). Nhánh này là bản port `V1.5.0-IMX93`, tách ra từ `V1.5.0-cm5` (Raspberry Pi CM5).

Tài liệu gồm hai phần: **mô tả dự án** (mục "Dự án là gì") và **hướng dẫn cụ thể** dựng lại board từ đầu: cài lại image/boot → mạng → tải code từ git → cài và chạy (mục 0 trở đi).

## Mục lục

- [Dự án là gì](#dự-án-là-gì)
- [Cấu trúc mã nguồn](#cấu-trúc-mã-nguồn)
- [Các nhánh](#các-nhánh)
- [0. Chuẩn bị](#0-chuẩn-bị) · [1. Cài lại image / boot](#1-cài-lại-image--boot-uuu) · [2. Tài khoản](#2-lần-boot-đầu-tài-khoản) · [3. Mạng](#3-mạng) · [4. Tắt máy](#4-tắt-máy-đúng-cách) · [5. HDMI](#5-màn-hình-hdmi-waveshare-7-1024x600)
- [6. Tải code từ git](#6-tải-code-từ-git-về) · [7. Cài Go và cài đặt](#7-cài-go-aarch64-và-cài-đặt-dự-án) · [8. Đăng ký và chạy](#8-đăng-ký-thiết-bị-lần-đầu-và-chạy) · [9. Quản lý](#9-quản-lý-hằng-ngày) · [10. Sự cố](#10-xử-lý-sự-cố) · [11. Git](#11-quy-tắc-làm-việc-với-git)

**Cách đọc mức độ chắc chắn**
- Không có nhãn: lấy từ repo (`install/frdm-imx93/*`, `docs/FRDM_IMX93_PORT.md`) hoặc đã chạy thật trên board trong quá trình bring-up.
- **[Chưa kiểm chứng]**: suy luận hoặc chưa chạy thử; kiểm tra lại trước khi dựa vào.

---

## Dự án là gì

UAVLink-Edge (module Go tên `DroneBridge`, Go 1.24.4) là cầu nối **MAVLink** giữa bộ điều khiển bay (PX4/Pixhawk) và hệ thống **QCC Cloud Control Station**. Chương trình chạy trên máy tính đồng hành gắn cùng UAV, nhận MAVLink từ flight controller và chuyển lên trạm điều khiển qua đường truyền an toàn, đồng thời cung cấp giao diện quản lý tại chỗ.

Chức năng chính (theo tài liệu và mã nguồn trong repo):

| Chức năng | Mô tả ngắn |
|---|---|
| Chuyển tiếp MAVLink | Chuyển hai chiều giữa Pixhawk và server qua UDP (gói `forwarder`, thư viện `gomavlib`) |
| Xác thực thiết bị | TCP (cổng 5770) với HMAC-SHA256, đăng ký thiết bị lần đầu để lấy `secret_key` (gói `auth`) |
| VPN | Sau khi xác thực, MAVLink đi qua tunnel WireGuard (gói `vpn`) |
| Dashboard web | HTTP `:8080`: trạng thái hệ thống, thống kê gói tin, log trực tiếp, sửa tham số (gói `web`) |
| Chuyển mạng WiFi/4G | Policy-Based Routing và failover (`Module_4G`, `Module_Cellular`, `network`); **tắt trên IMX93** |
| Phát hiện điểm hạ cánh | Nhận dạng ArUco và chữ "H" từ camera (`Find_landing`, `camera`); **chưa hỗ trợ trên IMX93** (camera chỉ stream) |
| Gimbal | Điều khiển gimbal C-20T qua UART/PWM (`gimbal`) |
| Hiển thị tại chỗ | OLED/LCD (`lcd_monitor`, tắt trên IMX93) và bảng điều khiển HDMI GTK3 (`install/frdm-imx93/hdmi_dashboard.py`) |

Bản port IMX93 khác bản CM5 ở những điểm sau (xem `docs/FRDM_IMX93_PORT.md`):
- Pixhawk nối qua **Ethernet UDP trên `eth1`** (IP `10.41.10.10`, Pixhawk `10.41.10.2`); `eth0` dành cho LAN/SSH.
- Mạng ra ngoài là **Wi-Fi** (`mlan0`); tắt 4G và LCD/OLED. Camera OV5647 stream được 640x480 qua mã hóa phần mềm (mục [Camera trên IMX93](docker/frdm-imx93/README.md)). Cấu hình: `config.yaml` ở gốc repo (file duy nhất).
- Helper mạng dùng `ip` nếu có, ngược lại dùng `ifconfig`; chỉ dùng `sudo` khi không phải root (`forwarder/netcmd.go`).
- Board không có trình duyệt, nên có bảng điều khiển HDMI GTK3 chạy trên Weston, đọc `http://127.0.0.1:8080/api/status`.

Luồng tổng quát:

```
PX4/Pixhawk ──UDP (eth1)──▶ dronebridge ──auth TCP :5770──▶ Auth server
                                │
                                └──WireGuard (UDP)──▶ MAVLink router (QCC Cloud)
                                │
                                └──HTTP :8080 ──▶ dashboard web / HDMI dashboard
```

## Cấu trúc mã nguồn

| Thư mục / file | Nội dung |
|---|---|
| `main.go`, `config/` | Điểm vào, nạp và kiểm tra cấu hình YAML |
| `auth/` | Client xác thực TCP, HMAC, lưu `.drone_secret` |
| `forwarder/` | Cầu nối MAVLink Pixhawk ↔ server, theo dõi IP (`netcmd.go`: helper `ip`/`ifconfig`) |
| `vpn/` | Quản lý WireGuard (userspace) |
| `web/` | Máy chủ HTTP và giao diện web nhúng |
| `mavlink_custom/`, `companion/`, `px4mode/` | Bản tin MAVLink tùy chỉnh (ID 42999), định danh companion, chế độ bay PX4 |
| `metrics/`, `logger/` | Số liệu cho `/api/status`, ghi log |
| `network/`, `Module_4G/`, `Module_Cellular/` | Routing, 4G/WiFi failover (bản CM5) |
| `camera/`, `Find_landing/` | Camera, phát hiện điểm hạ cánh |
| `gimbal/`, `lcd_monitor/` | Gimbal, màn LCD/OLED |
| `install/` | Script cài đặt; `install/frdm-imx93/` là phần dành riêng cho board này |
| `etc/` | Unit systemd (bản CM5) và udev |
| `docker/` | Triển khai bằng Docker: CM5 ở gốc, IMX93 ở `docker/frdm-imx93/` |
| `docs/` | Tài liệu kiến trúc; bản port IMX93: `docs/FRDM_IMX93_PORT.md` |
| `vendor/`, `third_party/` | Thư viện Go đã vendor, driver bên thứ ba |
| `config.yaml` | Cấu hình duy nhất, cho IMX93 (bản CM5 ở nhánh `V1.5.0-cm5`) |

Tài liệu kiến trúc gốc (viết cho bản CM5, còn đúng ở phần lõi): `docs/SYSTEM_ARCHITECTURE.md`, `docs/STARTUP_FLOW.md`, `docs/NETWORK_MANAGEMENT.md`, `DRONEBRIDGE_CODEBASE_KNOWLEDGE.md`. Bản CM5: `README_Dronebridge.md`.

## Các nhánh

| Nhánh | Dùng cho |
|---|---|
| `V1.5.0-cm5` | Raspberry Pi CM5 |
| **`V1.5.0-IMX93`** | **NXP FRDM-IMX93 (nhánh này)**, tách ra từ `V1.5.0-cm5` |

---

## 0. Chuẩn bị

| Cần có | Ghi chú |
|---|---|
| Board FRDM i.MX93 + nguồn USB-C PD vào **P1** | Kiểm tra yêu cầu điện áp của P1 trong UM12181 (**[Chưa kiểm chứng]** 12–20 V) |
| Cáp USB-C dữ liệu → **P2 (USB1 OTG)** | Dùng để UUU nạp. Phải là cáp có dây dữ liệu |
| Cáp USB → **P16 (Debug)** | Hiện ra COM18 và COM19 (chip CH342), console dùng **COM19**, 115200 |
| microSD (đã dùng thẻ 64 GB) cắm vào **P13** | Hoặc ghi thẳng vào eMMC 32 GB |
| Cáp mạng cắm vào cổng `eth0` | Dùng cho LAN/SSH. `eth1` dành cho PX4/Pixhawk (xem mục 7) |
| Màn hình Waveshare 7" 1024x600 qua HDMI (P5) | Xem mục 5 |
| Máy Windows có `uuu.exe` (bản 1.5.125 trở lên; đã dùng 1.5.243) | https://github.com/nxp-imx/mfgtools/releases |

Thư mục làm việc trên Windows, ví dụ `D:\HBQ_Technology\DuAn_Phattrien\FRDM_IMX93` (các lệnh UUU ở mục 1 chạy trong thư mục `boot`):

```
FRDM_IMX93\
├── boot\
│   ├── uuu.exe
│   ├── imx-boot-imx93frdm-sd.bin-flash_singleboot
│   └── imx-image-full-imx93frdm.rootfs.wic.zst
└── src\
    └── UAVLink-Edge-V1.5.0-IMX93\     (mã nguồn, README này)
```

### 0.1 Sao lưu trước khi ghi lại image (ghi image sẽ **xóa sạch** thiết bị đích)

Nếu board cũ còn chạy được, chép ra máy Windows (thay `<IP>` bằng IP board, PowerShell):

```powershell
scp root@<IP>:/opt/dronebridge/config.yaml .
scp root@<IP>:/opt/dronebridge/.drone_secret .
scp root@<IP>:/opt/dronebridge/vpn_config.json .
scp root@<IP>:/etc/xdg/weston/weston.ini .
scp root@<IP>:/etc/wpa_supplicant.conf .
```

- `config.yaml`, `.drone_secret`, `vpn_config.json` chứa thông tin đăng ký của thiết bị. **Không đưa lên git.**
- `weston.ini` chứa khối ép modeline màn hình (mục 5): có file này thì không phải dò lại.
- File nào không tồn tại thì bỏ qua.

---

## 1. Cài lại image / boot (UUU)

### 1.1 Công tắc SW1

Ký hiệu SW1[3:0] (đã đối chiếu U-Boot, Zephyr, NXP Community):

| Chế độ | SW1[3:0] | SW1-1 | SW1-2 | SW1-3 | SW1-4 |
|---|---|---|---|---|---|
| Serial Download (USB, để nạp) | 0001 | ON | OFF | OFF | OFF |
| eMMC boot | 0010 | OFF | ON | OFF | OFF |
| microSD boot | 0011 | ON | ON | OFF | OFF |

NXP Getting Started viết cùng cấu hình theo thứ tự ngược `SW1[1:4]`: eMMC `0100`, SD `1100`. Đó là cùng một trạng thái. Hãy đối chiếu chữ in trên board trước khi gạt.

### 1.2 Đưa board vào Serial Download và kiểm tra UUU nhận

1. Rút nguồn board. Đặt SW1 = `0001`.
2. Cắm P16 (Debug), P2 (USB1 OTG) vào máy, rồi cấp nguồn P1.
3. Chạy tại thư mục chứa `uuu.exe`:

```powershell
.\uuu.exe -lsusb
```

Kết quả đúng có dòng dạng `MX93  SDPS  0x1FC9  0x014E`. Nếu danh sách rỗng, thường là chưa cắm cáp vào P2 (cổng Debug P16 là UART, UUU không nhận).

### 1.3 Ghi image

**Ghi vào eMMC** (khớp mẫu NXP; xóa hết eMMC):

```powershell
.\uuu.exe -b emmc_all .\imx-boot-imx93frdm-sd.bin-flash_singleboot .\imx-image-full-imx93frdm.rootfs.wic.zst
```

**Ghi vào microSD** (**[Chưa kiểm chứng]**: dạng lệnh suy ra từ `emmc_all`, tài liệu gốc ghi `sd_all` nhưng thiếu file bootloader; nếu UUU báo lỗi cú pháp, đối chiếu mục 2.3 của [Getting Started NXP](https://www.nxp.com/document/guide/getting-started-with-frdm-imx93:GS-FRDM-IMX93)). Cắm thẻ vào P13 trước:

```powershell
.\uuu.exe -b sd_all .\imx-boot-imx93frdm-sd.bin-flash_singleboot .\imx-image-full-imx93frdm.rootfs.wic.zst
```

Nếu gặp `LIBUSB timeout`, kiểm tra lại cáp P2 và cổng USB trên máy.

### 1.4 Chạy từ thiết bị vừa ghi

1. Rút nguồn.
2. Đặt SW1: microSD = `0011`, eMMC = `0010` (nếu chạy eMMC thì tháo thẻ SD).
3. Cấp nguồn P1, mở COM19 (115200) để xem log.

### 1.5 Xác nhận đang boot từ đâu

```sh
findmnt /
lsblk -o NAME,SIZE,TYPE,MOUNTPOINTS
cat /proc/cmdline
```

Trên board đã dùng: `/` nằm trên `mmcblk1p2` (59.4G, thẻ SD) còn `mmcblk0` (28.9G) là eMMC. Chắc chắn nhất là rút thẻ SD và chuyển SW1 sang `0010`; nếu vẫn lên Linux thì board chạy từ eMMC.

---

## 2. Lần boot đầu: tài khoản

Console COM19, đăng nhập `root` (image NXP cho vào không cần mật khẩu).

```sh
passwd                          # đặt mật khẩu root (đừng để trống)
useradd -m -s /bin/sh imx93frdm
passwd imx93frdm
```

- Nếu `useradd` không có (BusyBox), dùng `adduser imx93frdm`.
- **User phải tên `imx93frdm`**: `install/frdm-imx93/install.sh` tìm Go ở `/home/imx93frdm/.local/go/bin/go`. Nếu dùng tên khác, đặt `GO=/đường/dẫn/go` khi chạy script (mục 7).
- Từ user thường, lên root bằng `su -` (user thường không có `poweroff`, `shutdown` trong PATH).

---

## 3. Mạng

### 3.1 Ethernet

- `eth0` (bộ `fec`, 42890000): LAN/SSH, nhận IP DHCP.
- `eth1` (bộ `imx-dwmac`, 428a0000, cổng TSN): nối với PX4/Pixhawk, IP tĩnh do dronebridge tự đặt (`10.41.10.10/24`, theo `config.yaml`; tên là `end1` trên image Debian).

Kiểm tra: `ip -br link`, `ip -br addr`, `ping -c 3 8.8.8.8`.

### 3.2 Wi-Fi (module SDIW612, driver `moal`)

Driver `moal` **không tự nạp**; interface tạo ra tên **`mlan0`** (cùng `uap0`, `wfd0`), không phải `wlan0`. Làm một lần, bằng root:

```sh
# 1) Nạp driver mỗi lần boot
echo "options moal mod_para=nxp/wifi_mod_para.conf" > /etc/modprobe.d/moal.conf
echo "moal" > /etc/modules-load.d/moal.conf

# 2) Nạp ngay và quét mạng để kiểm tra
modprobe moal mod_para=nxp/wifi_mod_para.conf
ip link set mlan0 up
iw dev mlan0 scan | grep SSID

# 3) Tạo cấu hình Wi-Fi (thay SSID, mật khẩu của bạn)
wpa_passphrase "TEN_WIFI" "MAT_KHAU" > /etc/wpa_supplicant.conf
```

Tạo script và service tự kết nối khi boot (`dronebridge.service` yêu cầu `wifi-up.service` nên **bắt buộc phải có**). Chép cả khối vào console một lần (dán từng dòng dễ lỗi):

```sh
cat > /usr/sbin/wifi-up.sh <<'EOF'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
for i in $(seq 1 30); do [ -d /sys/class/net/mlan0 ] && break; sleep 1; done
ip link set mlan0 up
wpa_supplicant -B -i mlan0 -c /etc/wpa_supplicant.conf -D nl80211
udhcpc -i mlan0 -b
EOF
chmod +x /usr/sbin/wifi-up.sh

cat > /etc/systemd/system/wifi-up.service <<'EOF'
[Unit]
Description=Connect Wi-Fi mlan0
After=systemd-modules-load.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/sbin/wifi-up.sh

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl enable wifi-up.service
```

Lưu ý: dùng `/usr/sbin` vì thư mục `/usr/local/bin` không có sẵn trên image này. Sau reboot, kiểm tra:

```sh
ip -br addr show mlan0
systemctl status wifi-up.service --no-pager | head -15
```

### 3.3 DNS

Nếu `ping platform.claude.com` hoặc `git clone` báo không phân giải được tên: `/etc/resolv.conf` trên image này là liên kết hỏng tới `/etc/resolv-conf.connman` (file không tồn tại). Sửa bằng root:

```sh
rm -f /etc/resolv.conf
printf 'nameserver 192.168.1.1\nnameserver 8.8.8.8\n' > /etc/resolv.conf
```

Thay `192.168.1.1` bằng địa chỉ router của bạn nếu khác. Dòng `8.8.8.8` là DNS của Google, xóa nếu không muốn dùng. Đã kiểm chứng: sau reboot file này vẫn còn (`connman` ở trạng thái `inactive`).

### 3.4 Rút ngắn thời gian boot (theo `docs/FRDM_IMX93_PORT.md`)

Nếu không tắt, `systemd-networkd-wait-online` chờ hết timeout, board mất ~2 phút 8 giây mới lên màn hình:

```sh
systemctl disable systemd-networkd-wait-online
```

Kiểm tra sau reboot: `systemd-analyze` và `systemd-analyze critical-chain dronebridge.service`.

### 3.5 SSH từ Windows

```powershell
ssh imx93frdm@<IP-board>
```

IP của `eth0` và `mlan0` do router cấp (ví dụ đã dùng `192.168.1.40` và `192.168.1.121`; địa chỉ của bạn có thể khác). Nếu `Connection refused`, chạy trên board `systemctl status sshd --no-pager | head -8` (**[Chưa kiểm chứng]** sshd có chạy mặc định không).

---

## 4. Tắt máy đúng cách

```sh
su -
poweroff
```

Đợi log báo tắt xong rồi mới rút nguồn P1, tránh hỏng filesystem trên thẻ SD.

---

## 5. Màn hình HDMI (Waveshare 7", 1024x600)

Hiện tượng khi chưa cấu hình: màn hình đen, `cat /sys/class/drm/card0-HDMI-A-1/modes` rỗng, log DRM ghi `Not using 1024x600 mode: BAD`, `weston.service` bị `SEGV`. Weston chạy tay cho ra `no available modes for HDMI-A-1`.

Xử lý theo `docs/FRDM_IMX93_PORT.md`:
- `/etc/xdg/weston/weston.ini` trên board đang dùng có khối `fix_display` **ép modeline 1280x720**. Tấm màn là 1024x600 nên chỉ hiện góc trên-trái, phần dưới và bên phải bị cắt.
- **Đừng** đặt modeline 1024x600 từ EDID (`mode=49.0 1024 1072 1168 1312 600 603 613 624 -hsync -vsync`): Weston bị `ABRT` và màn hình tắt.
- Dashboard HDMI (`hdmi_dashboard.py`) vẽ trong vùng nhìn thấy 1024x600 ở góc trên-trái (`DASH_VIEW_W=1024`, `DASH_VIEW_H=600`) để chống cắt.

Khối `fix_display` **không nằm trong repo**. Khi dựng lại board:
1. Nếu còn file `weston.ini` đã sao lưu ở mục 0.1: chép lại bằng `scp .\weston.ini root@<IP>:/etc/xdg/weston/weston.ini`.
2. Nếu không còn: thêm khối `[output]` ép 720p vào `weston.ini`. **[Chưa kiểm chứng]** modeline CEA 720p60 dưới đây chưa được thử trong phiên bring-up này; hãy so với khối `fix_display` thực tế nếu tìm lại được:

```ini
[output]
name=HDMI-A-1
mode=74.25 1280 1390 1430 1650 720 725 730 750 +hsync +vsync
```

Sau đó `systemctl restart weston`. Nếu màn hình tắt hoặc Weston lỗi, xem `journalctl -u weston -b --no-pager | tail -40`.

---

## 6. Tải code từ git về

Repo: https://github.com/hbqtechnologycompany/UAVLink-Edge.git. Nhánh dùng cho board này là **`V1.5.0-IMX93`** (không dùng `V1.5.0-cm5` hay `main`).

### Cách A: clone thẳng trên board (cần `git` và mạng)

Kiểm tra `which git` trước (**[Chưa kiểm chứng]** image có sẵn `git` hay không). Nếu repo là private, cần tài khoản/token có quyền đọc.

```sh
cd ~
git clone -b V1.5.0-IMX93 https://github.com/hbqtechnologycompany/UAVLink-Edge.git
cd UAVLink-Edge
git log --oneline -3
```

### Cách B: clone trên Windows rồi chép sang board (khi board không có `git`)

```powershell
git clone -b V1.5.0-IMX93 https://github.com/hbqtechnologycompany/UAVLink-Edge.git
tar -czf UAVLink-Edge.tar.gz UAVLink-Edge
scp .\UAVLink-Edge.tar.gz imx93frdm@<IP-board>:~
```

```sh
cd ~
tar -xzf UAVLink-Edge.tar.gz
cd UAVLink-Edge
```

Không commit các file thiết bị: binary `dronebridge`, `.drone_secret`, `vpn_config.json` (đã có trong `.gitignore`).

---

## 7. Cài Go (aarch64) và cài đặt dự án

`go.mod` yêu cầu Go `1.24.4` trở lên. `install.sh` build trực tiếp trên board bằng Go ở `/home/imx93frdm/.local/go`. Cần trống vài trăm MB ở `/`.

Cài Go dưới user `imx93frdm` (**[Chưa kiểm chứng]** URL và bản Go dưới đây, hãy xác nhận trên https://go.dev/dl/ trước):

```sh
mkdir -p ~/.local
cd ~
wget https://go.dev/dl/go1.24.4.linux-arm64.tar.gz
tar -C ~/.local -xzf go1.24.4.linux-arm64.tar.gz
~/.local/go/bin/go version
```

Nếu `wget` của BusyBox không tải được HTTPS, tải file trên Windows rồi `scp` sang board và chạy lại hai lệnh `tar` và `go version`.

Cài đặt (bằng **root**, từ thư mục repo đã tải ở mục 6):

```sh
su -
cd /home/imx93frdm/UAVLink-Edge          # hoặc thư mục bạn đã giải nén
sh install/frdm-imx93/install.sh
```

Script thực hiện:
1. Build `dronebridge` bằng `go build -buildvcs=false -mod=vendor` (vài phút ở lần đầu).
2. Cài vào `/opt/dronebridge`: binary, `wait-route.sh`, `hdmi_dashboard.py`.
3. Tạo symlink `/opt/dronebridge/config.yaml` → `config.yaml` của repo. Nếu ở đó đang có file thật thì đổi tên thành `config.yaml.old-<thời gian>`. Cấu hình bật Ethernet cho Pixhawk và cam0, tắt 4G và LCD/OLED. Về camera, xem [docker/frdm-imx93/README.md](docker/frdm-imx93/README.md).
4. Cài và bật hai service: `dronebridge.service` (chờ Wi-Fi có route, tối đa 25 giây) và `hdmi-dashboard.service` (chờ `weston`).

Nếu Go ở chỗ khác: `GO=/đường/dẫn/go sh install/frdm-imx93/install.sh`.

---

## 8. Đăng ký thiết bị lần đầu và chạy

Đăng ký để lấy `secret_key` (chỉ làm một lần trên mỗi thiết bị):

```sh
systemctl stop dronebridge
cd /opt/dronebridge
./dronebridge --config config.yaml --register
```

Khởi động:

```sh
systemctl start dronebridge hdmi-dashboard
journalctl -u dronebridge -f
```

Chạy thử dashboard HDMI bằng tay (không qua service):

```sh
XDG_RUNTIME_DIR=/run WAYLAND_DISPLAY=wayland-0 python3 /opt/dronebridge/hdmi_dashboard.py
```

Giao diện web (từ máy cùng mạng): `http://<IP-board>:8080/dashboard.html`.

`config.yaml` ở gốc repo là file cấu hình chạy thật (`/opt/dronebridge/config.yaml` là symlink tới nó); chỉnh các mục sau khi cần: `ethernet` (`interface`, `local_ip`, `pixhawk_ip`), `web.port`, `auth` (server xác thực), `vpn`. Dùng `shared_secret` mặc định của upstream, đừng ghi secret riêng của thiết bị vào file này rồi commit.

---

## 9. Quản lý hằng ngày

| Việc | Lệnh |
|---|---|
| Trạng thái | `systemctl status dronebridge hdmi-dashboard --no-pager` |
| Khởi động lại | `systemctl restart dronebridge hdmi-dashboard` |
| Log ứng dụng | `journalctl -u dronebridge -f` |
| Log dashboard | `journalctl -u hdmi-dashboard -f` |
| Thời gian boot | `systemd-analyze` ; `systemd-analyze critical-chain dronebridge.service` |
| Cập nhật code | `git pull` rồi `sh install/frdm-imx93/install.sh` lại (`config.yaml` đã sửa: `git stash` trước, `git stash pop` sau) |

Khi sửa `web/static/mavlink.html` hoặc `app-shell.js`, cập nhật `compute()`, `compute_pills()`, `draw()` trong `hdmi_dashboard.py` cho khớp.

---

## 10. Xử lý sự cố

| Triệu chứng | Nguyên nhân thường gặp | Cách xử lý |
|---|---|---|
| `uuu.exe -lsusb` rỗng | Chưa cắm P2, hoặc SW1 chưa ở `0001` | Cắm cáp dữ liệu vào P2, đặt SW1 = `0001`, cấp lại nguồn |
| UUU `LIBUSB timeout` | Cáp/cổng USB | Đổi cáp, đổi cổng USB trên máy |
| Không thấy `wlan0` | Interface tên `mlan0`, hoặc driver chưa nạp | `lsmod \| grep moal`; `modprobe moal mod_para=nxp/wifi_mod_para.conf`; `ip -br link` |
| Mất Wi-Fi sau reboot | Thiếu file ở mục 3.2 | Kiểm tra `systemctl status wifi-up.service` và `/etc/wpa_supplicant.conf` |
| `Temporary failure in name resolution` | `/etc/resolv.conf` hỏng | Mục 3.3 |
| `poweroff: command not found` | Đang là user thường | `su -` rồi `poweroff` |
| HDMI đen | Weston không có chế độ hiển thị | Mục 5 |
| `install.sh`: không thấy Go | Chưa cài Go, hoặc user khác `imx93frdm` | Mục 7, đặt `GO=...` |
| Màn hình lên rất chậm (~2 phút) | `systemd-networkd-wait-online` chờ timeout | Mục 3.4 |

---

## 11. Quy tắc làm việc với git

- Làm trên nhánh `V1.5.0-IMX93`, không commit vào `V1.5.0-cm5` để tránh lẫn với bản CM5.
- Không commit: binary `dronebridge`, `.drone_secret`, `vpn_config.json`.
- Tài liệu chi tiết bản port: [docs/FRDM_IMX93_PORT.md](docs/FRDM_IMX93_PORT.md). Các tài liệu kiến trúc khác nằm trong `docs/`.
