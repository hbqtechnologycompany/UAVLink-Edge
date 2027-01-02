# Phát triển UAVLink ESP32-P4

## Môi trường và vòng lặp phát triển

1. Mở terminal ESP-IDF 6.0.x. Bản 1.4.18 được build và thử với ESP-IDF 6.0.1 trên ESP32-P4-NANO rev 1.0. Giữ `dependencies.lock` và cấu hình rev phần cứng phù hợp. [Build và nạp](../README.md#build)
2. Đặt các tùy chọn riêng của board trong `sdkconfig` cục bộ hoặc qua Web UI và USB. Giữ cấu hình chung trong `sdkconfig.defaults`. Tránh đưa khóa server, Wi-Fi, mật khẩu thiết bị, bản dump NVS hoặc log vận hành lên Git.
3. Chạy `bash Main_P4/tools/test_host.sh` từ thư mục gốc trên Linux hoặc WSL. Chỉ cần g++ hỗ trợ C++17. Bộ kiểm thử bao gồm controller, mission, tích phân IMU, EKF Lite, định vị và server, QoS Wi-Fi và điều chỉnh video.
4. Chạy `idf.py build` trong `Main_P4` rồi thử trên board để bàn. Dùng console `ekfperf`, `gps`, `edge status` và `edge events` để kiểm tra lỗi trước khi chạy tải dài.

## Chọn module

| Khi sửa | Vị trí |
| --- | --- |
| FIFO, tích phân IMU và EKF | `imu.cpp`, `imu_integral.h`, `estimator.cpp`, `ekf_lite.cpp` |
| GPS và giám sát trạng thái định vị | `gnss.cpp`, `gnss_nav.cpp` |
| Mission và điều khiển tại biên | `mission_service.cpp`, `mission_planner.cpp`, `edge_control_service.cpp`, `edge_control.cpp`, `edge_safety.cpp` |
| Wi-Fi, QCloudStation và MAVLink | `net_wifi.c`, `netmon.cpp`, `wifi_qos.cpp`, `cloud.cpp`, `cloud_fsm.cpp`, `telemetry.cpp` |
| ISP, H.264, RTSP | `camera.cpp`, `camera_isp.cpp`, `video_adapt.cpp`, `rtsp.cpp` |
| Web UI, xác thực và khám phá BLE | `web.cpp`, `web_auth.cpp`, thư mục `web/`, `ble_app.cpp`, component `hbq_ble` |

Các tệp firmware trong bảng nằm tại `Main_P4/main` trừ component `hbq_ble`. Xem [sơ đồ luồng xử lý](../KNOWLEDGE.md) để biết nhiệm vụ trên từng nhân. Trong vòng điều khiển 50 Hz, dùng trạng thái đã công bố và giữ tác vụ ghi flash hoặc chờ mạng ở ngoài vòng lặp.

## Ghi log trên board

Chạy từ thư mục gốc và thay địa chỉ IP, cổng serial theo board đang thử. `monitor_edge.py` hỏi mật khẩu khi dùng `--login`. Công cụ stress cần Python và `pyserial`. Đặt mật khẩu Web riêng qua biến môi trường `UAVLINK_WEB_PASSWORD` nếu board đã đổi mật khẩu.

```powershell
python Main_P4/tools/monitor_edge.py <ip-board> --login --count 30 > edge.csv
python Main_P4/tools/stress_p4.py <ip-board> --serial COMx --seconds 14400 --output Main_P4/build/stress-local
```

Dùng thư mục output mới cho mỗi lượt. Bài stress giữ bốn phiên theo dõi Web, nhận MAVLink UDP cổng 14550 và chạy luân phiên replay rover, quad, hex qua USB. Đóng trình monitor serial khác trước khi chạy để tránh tranh cổng. Tệp `run.json` cho biết trạng thái hoàn thành. Đối chiếu `metrics.csv`, `events.jsonl`, `uart.log` và các báo cáo theo giờ trước khi kết luận. Firmware hoặc điều kiện tải thay đổi thì ghi thành lượt đo riêng.
