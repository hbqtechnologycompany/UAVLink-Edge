#include "camera.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#include "board_i2c.h"
#include "cloud.h"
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
#include "sdkconfig.h"
#include "settings.h"

static const char *TAG = "camera";

namespace
{
constexpr int kCamBuffers = 3;
constexpr int kTxFrames = 2;

struct TxFrame {
	uint8_t *data;
	uint32_t len;
	int64_t time_us;
};

int s_cam = -1, s_enc = -1;
/* Server doi bay chi nhan video toi da 1280x720 (lon hon la tra 400 / ngat phien). */
constexpr int kMaxHeight = 720;
uint32_t s_crop; /* byte bo qua o dau khung: cat deu tren duoi */
uint8_t *s_cam_buf[kCamBuffers];
uint32_t s_cam_len[kCamBuffers];
uint8_t *s_h264_buf;
uint32_t s_h264_len;
bool s_rtsp_wait_idr;
volatile bool s_viewing;            /* co nguoi nhan: task camera moi ma hoa */
RtspPublisher s_rtsp;               /* chi task "rtsp" dung */
TxFrame s_tx[kTxFrames];
QueueHandle_t s_tx_free, s_tx_full; /* chi so trong s_tx */
CameraInfo s_info;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
volatile bool s_restart;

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

esp_err_t set_format(int fd, uint32_t type, uint32_t pixfmt)
{
	v4l2_format f = {};
	f.type = type;
	f.fmt.pix.width = s_info.width;
	f.fmt.pix.height = s_info.height;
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

uint8_t *map_buffer(int fd, int index, uint32_t *len)
{
	v4l2_buffer b = {};
	b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = index;
	if (ioctl(fd, VIDIOC_QUERYBUF, &b) != 0) { return nullptr; }
	void *p = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
	if (len) { *len = b.length; }
	return p == MAP_FAILED ? nullptr : (uint8_t *)p;
}

esp_err_t queue_mmap(int fd, int index)
{
	v4l2_buffer b = {};
	b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = index;
	return ioctl(fd, VIDIOC_QBUF, &b) == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t open_camera()
{
	s_cam = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
	ESP_RETURN_ON_FALSE(s_cam >= 0, ESP_ERR_NOT_FOUND, TAG, "khong mo duoc %s (khong thay OV5647?)",
	                    ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
	v4l2_format f = {};
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ESP_RETURN_ON_FALSE(ioctl(s_cam, VIDIOC_G_FMT, &f) == 0, ESP_FAIL, TAG, "G_FMT");
	s_info.width = f.fmt.pix.width;
	s_info.height = f.fmt.pix.height;
	ESP_RETURN_ON_FALSE(s_info.width % 16 == 0 && s_info.height % 16 == 0, ESP_ERR_NOT_SUPPORTED, TAG,
	                    "%dx%d khong chia het cho 16, bo ma hoa H.264 khong nhan", s_info.width, s_info.height);
	/* ISP doi RAW cua cam bien sang YUV420 (O_UYY_E_VYY) dung dinh dang encoder can. */
	ESP_RETURN_ON_ERROR(set_format(s_cam, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_PIX_FMT_YUV420), TAG, "S_FMT YUV420");

#if CONFIG_UAVLINK_CAM_HFLIP
	set_ctrl(s_cam, V4L2_CTRL_CLASS_USER, V4L2_CID_HFLIP, 1);
#endif
#if CONFIG_UAVLINK_CAM_VFLIP
	set_ctrl(s_cam, V4L2_CTRL_CLASS_USER, V4L2_CID_VFLIP, 1);
#endif

	ESP_RETURN_ON_ERROR(request_buffers(s_cam, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_MMAP, kCamBuffers), TAG,
	                    "REQBUFS");
	for (int i = 0; i < kCamBuffers; i++) {
		s_cam_buf[i] = map_buffer(s_cam, i, &s_cam_len[i]);
		ESP_RETURN_ON_FALSE(s_cam_buf[i] && queue_mmap(s_cam, i) == ESP_OK, ESP_ERR_NO_MEM, TAG, "buffer %d", i);
	}
	if (s_info.height > kMaxHeight) {
		/* YUV420 1,5 byte/diem, lien tuc theo dong: chi can doi dia chi dau, khong phai chep. */
		s_crop = (s_info.height - kMaxHeight) / 4 * 2 * (s_info.width * 3 / 2);
		s_info.height = kMaxHeight;
	}
	const timeval timeout = {2, 0};
	ioctl(s_cam, VIDIOC_S_DQBUF_TIMEOUT, &timeout);
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ESP_RETURN_ON_FALSE(ioctl(s_cam, VIDIOC_STREAMON, &type) == 0, ESP_FAIL, TAG, "STREAMON");
	return ESP_OK;
}

esp_err_t open_encoder()
{
	s_enc = open(ESP_VIDEO_H264_DEVICE_NAME, O_RDWR);
	ESP_RETURN_ON_FALSE(s_enc >= 0, ESP_ERR_NOT_FOUND, TAG, "khong mo duoc bo ma hoa H.264");
	ESP_RETURN_ON_ERROR(set_format(s_enc, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_PIX_FMT_YUV420), TAG, "enc input");
	ESP_RETURN_ON_ERROR(set_format(s_enc, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_PIX_FMT_H264), TAG, "enc output");
	ESP_RETURN_ON_ERROR(request_buffers(s_enc, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_MEMORY_USERPTR, 1), TAG,
	                    "enc REQBUFS in");
	ESP_RETURN_ON_ERROR(request_buffers(s_enc, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_MEMORY_MMAP, 1), TAG,
	                    "enc REQBUFS out");
	s_h264_buf = map_buffer(s_enc, 0, &s_h264_len);
	ESP_RETURN_ON_FALSE(s_h264_buf, ESP_ERR_NO_MEM, TAG, "enc buffer");
	s_tx_free = xQueueCreate(kTxFrames, sizeof(int));
	s_tx_full = xQueueCreate(kTxFrames, sizeof(int));
	ESP_RETURN_ON_FALSE(s_tx_free && s_tx_full, ESP_ERR_NO_MEM, TAG, "hang doi gui");
	for (int i = 0; i < kTxFrames; i++) {
		s_tx[i].data = (uint8_t *)heap_caps_malloc(s_h264_len, MALLOC_CAP_SPIRAM);
		ESP_RETURN_ON_FALSE(s_tx[i].data, ESP_ERR_NO_MEM, TAG, "buffer gui");
		xQueueSend(s_tx_free, &i, 0);
	}
	return ESP_OK;
}

void apply_bitrate()
{
	const int kbps = settings_get_cam_kbps();
	if (!set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_BITRATE, kbps * 1000 / 25000 * 25000)) {
		ESP_LOGW(TAG, "khong dat duoc bitrate %d kbps", kbps);
	}
}

/*
 * Bat encoder mot lan luc khoi dong va giu luon: khung tham chieu can ~100 KB RAM noi
 * lien khoi, cap phat sau khi Wi-Fi/mang chay thi khong con du.
 */
esp_err_t encoder_start()
{
	apply_bitrate();
	bool ok = set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, CONFIG_UAVLINK_CAM_FPS);
	ok &= set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_MIN_QP, 20);
	ok &= set_ctrl(s_enc, V4L2_CID_CODEC_CLASS, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, 45);
	if (!ok) { ESP_LOGW(TAG, "khong dat duoc tham so encoder"); }

	v4l2_streamparm parm = {};
	parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	parm.parm.capture.timeperframe.numerator = 1;
	parm.parm.capture.timeperframe.denominator = CONFIG_UAVLINK_CAM_FPS;
	ioctl(s_enc, VIDIOC_S_PARM, &parm);

	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	ESP_RETURN_ON_FALSE(ioctl(s_enc, VIDIOC_STREAMON, &type) == 0, ESP_FAIL, TAG, "encoder STREAMON dau vao: errno %d",
	                    errno);
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ESP_RETURN_ON_FALSE(ioctl(s_enc, VIDIOC_STREAMON, &type) == 0, ESP_ERR_NO_MEM, TAG,
	                    "encoder STREAMON dau ra: errno %d", errno);
	return ESP_OK;
}

/* Sau loi ma hoa: xoa hang doi buffer. Khoi vua tra lai du cho de cap phat lai. */
void encoder_reset()
{
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ioctl(s_enc, VIDIOC_STREAMOFF, &type);
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	ioctl(s_enc, VIDIOC_STREAMOFF, &type);
	encoder_start();
}

/* Khung co NAL IDR (type 5): nguoi xem moi chi giai ma duoc tu day. */
bool has_idr(const uint8_t *d, uint32_t n)
{
	for (uint32_t i = 0; i + 3 < n; i++) {
		if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && (d[i + 3] & 0x1F) == 5) { return true; }
	}
	return false;
}

/* Ma hoa mot khung; tra ve so byte H.264 trong s_h264_buf, 0 neu loi. */
uint32_t encode(int cam_index)
{
	v4l2_buffer in = {};
	in.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	in.memory = V4L2_MEMORY_USERPTR;
	in.m.userptr = (unsigned long)(s_cam_buf[cam_index] + s_crop);
	in.length = s_info.width * s_info.height * 3 / 2;
	if (ioctl(s_enc, VIDIOC_QBUF, &in) != 0 || queue_mmap(s_enc, 0) != ESP_OK) { return 0; }

	v4l2_buffer out = {};
	out.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	out.memory = V4L2_MEMORY_MMAP;
	const bool got = ioctl(s_enc, VIDIOC_DQBUF, &out) == 0;
	ioctl(s_enc, VIDIOC_DQBUF, &in);
	return got && (out.flags & V4L2_BUF_FLAG_DONE) ? out.bytesused : 0;
}

void end_session()
{
	s_rtsp.close();
	portENTER_CRITICAL(&s_lock);
	s_info.streaming = false;
	portEXIT_CRITICAL(&s_lock);
}

void begin_stream()
{
	s_rtsp_wait_idr = true;
	s_info.streaming = true;
	s_info.connects++;
}

/* Co URL: day len server. Khong co URL: lam server cho VLC/ffplay mo thang vao P4. */
void start_session(int64_t &next_connect)
{
	char url[160];
	settings_get_cam_url(url, sizeof(url));
	if (url[0] == '\0' && !cloud_camera_url(url, sizeof(url))) {
		if (s_rtsp.listen(kRtspPort) == ESP_OK && s_rtsp.accept()) {
			ESP_LOGI(TAG, "co nguoi xem, phat %dx%d", s_info.width, s_info.height);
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
	ESP_LOGI(TAG, "dang phat %dx%d len %s", s_info.width, s_info.height, url);
	begin_stream();
}

/* Mo phien va gui (RTSP): tach khoi task camera de gui cham khong lam cham ma hoa. */
void rtsp_task(void *arg)
{
	int64_t next_connect = 0;
	for (;;) {
		if (s_restart) {
			s_restart = false;
			end_session();
			next_connect = 0;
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
		const bool idr = has_idr(s_tx[i].data, s_tx[i].len);
		const int64_t t = esp_timer_get_time();
		/* Nguoi moi chi giai ma duoc tu khung IDR (toi da 1 GOP). */
		esp_err_t err = ESP_OK;
		if (s_rtsp.connected() && (!s_rtsp_wait_idr || idr)) {
			s_rtsp_wait_idr = false;
			err = s_rtsp.send_frame(s_tx[i].data, s_tx[i].len, s_tx[i].time_us);
		}
		s_info.send_ms += ((esp_timer_get_time() - t) * 1e-3f - s_info.send_ms) * 0.05f;
		xQueueSend(s_tx_free, &i, 0);
		if (err != ESP_OK) {
			ESP_LOGW(TAG, "ket thuc phien RTSP");
			s_info.errors++;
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
		s_info.skipped++;
		return 0;
	}
	const uint32_t n = encode(cam_index);
	if (n == 0 || n > s_h264_len) {
		s_info.errors++;
		xQueueSend(s_tx_free, &i, 0);
		encoder_reset();
		return 0;
	}
	memcpy(s_tx[i].data, s_h264_buf, n);
	s_tx[i].len = n;
	s_tx[i].time_us = time_us;
	xQueueSend(s_tx_full, &i, 0);
	return n;
}

void task(void *arg)
{
	const int64_t frame_us = 1000000 / CONFIG_UAVLINK_CAM_FPS;
	int64_t next_frame = 0, t0 = esp_timer_get_time();
	uint32_t captured = 0, sent = 0, bytes = 0;

	for (;;) {
		v4l2_buffer frame = {};
		frame.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		frame.memory = V4L2_MEMORY_MMAP;
		if (ioctl(s_cam, VIDIOC_DQBUF, &frame) != 0) {
			s_info.errors++;
			ESP_LOGE(TAG, "khong co khung hinh tu cam bien");
			vTaskDelay(pdMS_TO_TICKS(1000));
			continue;
		}
		const int64_t now = esp_timer_get_time();
		captured++;
		s_info.frames++;

		/* Cam bien chay nhanh hon tan so can phat thi bo bot khung (truoc khi ma hoa). */
		if (s_viewing && (frame.flags & V4L2_BUF_FLAG_DONE) && now >= next_frame - frame_us / 4) {
			next_frame = now - next_frame > frame_us ? now + frame_us : next_frame + frame_us;
			const uint32_t n = encode_and_queue(frame.index, now);
			if (n) {
				sent++;
				bytes += n;
			}
		}
		queue_mmap(s_cam, frame.index);

		if (now - t0 >= 2000000) {
			const float dt = (now - t0) * 1e-6f;
			portENTER_CRITICAL(&s_lock);
			s_info.capture_fps = captured / dt;
			s_info.stream_fps = sent / dt;
			s_info.kbps = bytes * 8 / 1000.f / dt;
			portEXIT_CRITICAL(&s_lock);
			captured = sent = bytes = 0;
			t0 = now;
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
	ESP_RETURN_ON_ERROR(open_encoder(), TAG, "h264");
	ESP_RETURN_ON_ERROR(encoder_start(), TAG, "h264");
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
	apply_bitrate();
	s_restart = true;
}
