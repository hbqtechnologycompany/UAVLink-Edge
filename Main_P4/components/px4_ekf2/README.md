# px4_ekf2

Lõi EKF2 của PX4, chép nguyên từ `PX4-Autopilot-HBQ` commit `5074c391` (giấy phép BSD-3, xem `px4/LICENSE`).

- `px4/`: mã PX4, **không sửa**. Muốn cập nhật thì chép lại từ PX4.
- `shim/`: các header thay cho uORB và nền tảng PX4.

Đã bỏ GPS: thư mục `EKF/aid_sources/gnss/` và `EKF/yaw_estimator/` không được chép vào, `CONFIG_EKF2_GNSS` không bật.

`px4/modules/sensors/Integrator.hpp` (tích phân bù coning) chép từ `src/modules/sensors/`.
