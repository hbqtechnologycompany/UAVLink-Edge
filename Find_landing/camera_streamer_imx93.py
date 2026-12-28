#!/usr/bin/env python3
"""Camera publisher cho FRDM-IMX93: cảm biến raw (OV5647) -> V4L2 -> ffmpeg -> RTSP.

Board không có ISP, libcamera/Picamera2 hay bộ mã hóa H.264 phần cứng, nên
demosaic và cân bằng trắng làm bằng CPU, mã hóa bằng libx264.

Được dronebridge gọi như bản Pi:  python3 camera_streamer.py camera_config_0.json
(install/frdm-imx93/install.sh chép file này thành /opt/dronebridge/Find_landing/camera_streamer.py)

Thử camera, không cần ffmpeg hay root:
    python3 camera_streamer_imx93.py --snapshot /tmp/cam.png

Lưu ý phần cứng (đo trên kernel 6.18.20): CSI/ISI chỉ ghi 1 trong 3 pixel mỗi
dòng, dồn vào 1/3 trái của buffer. Thứ tự Bayer vẫn như driver báo (GBRG).
Đừng suy thứ tự từ test_pattern của cảm biến: nó lệch so với ảnh thật.
Ảnh vẫn đủ góc nhìn, chỉ giảm độ phân giải ngang; ở đây co giãn lại về OUT_SIZE.

Chưa hỗ trợ: overlay, nhận dạng điểm hạ cánh.
"""
import ctypes
import fcntl
import glob
import json
import mmap
import os
import re
import select
import shutil
import struct
import subprocess
import sys
import time

import cv2
import numpy as np

from stream.preview import write_preview  # ảnh cho "Test camera" trên web

SENSORS = ("ov5647",)
SIZE = (1296, 972)      # chế độ cảm biến (toàn khung, binned)
OUT_SIZE = (640, 480)   # khung gửi đi
MAX_FPS = 25
BLACK_LEVEL_10BIT = 16
# Board không có ISP nên tự làm phần màu. Ma trận (thứ tự B, G, R; mỗi hàng tổng = 1)
# và gamma chỉnh theo mắt, chưa hiệu chuẩn bằng bảng màu.
CCM = np.float32([[1.7, -0.6, -0.1],
                  [-0.3, 1.6, -0.3],
                  [-0.2, -0.6, 1.8]])
GAMMA_LUT = (255 * (np.arange(256) / 255.0) ** (1 / 1.8) + 0.5).astype(np.uint8)
BAYER = {
    "SBGGR10": ("BG10", cv2.COLOR_BayerBGGR2BGR),
    "SGBRG10": ("GB10", cv2.COLOR_BayerGBRG2BGR),
    "SGRBG10": ("BA10", cv2.COLOR_BayerGRBG2BGR),
    "SRGGB10": ("RG10", cv2.COLOR_BayerRGGB2BGR),
}


def run(*cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def setup_pipeline(fps):
    """Nối sensor -> CSI -> ISI; trả về (video node, subdev sensor, w, h, bayer)."""
    for media in sorted(glob.glob("/dev/media*")):
        topo = run("media-ctl", "-d", media, "-p")
        hit = re.search(r"entity \d+: ((?:%s)[^(]*?) \(" % "|".join(SENSORS), topo)
        if hit:
            break
    else:
        sys.exit("Không thấy cảm biến. Kiểm tra: sudo frdm-camera list")

    sensor = hit.group(1)
    entities = re.findall(r"entity \d+: (.+?) \(", topo)
    csi = next(e for e in entities if "csi" in e)
    xbar = next(e for e in entities if "crossbar" in e)
    isi = next(e for e in entities if re.fullmatch(r"mxc_isi\.\d+", e))
    code = re.search(r"fmt:(\w+?)_1X10/", topo[hit.start():]).group(1)

    def set_fmt(entity, code, w, h):
        run("media-ctl", "-d", media, "-V",
            f"'{entity}':0 [fmt:{code}_1X10/{w}x{h} field:none]")

    run("media-ctl", "-d", media, "-l", f"'{sensor}':0 -> '{csi}':0 [1]")
    set_fmt(sensor, code, *SIZE)
    got = run("media-ctl", "-d", media, "--get-v4l2", f"'{sensor}':0")
    code, w, h = re.search(r"fmt:(\w+?)_1X10/(\d+)x(\d+)", got).groups()
    w, h = int(w), int(h)
    for entity in (csi, xbar, isi):
        set_fmt(entity, code, w, h)

    subdev = run("media-ctl", "-d", media, "-e", sensor).strip()
    video = next(
        "/dev/" + os.path.basename(os.path.dirname(n))
        for n in glob.glob("/sys/class/video4linux/video*/name")
        if re.fullmatch(r"mxc_isi\.\d+\.capture", open(n).read().strip()))

    # Tự động phơi sáng/gain trong cảm biến; chỉnh vblank để giảm về fps mong muốn.
    ctrl = lambda name: int(run("v4l2-ctl", "-d", subdev, "-C", name).split(":")[1])
    pixel_rate = ctrl("pixel_rate")
    vblank = max(24, pixel_rate // ((w + ctrl("horizontal_blanking")) * fps) - h)
    for setting in (f"vertical_blanking={vblank}", "auto_exposure=0",
                    "gain_automatic=1", "white_balance_automatic=1"):
        subprocess.run(["v4l2-ctl", "-d", subdev, "-c", setting], capture_output=True)
    return video, w, h, code


# ioctl V4L2 (aarch64), đa mặt phẳng (CAPTURE_MPLANE = 9, MMAP = 1).
VIDIOC_S_FMT = 0xC0D05605
VIDIOC_REQBUFS = 0xC0145608
VIDIOC_QUERYBUF = 0xC0585609
VIDIOC_QBUF = 0xC058560F
VIDIOC_DQBUF = 0xC0585611
VIDIOC_STREAMON = 0x40045612
BUF_TYPE = 9


class Capture:
    """Đọc thẳng từ bộ đệm mmap của V4L2.

    Không đưa cả khung qua pipe của v4l2-ctl: chỉ riêng việc đó đã giới hạn ở
    ~19 fps trong khi cảm biến cho 25 fps.
    """

    def __init__(self, fps):
        self.video, self.w, self.h, code = setup_pipeline(fps)
        fourcc, self.demosaic = BAYER[code]
        self.fd = os.open(self.video, os.O_RDWR | os.O_NONBLOCK)

        fmt = bytearray(208)
        struct.pack_into("I", fmt, 0, BUF_TYPE)
        struct.pack_into("II4sI", fmt, 8, self.w, self.h, fourcc.encode(), 1)
        fmt[188] = 1  # num_planes
        fcntl.ioctl(self.fd, VIDIOC_S_FMT, fmt)
        self.stride = struct.unpack_from("I", fmt, 32)[0]

        req = bytearray(struct.pack("IIIII", 4, BUF_TYPE, 1, 0, 0))
        fcntl.ioctl(self.fd, VIDIOC_REQBUFS, req)
        self.views = []
        for index in range(struct.unpack_from("I", req)[0]):
            buf, plane = self._buffer(index)
            fcntl.ioctl(self.fd, VIDIOC_QUERYBUF, buf)
            length, offset = struct.unpack_from("II", plane, 4)
            mem = mmap.mmap(self.fd, length, offset=offset)
            self.views.append(np.frombuffer(mem, np.uint16, self.h * self.stride // 2)
                              .reshape(self.h, -1)[:, :self.w])
            fcntl.ioctl(self.fd, VIDIOC_QBUF, buf)
        fcntl.ioctl(self.fd, VIDIOC_STREAMON, struct.pack("i", BUF_TYPE))
        self.scale = None
        self.gains = None

    @staticmethod
    def _buffer(index=0):
        """struct v4l2_buffer kèm một v4l2_plane."""
        plane = (ctypes.c_uint8 * 64)()
        buf = bytearray(88)
        struct.pack_into("II", buf, 0, index, BUF_TYPE)
        struct.pack_into("I", buf, 60, 1)
        struct.pack_into("QI", buf, 64, ctypes.addressof(plane), 1)
        return buf, plane

    def _dequeue(self, timeout):
        if not select.select([self.fd], [], [], timeout)[0]:
            return None
        buf, plane = self._buffer()
        fcntl.ioctl(self.fd, VIDIOC_DQBUF, buf)
        return buf, plane  # giữ plane sống cùng buf

    def read(self):
        """Trả về khung BGR 8-bit mới nhất, hoặc None khi camera dừng."""
        item = self._dequeue(5)
        if item is None:
            return None
        # Nếu xử lý chậm thì bỏ khung cũ, giữ độ trễ thấp.
        while (newer := self._dequeue(0)) is not None:
            fcntl.ioctl(self.fd, VIDIOC_QBUF, item[0])
            item = newer
        view = self.views[struct.unpack_from("I", item[0])[0]]
        if self.scale is None:
            raw = view.copy()
            # Kernel đã sửa lỗi thì buffer đầy đủ, dùng nguyên như driver báo.
            if not raw[:, self.w // 2:].any():
                self.valid = (self.w + 2) // 3
            else:
                self.valid = self.w
            # ISI có thể căn 10 bit vào phía thấp hoặc phía cao của từ 16 bit.
            peak = int(raw.max())
            full = 1023 if peak <= 1023 else 4095 if peak <= 4095 else 16383 if peak <= 16383 else 65535
            self.black = BLACK_LEVEL_10BIT * (full + 1) // 1024
            self.scale = 255.0 / (full - self.black)
        if self.h >= 2 * OUT_SIZE[1]:
            # Trung bình hai dòng cùng màu (cách nhau 2): giữ nguyên Bayer, giảm nửa việc.
            quads = view[:self.h // 4 * 4, :self.valid].copy().reshape(-1, 4, self.valid)
            raw = ((quads[:, :2] + quads[:, 2:]) >> 1).reshape(-1, self.valid)
        else:
            raw = view[:, :self.valid].copy()
        fcntl.ioctl(self.fd, VIDIOC_QBUF, item[0])
        img = cv2.convertScaleAbs(cv2.subtract(raw, self.black), alpha=self.scale)
        img = cv2.cvtColor(img, self.demosaic)
        img = cv2.resize(img, OUT_SIZE, interpolation=cv2.INTER_LINEAR)
        # Cân bằng trắng grey-world, bỏ qua điểm cháy/quá tối, làm mượt để không nhấp nháy.
        sample = img[::8, ::8].reshape(-1, 3)
        usable = sample[(sample.max(axis=1) < 250) & (sample.max(axis=1) > 8)]
        if len(usable) > 100:
            mean = np.maximum(usable.mean(axis=0), 1)
            gains = mean.max() / mean  # không hệ số nào < 1: vùng cháy vẫn trắng, không ám hồng
            self.gains = gains if self.gains is None else 0.9 * self.gains + 0.1 * gains
        if self.gains is not None:
            lut = np.clip(np.arange(256)[:, None] * self.gains, 0, 255).astype(np.uint8)
            img = cv2.LUT(img, lut.reshape(256, 1, 3))
        return cv2.LUT(cv2.transform(img, CCM), GAMMA_LUT)

    def close(self):
        self.views = []
        os.close(self.fd)  # đóng fd thì driver tự dừng stream


def snapshot(path):
    cap = Capture(MAX_FPS)
    start = time.time()
    frame = None
    for _ in range(50):  # chờ tự động phơi sáng ổn định
        frame = cap.read()
        if frame is None:
            sys.exit("Không đọc được khung hình")
        if _ == 9:
            start = time.time()  # không tính thời gian khởi động
    fps = 40 / (time.time() - start)
    cap.close()
    cv2.imwrite(path, frame)
    print(f"cảm biến {cap.w}x{cap.h}, ảnh {OUT_SIZE[0]}x{OUT_SIZE[1]} ~{fps:.1f} fps, sáng trung bình {frame.mean():.0f}/255 -> {path}")


def write_stats(camera_id, sent, start, window_fps):
    path = f"/tmp/camera_stream_stats_{camera_id}.json"
    with open(path + ".tmp", "w") as f:
        json.dump({
            "camera_id": camera_id,
            "fps_sent": round(sent / max(time.time() - start, 0.001), 1),
            "fps_window": round(window_fps, 1),
            "fps_capture": round(window_fps, 1),
            "frames_sent": sent,
            "encode_drops": 0,
            "updated_at": time.time(),
        }, f)
    os.replace(path + ".tmp", path)


def publish(config_path):
    with open(config_path) as f:
        cfg = json.load(f)
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        sys.exit("Thiếu ffmpeg: sudo apt install ffmpeg")

    fps = min(int(cfg.get("framerate") or MAX_FPS), MAX_FPS)
    bitrate = min(int(cfg.get("bitrate") or 1500), 2000)
    url = f"rtsp://{cfg['mediamtx_host']}:{cfg['mediamtx_port']}{cfg['publish_path']}"
    cap = Capture(fps)
    enc = subprocess.Popen([
        ffmpeg, "-loglevel", "warning", "-nostats",
        "-f", "rawvideo", "-pix_fmt", "bgr24", "-s", "%dx%d" % OUT_SIZE,
        "-framerate", str(fps), "-i", "pipe:0",
        # Đóng dấu theo đồng hồ thật, mịn 1/90000 (đầu vào chỉ mịn 1/fps nên bị trùng).
        "-vf", "settb=1/90000,setpts=(RTCTIME-RTCSTART)/(TB*1000000)",
        "-c:v", "libx264", "-pix_fmt", "yuv420p", "-profile:v", "baseline",
        "-preset", "ultrafast", "-tune", "zerolatency",
        "-b:v", f"{bitrate}k", "-maxrate", f"{bitrate}k", "-bufsize", f"{bitrate}k",
        "-g", str(fps), "-bf", "0", "-x264-params", f"repeat-headers=1:fps={fps}",
        "-fps_mode", "passthrough", "-enc_time_base", "1/90000",
        "-f", "rtsp", "-rtsp_transport", "tcp", url,
    ], stdin=subprocess.PIPE)
    print(f"Publish {OUT_SIZE[0]}x{OUT_SIZE[1]}@{fps} {bitrate}k -> {url}", flush=True)

    camera_id = int(cfg.get("camera_id", 0))
    start = window_start = time.time()
    sent = window_sent = 0
    try:
        while True:
            frame = cap.read()
            if frame is None:
                sys.exit("Camera dừng gửi khung hình")
            enc.stdin.write(frame.data)
            write_preview(camera_id, frame)
            sent += 1
            now = time.time()
            if now - window_start >= 5:
                write_stats(camera_id, sent, start, (sent - window_sent) / (now - window_start))
                window_start, window_sent = now, sent
    except BrokenPipeError:
        sys.exit(f"ffmpeg đã thoát, mã {enc.wait()}")
    finally:
        cap.close()
        enc.kill()


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--snapshot":
        snapshot(sys.argv[2] if len(sys.argv) > 2 else "/tmp/cam.png")
    else:
        publish(sys.argv[1] if len(sys.argv) > 1 else "camera_config_0.json")
