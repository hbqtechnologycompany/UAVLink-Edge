#include "camera.h"
#include "../compat/h264_ref.h"

#include <algorithm>
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#include "board_i2c.h"
#include "cloud.h"
#include "driver/ppa.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "rtsp.h"
#include "netmon.h"
#include "sdkconfig.h"
#include "settings.h"

static const char *TAG = "camera";

namespace
{
constexpr int kCamBuffers = 3;
constexpr int kTxFrames = 2;
constexpr size_t kDmaAlign = 128;  /* ESP32-P4 PSRAM cache line alignment */
constexpr int kMaxFps = std::clamp(CONFIG_UAVLINK_CAM_FPS, kVideoMinFps, kVideoMaxFps);

struct TxFrame {
	uint8_t *data;
	uint32_t len;
	int64_t time_us;
	uint32_t epoch;
};

int s_cam = -1, s_enc = -1;
/* Gioi han cua server doi bay. */
constexpr int kMaxWidth = 1280;
constexpr int kMaxHeight = 720;
uint32_t s_crop; /* byte bo qua o dau khung: cat deu tren duoi */
int s_capture_w, s_capture_h, s_native_h, s_width, s_height, s_active_kbps;
int s_fps = kMaxFps;
bool s_scaled, s_sensor_hd, s_capture_ready, s_isp_crop;
ppa_client_handle_t s_ppa;
ppa_srm_oper_config_t s_scale;
uint8_t *s_cam_buf[kCamBuffers];
uint32_t s_h264_len;
uint32_t s_tx_capacity;
bool s_rtsp_wait_idr;
std::atomic<bool> s_viewing, s_encoder_ready, s_restart;
std::atomic<uint32_t> s_epoch{1};
std::atomic<VideoMode> s_mode{VideoMode::Auto};
bool s_scale_failed, s_recover; /* camera task only */
RtspPublisher s_rtsp;               /* chi task "rtsp" dung */
TxFrame s_tx[kTxFrames];
QueueHandle_t s_tx_free, s_tx_full; /* chi so trong s_tx */
CameraInfo s_info;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
uint32_t s_sent, s_sent_bytes;

bool set_ctrl(int fd, uint32_t ctrl_class, uint32_t id, int32_t value)
{
	v4l2_ext_control c = {};
	c.id = id;
	c.value = value;
	v4l2_ext_controls cs = {};
	cs.ctrl_class = ctrl_class;
	cs.count = 1;
	cs.controls = &c;
	return ioctl(fd, VIDIOC_S_EXT_CTRLS, &cs) == 0;
}

esp_err_t set_format(int fd, uint32_t type, uint32_t pixfmt, int width, int height)
{
	v4l2_format f = {};
	f.type = type;
	f.fmt.pix.width = width;
	f.fmt.pix.height = height;
	f.fmt.pix.pixelformat = pixfmt;
	return ioctl(fd, VIDIOC_S_FMT, &f) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t request_buffers(int fd, uint32_t type, uint32_t memory, int count)
{
	v4l2_requestbuffers req = {};
	req.count = count;
	req.type = type;
	req.memory = memory;
	return ioctl(fd, VIDIOC_REQBUFS, &req) == 0 ? ESP_OK : ESP_FAIL;
}

uint8_t *map_camera_buffer(int index)
{
	v4l2_buffer b = {};
	b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = index;
	if (ioctl(s_cam, VIDIOC_QUERYBUF, &b) != 0) { return nullptr; }
	void *p = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_cam, b.m.offset);
	return p == MAP_FAILED ? nullptr : (uint8_t *)p;
}

esp_err_t queue_camera_buffer(int index)
{
	v4l2_buffer b = {};
	b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = index;
	return ioctl(s_cam, VIDIOC_QBUF, &b) == 0 ? ESP_OK : ESP_FAIL;
}

bool select_sensor_format(int width, int height)
{
	v4l2_sensor_format_enum mode = {};
	while (ioctl(s_cam, VIDIOC_ENUM_SENSOR_FMT, &mode) == 0) {
		if (mode.format.width == width && mode.format.height == height) {
			return ioctl(s_cam, VIDIOC_S_SENSOR_FMT, &mode.format) == 0;
		}
		++mode.index;
	}
	return false;
}

esp_err_t start_capture()
{
	v4l2_format f = {};
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ESP_RETURN_ON_FALSE(ioctl(s_cam, VIDIOC_G_FMT, &f) == 0, ESP_FAIL, TAG, "G_FMT");
	s_capture_w = f.fmt.pix.width;
	s_capture_h = f.fmt.pix.height;
	/* CSI feeds RAW into the ISP and DMA writes the packed YUV420 used by H.264. */
	f.fmt.pix = {};
	f.fmt.pix.width = s_capture_w;
	f.fmt.pix.height = s_capture_h;
	f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
	f.fmt.pix.quantization = V4L2_QUANTIZATION_FULL_RANGE;
	f.fmt.pix.ycbcr_enc = V4L2_YCBCR_ENC_601;
	ESP_RETURN_ON_FALSE(ioctl(s_cam, VIDIOC_S_FMT, &f) == 0, ESP_FAIL, TAG, "ISP YUV420 BT.601");

	const int target_h = s_capture_w == 800 && s_capture_h == 640 ? 600 : std::min(s_capture_h, kMaxHeight);
	s_isp_crop = false;
	if (s_capture_w > kMaxWidth || s_capture_h > target_h) {
		v4l2_selection crop = {};
		crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		crop.target = V4L2_SEL_TGT_CROP;
		crop.r.width = std::min(s_capture_w, kMaxWidth);
		crop.r.height = target_h;
		crop.r.left = ((s_capture_w - crop.r.width) / 2) & ~1;
		crop.r.top = ((s_capture_h - crop.r.height) / 2) & ~1;
		if (ioctl(s_cam, VIDIOC_S_SELECTION, &crop) == 0) {
			s_capture_w = crop.r.width;
			s_capture_h = crop.r.height;
			s_isp_crop = true;
		} else {
			ESP_LOGW(TAG, "ISP crop unavailable, using the native frame buffer");
		}
	}
	ESP_RETURN_ON_FALSE(s_capture_w <= kMaxWidth, ESP_ERR_NOT_SUPPORTED, TAG, "CSI width exceeds RTSP limit");
	s_native_h = target_h;
	ESP_RETURN_ON_FALSE(s_capture_w % 16 == 0 && s_native_h % 2 == 0, ESP_ERR_NOT_SUPPORTED, TAG,
	                    "Unsupported H.264 size %dx%d", s_capture_w, s_native_h);
#if CONFIG_UAVLINK_CAM_HFLIP
	set_ctrl(s_cam, V4L2_CTRL_CLASS_USER, V4L2_CID_HFLIP, 1);
#endif
#if CONFIG_UAVLINK_CAM_VFLIP
	set_ctrl(s_cam, V4L2_CTRL_CLASS_USER, V4L2_CID_VFLIP, 1);
#endif

	ESP_RETURN_ON_ERROR(request_buffers(s_cam, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_MMAP, kCamBuffers), TAG,
	                    "REQBUFS");
	for (int i = 0; i < kCamBuffers; i++) {
		s_cam_buf[i] = map_camera_buffer(i);
		ESP_RETURN_ON_FALSE(s_cam_buf[i] && queue_camera_buffer(i) == ESP_OK, ESP_ERR_NO_MEM, TAG, "buffer %d", i);
	}
	/* Step by YUV420 row pairs, keeping USERPTR aligned for the encoder DMA. */
	const uint32_t stride = s_capture_w * 3 / 2;
	int crop_top = (s_capture_h - s_native_h) / 4 * 2;
	while ((crop_top * stride) % kDmaAlign) { crop_top -= 2; }
	s_crop = crop_top * stride;
	const timeval timeout = {2, 0};
	ioctl(s_cam, VIDIOC_S_DQBUF_TIMEOUT, &timeout);
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ESP_RETURN_ON_FALSE(ioctl(s_cam, VIDIOC_STREAMON, &type) == 0, ESP_FAIL, TAG, "STREAMON");
	s_capture_ready = true;
	ESP_LOGI(TAG, "CSI -> ISP YUV420 full-range BT.601 -> DMA %dx%d, ISP crop %s", s_capture_w, s_capture_h,
	         s_isp_crop ? "on" : "off");
	return ESP_OK;
}

esp_err_t open_camera()
{
	s_cam = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
	ESP_RETURN_ON_FALSE(s_cam >= 0, ESP_ERR_NOT_FOUND, TAG, "khong mo duoc %s (khong thay OV5647?)",
	                    ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
	if (settings_get_camera(true).hd) {
		s_info.hd = select_sensor_format(1280, 960);
		if (!s_info.hd) { ESP_LOGW(TAG, "OV5647 HD mode unavailable, using standard mode"); }
	}
	s_sensor_hd = s_info.hd;
	return start_capture();
}

esp_err_t switch_capture(bool hd)
{
	if (s_capture_ready) {
		int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		ESP_RETURN_ON_FALSE(ioctl(s_cam, VIDIOC_STREAMOFF, &type) == 0, ESP_FAIL, TAG, "CSI STREAMOFF");
		s_capture_ready = false;
	}
	/* S_SENSOR_FMT rebuilds the capture format. Discard the old DMA mappings first. */
	request_buffers(s_cam, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_MMAP, 0);
	ESP_RETURN_ON_FALSE(select_sensor_format(hd ? 1280 : 800, hd ? 960 : 640),
	                    ESP_ERR_NOT_SUPPORTED, TAG, "OV5647 sensor mode");
	ESP_RETURN_ON_ERROR(start_capture(), TAG, "CSI restart");
	s_sensor_hd = hd;
	return ESP_OK;
}

void setup_scaler()
{
	const int w = s_capture_w / 32 * 32, h = s_native_h / 32 * 32;
	if (w < 160 || h < 160) { return; }
	const int out_w = w/2, out_h = h/2;
	ppa_client_config_t cfg = {};
	cfg.oper_type = PPA_OPERATION_SRM;
	cfg.data_burst_length = PPA_DATA_BURST_LENGTH_32;
	if (ppa_register_client(&cfg, &s_ppa) != ESP_OK) { return; }
	const uint32_t bytes = (out_w * out_h * 3/2 + kDmaAlign - 1) & ~(kDmaAlign - 1);
	void *buffer = heap_caps_aligned_alloc(kDmaAlign, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
	if (!buffer) { ppa_unregister_client(s_ppa); s_ppa = nullptr; return; }
	s_scale.in.pic_w = s_capture_w;
	s_scale.in.pic_h = s_capture_h;
	s_scale.in.block_w = w;
	s_scale.in.block_h = h;
	s_scale.in.block_offset_x = ((s_capture_w - w) / 2) & ~1;
	s_scale.in.block_offset_y = ((s_capture_h - h) / 2) & ~1;
	s_scale.in.srm_cm = PPA_SRM_COLOR_MODE_YUV420;
	/* Match the CSI ISP's full-range BT.601 output, including dark scenes. */
	s_scale.in.yuv_range = PPA_COLOR_RANGE_FULL;
	s_scale.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;
	s_scale.out.buffer = buffer;
	s_scale.out.buffer_size = bytes;
	s_scale.out.pic_w = out_w;
	s_scale.out.pic_h = out_h;
	s_scale.out.srm_cm = PPA_SRM_COLOR_MODE_YUV420;
	s_scale.out.yuv_range = s_scale.in.yuv_range;
	s_scale.out.yuv_std = s_scale.in.yuv_std;
	s_scale.scale_x = s_scale.scale_y = .5f;
	s_scale.mode = PPA_TRANS_MODE_BLOCKING;
	s_info.can_scale = true;
}

esp_err_t encoder_buffers(int width, int height)
{
	ESP_RETURN_ON_ERROR(set_format(s_enc, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_PIX_FMT_YUV420, width, height),
	                    TAG, "enc input");
	ESP_RETURN_ON_ERROR(set_format(s_enc, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_PIX_FMT_H264, width, height),
	                    TAG, "enc output");
	ESP_RETURN_ON_ERROR(request_buffers(s_enc, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_USERPTR, 1), TAG,
	                    "enc REQBUFS in");
	ESP_RETURN_ON_ERROR(request_buffers(s_enc, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_USERPTR, 1), TAG,
	                    "enc REQBUFS out");
	v4l2_buffer out = {};
	out.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	out.memory = V4L2_MEMORY_USERPTR;
	ESP_RETURN_ON_FALSE(ioctl(s_enc, VIDIOC_QUERYBUF, &out) == 0 && out.length, ESP_FAIL, TAG, "enc QUERYBUF out");
	ESP_RETURN_ON_FALSE(!s_tx_capacity || out.length <= s_tx_capacity, ESP_ERR_INVALID_SIZE, TAG, "H264 TX capacity");
	s_h264_len = out.length;
	return ESP_OK;
}

esp_err_t setup_tx_buffers()
{
	s_tx_capacity = s_h264_len;
	s_tx_free = xQueueCreate(kTxFrames, sizeof(int));
	s_tx_full = xQueueCreate(kTxFrames, sizeof(int));
	ESP_RETURN_ON_FALSE(s_tx_free && s_tx_full, ESP_ERR_NO_MEM, TAG, "hang doi gui");
	for (int i = 0; i < kTxFrames; i++) {
		s_tx[i].data = (uint8_t *)heap_caps_aligned_alloc(kDmaAlign, s_tx_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
		ESP_RETURN_ON_FALSE(s_tx[i].data, ESP_ERR_NO_MEM, TAG, "buffer gui");
		xQueueSend(s_tx_free, &i, 0);
	}
	return ESP_OK;
}

bool apply_bitrate(int kbps)
{
	kbps = kbps / 25 * 25;
	if (!set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_BITRATE, kbps * 1000 / 25000 * 25000)) {
		ESP_LOGW(TAG, "khong dat duoc bitrate %d kbps", kbps);
		return false;
	}
	s_active_kbps = kbps;
	return true;
}

/*
 * Khoi tao encoder truoc Wi-Fi de co RAM noi lien khoi cho khung tham chieu.
 * Khi doi cau hinh, dung encoder cu truoc khi cap phat lai.
 */
esp_err_t encoder_start(int kbps, int fps)
{
	ESP_RETURN_ON_FALSE(apply_bitrate(kbps), ESP_FAIL, TAG, "bitrate");
	bool ok = set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, fps);
	ok &= set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, 20);
	ok &= set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, 45);
	if (!ok) { ESP_LOGW(TAG, "khong dat duoc tham so encoder"); }

	v4l2_streamparm parm = {};
	parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	parm.parm.capture.timeperframe.numerator = 1;
	parm.parm.capture.timeperframe.denominator = fps;
	ESP_RETURN_ON_FALSE(ioctl(s_enc, VIDIOC_S_PARM, &parm) == 0, ESP_FAIL, TAG, "encoder FPS");

	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	ESP_RETURN_ON_FALSE(ioctl(s_enc, VIDIOC_STREAMON, &type) == 0, ESP_FAIL, TAG, "encoder STREAMON dau vao: errno %d",
	                    errno);
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ESP_RETURN_ON_FALSE(ioctl(s_enc, VIDIOC_STREAMON, &type) == 0, ESP_ERR_NO_MEM, TAG,
	                    "encoder STREAMON dau ra: errno %d", errno);
	return ESP_OK;
}

void encoder_stop()
{
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ioctl(s_enc, VIDIOC_STREAMOFF, &type);
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	ioctl(s_enc, VIDIOC_STREAMOFF, &type);
}

bool configure_encoder(VideoProfile profile)
{
	encoder_stop();
	request_buffers(s_enc, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_USERPTR, 0);
	request_buffers(s_enc, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_USERPTR, 0);
	if (s_info.hd && (!s_capture_ready || s_sensor_hd == profile.small)) {
		if (switch_capture(!profile.small) != ESP_OK) { return false; }
	}
	const bool use_ppa = profile.small && !s_info.hd;
	const int w = use_ppa ? s_scale.out.pic_w : s_capture_w;
	const int h = use_ppa ? s_scale.out.pic_h : s_native_h;
	if (encoder_buffers(w, h) != ESP_OK || encoder_start(profile.kbps, profile.fps) != ESP_OK) { return false; }
	s_scaled = profile.small;
	s_fps = profile.fps;
	s_width = w;
	s_height = h;
	return true;
}

/* Khung co NAL IDR (type 5): nguoi xem moi chi giai ma duoc tu day. */
bool has_idr(const uint8_t *d, uint32_t n)
{
	for (uint32_t i = 0; i + 3 < n; i++) {
		if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && (d[i + 3] & 0x1F) == 5) { return true; }
	}
	return false;
}

/* Encoder DMA writes directly into the TX slot owned by the camera task. */
uint32_t encode(int cam_index, uint8_t *bitstream)
{
	v4l2_buffer in = {};
	in.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	in.memory = V4L2_MEMORY_USERPTR;
	const void *source = s_cam_buf[cam_index] + s_crop;
	if (s_scaled && !s_info.hd) {
		s_scale.in.buffer = s_cam_buf[cam_index];
		const auto err = ppa_do_scale_rotate_mirror(s_ppa, &s_scale);
		if (err != ESP_OK) {
			ESP_LOGW(TAG, "PPA scale: %s", esp_err_to_name(err));
			s_scale_failed = true;
			return 0;
		}
		source = s_scale.out.buffer;
	}
	in.m.userptr = (unsigned long)source;
	in.length = s_width * s_height * 3 / 2;

	v4l2_buffer out = {};
	out.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	out.memory = V4L2_MEMORY_USERPTR;
	out.m.userptr = (unsigned long)bitstream;
	out.length = s_h264_len;
	if (ioctl(s_enc, VIDIOC_QBUF, &in) != 0 || ioctl(s_enc, VIDIOC_QBUF, &out) != 0) { return 0; }

	const bool got = ioctl(s_enc, VIDIOC_DQBUF, &out) == 0;
	ioctl(s_enc, VIDIOC_DQBUF, &in);
	return got && (out.flags & V4L2_BUF_FLAG_DONE) ? out.bytesused : 0;
}

void end_session()
{
	s_viewing = false;
	s_rtsp.close();
	portENTER_CRITICAL(&s_lock);
	s_info.streaming = false;
	portEXIT_CRITICAL(&s_lock);
}

void begin_stream()
{
	s_rtsp_wait_idr = true;
	portENTER_CRITICAL(&s_lock);
	s_info.streaming = true;
	s_info.connects++;
	s_info.send_ms = 0;
	portEXIT_CRITICAL(&s_lock);
}

/* Co URL: day len server. Khong co URL: lam server cho VLC/ffplay mo thang vao P4. */
void start_session(int64_t &next_connect)
{
	char url[160];
	settings_get_cam_url(url, sizeof(url));
	if (url[0] == '\0' && !cloud_camera_url(url, sizeof(url))) {
		if (s_rtsp.listen(kRtspPort) == ESP_OK && s_rtsp.accept()) {
			const auto info = camera_info();
			ESP_LOGI(TAG, "co nguoi xem, phat %dx%d", info.width, info.height);
			begin_stream();
		}
		return;
	}
	if (esp_timer_get_time() < next_connect) { return; }
	const esp_err_t err = s_rtsp.connect(url);
	next_connect = esp_timer_get_time() + 3000000;
	if (err != ESP_OK) {
		ESP_LOGW(TAG, "chua ket noi duoc %s: %s", url, esp_err_to_name(err));
		return;
	}
	const auto info = camera_info();
	ESP_LOGI(TAG, "dang phat %dx%d len %s", info.width, info.height, url);
	begin_stream();
}

/* Mo phien va gui (RTSP): tach khoi task camera de gui cham khong lam cham ma hoa. */
void rtsp_task(void *arg)
{
	int64_t next_connect = 0;
	uint32_t epoch = 0;
	for (;;) {
		const uint32_t current = s_epoch.load();
		const bool restarting = s_restart.exchange(false);
		if (current != epoch || restarting) {
			end_session();
			if (current != epoch) { s_rtsp.clear_codec(); }
			epoch = current;
			next_connect = 0;
		}
		if (!s_encoder_ready.load()) {
			vTaskDelay(pdMS_TO_TICKS(20));
			continue;
		}
		if (!s_rtsp.connected()) { start_session(next_connect); }

		const bool want = s_rtsp.connected();
		if (want && !s_viewing) {
			int old;
			while (xQueueReceive(s_tx_full, &old, 0)) { xQueueSend(s_tx_free, &old, 0); } /* khung cu */
		}
		s_viewing = want;
		if (!want) {
			vTaskDelay(pdMS_TO_TICKS(100));
			continue;
		}

		int i;
		if (!xQueueReceive(s_tx_full, &i, pdMS_TO_TICKS(100))) { continue; }
		if (s_tx[i].epoch != epoch || s_epoch.load() != epoch || !s_encoder_ready.load()) {
			xQueueSend(s_tx_free, &i, 0);
			continue;
		}
		const int64_t t = esp_timer_get_time();
		/* Nguoi moi chi giai ma duoc tu khung IDR (toi da 1 GOP). */
		esp_err_t err = ESP_OK;
		const bool transmitting = s_rtsp.connected() &&
		                          (!s_rtsp_wait_idr || has_idr(s_tx[i].data, s_tx[i].len));
		if (transmitting) {
			s_rtsp_wait_idr = false;
			err = s_rtsp.send_frame(s_tx[i].data, s_tx[i].len, s_tx[i].time_us);
		}
		const float elapsed = (esp_timer_get_time() - t) * 1e-3f;
		portENTER_CRITICAL(&s_lock);
		if (transmitting) {
			s_info.send_ms += (elapsed - s_info.send_ms) * 0.05f;
			if (err == ESP_OK) { ++s_sent; s_sent_bytes += s_tx[i].len; }
		}
		if (err != ESP_OK) { ++s_info.errors; ++s_info.tx_errors; }
		portEXIT_CRITICAL(&s_lock);
		xQueueSend(s_tx_free, &i, 0);
		if (err != ESP_OK) {
			ESP_LOGW(TAG, "ket thuc phien RTSP");
			end_session();
		}
	}
}

/*
 * Ma hoa mot khung va xep hang gui. Het buffer gui (mang cham) thi bo khung TRUOC khi ma hoa,
 * de chuoi khung P khong bi thung. Tra ve so byte da xep hang.
 */
uint32_t encode_and_queue(int cam_index, int64_t time_us)
{
	int i;
	if (!xQueueReceive(s_tx_free, &i, 0)) {
		portENTER_CRITICAL(&s_lock);
		s_info.skipped++;
		portEXIT_CRITICAL(&s_lock);
		return 0;
	}
	const uint32_t n = encode(cam_index, s_tx[i].data);
	if (n == 0 || n > s_h264_len || n > s_tx_capacity) {
		portENTER_CRITICAL(&s_lock);
		s_info.errors++;
		++s_info.encode_errors;
		portEXIT_CRITICAL(&s_lock);
		xQueueSend(s_tx_free, &i, 0);
		s_recover = true;
		return 0;
	}
	s_tx[i].len = n;
	s_tx[i].time_us = time_us;
	s_tx[i].epoch = s_epoch.load();
	xQueueSend(s_tx_full, &i, 0);
	return n;
}

void publish_profile()
{
	portENTER_CRITICAL(&s_lock);
	s_info.width = s_width;
	s_info.height = s_height;
	s_info.scaled = s_scaled;
	s_info.isp_crop = s_isp_crop;
	s_info.active_kbps = s_active_kbps;
	s_info.target_fps = s_fps;
	s_info.mode = s_mode.load();
	if (s_scale_failed) { s_info.can_scale = false; }
	portEXIT_CRITICAL(&s_lock);
}

bool switch_profile(VideoProfile desired)
{
	s_encoder_ready = false;
	s_viewing = false;
	++s_epoch;
	const VideoProfile old{s_active_kbps, s_scaled && !s_scale_failed, s_fps};
	if (!configure_encoder(desired)) {
		ESP_LOGW(TAG, "khong doi duoc H264, thu phuc hoi cau hinh truoc");
		if (!configure_encoder(old)) { return false; }
	}
	publish_profile();
	s_encoder_ready = true;
	ESP_LOGI(TAG, "H264 %dx%d %d kbit/s, muc tieu %d fps", s_width, s_height, s_active_kbps, s_fps);
	return true;
}

void task(void *arg)
{
	int64_t next_frame = 0, t0 = esp_timer_get_time();
	int64_t next_profile_try = 0;
	uint32_t captured = 0, encoded = 0, last_sent = 0, last_bytes = 0;
	uint32_t last_skipped = 0, last_tx_errors = 0, last_encode_errors = 0;
	uint32_t last_connects = 0;
	VideoAdapt policy(s_info.hd);

	for (;;) {
		if (!s_capture_ready) {
			vTaskDelay(pdMS_TO_TICKS(1000));
			switch_profile({s_active_kbps, s_scaled && !s_scale_failed, s_fps});
			continue;
		}
		v4l2_buffer frame = {};
		frame.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		frame.memory = V4L2_MEMORY_MMAP;
		if (ioctl(s_cam, VIDIOC_DQBUF, &frame) != 0) {
			portENTER_CRITICAL(&s_lock);
			s_info.errors++;
			portEXIT_CRITICAL(&s_lock);
			ESP_LOGE(TAG, "khong co khung hinh tu cam bien");
			vTaskDelay(pdMS_TO_TICKS(1000));
			continue;
		}
		const int64_t now = esp_timer_get_time();
		const int64_t frame_us = 1000000 / s_fps;
		if (frame.flags & V4L2_BUF_FLAG_DONE) { captured++; }

		/* Cam bien chay nhanh hon tan so can phat thi bo bot khung (truoc khi ma hoa). */
		if (s_encoder_ready && s_viewing && (frame.flags & V4L2_BUF_FLAG_DONE) && now >= next_frame - frame_us / 4) {
			next_frame = now - next_frame > frame_us ? now + frame_us : next_frame + frame_us;
			if (encode_and_queue(frame.index, now)) { encoded++; }
		}
		queue_camera_buffer(frame.index);

		if (s_recover || (!s_encoder_ready && now >= next_profile_try)) {
			s_recover = false;
			switch_profile({s_active_kbps, s_scaled && !s_scale_failed, s_fps});
			next_frame = 0;
			next_profile_try = now + 3000000;
		}
		if (now - t0 >= 2000000) {
			const float dt = (now - t0) * 1e-6f;
			VideoWindow w;
			portENTER_CRITICAL(&s_lock);
			s_info.capture_fps = captured / dt;
			s_info.encoded_fps = encoded / dt;
			s_info.stream_fps = (s_sent - last_sent) / dt;
			s_info.kbps = (s_sent_bytes - last_bytes) * 8.f / 1000.f / dt;
			s_info.frames += captured;
			const bool continuous = s_info.streaming && s_info.connects == last_connects;
			w = {s_info.capture_fps, s_info.encoded_fps, s_info.stream_fps, s_info.send_ms,
			     s_info.skipped - last_skipped, s_info.tx_errors - last_tx_errors,
			     s_info.encode_errors - last_encode_errors, continuous};
			last_sent = s_sent;
			last_bytes = s_sent_bytes;
			last_skipped = s_info.skipped;
			last_tx_errors = s_info.tx_errors;
			last_encode_errors = s_info.encode_errors;
			last_connects = s_info.connects;
			portEXIT_CRITICAL(&s_lock);
			captured = encoded = 0;
			t0 = now;

			const auto qos = netmon_now().qos;
			const int cap = std::max(100, settings_get_cam_kbps() * (int)qos.video_percent / 2500 * 25);
			const VideoProfile desired = policy.update({s_active_kbps, s_scaled, s_fps}, cap, kMaxFps, s_mode.load(),
			                                           s_info.hd || (s_ppa && !s_scale_failed), w);
			const bool fps_changed_in_hd = s_info.hd && desired.small == s_scaled && desired.fps != s_fps;
			/* FPS-only changes pace input and update GOP without opening a new RTSP session. */
			if (s_encoder_ready && fps_changed_in_hd) {
				set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, desired.fps);
				s_fps = desired.fps;
				next_frame = 0;
				ESP_LOGI(TAG, "H264 HD muc tieu %d fps", s_fps);
			}
			const bool reconfigure = desired.small != s_scaled || desired.fps != s_fps;
			if (s_encoder_ready && reconfigure && now >= next_profile_try) {
				switch_profile(desired);
				next_frame = 0;
				next_profile_try = now + 6000000;
			} else if (s_encoder_ready && !reconfigure && desired.kbps != s_active_kbps) {
				if (apply_bitrate(desired.kbps)) { ESP_LOGI(TAG, "H264 bitrate %d kbit/s", s_active_kbps); }
				publish_profile();
			} else { publish_profile(); }
		}
	}
}
} // namespace

esp_err_t camera_start(void)
{
	i2c_master_bus_handle_t bus = nullptr;
	ESP_RETURN_ON_ERROR(board_i2c_get(&bus), TAG, "i2c");

	esp_video_init_csi_config_t csi = {};
	csi.sccb_config.init_sccb = false;
	csi.sccb_config.i2c_handle = bus;
	csi.sccb_config.freq = 100000;
	csi.reset_pin = GPIO_NUM_NC;   /* module Pi: XCLK va nguon tu cap, khong dung reset/pwdn */
	csi.pwdn_pin = GPIO_NUM_NC;
	esp_video_init_config_t cfg = {};
	cfg.csi = &csi;
	/* Bus I2C dung chung voi cam bien, doi khi loi mot lan luc bat: thu lai thay vi bo camera ca phien. */
	esp_err_t err = ESP_FAIL;
	for (int i = 1; i <= 4; i++) {
		err = esp_video_init(&cfg);
		if (err == ESP_OK) { break; }
		ESP_LOGW(TAG, "khoi tao camera loi (lan %d/4): %s", i, esp_err_to_name(err));
		esp_video_deinit();
		vTaskDelay(pdMS_TO_TICKS(300));
	}
	ESP_RETURN_ON_ERROR(err, TAG, "esp_video_init");

	ESP_RETURN_ON_ERROR(open_camera(), TAG, "camera");
	if (s_info.hd) { s_info.can_scale = true; }
	else { setup_scaler(); }
	s_enc = open(ESP_VIDEO_H264_DEVICE_NAME, O_RDWR);
	ESP_RETURN_ON_FALSE(s_enc >= 0, ESP_ERR_NOT_FOUND, TAG, "khong mo duoc bo ma hoa H.264");
	ESP_RETURN_ON_ERROR(encoder_buffers(s_capture_w, s_native_h), TAG, "h264");
	ESP_RETURN_ON_ERROR(setup_tx_buffers(), TAG, "h264 tx");
	if (s_info.hd) { uavlink_h264_reserve_reference(); }
	err = encoder_start(settings_get_cam_kbps(), s_fps);
	if (err != ESP_OK) { uavlink_h264_release_unused_reference(); }
	ESP_RETURN_ON_ERROR(err, TAG, "h264");
	s_width = s_capture_w;
	s_height = s_native_h;
	publish_profile();
	s_encoder_ready = true;
	s_info.present = true;
	ESP_LOGI(TAG, "OV5647 %dx%d OK, RAM noi con %u (khoi lon nhat %u)", s_info.width, s_info.height,
	         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
	         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

	ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(task, "camera", 8192, nullptr, 5, nullptr, 1) == pdPASS &&
	                            xTaskCreatePinnedToCore(rtsp_task, "rtsp", 8192, nullptr, 5, nullptr, 0) == pdPASS,
	                    ESP_ERR_NO_MEM, TAG, "tao task");
	return ESP_OK;
}

CameraInfo camera_info()
{
	portENTER_CRITICAL(&s_lock);
	const CameraInfo i = s_info;
	portEXIT_CRITICAL(&s_lock);
	return i;
}

void camera_restart_stream()
{
	s_restart = true;
}

bool camera_set_mode(VideoMode mode)
{
	if (mode == VideoMode::Small && !camera_info().can_scale) { return false; }
	s_mode = mode;
	return true;
}
