# DroneBridge + camera trên FRDM-IMX93 bằng Docker

```sh
sudo sh docker/frdm-imx93/setup.sh     # lần đầu và mỗi khi đổi mã nguồn
sudo docker logs -f dronebridge
```

Đăng ký: nút «Đăng ký lại» trên web (mật khẩu sudo của user đã chạy `setup.sh`), hoặc:

```sh
sudo docker compose -f docker/frdm-imx93/docker-compose.yml run --rm dronebridge --register
sudo docker restart dronebridge
```

Quay lại bản chạy trực tiếp:

```sh
sudo docker compose -f docker/frdm-imx93/docker-compose.yml down
sudo sh install/frdm-imx93/install.sh && sudo systemctl enable --now dronebridge
```

Cấu hình: chỉ sửa `config.yaml` ở gốc repo, rồi `sudo docker restart dronebridge`.
Container đọc thẳng file đó; `/opt/dronebridge/config.yaml` là symlink tới nó.
Dữ liệu đăng ký nằm ở `/opt/dronebridge`, dùng chung cho cả hai cách chạy.

## Những điều đã dò ra trên board (kernel 6.18.20, OV5647)

- Camera phải được bật trên host trước (`sudo frdm-camera list` để kiểm tra).
- CSI/ISI chỉ ghi 1/3 số pixel mỗi dòng, thứ tự Bayer vẫn là GBRG. Streamer tự xử lý.
- **Không crop đầu ra ISI (`mxc_isi.0:1`)**: hai lần thử đều mất kết nối, ít nhất
  một lần board reboot.
- Đọc khung qua pipe của `v4l2-ctl` chỉ được ~19 fps; đọc mmap trực tiếp được 25 fps.
- Không có `rpicam-hello` nên phải để `skip_missing_sensors: false`.
- Thử camera: `python3 Find_landing/camera_streamer_imx93.py --snapshot /tmp/cam.png`
- `ffmpeg`: đóng dấu thời gian trong filter (`setpts` theo `RTCTIME`) và đặt `fps` cho x264;
  dùng `-use_wallclock_as_timestamps` thì bị trùng timestamp.
- Không có ISP: streamer tự làm cân bằng trắng, ma trận màu (`CCM`) và gamma; chưa hiệu chuẩn.
- **Đừng dùng `test_pattern` để xác định thứ tự Bayer**: nó cho ra BGGR, ảnh thật là GBRG
  (sai thì xanh lá thành tím).
- "Test camera" trên web đọc `/tmp/dronebridge_preview_<id>.jpg` do streamer ghi.
- Nút tắt nguồn/khởi động lại trên web: nhập mật khẩu sudo của user đã chạy `setup.sh`.
