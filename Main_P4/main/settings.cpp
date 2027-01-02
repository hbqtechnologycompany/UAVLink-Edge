#include "settings.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "settings";

#include "cmdout.h"
#define printf con_printf /* ket qua hien ca tren web */

namespace
{
constexpr char kNamespace[] = "uavlink";
constexpr uint32_t kCalVersion = 1;

struct CalBlob {
	uint32_t version;
	Calibration cal;
};

struct Param {
	const char *name; /* dat theo ten PX4; NVS gioi han 15 ky tu */
	float estimator::parameters::*f;
	int32_t estimator::parameters::*i;
	float min, max;
};

#define PF(n, lo, hi) {#n, &estimator::parameters::n, nullptr, lo, hi}
#define PI(n, lo, hi) {#n, nullptr, &estimator::parameters::n, lo, hi}
const Param kParams[] = {
	PF(ekf2_mag_decl, -180.f, 180.f),  /* do tu thien (do): khong co GPS nen phai nhap tay */
	PI(ekf2_mag_type, 0, 5),
	PF(ekf2_mag_noise, 0.001f, 1.f),
	PF(ekf2_mag_gate, 1.f, 100.f),
	PF(ekf2_mag_delay, 0.f, 300.f),
	PF(ekf2_head_noise, 0.01f, 1.f),
	PF(ekf2_gyr_noise, 0.0001f, 0.1f),
	PF(ekf2_acc_noise, 0.01f, 1.f),
	PF(ekf2_gyr_b_noise, 0.f, 0.01f),
	PF(ekf2_acc_b_noise, 0.f, 0.01f),
	PF(ekf2_gbias_init, 0.f, 0.2f),
	PF(ekf2_abias_init, 0.f, 0.5f),
	PF(ekf2_angerr_init, 0.f, 0.5f),
	PF(ekf2_baro_noise, 0.01f, 15.f),
	PF(ekf2_baro_gate, 1.f, 100.f),
	PF(ekf2_baro_delay, 0.f, 300.f),
	PF(ekf2_grav_noise, 0.1f, 10.f),
};
constexpr int kParamCount = sizeof(kParams) / sizeof(kParams[0]);

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
Calibration s_cal;
float s_value[kParamCount]; /* NAN = dung mac dinh */
char s_host[40];
uint16_t s_port = 14550;
char s_ssid[33] = CONFIG_UAVLINK_WIFI_SSID;
char s_pass[65] = CONFIG_UAVLINK_WIFI_PASSWORD;
char s_cam_url[160] = CONFIG_UAVLINK_CAM_RTSP_URL;
int32_t s_cam_kbps = CONFIG_UAVLINK_CAM_KBPS;
CameraTuning s_cam_saved, s_cam_preview;
constexpr char kCameraKey[] = "cam_isp1";
constexpr char kVehicleKey[] = "vehicle";

bool valid_camera(const CameraTuning &c)
{
	return c.hd >= 0 && c.hd <= 1 && c.brightness >= -64 && c.brightness <= 64 &&
	       c.contrast >= 0 && c.contrast <= 255 && c.saturation >= 0 && c.saturation <= 255 &&
	       c.hue >= 0 && c.hue <= 359;
}

Calibration default_cal()
{
	Calibration c = {};
	for (int i = 0; i < 3; i++) {
		for (int n = 0; n < kImuCount; n++) { c.accel_scale[n][i] = 1.f; }
		c.mag_scale[i] = 1.f;
	}
	return c;
}

/* NVS key toi da 15 ky tu: bo tien to "ekf2_". */
const char *key_of(const Param &p) { return p.name + 5; }

esp_err_t store_blob(const char *key, const void *data, size_t len)
{
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_blob(h, key, data, len);
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

esp_err_t erase_key(nvs_handle_t h, const char *key)
{
	const esp_err_t err = nvs_erase_key(h, key);
	return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}
} // namespace

void settings_init()
{
	s_cal = default_cal();
	for (float &v : s_value) { v = NAN; }

	nvs_handle_t h;
	if (nvs_open(kNamespace, NVS_READONLY, &h) != ESP_OK) {
		ESP_LOGW(TAG, "chua co du lieu luu: dung mac dinh, CHUA HIEU CHUAN");
		return;
	}
	CalBlob blob;
	size_t len = sizeof(blob);
	if (nvs_get_blob(h, "cal", &blob, &len) == ESP_OK && len == sizeof(blob) && blob.version == kCalVersion) {
		s_cal = blob.cal;
		ESP_LOGI(TAG, "da nap hieu chuan");
	} else {
		ESP_LOGW(TAG, "CHUA HIEU CHUAN (go: cal gyro / cal accel / cal mag)");
	}
	for (int i = 0; i < kParamCount; i++) {
		float v;
		len = sizeof(v);
		if (nvs_get_blob(h, key_of(kParams[i]), &v, &len) == ESP_OK) { s_value[i] = v; }
	}
	len = sizeof(s_host);
	if (nvs_get_str(h, "host", s_host, &len) != ESP_OK) { s_host[0] = '\0'; }
	nvs_get_u16(h, "port", &s_port);
	len = sizeof(s_ssid);
	nvs_get_str(h, "ssid", s_ssid, &len);
	len = sizeof(s_pass);
	nvs_get_str(h, "pass", s_pass, &len);
	len = sizeof(s_cam_url);
	nvs_get_str(h, "cam_url", s_cam_url, &len);   /* khong co thi giu mac dinh */
	nvs_get_i32(h, "cam_kbps", &s_cam_kbps);
	CameraTuning tuning;
	len = sizeof(tuning);
	if (nvs_get_blob(h, kCameraKey, &tuning, &len) == ESP_OK && len == sizeof(tuning) && valid_camera(tuning)) {
		s_cam_saved = s_cam_preview = tuning;
	}
	uint8_t vehicle;
	len = sizeof(vehicle);
	if (nvs_get_blob(h, kVehicleKey, &vehicle, &len) == ESP_OK && len == sizeof(vehicle) &&
	    vehicle <= static_cast<uint8_t>(VehicleProfile::Rover)) {
		control_preview_select(static_cast<VehicleProfile>(vehicle));
	}
	nvs_close(h);
}

Calibration settings_get_cal()
{
	portENTER_CRITICAL(&s_lock);
	const Calibration c = s_cal;
	portEXIT_CRITICAL(&s_lock);
	return c;
}

esp_err_t settings_set_cal(const Calibration &cal)
{
	portENTER_CRITICAL(&s_lock);
	s_cal = cal;
	portEXIT_CRITICAL(&s_lock);
	const CalBlob blob = {kCalVersion, cal};
	return store_blob("cal", &blob, sizeof(blob));
}

esp_err_t settings_clear_cal()
{
	const Calibration c = default_cal();
	portENTER_CRITICAL(&s_lock);
	s_cal = c;
	portEXIT_CRITICAL(&s_lock);
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = erase_key(h, "cal");
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

void settings_apply_ekf_params(estimator::parameters &p)
{
	for (int i = 0; i < kParamCount; i++) {
		if (isnan(s_value[i])) { continue; }
		if (kParams[i].f) {
			p.*kParams[i].f = s_value[i];
		} else {
			p.*kParams[i].i = (int32_t)lroundf(s_value[i]);
		}
	}
}

esp_err_t settings_set_param(const char *name, float value)
{
	for (int i = 0; i < kParamCount; i++) {
		if (strcmp(name, kParams[i].name) != 0) { continue; }
		if (!(value >= kParams[i].min && value <= kParams[i].max)) { return ESP_ERR_INVALID_ARG; }
		s_value[i] = value;
		return store_blob(key_of(kParams[i]), &value, sizeof(value));
	}
	return ESP_ERR_NOT_FOUND;
}

esp_err_t settings_reset_params()
{
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	for (int i = 0; i < kParamCount && err == ESP_OK; i++) {
		s_value[i] = NAN;
		err = erase_key(h, key_of(kParams[i]));
	}
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

void settings_print_params()
{
	const estimator::parameters defaults{};
	for (int i = 0; i < kParamCount; i++) {
		const Param &k = kParams[i];
		const float def = k.f ? defaults.*k.f : (float)(defaults.*k.i);
		const bool set = !isnan(s_value[i]);
		printf("  %-18s %10.5f %s\n", k.name, (double)(set ? s_value[i] : def), set ? "(da luu)" : "");
	}
}

void settings_get_output(char *host, size_t len, uint16_t *port)
{
	portENTER_CRITICAL(&s_lock);
	strlcpy(host, s_host, len);
	*port = s_port;
	portEXIT_CRITICAL(&s_lock);
}

esp_err_t settings_set_output(const char *host, uint16_t port)
{
	if (strlen(host) >= sizeof(s_host) || port == 0) { return ESP_ERR_INVALID_ARG; }
	portENTER_CRITICAL(&s_lock);
	strlcpy(s_host, host, sizeof(s_host));
	s_port = port;
	portEXIT_CRITICAL(&s_lock);
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_str(h, "host", host);
	if (err == ESP_OK) { err = nvs_set_u16(h, "port", port); }
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

void settings_get_cam_url(char *url, size_t len)
{
	portENTER_CRITICAL(&s_lock);
	strlcpy(url, s_cam_url, len);
	portEXIT_CRITICAL(&s_lock);
}

int settings_get_cam_kbps()
{
	portENTER_CRITICAL(&s_lock);
	const int kbps = s_cam_kbps;
	portEXIT_CRITICAL(&s_lock);
	return kbps;
}

CameraTuning settings_get_camera(bool saved)
{
	portENTER_CRITICAL(&s_lock);
	const CameraTuning value = saved ? s_cam_saved : s_cam_preview;
	portEXIT_CRITICAL(&s_lock);
	return value;
}

/* The HTTP server is the only writer. Only explicit save requests commit flash. */
esp_err_t settings_set_camera(const CameraTuning &value, bool save)
{
	if (!valid_camera(value)) { return ESP_ERR_INVALID_ARG; }
	if (save && value != settings_get_camera(true)) {
		const esp_err_t err = store_blob(kCameraKey, &value, sizeof(value));
		if (err != ESP_OK) { return err; }
	}
	portENTER_CRITICAL(&s_lock);
	s_cam_preview = value;
	if (save) { s_cam_saved = value; }
	portEXIT_CRITICAL(&s_lock);
	return ESP_OK;
}

esp_err_t settings_set_vehicle(VehicleProfile profile)
{
	const auto value = static_cast<uint8_t>(profile);
	if (value > static_cast<uint8_t>(VehicleProfile::Rover)) { return ESP_ERR_INVALID_ARG; }
	if (control_preview_status().profile == profile) { return ESP_OK; }
	const auto err = store_blob(kVehicleKey, &value, sizeof(value));
	if (err == ESP_OK) { control_preview_select(profile); }
	return err;
}

esp_err_t settings_set_cam_url(const char *url)
{
	if (strlen(url) >= sizeof(s_cam_url) || (url[0] && strncmp(url, "rtsp://", 7) != 0)) { return ESP_ERR_INVALID_ARG; }
	portENTER_CRITICAL(&s_lock);
	strlcpy(s_cam_url, url, sizeof(s_cam_url));
	portEXIT_CRITICAL(&s_lock);
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_str(h, "cam_url", url);
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

esp_err_t settings_set_cam_kbps(int kbps)
{
	if (kbps < 100 || kbps > 20000) { return ESP_ERR_INVALID_ARG; }
	s_cam_kbps = kbps;
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_i32(h, "cam_kbps", kbps);
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}

void settings_get_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
	strlcpy(ssid, s_ssid, ssid_len);
	strlcpy(pass, s_pass, pass_len);
}

esp_err_t settings_set_wifi(const char *ssid, const char *pass)
{
	if (strlen(ssid) >= sizeof(s_ssid) || strlen(pass) >= sizeof(s_pass)) { return ESP_ERR_INVALID_ARG; }
	strlcpy(s_ssid, ssid, sizeof(s_ssid));
	strlcpy(s_pass, pass, sizeof(s_pass));
	nvs_handle_t h;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_str(h, "ssid", ssid);
	if (err == ESP_OK) { err = nvs_set_str(h, "pass", pass); }
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	return err;
}
