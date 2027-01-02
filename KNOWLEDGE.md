# Kiến trúc và vận hành UAVLink Edge

Tài liệu áp dụng cho `Main_P4` **1.4.18-edge-preview** và cấu hình ESP32-P4-NANO dùng ESP32-C6 qua ESP-Hosted. Xem [README](README.md) để đấu nối, cấu hình, build và nạp. Xem [thiết kế controller và I/O](Docs/edge-controller-io.md) để tra giới hạn điều khiển và lệnh mô phỏng.

## 1. Sơ đồ hệ thống

```mermaid
flowchart LR
    SPI["Hai IMU SPI và FIFO"] --> IMU["Tích phân theo từng chip"]
    I2C["La bàn, áp kế qua I²C"] --> Aiding["Hộp thư mẫu mới nhất"]
    IMU -->|"Hàng đợi IMU"| EKF["Hai lane EKF trên HP1"]
    Aiding --> EKF
    UART["0, 1 hoặc 2 GPS qua UART"] --> GNSS["Chọn nguồn và lọc ngang"]
    EKF -->|"Ảnh chụp trạng thái"| Edge["Giám sát và controller trên HP0"]
    GNSS --> Edge
    Edge --> Demand["Setpoint trong RAM và nhật ký sự kiện"]
    Demand -.-> IO["Mô hình IO-A và IO-B"]
    EKF --> MAV["MAVLink UDP"]
    GNSS --> MAV
    MAV --> Link["WireGuard qua Wi-Fi C6 hoặc Ethernet"]
    Link --> Station["QCloudStation"]
    Station --> Link
    Link --> Input["Joystick và Mission Planner"]
    Input --> Edge
    Camera["OV5647 qua MIPI-CSI"] --> ISP["ISP và DMA YUV420"]
    ISP --> Encoder["Bộ mã hóa H.264 phần cứng"]
    Encoder -->|"Hai vùng đệm gửi"| RTSP["RTP qua RTSP"]
    RTSP --> Station
    Link --> Quality["Đo mạng và QoS"]
    MAV --> Quality
    RTSP --> Quality
    Quality --> MAV
    Quality --> Encoder
```

Khi khởi động, P4 mở NVS và cảm biến, chạy EKF và console USB, rồi cấp phát cho camera trước khi bật mạng. Thứ tự này giúp encoder lấy vùng RAM nội liên tục. Sau đó các tác vụ mạng, Web, MAVLink, Mission Planner và controller hoạt động độc lập. Lỗi camera vẫn cho phép khởi động mạng và đọc cảm biến. [app_main.c](Main_P4/main/app_main.c)

## 2. Phân luồng và ranh giới dữ liệu

| Tác vụ | Nhân | Ưu tiên | Nhịp hoặc điều kiện chạy |
| --- | --- | --- | --- |
| `imu` | HP1 | `configMAX_PRIORITIES - 1` | Thăm dò FIFO mỗi 1 ms và xuất cửa sổ tích phân khoảng 5 ms cho từng chip |
| `ekf_lite` hoặc `ekf2` | HP1 | `configMAX_PRIORITIES - 2` | Chờ mẫu IMU, xử lý hai lane và công bố lane đang chọn |
| `edge_ctl` | HP0 | TCP/IP + 1, hiện là 19 | 50 Hz khi hoạt động. Ngủ chờ lệnh khi nghỉ, hoàn tất hoặc giữ an toàn ngoài mô phỏng |
| TCP/IP | Theo ESP-IDF, mặc định không cố định nhân | 18 | Sự kiện mạng |
| `telemetry`, `vib` | HP0 | 6 | MAVLink tick 10 ms, đọc gói đến mỗi 20 ms. `vib` đọc cảm biến rung riêng |
| `camera`, `rtsp` | HP1, HP0 | 5 | Camera theo khung CSI, RTSP chờ khung hoặc thử mở phiên |
| `env` | HP0 | 5 | Đọc la bàn và áp kế, có giới hạn chờ I²C |
| `net`, `cloud`, `mission` | HP0 | 4 | Wi-Fi và đo mạng khoảng 1 giây, cloud kiểm tra mỗi 500 ms, mission chờ hàng đợi |
| `nav_status` | HP0 | 3 | Đọc UART và chọn GPS mỗi 20 ms, cập nhật giám sát trạng thái ước lượng mỗi 100 ms |
| Web, BLE, ThingsBoard | Theo cấu hình từng tác vụ | Web 3, ThingsBoard 2 | Cấu hình, khám phá thiết bị và lấy trạng thái |

- IMU chạy trên SPI. Lỗi FIFO làm bỏ phần tích phân dang dở, và lần tích phân sau bắt đầu từ mẫu hợp lệ đầu tiên. Tác vụ `env` đọc I²C với timeout 10 ms. Một số lần đọc mẫu la bàn hoặc áp kế được thử lại một lần với timeout 4 ms. Mẫu hỗ trợ dùng hộp thư ghi đè để hạn chế tồn đọng. [imu.cpp](Main_P4/main/imu.cpp) · [env_sensors.cpp](Main_P4/main/env_sensors.cpp) · [estimator.cpp](Main_P4/main/estimator.cpp)
- Hàng đợi IMU có 12 phần tử. Theo dõi mẫu tới trễ hơn 5 ms và rớt hàng đợi bằng `ekfperf`. Vòng nhận loại mẫu IMU cũ hơn 20 ms. Tác vụ điều khiển tự kiểm tra tuổi tư thế 20 ms kể cả khi bộ giám sát EKF còn giữ lane trong thời gian chờ phục hồi. [estimator.cpp](Main_P4/main/estimator.cpp) · [edge_safety.cpp](Main_P4/main/edge_safety.cpp)
- GPS 0 kênh cho phép giám sát tư thế. GPS 1 kênh cần ba fix hợp lệ liên tiếp. Với 2 kênh, bộ chọn so chất lượng và độ nhất quán, dùng kênh còn khỏe khi kênh kia mất. Khi hai nguồn hợp lệ xung đột hoặc vị trí quá 1,5 giây, vị trí hết hiệu lực. Lọc ngang và chọn nguồn GPS chạy tách khỏi EKF tư thế. [gnss.cpp](Main_P4/main/gnss.cpp) · [gnss_nav.cpp](Main_P4/main/gnss_nav.cpp)
- Controller đọc trạng thái EKF, GPS, joystick và tối đa một waypoint bằng ảnh chụp trạng thái. Task mission có hàng đợi 8 khung vào và 4 phản hồi ra. Bản mission mới chỉ được công bố sau khi lưu NVS thành công. Task controller đọc một mục từ bản đã công bố. [edge_control_service.cpp](Main_P4/main/edge_control_service.cpp) · [mission_service.cpp](Main_P4/main/mission_service.cpp)

## 3. Điều khiển, mission và giám sát

```mermaid
flowchart TD
    Wake["Lệnh USB hoặc lượt 20 ms"] --> Mode{"Chế độ đang yêu cầu"}
    Mode -->|"Manual"| Pilot["Joystick còn hạn 250 ms và EKF hợp lệ"]
    Mode -->|"Mission"| Plan["Kiểm tra EKF, GPS và bản mission"]
    Plan --> Validate["Mỗi lượt kiểm tra một waypoint"]
    Pilot --> Output["Tính setpoint rover hoặc quad/hex"]
    Validate --> Output
    Output --> Commit{"Kết quả hợp lệ và trong 750 µs?"}
    Commit -->|"Có"| Publish["Công bố setpoint và tiến độ được chấp nhận"]
    Commit -->|"Quá ngân sách"| Drop["Bỏ setpoint, giữ chỉ số waypoint"]
    Drop -->|"3 lượt liên tiếp"| Hold["Hold và ghi sự kiện"]
    Pilot -->|"Mất đầu vào"| Hold
    Plan -->|"Mất vị trí hoặc đổi lane EKF"| Hold
    Wake -->|"Khoảng giữa lượt ≥ 40 ms"| Hold
    Hold -->|"Lệnh chọn lại chế độ hoặc stop"| Mode
```

Joystick mất hiệu lực khi mất phiên hoặc vượt 250 ms. Mission đang mô phỏng tiếp tục xử lý tại chỗ nếu EKF, GPS và bản mission còn hợp lệ. Nếu thời gian xử lý một lượt đạt 20 ms, controller cũng vào `hold`. Lệnh `edge stop` có quyền thay thế yêu cầu đang chờ. Nhật ký RAM giữ 8 sự kiện để truy lại sau khi dừng. [edge_control.cpp](Main_P4/main/edge_control.cpp) · [edge_control_service.cpp](Main_P4/main/edge_control_service.cpp)

Rover tính yêu cầu tiến/lùi và lái. Quad và hex dùng chung vòng ngoài cho roll, pitch, yaw rate và tốc độ lên/xuống. Mô phỏng mission dùng `NAV_WAYPOINT`, tối đa 128 mục, trong bán kính 100 m. Với drone, độ cao waypoint tương đối nằm trong 0–30 m. Khâu nhận và lưu mission giữ cả các mục MAVLink chưa được controller hỗ trợ để tải xuống lại. [rover_controller.cpp](Main_P4/main/rover_controller.cpp) · [drone_controller.cpp](Main_P4/main/drone_controller.cpp) · [edge-controller-io.md](Docs/edge-controller-io.md)

Setpoint và quyền IO-A/IO-B hiện được mô phỏng trong RAM. HP0 và HP1 cùng SoC. Thiết kế khóa đầu ra độc lập bằng MCU ngoài đang ở mức đề xuất phần cứng. Các thử nghiệm trong repo dùng mô phỏng trên máy hoặc board để bàn.

## 4. Kết nối, QoS và video

```mermaid
flowchart LR
    Link["Có IP và đồng hồ"] --> Reg["Đã đăng ký hoặc nhận yêu cầu đăng ký"]
    Reg --> Auth["Xác thực và mở VPN"]
    Auth --> Tunnel["Chờ peer WireGuard"]
    Tunnel --> Online["Online"]
    Online -->|"3 nhịp chất lượng xấu"| Degraded["Degraded"]
    Degraded -->|"3 nhịp tốt"| Online
    Auth -->|"Lỗi"| Retry["Retry 2–60 giây và jitter"]
    Tunnel -->|"Mất peer kéo dài"| Retry
    Online -->|"Mất TCP, đổi tuyến hoặc mất probe kéo dài"| Retry
    Degraded -->|"Lỗi kéo dài"| Retry
    Retry --> Link
```

Task `net` sở hữu Wi-Fi qua C6 và đo chất lượng đường mạng. Task `cloud` sở hữu phiên server, làm mới phiên và triển khai hành động từ máy trạng thái. RTSP có vòng mở lại riêng, nên `server.phase=online` và `cam.pushing=0` có thể cùng xuất hiện. Khi đổi hồ sơ encoder, phiên RTSP mở lại và bắt đầu từ khung IDR. [net_wifi.c](Main_P4/main/net_wifi.c) · [cloud_fsm.cpp](Main_P4/main/cloud_fsm.cpp) · [cloud.cpp](Main_P4/main/cloud.cpp) · [camera.cpp](Main_P4/main/camera.cpp)

Đăng ký lần đầu lưu khóa thiết bị vào NVS sau khi server xác nhận. Sau mỗi lần khởi động hoặc kết nối lại, task `cloud` dùng khóa đã lưu để xác thực, thiết lập VPN và yêu cầu gia hạn phiên qua `SESSION_REFRESH`. Khi gia hạn lỗi, task đóng phiên và thử lại theo backoff. Kiểm tra ACK bằng `server.refresh_count` trong API. [cloud.cpp](Main_P4/main/cloud.cpp)

| Mức cảm biến MAVLink | Trần bitrate video theo QoS | Điều kiện |
| --- | --- | --- |
| 20 Hz | 100% | Quad hoặc hex qua Wi-Fi khi ổn định 10 giây ở mức 10 Hz |
| 10 Hz | 100% | Mức mặc định, trần của rover và của tuyến Ethernet mặc định |
| 5 Hz | 75% | Có áp lực đường truyền trong ba lần đo liên tiếp ở mức 10 Hz |
| 2 Hz | 50% | Nghẽn nặng trong hai lần đo liên tiếp |

- Mỗi mức áp dụng độc lập cho `ATTITUDE`, `ATTITUDE_QUATERNION`, `HIGHRES_IMU` và `ALTITUDE`. Heartbeat ở 1 Hz và vị trí ở 2 Hz khi định vị hợp lệ. Qua Wi-Fi, QoS nhìn RTT và mất probe của router/VPN, lỗi socket MAVLink, lần gửi chậm từ 6 ms, video bỏ khung và dấu hiệu TCP bị nghẽn. Ở 20 Hz, một lần đo có áp lực hạ về 10 Hz. Mỗi 10 giây yên ổn tăng một mức. [telemetry.cpp](Main_P4/main/telemetry.cpp) · [wifi_qos.cpp](Main_P4/main/wifi_qos.cpp)
- Bản 1.4.13 tách mất probe router và VPN theo từng lần đo, kể cả lúc chốt thống kê 10 giây. Nếu VPN có phản hồi tốt và hai luồng đang ổn, ping router riêng lẻ không hạ mức. Khi mất tín hiệu VPN hoặc bộ đếm truyền có dấu hiệu nghẽn, ping router trở lại là đầu vào QoS. Các bộ đếm truyền và RTT của VPN vẫn có thể hạ mức. [netmon.cpp](Main_P4/main/netmon.cpp) · [wifi_qos.cpp](Main_P4/main/wifi_qos.cpp)
- ISP xuất YUV420 vào DMA. Encoder ghi H.264 trực tiếp vào vùng đệm gửi. Khi cả hai vùng đệm bận, camera bỏ khung trước mã hóa để giữ chuỗi khung P có thể giải mã. Tham số hình ảnh ở Web UI dùng được ngay trong RAM và lưu vào NVS khi bấm lưu. [camera.cpp](Main_P4/main/camera.cpp) · [camera_isp.cpp](Main_P4/main/camera_isp.cpp)
- Chính sách video đọc cửa sổ 2 giây. Nếu encoder mã hóa đủ còn tốc độ gửi thấp, ưu tiên giảm bitrate. Nếu đường truyền tiếp tục nghẽn hoặc encoder quá tải, Auto có thể chuyển cảm biến sang 800×600 và hạ mục tiêu từng 5 fps trong dải 10–30. Với cấu hình HD, thử lại 720p sau ít nhất 24 giây ổn định ở bitrate phù hợp. Nếu phải hạ độ phân giải trong khoảng 20 giây sau khi lên 720p, thời gian ổn định cần cho lần thử tiếp theo tăng từ 24 lên 48 rồi 96 giây. Một lần thử 720p đủ dài đưa thời gian này về 24 giây. Việc chuyển chế độ lúc chạy giữ nguyên địa chỉ RTSP và có thể gây gián đoạn lúc mở lại phiên. FPS lúc kết nối gián đoạn có thể thấp hơn mục tiêu. [video_adapt.cpp](Main_P4/main/video_adapt.cpp) · [rtsp.cpp](Main_P4/main/rtsp.cpp)

## 5. Chẩn đoán và phát triển

Web UI giữ tối đa bốn socket SSE đang hoạt động. Tác vụ HTTP giải phóng chỗ khi đóng socket, ngắt khi ghi dở hoặc bị nghẽn liên tục và dừng timer khi hết người xem. Timer chỉ chạy 10 Hz khi có trang cần tư thế. Mật khẩu Web UI mặc định là `123456`. Mật khẩu tùy chỉnh lưu dưới dạng băm PBKDF2 có salt trong NVS. Tác vụ xác thực ưu tiên thấp trên HP0 xử lý băm mật khẩu. Phiên Web ở RAM, hết hiệu lực sau khi đổi mật khẩu hoặc khởi động lại. Có thể dùng `webpass reset` trên console USB để trở về mật khẩu mặc định. [web.cpp](Main_P4/main/web.cpp) · [web_auth.cpp](Main_P4/main/web_auth.cpp)

| Hiện tượng | Số liệu cần đối chiếu |
| --- | --- |
| Không thấy thiết bị trong HBQ IoT Tool | Kiểm tra BLE quảng bá và IP từ `status`. Kiểm tra Wi-Fi hoặc Ethernet có IP trước khi mở Web UI |
| EKF trễ hoặc đổi lane | `ekfperf` cho tuổi mẫu, thời gian xử lý, hàng đợi, lỗi FIFO và thống kê timeout I²C. Đối chiếu `gps` và trạng thái cảm biến |
| Controller vào `hold` | `edge status` và `edge events`. Dùng `over` cho ngân sách 750 µs, `missed` cho hạn 20/40 ms và `reason` để tìm kiểm tra đã kích hoạt |
| Server mất kết nối | `/api/state.server` cho `phase`, `retries`, `backoff_s` và RTT. Kiểm tra IP, tuyến mặc định và peer |
| Video giật | So `cam.cap`, `cam.encoded_fps` và `cam.fps`. `cam.encode_errors` cho lỗi encoder, `cam.tx_errors` cho lỗi gửi, `cam.connects` theo dõi phiên mở thành công |
| MAVLink hạ tần số | So `mav.sensor_hz` với `wifi_qos.router_ms`, `vpn_ms`, `router_missed`, `vpn_missed`, `video_percent` và `mav.slow`. Đo gói tại đầu nhận để biết tần số thực |

Chạy các lệnh sau từ thư mục gốc. Thay IP bằng địa chỉ của board.

```sh
bash Main_P4/tools/test_host.sh
python Main_P4/tools/monitor_edge.py 192.168.1.62 --login --count 30 > edge.csv
```

`test_host.sh` chạy bảy nhóm kiểm thử C++ trên Linux hoặc WSL. Khi thử trên board, ghi CSV trong lúc chạy `edge bench rover`, `edge bench quad` và `edge bench hex` qua USB. Mỗi lượt mô phỏng kéo dài 12 giây. Ghi `ekfperf` trước và sau. So thời gian ở cùng độ phân giải, FPS thực gửi, tần số MAVLink và điều kiện mạng. `edge bench` chọn loại phương tiện trong lượt mô phỏng. Profile heartbeat và trần 20 Hz dựa trên loại phương tiện được chọn bằng `controlsim`.

Khi thêm tính năng, giữ I/O có thể chặn, ghi flash và ghi log ngoài vòng 50 Hz. Dùng hàng đợi có giới hạn cho dữ liệu cần xử lý từng phần và ảnh chụp cho trạng thái đọc nhiều lần. Viết kiểm thử cho nhánh phục hồi hoặc quá hạn trước khi thử trên board. Thực hiện đo riêng ở lúc vừa kết nối, khi đã ổn định và khi đường truyền bị suy giảm.

### Mốc kiểm thử 1.4.13

Qua đủ bảy nhóm kiểm thử trên máy, gồm ca mô phỏng ping router tăng riêng lẻ và ca encoder mã hóa đủ nhưng luồng gửi chậm. Trên P4, kết thúc ba lượt mô phỏng rover, quad và hex với `missed=0`. Trong lượt đo, `ekfperf` ghi nhận tuổi mẫu xuất tối đa 4,51 ms trên lane đang chọn, không rớt hàng đợi. Hai IMU mỗi kênh có một lỗi đầu khung FIFO trong bộ đếm tích lũy.

Board ghi nhận 720p ở khoảng 30 fps tại thời điểm QoS báo 20 Hz, sau đó hạ mức khi RTT và lỗi gửi tăng. Trong 18 mẫu trạng thái khi mô phỏng và ép 720p, FPS thực gửi trung bình là 26,5, có cửa sổ về 0 khi RTSP mở lại. Đầu nhận UDP nội bộ ghi được 46 heartbeat và 255 gói `ATTITUDE` qua cả lượt thử tải. Đây là số liệu khi bitrate và tần số MAVLink thay đổi theo tải. Chưa xác nhận giữ 720p trên 20 fps và MAVLink 20 Hz liên tục trong điều kiện mạng yếu.

### Mốc kiểm thử Web UI 1.4.17

Chạy đồng thời bốn luồng SSE trong khi đọc được API trạng thái. Luồng thứ năm nhận HTTP 503. Trong sáu lần thay luồng trên mạng LAN thử nghiệm, thời gian từ lúc đóng luồng cũ đến khi nhận ảnh chụp đầu tiên qua luồng mới là 78–125 ms. P4 đổi mật khẩu trong khoảng 28 giây, thu hồi phiên cũ và đăng nhập được bằng mật khẩu mới sau khi khởi động lại. Lệnh USB khôi phục được mật khẩu mặc định. QCloudStation xác nhận yêu cầu gia hạn khi board dùng lại đăng ký đã lưu trong hai lần khởi động của bài thử.
