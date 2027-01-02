# UAVLink ESP32-P4 (Waveshare ESP32-P4-NANO)

Bản ESP32 của UAVLink-Edge (tham chiếu nhánh `V1.5.0-cm5`). ESP-IDF **v6.0**.

| Thư mục | Chip | Vai trò |
|---|---|---|
| `Main_P4/` | ESP32-P4 | Ứng dụng chính: camera H.264/RTSP, cảm biến và EKF2, Wi-Fi qua C6 |
| `WIFI_ESP32C6_Mini/` | ESP32-C6 | Wi-Fi/BLE co-processor: slave chính thức `esp_hosted` 2.13.1 |

P4 và C6 nói chuyện qua SDIO trên board: CLK=18, CMD=19, D0..D3=14..17, reset C6=54.

Firmware P4 **1.4.18-edge-preview** được đặt trong `Main_P4/CMakeLists.txt`. Cấu hình nằm ở `sdkconfig.defaults`. File `sdkconfig` không đưa lên git.

Sơ đồ kiến trúc, phân luồng, các ngưỡng giám sát và quy trình chẩn đoán nằm trong [KNOWLEDGE.md](KNOWLEDGE.md).

## Tính năng chính

- Thu hình OV5647 qua MIPI-CSI, xử lý ảnh bằng ISP, mã hóa H.264 phần cứng và gửi RTSP. Chế độ Auto chuyển giữa 1280×720 và 800×600 khi cần.
- Đọc hai IMU qua SPI, chạy hai lane ước lượng và chọn lane đang khỏe. Hỗ trợ 0, 1 hoặc 2 GPS qua UART, với bộ chọn nguồn chạy riêng.
- Kết nối QCloudStation qua WireGuard, nhận joystick và trao đổi Mission Planner. QoS điều chỉnh tốc độ MAVLink theo tải mạng. Board cũng phát hiện và cung cấp IP qua BLE.
- Web UI có đăng nhập, chỉnh ảnh và tối đa bốn luồng theo dõi trực tiếp. Console USB có công cụ đo EKF, xem sự kiện và chạy mô phỏng rover hoặc drone.

Xem [Hướng dẫn phát triển](Docs/development.md) để chọn module cần sửa, chạy kiểm thử và đo trên board. [Kết quả stress test và giới hạn](Docs/validation.md) phân biệt kết quả của đợt đo 4 giờ với bài kiểm chứng bản vá.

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

OV5647 (MIPI-CSI) → **ISP P4** (Bayer RAW8/RAW10 → YUV420 BT.601 toàn dải) → **PPA** khi thu nhỏ → **H.264 phần cứng** → RTSP/TCP lên MediaMTX theo đường `<uuid>/cam0`. Bộ điều khiển ISP dùng thống kê phần cứng để điều chỉnh ảnh. ISP ghi YUV bằng DMA và bộ mã hóa ghi bitstream thẳng vào buffer gửi. CPU đóng gói RTP, xử lý mạng và cập nhật tham số ISP. [Tài liệu ISP của Espressif](https://docs.espressif.com/projects/esp-idf/en/release-v6.0/esp32p4/api-reference/peripherals/isp.html)

| Thông số | Mặc định | Đổi ở đâu |
|---|---|---|
| Cảm biến | OV5647 800×640 RAW8 hoặc 1280×960 RAW10 binning | Trang Camera |
| Độ phân giải phát tối đa | 800×600 (mặc định) hoặc 1280×720 | Trang Camera > **Lưu vào flash**, rồi khởi động lại |
| Mục tiêu phát | Tự điều chỉnh trong dải 10–30 FPS | Trần cấu hình trong `menuconfig` > *UAVLink P4* |
| Trần bitrate | 1000 kbit/s | console `camera bitrate <kbit/s>` |
| GOP | 1 khung IDR mỗi giây ở tốc độ đặt | — |
| Lật ảnh | tắt | `menuconfig` > *UAVLink P4* |

Chế độ `auto` ưu tiên giữ trên 20 FPS bằng cách giảm bitrate trước. Khi đã chọn 1280×720, firmware chuyển cảm biến sang chế độ 800×600 nếu đường truyền tiếp tục nghẽn, rồi thử lại 720p sau ít nhất 24 giây ổn định ở bitrate phù hợp. Nếu lần thử 720p phải hạ độ phân giải trong khoảng 20 giây, lần thử tiếp theo chờ 48 giây, rồi tối đa 96 giây nếu tiếp tục lặp lại. Khi cần, firmware hạ mục tiêu FPS theo bước 5 trong dải 10–30 FPS. Đổi độ phân giải tự động mở lại phiên RTSP cùng đường dẫn và không cần khởi động lại board. Nếu mất kết nối, FPS thực có thể xuống dưới 10.

`camera status` và `/api/state` hiển thị mục tiêu, FPS đã mã hóa và FPS đã gửi trọn khung vào socket RTSP. `camera profile native` và `camera profile small` cố định cấu hình để đo thử. Dùng `camera profile auto` để khôi phục chế độ tự điều chỉnh.

Trang **Camera** có thanh chỉnh độ sáng, tương phản, bão hòa màu và sắc độ. Bản xem trước áp dụng trực tiếp lên luồng H.264. Nút **Lưu vào flash** lưu độ phân giải tối đa và bốn thông số ISP vào NVS. Việc đổi chế độ cảm biến đã lưu cần khởi động lại một lần. Khi đã chọn 1280×720, firmware tự chuyển giữa 720p và 800×600 trong lúc chạy.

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

## Cảm biến và EKF (Main_P4)

P4 đọc trực tiếp module **HBQ_IMU_A** (`IMU_A_REV1.2`). Mặc định bản preview chạy **EKF 9 trạng thái** cho từng IMU. Trong `menuconfig` > *UAVLink P4*, tắt **EKF 9 trang thai toi uu cho P4** để build với lõi **PX4 EKF2** (`Main_P4/components/px4_ekf2`).

### Lịch chạy và chế độ GPS

Nhân 1 chạy đọc FIFO IMU và EKF ở hai mức ưu tiên liên tiếp, cao hơn camera. Hàng đợi IMU chứa 12 mẫu. EKF bỏ mẫu đã quá 20 ms và đếm vào `stale_drop`. La bàn và áp kế mỗi loại có một ô giữ mẫu mới nhất. Nhân 0 đọc GPS, giám sát độ tươi của nghiệm EKF, ghi log và phục vụ mạng. Dùng `ekfperf` để phân biệt mẫu rớt do hàng đợi đầy và mẫu đã quá hạn.

Task IMU kiểm tra FIFO mỗi 1 ms. Khi một IMU ngừng trả dữ liệu, task cấu hình lại chip theo từng bước và tiếp tục đọc IMU còn lại trong thời gian chờ. La bàn và áp kế dùng lịch I²C lệch pha. Các lượt đọc mẫu IIS2MDC và BMP581 có tối đa một lần thử lại khi gặp timeout hoặc phản hồi lỗi. `ekfperf` hiển thị `input_gt_5000` cho mẫu đến EKF sau 5 ms, `age_gt_5000` cho kết quả xuất sau 5 ms và các bộ đếm lỗi theo từng cảm biến.

Chọn số bộ thu trong `menuconfig` > *UAVLink P4* > **So bo thu GPS doc lap (0/1/2)**:

| Chế độ | Đầu vào và đầu ra |
|---|---|
| 0 | Tư thế, hướng la bàn và độ cao áp kế. Không khởi tạo UART GPS. |
| 1 | UART1 nhận GPS 1. Có vị trí và vận tốc ngang sau khi đủ ba fix đạt chất lượng. |
| 2 | UART1 và UART2 nhận hai bộ thu độc lập. Chọn một bộ theo độ chính xác và chuyển nguồn khi bộ đang dùng hết hạn hoặc bộ kia tốt hơn rõ rệt trong 2,5 giây. Nếu hai nghiệm mâu thuẫn, tạm ngưng xuất vị trí. |

Cấu hình mỗi bộ thu phát **UBX NAV-PVT** (92 byte) qua UART ở cùng baudrate, mặc định 115200. Khai báo GPIO RX riêng cho mỗi UART, mặc định `-1` để tránh tự chiếm chân. Dùng sơ đồ board để chọn chân trống, kết nối TX của bộ thu tới RX 3,3 V của P4 và nối chung GND. Chế độ 2 dùng dự phòng bộ thu, còn heading vẫn lấy từ la bàn. [Định dạng UBX NAV-PVT](https://content.u-blox.com/sites/default/files/documents/M9-MDR-2.16_InterfaceDescription_UBX-22037308.pdf#page=143) · [UART ESP32-P4](https://docs.espressif.com/projects/esp-idf/en/v6.0.1/esp32p4/api-reference/peripherals/uart.html)

Bộ lọc Kalman ngang chạy riêng ở nhịp GPS, giữ mốc N/E khi mất fix tạm thời và tiếp tục cập nhật sau khi có lại fix tốt. GPS không chặn vòng EKF IMU. Khi fix quá 1,5 giây, vị trí hết hiệu lực, MAVLink dừng gửi vị trí và vẫn gửi tư thế khi IMU còn khỏe. Lệnh `gps` và `/api/state` cho biết số UART, nguồn đang chọn, xung đột và trạng thái ước lượng.

Trong phép thử bản 1.4.0 không GPS trên board thật, EKF vẫn cung cấp tư thế khi mở lại phiên QCloudControl. Trong cửa sổ đo 33 giây, có khoảng 7.000 mẫu tư thế mới, với hai mẫu vượt 5 ms và không rớt mẫu ở hàng đợi. Độ tuổi mẫu P99 tích lũy là 2,73 ms. Chế độ có GPS được kiểm thử qua replay UBX trên máy tính. Cần xác nhận thời gian nhận fix, nhiễu và chuyển nguồn với phần cứng GPS thực tế.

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

### EKF 9 trạng thái

- Mỗi IMU cung cấp góc quay và vận tốc tích phân 200 Hz từ FIFO, có bù coning. EKF dự đoán ngay ở nhịp này. Quaternion FRD → NED biểu diễn tư thế, với hiệp phương sai 9 × 9 cho sai số góc ba trục, bias gyro ba trục, vị trí và vận tốc theo trục xuống, và bias gia tốc trên trục đó.
- Gia tốc kế hiệu chỉnh hướng trọng lực khi phát hiện đứng yên. La bàn 50 Hz hiệu chỉnh heading sau bù nghiêng, áp kế 25 Hz hiệu chỉnh cao độ tương đối. Hai IMU dùng chung mốc áp suất. Bộ lọc xét độ tuổi và innovation của phép đo. Mẫu hỗ trợ được đưa vào lần dự đoán đầu tiên có timestamp phù hợp, trong cửa sổ 20 ms. [PX4 EKF2](https://docs.px4.io/main/en/advanced_config/tuning_the_ecl_ekf) và [ArduPilot EKF3](https://ardupilot.org/dev/docs/common-ek3-affinity-lane-switching.html) mô tả các cách dùng nhiều IMU và căn thời gian phép đo.
- `ekfperf` in thời gian từ lúc lấy mẫu ra khỏi hàng đợi đến khi xử lý xong (`work`) và độ tuổi mẫu IMU lúc xuất trạng thái (`age`). P99 là cận trên của nhóm 25 µs. Ngưỡng `age_gt_5000` tương ứng chu kỳ danh định 5 ms.
- Cấu hình `ekf2_mag_decl`, `ekf2_head_noise`, ngưỡng `ekf2_mag_gate` và công tắc la bàn `ekf2_mag_type 5` có tác dụng với bản gọn. `ekf2_mag_noise`, `ekf2_mag_delay` và `ekf2_baro_delay` phục vụ bản PX4 EKF2.
- Có thể chạy thử giải thuật trên máy tính bằng `g++ -std=c++17 -O2 -I Main_P4/main Main_P4/main/ekf_lite.cpp Main_P4/tools/test_ekf_lite.cpp -o /tmp/test_ekf_lite && /tmp/test_ekf_lite` từ thư mục repo. Bản preview chỉ ước lượng tư thế, hướng và chuyển động thẳng đứng, với dữ liệu đã thử trên bàn.

Kết quả đo của bản **1.3.0-ekf-preview** trên P4 360 MHz với cả hai IMU, Wi-Fi, QCloudControl và video khoảng 1 Mb/s:

| Chỉ số | PX4 EKF2 | EKF 9 trạng thái |
|---|---:|---:|
| Thời gian xử lý trung bình mỗi mẫu, theo IMU | 1.807–1.822 µs | 55–64 µs |
| Mẫu tư thế có độ tuổi trên 5 ms trong cửa sổ đo ổn định | 4.434 / 9.328 (46 giây) | 0 / 9.188 (45 giây) |
| Mẫu IMU rớt ở hàng đợi trong cửa sổ đo | 0 | 0 |
| RAM nội bộ còn trống cuối phép đo | 136.743 byte | 165.087 byte |

Độ tuổi mẫu P99 của bản gọn là 2,38 ms trong thống kê tích lũy từ lúc bật. Giai đoạn đầu có 11 mẫu vượt 5 ms, lớn nhất 30,74 ms. Trên bàn thử, roll/pitch của hai bộ lọc lệch dưới 0,1° tại lần đọc cuối. Yaw lệch khoảng 11° và cần chuẩn hướng độc lập để đánh giá sai số tuyệt đối.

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
| `ekfperf` | thời gian xử lý, độ tuổi mẫu, số lần vượt 5 ms và số mẫu rớt ở hàng đợi |
| `controlsim [status\|test\|quad\|hex\|rover]` | kiểm tra đầu vào QCloudStation hoặc chọn loại phương tiện qua USB |
| `edge status` / `edge bench <rover\|quad\|hex>` | theo dõi controller mô phỏng, thử tải và đo hạn xử lý |
| `edge events` | xem 8 sự kiện gần nhất trong RAM, kể cả sau `edge stop` |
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

Độ từ thiên nhập tay ở mọi chế độ, ví dụ `param set ekf2_mag_decl -1.5` (tra giá trị tại nơi dùng). Để 0 thì yaw tính theo Bắc từ.

### Đầu ra MAVLink v2

`HEARTBEAT`, `SYS_STATUS`, `VIBRATION` chạy ở 1 Hz. Khi có nghiệm định vị hợp lệ, bản tin vị trí chạy ở 2 Hz. System ID mặc định là 1, component `AUTOPILOT1`, autopilot PX4. `HEARTBEAT` báo loại quadrotor, hexarotor hoặc ground rover theo cấu hình. Gửi tới server qua VPN, đồng thời broadcast trong mạng nội bộ cổng 14550. Header MAVLink trong `Main_P4/components/mavlink` sinh từ `common.xml` của PX4-Autopilot-HBQ.

#### Đầu vào QCloudStation

`control_preview.cpp` nhận `MANUAL_CONTROL` (69) từ Hybrid Router qua phiên VPN đang hoạt động. Module kiểm tra MAVLink v2, ID nguồn `255/173`, checksum, system ID đích và miền giá trị các trục. Rover đổi ga `0…1000` sang `−1000…1000` với điểm giữa bằng 0. Quad và hex giữ nguyên miền ga `0…1000`. `controlsim status` cho biết giá trị đầu vào còn hiệu lực và đếm số khung nhận hoặc từ chối. Đầu vào về 0 khi quá 250 ms hoặc khi mất phiên. Chọn loại phương tiện qua USB, áp dụng ngay và lưu vào NVS. Tính năng hiện chỉ chạy mô phỏng đầu vào, với cờ `armed` tắt và đầu ra động cơ chưa được triển khai. [MAVLink MANUAL_CONTROL](https://mavlink.io/en/messages/common.html#MANUAL_CONTROL)

#### Mission Planner của QCloudStation

Trong Pilot UI, dùng **Plan** để upload, download hoặc xóa mission trên P4. Hybrid Router gửi MAVLink v2 từ system `255`, component `190` qua VPN. P4 phản hồi qua component autopilot `1`, dùng số thứ tự từ 0 theo quy ước PX4. Hỗ trợ tối đa 128 mục `MISSION_ITEM_INT`, giữ tọa độ nguyên, độ cao, frame, các tham số và cờ tự tiếp tục. Lệnh `mission` trên USB hiển thị số mục đã lưu.

Task `mission` trên nhân 0 xử lý giao dịch riêng và chỉ xác nhận upload sau khi đủ các mục hợp lệ và NVS lưu thành công. Khi mất phiên, quá hạn hoặc nhận dữ liệu sai, bản đã lưu vẫn sử dụng được. Hỗ trợ `MISSION_CLEAR_ALL` cho mission thường. Firmware hiện hỗ trợ trao đổi và lưu kế hoạch. Chạy mission, arm và điều khiển phương tiện chưa được triển khai. [MAVLink Mission Protocol](https://mavlink.io/en/services/mission.html)

#### Controller rover và drone tại biên

Rover và drone dùng controller riêng. Cả hai có thể mô phỏng setpoint từ joystick hoặc duyệt waypoint đã lưu. Bộ giám sát phần mềm kiểm tra cảm biến, giới hạn mission và ngân sách thời gian trên HP0. Mô hình IO-A/IO-B kiểm tra quyền khóa độc lập, hạn khung và chuyển quyền dự phòng. [Thiết kế controller và I/O](Docs/edge-controller-io.md)

Chạy `bash Main_P4/tools/test_host.sh` từ thư mục gốc trên Linux hoặc WSL với g++ hỗ trợ C++17. Bộ kiểm thử chạy độc lập với board và ESP-IDF, bao gồm controller, Mission Planner, tích phân IMU, EKF Lite, định vị và máy trạng thái server, QoS Wi-Fi và điều chỉnh video.

#### Điều phối hai luồng gửi qua Wi-Fi

Khi Wi-Fi là giao diện mặc định, board đánh giá tải mỗi giây từ RTT tới router và VPN, lần gửi MAVLink chậm hoặc lỗi, thời gian gửi video, khung bị bỏ và lần truyền lại TCP do hết thời gian chờ. Mức cảm biến áp dụng riêng cho từng loại gói `ATTITUDE`, `ATTITUDE_QUATERNION`, `HIGHRES_IMU` và `ALTITUDE`. Ở mức 20 Hz, board rải bốn loại gói qua bốn lượt cách nhau 10 ms, lặp lại mỗi 50 ms. Nhịp heartbeat và GPS giữ lần lượt 1 Hz và 2 Hz.

| Mức | Mỗi loại gói cảm biến | Trần bitrate video | Ví dụ với cấu hình 1.000 kbit/s |
|---|---:|---:|---:|
| Drone (`quad` và `hex`) | 20 Hz | 100% | 1.000 kbit/s |
| Cao | 10 Hz | 100% | 1.000 kbit/s |
| Trung bình | 5 Hz | 75% | 750 kbit/s |
| Thấp | 2 Hz | 50% | 500 kbit/s |

Với `quad` hoặc `hex`, board lên 20 Hz sau 10 giây ổn định ở mức 10 Hz và hạ ngay xuống 10 Hz khi lần đo kế tiếp báo nghẽn. Ba giây liên tục có dấu hiệu nghẽn đưa mức 10 Hz về 5 Hz. Hai giây liên tục nghẽn nặng đưa về 2 Hz. Cứ 10 giây ổn định, board tăng một mức tới trần của profile. `rover` có trần 10 Hz. Video gửi từng đợt nhỏ, nhường CPU giữa các đợt. Bộ điều chỉnh H.264 có thể hạ bitrate thêm theo tình trạng RTSP. Mức tối thiểu của encoder là 100 kbit/s và bitrate theo bước 25 kbit/s. Khi Ethernet là đường mặc định, MAVLink chạy ở 10 Hz và bộ điều chỉnh video dùng trần cấu hình.

Trang **Camera** hiển thị mức đang chọn, tổng gói MAVLink mỗi giây, trần video theo mạng và bitrate đang đặt. API `/api/state` có `mav.sensor_hz`, `mav.slow` (tổng lượt gửi mất ít nhất 6 ms), `wifi_qos.video_percent` và `cam.active_kbps`. API cũng tách RTT và mất probe của router/VPN, số lần mở phiên RTSP, lỗi mã hóa và lỗi gửi video. Số gói gửi thành công trên board là số gói socket chấp nhận. Đo tại đầu nhận để kiểm tra mất gói UDP trên đường truyền.

### Giới hạn và lỗi đã biết

- **ICP-20100** (áp kế dự phòng) đôi khi khoá sau khi nạp code; ngắt nguồn rồi cấp lại thì chạy. BMP581 vẫn hoạt động.
- IIS3DWB chưa được thử (chưa hàn trên mạch mẫu).
- Hiệu chuẩn, chiều trục và hướng la bàn chưa được kiểm chứng bằng cách xoay mạch thật.
- Ở chế độ 0 hoặc khi mất fix, vị trí và vận tốc ngang không khả dụng. Tư thế, hướng và độ cao áp kế vẫn cập nhật theo trạng thái cảm biến.
- Luôn coi là đang ở mặt đất (`in_air = false`), chưa dùng cho điều khiển bay.
- Chưa bù nhiệt IMU, chưa điều khiển heater.
- Lệnh camera `#42996` có xử lý riêng. Đầu vào joystick hiện chỉ dùng cho chẩn đoán và mô phỏng.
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
- `/api/live` đẩy trạng thái mỗi giây và tư thế 10 lần/giây cho trang yêu cầu. Tối đa **4 luồng trực tiếp**, mỗi socket chiếm một chỗ. Luồng thứ năm nhận HTTP 503. Web trả chỗ khi socket đóng và trình duyệt đóng luồng khi ẩn tab hoặc rời trang. API và tệp trang có thêm socket phục vụ yêu cầu ngắn.
- Web chỉ chạy được các lệnh `status`, `cal`, `camera`, `server`, `wifi`, `reboot`. Lệnh khác phải dùng cổng USB.
- Đăng nhập bằng mật khẩu mặc định `123456`. Vào **Cài đặt → Đổi mật khẩu** để lưu mật khẩu khác. Board lưu giá trị băm có salt trong NVS và thu hồi các phiên cũ khi đổi mật khẩu. Nếu quên mật khẩu, dùng `webpass reset` trên console USB. Web UI phục vụ qua HTTP, nên chỉ mở trên mạng quản trị tin cậy.

### Đánh giá kết nối

Trang chủ gộp thành một khối cho khách hàng: một câu kết luận, bốn số và biểu đồ tốc độ 5 phút (mỗi giây một điểm, vạch đỏ là lúc Wi-Fi chập chờn). Đo trong `netmon.cpp`:

| Trên trang | Đo bằng |
|---|---|
| Tốc độ gửi lên | byte video đưa vào TCP + byte MAVLink, mỗi giây |
| Gói MAVLink gửi lên | số gói gửi qua VPN và số gói không gửi được |
| Gói nhận từ server | bộ đếm gói MAVLink server gửi xuống, gồm camera, joystick và mission |
| Sóng Wi-Fi, trễ | RSSI; ping router mỗi giây |
| Mất gói | ping router và ping server qua VPN, 5 phút gần nhất |

## Dò P4 và đọc IP qua BLE

Trong **HBQ IoT Tool Windows 1.0.7**, chọn **BLE**. Khi hiện `HBQ.UAVLink_P4_<serial>`, kết quả dò hiển thị profile `UAVLink_P4_IMU` và IP nếu board đã có địa chỉ. Bấm thiết bị để xem chi tiết hoặc chọn **Mở webserver**. Chọn **Kết nối** để xác minh serial, firmware và đọc lại IP trực tiếp từ board. Máy tính cần có đường mạng tới IP này để mở web.

Tool dùng ba lệnh đọc qua Nordic UART Service (`ToolDescribe`, `DeviceInform`, `GetStatus`). Board trả IP Wi-Fi hiện tại, ưu tiên địa chỉ này khi cả hai đường mạng cùng hoạt động. Nếu Wi-Fi chưa có IP, board trả IP Ethernet đang hoạt động. Khi cả hai đều mất mạng, Tool hiển thị dấu gạch ngang.

ESP32-C6 quảng bá BLE mỗi 500–750 ms. Quảng bá chứa URI 8 byte với marker `0x01`, loại giao diện `U` (Wi-Fi) hoặc `E` (Ethernet) và bốn byte IPv4 mã hóa base64url bỏ dấu đệm. Địa chỉ rỗng được quảng bá dưới dạng `0.0.0.0`. Firmware đọc trạng thái giao diện mỗi 2 giây và chỉ cập nhật quảng bá khi IP đổi. Tool đọc dữ liệu quảng bá ngay trong phiên dò BLE.

## Cài Wi-Fi và ThingsBoard

Cài Wi-Fi bằng app HBQ qua Bluetooth (`HBQ.UAVLink_P4_<serial>`), trang `connect.html`, hoặc lệnh `wifi <tên> <mật khẩu>`. Board nhớ 5 mạng gần nhất.

ThingsBoard chỉ nhận **thông tin cố định** (địa chỉ IP, Drone ID, serial, firmware, phần cứng), gửi một lần bằng HTTP khi app cấp token rồi dừng, không giữ kết nối. Chỉ gửi lại khi token hoặc chính các thông tin đó đổi. Lệnh: `tb`, `tb send`.

## Tác vụ (FreeRTOS)

| Tác vụ | Ưu tiên | Nhân | Việc |
|---|---|---|---|
| `imu` | `configMAX_PRIORITIES - 1` | 1 | đọc FIFO IMU |
| `ekf_lite` hoặc `ekf2` | `configMAX_PRIORITIES - 2` | 1 | ước lượng |
| `edge_ctl` | TCP/IP + 1 (19) | 0 | controller mô phỏng 50 Hz khi hoạt động |
| `telemetry` / `vib` | 6 | 0 | MAVLink / đo rung |
| `env` | 5 | 0 | la bàn, áp kế |
| `camera` / `rtsp` | 5 | 1 / 0 | mã hoá / gửi video |
| `net` | 4 | 0 | máy trạng thái Wi-Fi, đo mạng và web |
| `cloud` | 4 | 0 | máy trạng thái server và VPN |
| `mission` | 4 | 0 | giao dịch Mission Planner và ghi NVS |
| `nav_status` | 3 | 0 | trạng thái định vị |
| `httpd` | 3 | mặc định ESP-IDF | web |
| `thingsboard` | 2 | 0 | gửi thông tin thiết bị |
| `hbq_ble_worker` | 2 | — | lệnh từ app |

Chỉ `net` gọi `esp_wifi_*`. Hiệu chuẩn từ web chạy trong tác vụ tạm, xong tự xoá.

## Server đội bay và VPN (Main_P4)

Theo giao thức của bản CM5: đăng ký và xác thực qua TCP 5770 (HMAC-SHA256), WireGuard, MAVLink tới `10.8.0.1:14550`, RTSP đẩy lên `rtsp://<server>:8554/<uuid>/cam0`.

`cloud_fsm.cpp` giữ chính sách kết nối, còn `cloud.cpp` sở hữu socket và thực hiện các bước đăng ký, xác thực, tạo VPN và làm mới phiên. Máy trạng thái chờ IP và giờ, giới hạn thời gian kết nối TCP, rồi theo dõi peer WireGuard và probe tới server. Sau ba nhịp kiểm tra xấu, trạng thái chuyển sang suy giảm. Mất TCP, đổi IP/đường mạng, mất peer kéo dài hoặc mất probe kéo dài sau khi đã từng nhận probe sẽ đóng phiên và thử lại theo backoff 2–60 giây kèm jitter. Đường đã ổn định 15 giây sẽ xóa chuỗi lỗi. ThingsBoard chạy tác vụ riêng.

`server` và `/api/state` cho biết phase, số lần thử lại, thời gian backoff và RTT VPN. Sau khi đăng ký lần đầu, board lưu khóa thiết bị vào NVS. Mỗi lần khởi động hoặc kết nối lại, board dùng khóa đó để xác thực và yêu cầu server gia hạn phiên mới. `server.refresh_count` đếm các ACK gia hạn từ lúc khởi động. Mã truy cập dành cho người điều khiển trên trang `tokens.html` là thông tin riêng do server quản lý.

```
server set <ip-server> new <shared_secret>   # tạo UUID mới, không dùng lại UUID của thiết bị khác
server register                              # một lần, server cấp khoá riêng
server on
server                                       # xem trạng thái
server key <số giờ|show|delete>              # mã truy cập có thời hạn
```

Cấu hình và khoá lưu trong NVS của board, không nằm trong mã nguồn. Đã thử với server thật: đăng ký, xác thực, VPN, tạo mã truy cập và đẩy video. Chưa kiểm chứng MAVLink nhận được ở phía server.

Server chỉ nhận video tối đa **1280×720**. Firmware dùng vùng giữa của khung cảm biến 1280×960 hoặc 800×640 để phát 1280×720 hoặc 800×600. Encoder dùng lại vùng RAM nội đã cấp phát cho khung tham chiếu khi đổi cấu hình.

## Giới hạn vận hành

- Controller rover, quad và hex xuất setpoint mô phỏng. Điều khiển động cơ, arm, điều khiển bay và chuyển tiếp MAVLink từ Pixhawk chưa được triển khai.
- Auto cố giữ FPS cao trong khả năng của đường truyền. Đổi chế độ camera hoặc mở lại RTSP có thể làm gián đoạn hình ảnh. Tần số MAVLink thay đổi theo QoS.
- Web UI dùng HTTP. Chỉ sử dụng trong mạng quản trị tin cậy và đổi mật khẩu mặc định. Giữ khóa đăng ký, cấu hình Wi-Fi và mật khẩu riêng ngoài Git.
- Kết quả trên board để bàn chưa xác nhận vận hành ngoài thực địa. Xem [phạm vi kiểm chứng](Docs/validation.md).
