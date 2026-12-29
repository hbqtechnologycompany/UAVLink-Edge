# UAVLink ESP32-P4 (Waveshare ESP32-P4-NANO)

Bản ESP32 của UAVLink-Edge (tham chiếu nhánh `V1.5.0-cm5`). ESP-IDF **v6.0**.

| Thư mục | Chip | Vai trò |
|---|---|---|
| `Main_P4/` | ESP32-P4 | Ứng dụng chính: camera H.264/RTSP, cảm biến và EKF2, Wi-Fi qua C6 |
| `WIFI_ESP32C6_Mini/` | ESP32-C6 | Wi-Fi/BLE co-processor: slave chính thức `esp_hosted` 2.13.1 |

P4 và C6 nói chuyện qua SDIO trên board: CLK=18, CMD=19, D0..D3=14..17, reset C6=54.

Phiên bản firmware P4: **1.2.0** (đặt trong `Main_P4/CMakeLists.txt`). Cấu hình nằm ở `sdkconfig.defaults`; `sdkconfig` không đưa lên git.

## Build

Mở terminal ESP-IDF v6.0, chạy trong từng thư mục:

```powershell
idf.py build
idf.py -p COMx flash monitor
```

Target đã khai trong `sdkconfig.defaults`, không cần `set-target`.

### Thứ tự nạp lần đầu

1. **C6**: chỉ nạp khi cần. Board thử nghiệm đã có sẵn firmware slave chạy được (console P4 in `Identified slave [esp32c6]`, lệnh `wifi scan` thấy mạng). Nếu cần nạp, dùng UART0 riêng của C6 bằng USB-UART **3,3 V** (xem bảng dưới).
2. **P4**: đặt SSID/mật khẩu bằng `idf.py menuconfig` > *UAVLink P4*, rồi nạp qua cổng Type-C.

### Đấu dây nạp C6 (header P2, theo `Docs/ESP32-P4-NANO-schematic.pdf`)

| Chân P2 | Net | Nối tới |
|---|---|---|
| 20 | `C6_U0RXD` | TXD của USB-UART |
| 22 | `C6_U0TXD` | RXD của USB-UART |
| 26 | GND | GND của USB-UART |
| 24 | `C6_IO9` | GND (jumper, chỉ khi nạp) |

Không nối 3V3/5V của USB-UART: board lấy nguồn từ Type-C. Trên P2, chân 1 là 5V và chân 5 là 3V3, đếm kỹ trước khi cắm.

1. Rút nguồn, đấu dây theo bảng.
2. Giữ nút BOOT, cắm Type-C, rồi nhả BOOT (P4 vào chế độ nạp, C6 khởi động với IO9 thấp).
3. Trong `WIFI_ESP32C6_Mini/`: `idf.py -p COMx flash` (COM của USB-UART).
4. Rút nguồn, tháo jumper chân 24, cấp nguồn lại.

File gộp sẵn (nạp ở địa chỉ `0x0`, không cần build): `WIFI_ESP32C6_Mini/release/C6_esp_hosted_2.13.1_full.bin`

```powershell
esptool --chip esp32c6 -p COMx -b 460800 erase-flash
esptool --chip esp32c6 -p COMx -b 460800 write-flash 0x0 C6_esp_hosted_2.13.1_full.bin
```

Sau `erase-flash` phải đưa C6 vào chế độ nạp lại (giữ chân 24 nối GND, chạm chân 13 xuống GND rồi nhả).

Tuỳ chọn: chân **13** là `GPIO54` = `C6_CHIP_PU`. Chạm chân 13 xuống GND rồi nhả sẽ reset riêng C6 (không cần rút nguồn), chỉ làm khi P4 đang ở chế độ nạp. `C6_IO8` đã có điện trở kéo lên 10K trên board, không cần nối.

### Cách nhanh: nạp C6 qua chính P4 (không cần đấu dây)

Dùng khi C6 còn chạy được. Để ảnh C6 vào ngăn trống `ota_1` của P4 rồi gõ lệnh `c6ota` ở console:

```powershell
esptool --chip esp32p4 -p COM21 write-flash --force 0x420000 WIFI_ESP32C6_Mini\build\network_adapter.bin
# console P4, sau khi khởi động xong:
c6ota <kích thước file network_adapter.bin tính bằng byte>
```

### Cách khác: nạp C6 bằng USB gốc của C6 (không cần USB-UART)

| Chân P2 | Net | Dây USB (màu thường gặp) |
|---|---|---|
| 21 | `C6_IO12` | D− (trắng) |
| 23 | `C6_IO13` | D+ (xanh lá) |
| 26 | GND | GND (đen) |

Không nối dây 5V (đỏ). Vẫn đưa P4 vào chế độ nạp (giữ BOOT khi cắm Type-C). Nếu cổng COM của C6 không tự vào chế độ nạp, nối thêm chân 24 xuống GND và reset C6. Cách này chưa thử trên board.

Nạp firmware C6 này sẽ ghi đè firmware đang có trên C6 (ví dụ Zigbee NCP của `fw_c6_ncp`).

## Mạng

| Giao diện | Cấu hình | Dùng cho |
|---|---|---|
| Ethernet | DHCP; quá 15 giây không ai cấp thì 10.41.10.10/24, không gateway | Cắm router: đường Internet chính (ưu tiên hơn Wi-Fi). Nối thẳng thiết bị: IP tĩnh |
| Wi-Fi STA | DHCP | Server / cloud khi không cắm dây |

## Wi-Fi lúc được lúc không (chưa giải quyết)

Trên board đang dùng, ở một số lần khởi động Wi-Fi bắt tay được nhưng không gói nào qua lại (không nhận IP). Đã thử đổi router, mật khẩu, chuẩn 11b/n/ax, công suất, gộp gói, tắt Bluetooth, C6 build bằng IDF 6.0 và 5.5.4: vẫn còn. Cần ổn định thì cắm dây mạng.

Cách chữa tạm trong firmware: không có đường mạng nào sau 25 giây thì board tự khởi động lại (tối đa 20 lần liền), đã từng có mạng rồi mất thì đợi 90 giây.

## Lưu ý phiên bản

- Host (`Main_P4/main/idf_component.yml`) và slave C6 phải cùng phiên bản `esp_hosted` (2.13.1).
- `esp_wifi_remote` ghim 1.6.3: bản mới hơn khiến component manager xét `esp_hosted` 3.x và cmake báo `Missing required kconfig option`.
- Không bật `MINIMAL_BUILD` cho `Main_P4` khi chưa kiểm tra lại cấu hình `esp_hosted`.
- Chip P4 trên board là rev v1.0: giữ `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`.
- Nếu component manager báo lỗi `file://C:\Espressif\tools`, chạy `Remove-Item env:IDF_COMPONENT_LOCAL_STORAGE_URL` rồi build lại.
- Trong `main/idf_component.yml` của C6 đã bỏ dependency `cmd_system` (không dùng; gây lỗi khi ESP-IDF và dự án khác ổ đĩa).

## Camera OV5647 và H.264 (Main_P4)

OV5647 (cổng CSI) → ISP (RAW10 → YUV420, tự phơi sáng và cân bằng trắng) → **H.264 phần cứng** → đẩy **RTSP qua TCP** lên MediaMTX, giống đường `<uuid>/cam0` của bản CM5.

| Thông số | Mặc định | Đổi ở đâu |
|---|---|---|
| Cảm biến | 1280x960 binning, 45 fps | `menuconfig` > *Component config* > *Espressif Camera Sensors* |
| Tần số phát | tối đa 30 fps (bỏ bớt khung trước khi nén) | `menuconfig` > *UAVLink P4* |
| Bitrate | 4000 kbit/s | console `camera bitrate` |
| GOP | 1 khung I mỗi giây | — |
| Lật ảnh | tắt | `menuconfig` > *UAVLink P4* |

Độ phân giải phải có chiều rộng và cao chia hết cho 16, nên 1920x1080 của cảm biến không dùng được trực tiếp.

### Xem trực tiếp (không cần server)

Để trống `camera url` (hoặc `camera url off`), rồi mở `rtsp://<ip-P4>:8554/cam0` bằng VLC hoặc `ffplay`. Xem IP bằng lệnh `wifi`. Mỗi lúc chỉ một người xem.

Nên để VLC dùng TCP: `vlc --rtsp-tcp rtsp://<ip-P4>:8554/cam0` (hoặc Tools > Preferences > Input/Codecs > *Live555 stream transport* = TCP). Qua Wi-Fi, UDP (mặc định của VLC) có lần mất khoảng 9% gói, gây vỡ hình.

### Đẩy lên server

1. Trên PC cùng mạng, chạy [MediaMTX](https://github.com/bluenviron/mediamtx) với cấu hình mặc định (cổng 8554).
2. Ở console P4 gõ `wifi <ssid> <mật khẩu>`; board khởi động lại và nhận IP từ router. PC phải cùng mạng.
3. Ở console P4, `<IP-PC>` là địa chỉ của máy chạy MediaMTX:
   ```
   camera url rtsp://<IP-PC>:8554/test/cam0
   camera status
   ```
4. Xem: `ffplay -rtsp_transport tcp rtsp://<IP-PC>:8554/test/cam0`, hoặc mở `http://<IP-PC>:8889/test/cam0` (WebRTC).

Địa chỉ lưu trong NVS; `camera url off` để tắt. Mất kết nối thì firmware tự thử lại mỗi 3 giây.

### Giới hạn

- Đã chạy trên ESP32-P4-NANO + OV5647, xem trực tiếp qua Wi-Fi: VLC hiển thị được hình; đo bằng script, TCP không mất gói, khoảng 15–25 fps tuỳ sóng; UDP 27 fps nhưng có mất gói. Chế độ đẩy lên MediaMTX chưa thử.
- RTSP không có xác thực (bản CM5 cũng không dùng) và không mã hoá.
- Một camera, chỉ phát đi; chưa có overlay, ghi file, nhận diện điểm hạ cánh hay trạng thái camera qua MAVLink.
- `esp_h264` 1.4.x gọi một hàm không có trong IDF 6.0 đang cài: bù bằng `Main_P4/compat/esp_h264_idf6.h`. Khi nâng IDF hoặc component, kiểm tra xem còn cần không.

## Cảm biến và EKF2 (Main_P4)

P4 đọc trực tiếp module **HBQ_IMU_A** (`IMU_A_REV1.2`) và chạy lõi **EKF2 của PX4** (`Main_P4/components/px4_ekf2`). Không dùng GPS.

| Cảm biến | Bus | Cách dùng |
|---|---|---|
| ICM-42688-P (U1) | SPI2, CS1 | FIFO 2 kHz, bù coning, EKF instance 0 |
| ICM-45686 (U5) | SPI2, CS2 | FIFO 1,6 kHz, bù coning, EKF instance 1 |
| IIS3DWB (IC2) | SPI3 | 26,7 kHz, chỉ giám sát rung |
| IIS2MDC (IC1) | I2C 0x1E | la bàn, dùng chung cho hai EKF |
| BMP581 (U2) | I2C 0x46/0x47 | độ cao chính |
| ICP-20100 (U3) | I2C 0x63/0x64 | độ cao dự phòng, bù lệch so với BMP581 |
| EEPROM AT24C64 (U4) | — | không dùng |

Bộ chọn chuyển sang EKF còn lại khi instance đang dùng mất dữ liệu hoặc báo lỗi, hoặc khi nó có tỉ số innovation kém hơn kéo dài. Đây là bản rút gọn của `EKF2Selector`.

### Đấu dây J1 (module) vào header P1 (P4-Nano)

J1 là đầu nối `BM20B(0.8)-34DP` bước 0,8 mm: cần đầu đối `BM20B(0.8)-34DS` trên một board chuyển.

| J1 | Tín hiệu | P4 GPIO | Chân P1 |
|---|---|---|---|
| 20 | SPI SCK | 20 | 13 |
| 24 | SPI MOSI | 21 | 15 |
| 22 | SPI MISO | 22 | 16 |
| 33 | CS1 (42688) | 23 | 7 |
| 4 | CS2 (45686) | 26 | 21 |
| 5 | I2C SDA | 7 | 3 |
| 7 | I2C SCL | 8 | 5 |
| 32 | 3V3_SENSOR2 | 3V3 | 1 |
| 16 | 3V3_SENSOR4 | 3V3 | 17 |
| 10 | SPI3 SCK (IIS3DWB) | 4 | P1.12 |
| 14 | SPI3 MOSI | 5 | P1.11 |
| 12 | SPI3 MISO | 33 | P1.24 |
| 2 | SPI3 CS | 2 | **P2.11** |
| 6 | 3V3_SENSOR3 | 3V3 | 1 hoặc 17 |
| 1, 8, 13, 17, 18, 21, 25, 26, 34 | GND | GND | 9, 14, 20, 25 |

Không cần nối các chân DRDY (firmware đọc FIFO). Đổi chân trong `menuconfig` > *UAVLink P4*.

**Không nối J1.28 (5V heater) và J1.30 (HEATER).**

### Lần chạy đầu

1. **Không cần module:** bật `menuconfig` > *UAVLink P4* > *Du lieu cam bien gia lap*. Log `ekf2` phải về gần `rpy 0 0 0`, `tilt 1 yaw 1 mag 1 baro 1`.
2. **Module thật:** gõ `status` ở console. Cả hai IMU phải có (~2000 Hz và ~1600 Hz), board nằm ngang thì `accel` z gần **-9.8**.
3. **Kiểm tra chiều trục:** mũi lên thì pitch dương, nghiêng phải thì roll dương, quay theo chiều kim đồng hồ (nhìn từ trên) thì yaw tăng. Làm với cả hai IMU (rút CS để thử từng chip).
4. Hiệu chuẩn theo mục dưới.

Chiều trục lấy theo cấu hình PX4 của bản A (`-R 27` cho 42688, `-R 12` cho 45686, `-R 4` cho IIS3DWB). Chưa kiểm chứng trên phần cứng.

### Console (cổng Type-C, `idf.py monitor`)

| Lệnh | Tác dụng |
|---|---|
| `status` | tư thế, độ cao, trạng thái từng cảm biến và EKF |
| `cal gyro` | để yên 5 giây |
| `cal accel` | gõ 6 lần, mỗi lần một mặt: ±x, ±y, ±z hướng lên |
| `cal mag [giây]` | xoay board đủ mọi hướng (mặc định 60 giây) |
| `cal show` / `cal clear` | xem / xoá hiệu chuẩn |
| `param list` / `param set <tên> <giá trị>` / `param reset` | tham số EKF2 |
| `output <ip\|broadcast> [cổng]` | đích MAVLink |
| `wifi <ssid> <mật khẩu>` / `wifi` / `wifi forget` | kết nối Wi-Fi (DHCP), xem IP, tắt |
| `camera status` / `camera url <rtsp://…\|off>` / `camera bitrate <kbit/s>` | camera |
| `log <giây>` | chu kỳ in trạng thái, `0` = tắt |

Hiệu chuẩn và tham số được lưu trong NVS. Sau khi lưu, EKF tự khởi tạo lại.

Không có GPS nên độ từ thiên phải nhập tay, ví dụ `param set ekf2_mag_decl -1.5` (tra giá trị tại nơi dùng). Để 0 thì yaw tính theo Bắc từ.

### Đầu ra MAVLink v2

`HEARTBEAT`, `SYS_STATUS` 1 Hz; `ATTITUDE`, `ATTITUDE_QUATERNION`, `HIGHRES_IMU`, `ALTITUDE` 10 Hz; `VIBRATION` 1 Hz. System id mặc định 1, component `AUTOPILOT1`, khai là quadrotor/PX4. Gửi tới server qua VPN, đồng thời broadcast trong mạng nội bộ cổng 14550. Header MAVLink trong `Main_P4/components/mavlink` sinh từ `common.xml` của PX4-Autopilot-HBQ.

### Giới hạn và lỗi đã biết

- **ICP-20100** (áp kế dự phòng) đôi khi khoá sau khi nạp code; ngắt nguồn rồi cấp lại thì chạy. BMP581 vẫn hoạt động.
- IIS3DWB chưa được thử (chưa hàn trên mạch mẫu).
- Hiệu chuẩn, chiều trục và hướng la bàn chưa được kiểm chứng bằng cách xoay mạch thật.
- Không có GPS: vị trí và vận tốc ngang không quan sát được. Dùng được tư thế, hướng và độ cao áp kế.
- Luôn coi là đang ở mặt đất (`in_air = false`), chưa dùng cho điều khiển bay.
- Chưa bù nhiệt IMU, chưa điều khiển heater.
- MAVLink chỉ xử lý lệnh camera `#42996`, không thi hành lệnh bay.
- Driver I2C của ESP-IDF 6.0 được vá trong `Main_P4/components/esp_driver_i2c` (tìm chú thích `UAVLink fix`).

## Điều khiển camera từ Pilot (`camctl.cpp`)

Theo hợp đồng "Pilot UI — Gimbal và Object Tracking": nhận `QCC_CAMERA_CONTROL` (#42996) từ Router, gửi `QCC_CAMERA_STATUS` (#42997, component 100) 1 Hz cho MainCam và trả lời ngay mỗi lệnh. Định dạng được đối chiếu với hai khung mẫu lúc build (`static_assert`).

Board **chưa có gimbal và bộ bám đối tượng**: `capabilities = 0` (Pilot không bật nút), chỉnh góc và bám trả `result = 3`, `tracking_stop` trả `1`.

## Hướng cảm biến

Hướng gốc lấy từ PX4 `boards/px4/fmu-v6x-hbq/init/rc.board_sensors` (ICM-42688-P `-R 27`, ICM-45686 `-R 12`, IIS3DWB `-R 4`, IIS2MDC không xoay), viết trong `imu.cpp` (`to_body`), `env_sensors.cpp`, `vibration.cpp`.

Khi linh kiện hàn lệch, không cần sửa code: làm trên web theo hình hướng dẫn (**Cài đặt → Thiết lập cảm biến**, trang `orient.html`, kiểu QGroundControl: hướng lắp, con quay, gia tốc 6 mặt, la bàn, so hướng) hoặc dùng console. Xoay thêm theo bước 90°, áp sau hiệu chuẩn, lưu trong NVS (`orient.cpp`). IIS3DWB chưa áp dụng.

```
orient level        # đặt mạch đúng tư thế lắp
orient nose         # nhấc cạnh làm mũi lên rồi gõ: tự đặt hướng cả mạch
orient check 30     # xoay mạch theo cả 3 trục ; so IMU2 và la bàn với IMU1
orient apply        # lưu kết quả
orient set imu1 6   # hoặc đặt tay: <imu0|imu1|mag|board> <0..23>
orient              # xem; orient reset để về mặc định
```

`board` xoay cả ba cùng lúc, dùng khi mạch lắp xoay so với thân máy bay.

## Web trên board (Main_P4)

Mở `http://<ip-P4>/` (chỉ http). Mỗi trang là file tĩnh nén gzip trong flash (1–6 KB).

| Trang | Nội dung |
|---|---|
| `/` | Tổng quan, đánh giá kết nối theo từng chặng |
| `camera.html` | Video (lấy từ máy chủ video, board không phát thêm luồng) |
| `imu.html` | Tư thế EKF2, tình trạng cảm biến |
| `connect.html`, `tokens.html` | Server, VPN, Wi-Fi, mã truy cập |
| `settings.html`, `log.html` | Bitrate, hiệu chuẩn, dòng lệnh, nhật ký |

- Nguồn ở `Main_P4/main/web/`, `Main_P4/tools/gz.py` nén lúc build.
- Số liệu do board **tự đẩy** (`/api/live`, Server-Sent Events): tư thế 10 lần/giây bằng nhịp MAVLink, trạng thái 1 lần/giây.
- **Tối đa 3 thiết bị** (tính theo IP). Thiết bị im lặng quá 30 giây bị ngắt và mất chỗ; thiết bị thứ 4 nhận lỗi 503.
- Web chỉ chạy được các lệnh `status`, `cal`, `camera`, `server`, `wifi`, `reboot`. Lệnh khác phải dùng cổng USB.
- **Không có mật khẩu**: ai cùng mạng đều mở được; shared secret gõ trên trang đi qua HTTP không mã hoá.

### Đánh giá kết nối

Trang chủ gộp thành một khối cho khách hàng: một câu kết luận, bốn số và biểu đồ tốc độ 5 phút (mỗi giây một điểm, vạch đỏ là lúc Wi-Fi chập chờn). Đo trong `netmon.cpp`:

| Trên trang | Đo bằng |
|---|---|
| Tốc độ gửi lên | byte video đưa vào TCP + byte MAVLink, mỗi giây |
| Gói MAVLink gửi lên | số gói gửi qua VPN và số gói không gửi được |
| Gói nhận từ server | gói MAVLink server gửi xuống (chỉ đếm, board không thi hành) |
| Sóng Wi-Fi, trễ | RSSI; ping router mỗi giây |
| Mất gói | ping router và ping server qua VPN, 5 phút gần nhất |

## Cài Wi-Fi và ThingsBoard

Cài Wi-Fi bằng app HBQ qua Bluetooth (`HBQ.UAVLink_P4_<serial>`), trang `connect.html`, hoặc lệnh `wifi <tên> <mật khẩu>`. Board nhớ 5 mạng gần nhất.

ThingsBoard chỉ nhận **thông tin cố định** (địa chỉ IP, Drone ID, serial, firmware, phần cứng), gửi một lần bằng HTTP khi app cấp token rồi dừng, không giữ kết nối. Chỉ gửi lại khi token hoặc chính các thông tin đó đổi. Lệnh: `tb`, `tb send`.

## Tác vụ (FreeRTOS)

| Tác vụ | Ưu tiên | Nhân | Việc |
|---|---|---|---|
| `imu` | cao nhất − 1 | 1 | đọc FIFO IMU |
| `ekf2` | 10 | 0 | ước lượng |
| `env` | 5 | 0 | la bàn, áp kế |
| `camera` / `rtsp` | 5 | 1 / 0 | mã hoá / gửi video |
| `net` | 4 | 0 | máy trạng thái Wi-Fi; nhịp 1 giây cho đo mạng và web |
| `cloud` | 4 | 0 | máy trạng thái server, VPN; gửi thông tin ThingsBoard |
| `telemetry` | 4 | 0 | MAVLink |
| `httpd` | 3 | 0 | web |
| `hbq_ble_worker` | 2 | — | lệnh từ app |

Chỉ `net` gọi `esp_wifi_*`. Hiệu chuẩn từ web chạy trong tác vụ tạm, xong tự xoá.

## Server đội bay và VPN (Main_P4)

Theo giao thức của bản CM5: đăng ký và xác thực qua TCP 5770 (HMAC-SHA256), WireGuard, MAVLink tới `10.8.0.1:14550`, RTSP đẩy lên `rtsp://<server>:8554/<uuid>/cam0`.

```
server set <ip-server> new <shared_secret>   # tạo UUID mới, không dùng lại UUID của thiết bị khác
server register                              # một lần, server cấp khoá riêng
server on
server                                       # xem trạng thái
server key <số giờ|show|delete>              # mã truy cập có thời hạn
```

Cấu hình và khoá lưu trong NVS của board, không nằm trong mã nguồn. Đã thử với server thật: đăng ký, xác thực, VPN, tạo mã truy cập và đẩy video. Chưa kiểm chứng MAVLink nhận được ở phía server.

Server chỉ nhận video tối đa **1280x720** (lớn hơn thì trả 400 hoặc ngắt phiên), nên firmware cắt đều trên dưới khung 1280x960 của cảm biến.

## Chưa có

Chuyển tiếp MAVLink từ thiết bị khác (Pixhawk), nhận lệnh MAVLink từ server.
