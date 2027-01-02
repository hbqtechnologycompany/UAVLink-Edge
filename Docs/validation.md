# Kiểm chứng và giới hạn

## Stress test 4 giờ

Đo trên ESP32-P4-NANO chạy **1.4.17-edge-preview**, với bốn phiên Web, camera Auto, MAVLink LAN và QCloudStation qua WireGuard. Bộ điều khiển chạy luân phiên ba profile mô phỏng rover, quad và hex.

| Chỉ số | Kết quả |
| --- | --- |
| Thời lượng | 4 giờ, 14.400 mẫu, không ghi nhận reset hoặc watchdog |
| Web | Bốn luồng ở toàn bộ các điểm đo. Thay luồng mất 15–406 ms, trung vị 125 ms. Bốn lần thử luồng thứ năm đều nhận HTTP 503 |
| Server và MAVLink LAN | 14.394 mẫu online và 6 mẫu degraded. 478 ACK gia hạn mới. Đầu nhận LAN ghi 14.337 heartbeat và 67.876 ATTITUDE |
| Video | Trung bình 28,69 fps. Có 533 mẫu dưới 20 fps, gồm 10 mẫu ở 0 fps. Có 430 lần đổi độ phân giải |
| Điều khiển mô phỏng | 56 trong 957 lượt lỡ hạn. Khoảng cách lớn nhất giữa hai lần bắt đầu lượt là 56,76 ms |
| IMU và EKF | 4 mẫu EKF xuất quá 5 ms, lớn nhất 5,929 ms. Không ghi nhận rớt hàng đợi |

Số liệu MAVLink ở bảng là gói nhận tại đầu LAN. Tốc độ cảm biến được ghi nhận ở 2, 5 và 10 Hz trong lượt này. Kết quả không xác nhận 20 Hz liên tục khi video đang tải.

## Bản vá 1.4.18

- Khi trễ deadline đồng thời làm dữ liệu đầu vào hết hạn, log ưu tiên ghi nhận deadline. Ngưỡng giữ an toàn vẫn áp dụng.
- Các lần lên 720p rồi hạ độ phân giải sớm làm tăng thời gian chờ thử lại ở 800×600. Quy tắc này giảm việc đổi độ phân giải liên tục khi mạng chưa ổn định.
- Bản vá qua 7 nhóm kiểm thử trên máy. Sau khi nạp, bài thử riêng 180 giây giữ đủ bốn luồng Web, QCloudStation online và không ghi nhận lỡ hạn trong 12 lượt replay. Board đã quan sát một lần chờ 67 giây trước khi thử lại 720p sau khi phải hạ độ phân giải.

## Phạm vi kết luận

Bài 4 giờ đo bản 1.4.17. Bài 180 giây mới kiểm tra hoạt động của bản vá trên board. Chưa xác định dứt điểm nguồn gây lỡ hạn khi chạy tải dài. Timeout I²C và lỗi đầu khung IMU vẫn xuất hiện. Các lượt replay dùng setpoint trong bộ nhớ, nên chưa xác nhận điều khiển động cơ, xe hoặc bay thực tế.
