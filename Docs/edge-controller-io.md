# Controller biên và I/O dự phòng

```mermaid
flowchart LR
    QCC[QCloudStation] --> Pilot[Đầu vào joystick]
    QCC --> Store[Mission Planner và NVS]
    subgraph P4[ESP32-P4]
        EKF[Hai EKF trên HP1] --> SW[Giám sát phần mềm]
        GPS[Bộ chọn GPS] --> SW
        Pilot --> SW
        Store --> SW
        SW --> Rover[Controller rover]
        SW --> Drone[Controller quad hoặc hex]
        Rover --> Demand[Setpoint có thời hạn]
        Drone --> Demand
    end
    Demand -. kênh riêng A .-> A[MCU IO-A]
    Demand -. kênh riêng B .-> B[MCU IO-B]
    A -. quyền khóa A .-> Gate[Khóa đầu ra và bộ chọn nguồn]
    B -. quyền khóa B .-> Gate
    A -. nguồn đầu ra chính .-> Gate
    B -. nguồn đầu ra dự phòng .-> Gate
```

Các đường chấm thuộc thiết kế phần cứng. Firmware hiện tại chỉ tính setpoint trong bộ nhớ và mô phỏng quyền I/O. Mạch P4 đang dùng không có hai MCU I/O này.

## Controller và Mission Planner

- [Controller rover](../Main_P4/main/rover_controller.cpp) xuất yêu cầu tiến/lùi và lái. Chế độ waypoint dùng sai số hướng, gyro yaw và tốc độ ngang từ GPS.
- [Controller drone](../Main_P4/main/drone_controller.cpp) xuất góc roll/pitch, tốc độ yaw và tốc độ lên/xuống. Quad và hex dùng chung vòng ngoài. Việc phân bổ động cơ thuộc driver riêng của từng khung.
- [Điều phối](../Main_P4/main/edge_control.cpp) nhận mission đã xác nhận từ QCloudStation. Kiểm một waypoint mỗi chu kỳ, giữ nguyên phiên bản kế hoạch trong khi chạy và chuyển sang `hold` nếu kế hoạch đổi. Mission đang mô phỏng tiếp tục xử lý tại chỗ khi mất Wi‑Fi nếu dữ liệu EKF/GPS vẫn hợp lệ. Joystick hết hạn thì về `hold` và cần chọn chế độ lại.
- Hỗ trợ mô phỏng `NAV_WAYPOINT`, bán kính chấp nhận, thời gian dừng và `autocontinue`, tối đa 128 mục. Với drone, độ cao tương đối lấy từ mốc tại lúc bắt đầu mô phỏng. Giới hạn mô phỏng là bán kính 100 m và độ cao waypoint 0–30 m. Upload/download vẫn giữ các lệnh MAVLink khác. Kế hoạch chứa mục mà controller chưa hỗ trợ sẽ dừng ở bước kiểm tra. [MAVLink NAV_WAYPOINT](https://mavlink.io/en/messages/common.html#MAV_CMD_NAV_WAYPOINT)

## Giám sát phần mềm trên P4

- Task `edge_ctl` chạy trên HP0 ở 50 Hz với stack tĩnh 3 KiB. Ưu tiên cao hơn TCP/IP một mức (19 trên cấu hình hiện tại). Khi không chạy mô phỏng thử tải, task ngủ ở `idle`, `hold` và `complete` cho tới khi có lệnh. Lệnh dừng được phép thay thế lệnh đang chờ. Mỗi lượt đọc tối đa một waypoint. Xác thực mạng, ghi NVS và in log chạy ở task khác. Hai EKF và đọc FIFO giữ trên HP1.
- Ngân sách 750 µs tính từ lúc task bắt đầu lượt tới khi có kết quả dự kiến, gồm cả thời gian bị ngắt. Quét mức sử dụng stack và công bố trạng thái ở ngoài khoảng đo. Lượt vượt ngân sách bị loại setpoint, không đổi gốc tọa độ và không tăng chỉ số waypoint. Các quyết định dừng vẫn có hiệu lực.
- Ba lượt liên tiếp vượt ngân sách, một lượt xử lý từ 20 ms hoặc khoảng cách giữa hai lần bắt đầu từ 40 ms đều dẫn tới `hold`. Bộ giám sát kiểm tra tuổi mẫu EKF 20 ms, tuổi GPS 1,5 giây, sức khỏe EKF đang chọn, thay lane trong mission và biên nhiệm vụ. Khi mở rộng chức năng, đưa công việc có thể chặn vào task riêng và giới hạn chiều dài hàng đợi.
- [Bộ tích phân IMU](../Main_P4/main/imu_integral.h) giữ cửa sổ riêng cho từng chip. Khi xóa FIFO, loại cả phần tích phân dở dang và lịch sử bù góc. Mẫu hợp lệ đầu tiên sau gián đoạn làm mốc cho cửa sổ 5 ms mới.

## Quy trình kiểm tra

1. Chạy `bash Main_P4/tools/test_host.sh` từ thư mục gốc trên Linux hoặc WSL. Các bài kiểm thử dùng C++17, tự tạo thư mục tạm và dừng khi gặp lỗi.
2. Qua USB, chạy lần lượt `edge bench rover`, `edge bench quad`, `edge bench hex`, mỗi lần đợi 12 giây. [Mô phỏng](../Main_P4/main/edge_replay.cpp) dùng dữ liệu giả và giữ nguyên mission trong NVS. Đọc `edge status` sau 4 và 9 giây. So sánh các lần chạy ở cùng độ phân giải, fps thực gửi và tần số MAVLink.
3. `samples`, `mean_us`, `max_us`, `max_gap_us`, `over` và `missed` tính theo lượt chạy. `over` đếm lượt vượt 750 µs. `missed` đếm lượt xử lý từ 20 ms hoặc khoảng cách từ 40 ms. Khi dừng, các bộ đếm giữ nguyên đến lượt chạy mới.
4. Dùng `edge manual` hoặc `edge mission` để mô phỏng với dữ liệu thật. Sau `edge stop`, đọc `edge events` để xem 8 sự kiện mới nhất trong RAM, gồm thời điểm từ lúc khởi động (ms), profile, chế độ, nguyên nhân, waypoint, thời gian xử lý, khoảng cách giữa hai lượt và cờ mô phỏng. Khởi động lại sẽ xóa lịch sử.
5. Trên `GET /api/state`, xem `firmware`, `edge`, `imu_errors` của hai chip và `cam.encoded_fps` so với `cam.fps` thực gửi. RSSI lấy từ lần đo của task mạng gần nhất. Khi bộ đếm lỗi tăng, dùng `ekfperf` để phân biệt lỗi đầu khung, lỗi FIFO, rớt hàng đợi và mẫu trễ hơn 5 ms.

Để ghi CSV từ máy cùng mạng, thay địa chỉ bằng IP của P4 rồi chạy ở thư mục gốc. [Công cụ giám sát](../Main_P4/tools/monitor_edge.py) dùng Python 3, đọc mỗi hai giây và không thay đổi cấu hình. Mỗi lần đọc lỗi vẫn có một dòng CSV. Mã thoát bằng 1 nếu có mẫu lỗi. Tệp chỉ chứa các chỉ số vận hành, không lưu URL video hay thông tin đăng nhập.

```sh
python Main_P4/tools/monitor_edge.py 192.168.1.62 --login --count 30 > edge.csv
```

## Giới hạn phần cứng
- P4 có LP RISC‑V 40 MHz trên cùng SoC. LP phù hợp cho giám sát năng lượng thấp nhưng thiết kế này giữ cả hai EKF trên HP1, vì LP và HP không tạo hai thiết bị giám sát độc lập. Pixhawk 6X có thêm MCU I/O Cortex‑M3 bên cạnh FMU. [ESP32-P4](https://docs.espressif.com/projects/esp-idf/en/v5.5.7/esp32p4/about.html) · [Holybro Pixhawk 6X](https://docs.px4.io/main/en/flight_controller/pixhawk6x)
- HP0 có thể vận hành I/O dự phòng nội bộ hoặc cầu nối đến MCU I/O. LP có thể làm lớp theo dõi heartbeat và kéo một chân khóa tương thích nếu PCB định tuyến chân đó. Cả hai loại dự phòng nội bộ vẫn dùng chung nguồn và SoC. Nếu cần EKF độc lập cấp phần cứng, bộ xử lý dự phòng phải có nguồn, clock và đường IMU riêng. [Ngoại vi LP của ESP32-P4](https://docs.espressif.com/projects/esp-idf/en/v6.0/esp32p4/api-reference/system/ulp-lp-core.html)

## Thiết kế hai kênh I/O phần cứng

| Thành phần | Trách nhiệm |
| --- | --- |
| IO-A | MCU điều khiển chính, nhận setpoint qua link A, kiểm thứ tự, hạn áp dụng, giới hạn kênh và phản hồi trạng thái riêng. Có đường khóa vật lý độc lập. |
| IO-B | MCU dự phòng, đọc link B và giám sát chủ động. Có quyền khóa vật lý ngay cả khi IO-A vẫn phát xung. Có thể được chọn làm nguồn sau khi khóa và kiểm tra lại cả hai kênh. |
| Khóa đầu ra | Mạch chọn một nguồn tại một thời điểm, ngắt nguồn cũ trước khi chọn nguồn mới và kiểm tra phản hồi vị trí chọn. Hai quyền cho phép mắc theo logic AND. Tín hiệu mặc định khi reset, timeout hoặc mất nguồn phải đưa mạch về trạng thái khóa. |

IO-A và IO-B cần hai miền reset, watchdog, nguồn và đường liên lạc riêng. Mỗi MCU kiểm tra CRC và số thứ tự theo từng phiên. Hạn được tính bằng đồng hồ cục bộ kể từ lần nhận khung hợp lệ. Mẫu mô phỏng dùng hạn 60 ms và yêu cầu xác nhận lại sau khi timeout, veto hoặc reset link. Firmware phần cứng cần đồng bộ phiên mới trước khi chấp nhận số thứ tự khởi động lại. Hành vi của tầng công suất sau khi khóa phụ thuộc bộ chấp hành và phải được xác minh riêng cho rover và drone.

Trình tự chuyển A → B là khóa đầu ra, xác nhận khóa bằng đường phản hồi, kiểm tra hai kênh, chọn B rồi xin phép lại. Nếu một MCU mất hẳn, hai quyền cho phép không còn đủ nên hệ thống giữ khóa. Thiết kế ưu tiên khóa khi lỗi, với khả năng chuyển nguồn phát khi hai bộ giám sát vẫn hoạt động. [Mô hình kiểm thử quyền I/O](../Main_P4/main/edge_safety.cpp)

Trên prototype, cần đo bằng logic analyzer khoảng thời gian từ lúc ngắt P4, ngắt từng link hoặc reset từng MCU đến lúc khóa thực sự đổi trạng thái. Đo cả hai nguồn trong lúc chuyển quyền để kiểm tra chúng không xuất đồng thời. Các thử nghiệm này dùng tải giả trước khi tích hợp tầng công suất.
