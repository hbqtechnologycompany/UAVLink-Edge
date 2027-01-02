#include "console.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "calibration.h"
#include "camera.h"
#include "cloud.h"
#include "edge_control_service.h"
#include "env_sensors.h"
#include "esp_check.h"
#include "esp_console.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "estimator.h"
#include "gnss.h"
#include "imu.h"
#include "mission_service.h"
#include "sdkconfig.h"
#include "board_i2c.h"
#include "driver/i2c_master.h"
#include "esp_hosted.h"
#include "esp_hosted_ota.h"
#include "esp_partition.h"
#include "net_eth.h"
#include "net_wifi.h"
#include "orient.h"
#include "tbinfo.h"
#include "settings.h"
#include "vibration.h"
#include "web_auth.h"

#include "cmdout.h"
#define printf con_printf /* ket qua hien ca tren web */

namespace
{
double deg(float r) { return (double)r * 180.0 / M_PI; }

int cmd_status(int, char **)
{
	const EstimatorState s = estimator_state();
	printf("EKF chon: %d  healthy: 0x%x  so lan chuyen: %u\n", s.primary, s.healthy_mask, (unsigned)s.switches);
	printf("  roll %.2f  pitch %.2f  yaw %.2f deg\n", deg(s.rpy[0]), deg(s.rpy[1]), deg(s.rpy[2]));
	printf("  cao %.2f m  vz %.2f m/s  do cao ap suat %.2f m\n", (double)-s.pos[2], (double)s.vel[2],
	       (double)s.pressure_alt);
	printf("  accel %.3f %.3f %.3f m/s2\n", (double)s.accel[0], (double)s.accel[1], (double)s.accel[2]);
	printf("  bias gyro %.4f %.4f %.4f  accel %.3f %.3f %.3f\n", (double)s.gyro_bias[0], (double)s.gyro_bias[1],
	       (double)s.gyro_bias[2], (double)s.accel_bias[0], (double)s.accel_bias[1], (double)s.accel_bias[2]);
	printf("  mag %.3f %.3f %.3f G\n", (double)s.mag[0], (double)s.mag[1], (double)s.mag[2]);
	printf("  tilt %d yaw %d mag %d baro %d rest %d | test ratio %.2f %.2f | lech 2 IMU %.2f deg\n",
	       s.tilt_ok, s.yaw_ok, s.mag_used, s.baro_used, s.at_rest, (double)s.test_ratio[0],
	       (double)s.test_ratio[1], deg(s.tilt_diff));
	for (int i = 0; i < kImuCount; i++) {
		const ImuInfo m = imu_info(i);
		if (!m.present) { printf("IMU%d: khong co\n", i); continue; }
		printf("IMU%d %s: %.0f Hz, rung %.3f %.3f %.3f, bao hoa %u, loi %u\n", i, m.name, (double)m.rate_hz,
		       (double)m.vibration[0], (double)m.vibration[1], (double)m.vibration[2], (unsigned)m.clipping,
		       (unsigned)m.errors);
	}
	const VibrationInfo v = vibration_info();
	if (v.present) {
		printf("IIS3DWB: %.0f Hz, rms %.3f %.3f %.3f, dinh %.2f m/s2, DC %.2f %.2f %.2f\n", (double)v.rate_hz,
		       (double)v.rms[0], (double)v.rms[1], (double)v.rms[2], (double)v.peak, (double)v.mean[0],
		       (double)v.mean[1], (double)v.mean[2]);
	} else {
		printf("IIS3DWB: khong co\n");
	}
	const BaroInfo b = env_info();
	printf("La ban %d | BMP581 %d %.1f Pa %.1f C | ICP20100 %d %.1f Pa %.1f C | dang dung %d\n", b.mag_ok,
	       b.bmp581_ok, (double)b.pressure_pa[0], (double)b.temperature[0], b.icp201xx_ok,
	       (double)b.pressure_pa[1], (double)b.temperature[1], b.active);
	return 0;
}

int cmd_cal(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "";
	if (strcmp(what, "gyro") == 0) { return calibrate_gyro(); }
	if (strcmp(what, "accel") == 0) { return calibrate_accel(); }
	if (strcmp(what, "mag") == 0) { return calibrate_mag(argc > 2 ? atoi(argv[2]) : 60); }
	if (strcmp(what, "show") == 0) { calibration_print(); return 0; }
	if (strcmp(what, "clear") == 0) {
		const esp_err_t err = settings_clear_cal();
		estimator_request_reset();
		printf("%s\n", esp_err_to_name(err));
		return err != ESP_OK;
	}
	printf("cal gyro | accel | mag [giay] | show | clear\n");
	return 1;
}

int cmd_ekfperf(int, char **)
{
	printf("%s | us | p99: upper bound of 25 us bucket\n", estimator_backend());
	for (int i = 0; i < kImuCount; ++i) {
		const auto perf = estimator_perf(i);
		uint32_t bad, faults;
		uint8_t header;
		imu_fifo_stats(i, bad, faults, header);
		printf("  IMU%d processed %u published %u queue_drop %u stale_drop %u age_gt_5000 %u\n"
		       "    work mean/p99/max %u/%u/%u | age mean/p99/max %u/%u/%u\n",
		       i, (unsigned)perf.processed, (unsigned)perf.published, (unsigned)imu_queue_drops(i),
		       (unsigned)estimator_stale_drops(i),
		       (unsigned)perf.late_over_5ms, (unsigned)perf.work_mean, (unsigned)perf.work_p99,
		       (unsigned)perf.work_max, (unsigned)perf.age_mean, (unsigned)perf.age_p99, (unsigned)perf.age_max);
		printf("    wait_us max %u input_gt_5000 %u last_late_s %u errors %u fifo_faults %u bad_header %u last 0x%02x\n", (unsigned)perf.wait_max,
		       (unsigned)perf.input_late, (unsigned)perf.last_late_s, (unsigned)imu_info(i).errors, (unsigned)faults, (unsigned)bad, header);
	}
	const char *devices[kEnvDevices] = {"IIS2MDC", "BMP581", "ICP20100"};
	for (int i = 0; i < kEnvDevices; ++i) {
		const auto b = env_bus_stats(i);
		printf("I2C %s calls %u errors %u timeout %u max_us %u last_reg 0x%02x last_err %s last_us %u retry %u recovered %u\n",
		       devices[i], (unsigned)b.calls, (unsigned)b.failures, (unsigned)b.timeouts, (unsigned)b.max_us,
		       b.last_reg, esp_err_to_name(b.last_error), (unsigned)b.last_us, (unsigned)b.retried, (unsigned)b.recovered);
	}
	return 0;
}

int cmd_controlsim(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "test") == 0) {
		const bool ok = control_preview_selftest();
		printf("controlsim test %s\n", ok ? "PASS" : "FAIL");
		return !ok;
	}
	if (argc == 2 && strcmp(argv[1], "status") != 0) {
		constexpr VehicleProfile profiles[] = {VehicleProfile::Quad, VehicleProfile::Hex, VehicleProfile::Rover};
		bool matched = false;
		for (const auto profile : profiles) {
			if (strcmp(argv[1], vehicle_profile_name(profile)) != 0) { continue; }
			matched = true;
			const auto err = settings_set_vehicle(profile);
			if (err != ESP_OK) { printf("%s\n", esp_err_to_name(err)); return 1; }
			break;
		}
		if (!matched) {
			printf("controlsim [status | test | quad | hex | rover]\n");
			return 1;
		}
	} else if (argc > 2) {
		printf("controlsim [status | test | quad | hex | rover]\n");
		return 1;
	}
	const auto p = control_preview_status();
	printf("controlsim %s %s pitch %d roll %d throttle %d yaw %d accepted %u rejected %u\n",
	       vehicle_profile_name(p.profile), p.fresh ? "fresh" : "idle", p.x, p.y, p.z, p.yaw,
	       (unsigned)p.received, (unsigned)p.rejected);
	return 0;
}

int cmd_gps(int, char **)
{
	const auto gps = gnss_info();
	printf("GPS mode %u | UART 0x%x | active %d | good 0x%x | conflict %d | switches %u | %s\n",
	       (unsigned)gps.mode, (unsigned)gps.uart_mask, gps.nav.active + 1, (unsigned)gps.nav.good_mask,
	       gps.nav.conflict, (unsigned)gps.nav.switches, estimate_phase_name(gps.estimate));
	for (unsigned i = 0; i < gps.mode; ++i) {
		const auto &fix = gps.receiver[i];
		printf("  GPS%u fix %u | sats %u | hacc %.2f m | sacc %.2f m/s | PDOP %.2f\n",
		       i+1, (unsigned)fix.fix, (unsigned)fix.satellites, (double)fix.hacc, (double)fix.sacc, (double)fix.pdop);
	}
	if (gps.nav.valid) {
		printf("  N %.2f m E %.2f m | VN %.2f m/s VE %.2f m/s\n", (double)gps.nav.north, (double)gps.nav.east,
		       (double)gps.nav.vn, (double)gps.nav.ve);
	}
	return 0;
}

int cmd_mission(int, char **)
{
	printf("mission %u/%u items (plan storage)\n", (unsigned)mission_count(), (unsigned)kMissionCapacity);
	return 0;
}

int cmd_edge(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "events") == 0) {
		EdgeEvent events[kEdgeEventCount];
		const unsigned count = edge_control_events(events);
		printf("edge events %u\n", count);
		for (unsigned i = 0; i < count; ++i) {
			const auto &e = events[i];
			printf("edge event ms %u %s %s reason %s item %u work_us %u gap_us %u replay %u\n",
			       unsigned(e.uptime_ms), vehicle_profile_name(e.profile), edge_mode_name(e.mode),
			       edge_stop_name(e.reason), unsigned(e.index), unsigned(e.work_us), unsigned(e.gap_us), unsigned(e.replay));
		}
		return 0;
	}
	if (argc == 1 || (argc == 2 && strcmp(argv[1], "status") == 0)) {
		const auto s = edge_control_status();
		const auto &o = s.output;
		const auto &b = s.budget;
		printf("edge %s %s reason %s item %u/%u replay %u frames %u io_model %u\n",
		       vehicle_profile_name(o.profile), edge_mode_name(o.mode), edge_stop_name(o.reason),
		       unsigned(o.index), unsigned(o.count), unsigned(s.bench_active), unsigned(s.bench_frames), unsigned(s.io_model_ready));
		printf("edge timing samples %u mean_us %u max_us %u budget_us %u over %u missed %u stack_free %u max_gap_us %u\n",
		       unsigned(b.samples), unsigned(b.samples ? b.total_us / b.samples : 0), unsigned(b.maximum_us),
		       unsigned(kEdgeBudgetUs), unsigned(b.over_budget), unsigned(b.missed), unsigned(s.stack_free),
		       unsigned(b.max_gap_us));
		if (o.profile == VehicleProfile::Rover) {
			printf("edge demand drive %.3f steering %.3f\n", double(o.rover.drive), double(o.rover.steering));
		} else {
			printf("edge demand roll %.3f pitch %.3f yaw_rate %.3f climb %.3f\n",
			       double(o.drone.roll), double(o.drone.pitch), double(o.drone.yaw_rate), double(o.drone.climb));
		}
		return 0;
	}
	struct Request { const char *action; const char *profile; EdgeCommand command; };
	constexpr Request requests[] = {{"stop", nullptr, EdgeCommand::Stop}, {"manual", nullptr, EdgeCommand::Manual},
		{"mission", nullptr, EdgeCommand::Mission}, {"bench", "rover", EdgeCommand::BenchRover},
		{"bench", "quad", EdgeCommand::BenchQuad}, {"bench", "hex", EdgeCommand::BenchHex}};
	for (const auto &r : requests) {
		if (strcmp(argv[1], r.action) == 0 && ((argc == 2 && !r.profile) ||
		    (argc == 3 && r.profile && strcmp(argv[2], r.profile) == 0))) {
			if (!edge_control_request(r.command)) {
				printf("edge busy or unavailable\n");
				return 1;
			}
			printf("edge queued %s\n", r.action);
			return 0;
		}
	}
	printf("edge [status | events | manual | mission | stop | bench rover|quad|hex]\n");
	return 1;
}

int cmd_param(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "list";
	esp_err_t err = ESP_ERR_INVALID_ARG;
	if (strcmp(what, "list") == 0) { settings_print_params(); return 0; }
	if (strcmp(what, "set") == 0 && argc == 4) {
		char *end = nullptr;
		const float v = strtof(argv[3], &end);
		if (end != argv[3] && *end == '\0') { err = settings_set_param(argv[2], v); }
	} else if (strcmp(what, "reset") == 0) {
		err = settings_reset_params();
		if (err == ESP_OK) {
			printf("Da xoa. Khoi dong lai de ve mac dinh.\n");
			return 0;
		}
	}
	if (err == ESP_OK) { estimator_request_reset(); }
	printf("%s\n", esp_err_to_name(err));
	return err != ESP_OK;
}

int cmd_output(int argc, char **argv)
{
	char host[40];
	uint16_t port;
	settings_get_output(host, sizeof(host), &port);
	if (argc > 1) {
		const char *h = strcmp(argv[1], "broadcast") == 0 ? "" : argv[1];
		const int p = argc > 2 ? atoi(argv[2]) : port;
		const esp_err_t err = p > 0 && p < 65536 ? settings_set_output(h, p) : ESP_ERR_INVALID_ARG;
		if (err != ESP_OK) { printf("%s\n", esp_err_to_name(err)); return 1; }
		settings_get_output(host, sizeof(host), &port);
	}
	printf("MAVLink -> %s:%u\n", host[0] ? host : "broadcast", port);
	return 0;
}

int cmd_camera(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "status";
	if (strcmp(what, "status") == 0) {
		const CameraInfo c = camera_info();
		char url[160];
		settings_get_cam_url(url, sizeof(url));
		const bool explicit_url = url[0] != '\0';
		if (url[0] == '\0') { cloud_camera_url(url, sizeof(url)); }
		printf("camera %s %dx%d | chup %.1f fps | phat %s %.1f fps %.0f kbit/s\n", c.present ? "OK" : "khong co",
		       c.width, c.height, (double)c.capture_fps, c.streaming ? "co" : "khong", (double)c.stream_fps,
		       (double)c.kbps);
		printf("khung %u, loi %u, so lan ket noi %u\nurl: %s\nbitrate dat: %d kbit/s\n", (unsigned)c.frames,
		       (unsigned)c.errors, (unsigned)c.connects, url[0] ? url : "(trong: xem truc tiep rtsp://<ip-P4>:8554/cam0)",
		       settings_get_cam_kbps());
		printf("nguon dich RTSP: %s\n", explicit_url ? "camera url" : "tu dong");
		printf("H264 %s | muc tieu %d fps | ma hoa %.1f fps | bitrate dang dung %d kbit/s\n",
		       c.scaled ? (c.hd ? "SD sensor" : "scaled") : "native",
		       c.target_fps, (double)c.encoded_fps, c.active_kbps);
		printf("che do %s | gui %.1f ms/khung, bo %u khung do mang cham\n",
		       c.mode == VideoMode::Auto ? "auto" : c.mode == VideoMode::Small ? "small" : "native",
		       (double)c.send_ms, (unsigned)c.skipped);
		if (c.present) {
			printf("CSI -> ISP YUV420 -> %sH264 DMA | ISP crop %s\n", c.scaled && !c.hd ? "PPA -> " : "",
			       c.isp_crop ? "on" : "off");
		}
		return 0;
	}
	esp_err_t err = ESP_ERR_INVALID_ARG;
	if (strcmp(what, "url") == 0 && argc == 3) {
		err = settings_set_cam_url(strcmp(argv[2], "off") == 0 ? "" : argv[2]);
		if (err == ESP_OK) { camera_restart_stream(); }
	} else if (strcmp(what, "bitrate") == 0 && argc == 3) {
		err = settings_set_cam_kbps(atoi(argv[2]));
	} else if (strcmp(what, "profile") == 0 && argc == 3) {
		const bool automatic = strcmp(argv[2], "auto") == 0;
		const bool native = strcmp(argv[2], "native") == 0;
		const bool small = strcmp(argv[2], "small") == 0;
		if (automatic || native || small) {
			err = camera_set_mode(automatic ? VideoMode::Auto : small ? VideoMode::Small : VideoMode::Native)
			      ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
		}
	}
	printf("%s\n", esp_err_to_name(err));
	return err != ESP_OK;
}

/* Chi task "net" duoc goi esp_wifi_*: xin quet roi in ket qua. */
int wifi_scan()
{
	const unsigned before = net_wifi_scan_count();
	net_wifi_request_scan();
	for (int i = 0; i < 80 && net_wifi_scan_count() == before; i++) { vTaskDelay(pdMS_TO_TICKS(100)); }
	int n = 0;
	const wifi_ap_record_t *ap = net_wifi_last_scan(&n);
	for (int i = 0; i < n; i++) {
		printf("  %-32s %4d dBm  kenh %d\n", (const char *)ap[i].ssid, ap[i].rssi, ap[i].primary);
	}
	printf("%d mang\n", n);
	return 0;
}

int cmd_wifi(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "scan") == 0) { return wifi_scan(); }
	if (argc < 2) {
		char ssid[33], pass[65];
		settings_get_wifi(ssid, sizeof(ssid), pass, sizeof(pass));
		esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
		esp_netif_ip_info_t ip = {};
		if (sta) { esp_netif_get_ip_info(sta, &ip); }
		printf("Ethernet: %s\n", net_eth_ip()[0] ? net_eth_ip() : "(chua co)");
		printf("SSID: %s\nIP: " IPSTR "\n", ssid[0] ? ssid : "(chua dat)", IP2STR(&ip.ip));
		return 0;
	}
	if (argc == 2 && (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "forget") == 0)) {
		net_wifi_forget();
		printf("Da xoa cac mang da nho, khoi dong lai...\n");
		fflush(stdout);
		esp_restart();
	}
	const esp_err_t err = argc > 3 ? ESP_ERR_INVALID_ARG : net_wifi_join(argv[1], argc == 3 ? argv[2] : "");
	if (err != ESP_OK) {
		printf("%s (ten co dau cach thi dat trong dau nhay kep)\n", esp_err_to_name(err));
		return 1;
	}
	printf("Dang chuyen sang mang %s\n", argv[1]);
	return 0;
}

/* Quet bus I2C dung chung voi camera: dia chi nao tra loi. */
int cmd_i2c(int, char **)
{
	i2c_master_bus_handle_t bus;
	if (board_i2c_get(&bus) != ESP_OK) { printf("khong mo duoc I2C\n"); return 1; }
	int n = 0;
	for (int a = 0x08; a < 0x78; a++) {
		if (i2c_master_probe(bus, a, 20) == ESP_OK) {
			printf("  0x%02x co tra loi\n", a);
			n++;
		}
	}
	printf("%d thiet bi (camera 0x36, la ban 0x1e, BMP581 0x46/47, ICP 0x63/64, EEPROM 0x50)\n", n);
	return 0;
}

/* Nap firmware cho C6 qua SDIO, khong can day UART. File phai co san trong phan vung ota_1 cua P4. */
int cmd_c6ota(int argc, char **argv)
{
	const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
	const size_t total = argc > 1 ? strtoul(argv[1], nullptr, 0) : 0;
	static uint8_t buf[1400];
	if (!part || total < 4096 || total > part->size) { printf("c6ota <so byte cua file trong ota_1>\n"); return 1; }
	esp_err_t err = esp_partition_read(part, 0, buf, 16);
	/* Anh app ESP: byte 0 = 0xE9, byte 12-13 = chip id (C6 = 13). */
	if (err != ESP_OK || buf[0] != 0xE9 || buf[12] != 13) { printf("ota_1 khong chua firmware ESP32-C6\n"); return 1; }
	err = esp_hosted_slave_ota_begin();
	for (size_t off = 0; err == ESP_OK && off < total; off += sizeof(buf)) {
		const size_t n = total - off < sizeof(buf) ? total - off : sizeof(buf);
		err = esp_partition_read(part, off, buf, n);
		if (err == ESP_OK) { err = esp_hosted_slave_ota_write(buf, n); }
	}
	if (err == ESP_OK) { err = esp_hosted_slave_ota_end(); }
	if (err == ESP_OK) { err = esp_hosted_slave_ota_activate(); }
	printf("nap C6: %s\n", esp_err_to_name(err));
	if (err == ESP_OK) { vTaskDelay(pdMS_TO_TICKS(1500)); esp_restart(); }
	return err != ESP_OK;
}

int cmd_log(int argc, char **argv)
{
	estimator_set_log_period(argc > 1 ? atoi(argv[1]) : 0);
	return 0;
}

int cmd_reboot(int, char **)
{
	esp_restart();
	return 0;
}

void add(const char *name, const char *help, esp_console_cmd_func_t func)
{
	esp_console_cmd_t cmd = {};
	cmd.command = name;
	cmd.help = help;
	cmd.func = func;
	ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}
} // namespace

/* Web chi goi duoc cac lenh trong bang nay, goi thang ham (khong dung chung bo dem voi cong USB). */
int console_web(const char *line)
{
	static const struct {
		const char *name;
		int (*run)(int, char **);
	} kAllowed[] = {
		{"status", cmd_status}, {"cal", cmd_cal}, {"orient", orient_command}, {"camera", cmd_camera}, {"server", cloud_command}, {"wifi", cmd_wifi},
	};
	char buf[240];
	char *argv[8];
	strlcpy(buf, line, sizeof(buf));
	const int argc = esp_console_split_argv(buf, argv, 8);
	if (argc < 1) { return 1; }
	/* Xoa het mang thi web cung mat duong vao: chi lam qua USB. */
	const bool forget = argc == 2 && !strcmp(argv[0], "wifi") && (!strcmp(argv[1], "forget") || !strcmp(argv[1], "off"));
	for (const auto &c : kAllowed) {
		if (!forget && strcmp(argv[0], c.name) == 0) { return c.run(argc, argv); }
	}
	printf("Lenh nay chi dung duoc qua cong USB\n");
	return 1;
}

esp_err_t console_start(void)
{
	esp_console_repl_t *repl = nullptr;
	esp_console_repl_config_t cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
	cfg.prompt = "p4>";
	cfg.task_stack_size = 8192;

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
	esp_console_dev_usb_serial_jtag_config_t hw = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
	ESP_RETURN_ON_ERROR(esp_console_new_repl_usb_serial_jtag(&hw, &cfg, &repl), "console", "repl");
#else
	esp_console_dev_uart_config_t hw = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
	ESP_RETURN_ON_ERROR(esp_console_new_repl_uart(&hw, &cfg, &repl), "console", "repl");
#endif

	esp_console_register_help_command();
	add("status", "Trang thai EKF va cam bien", cmd_status);
	add("ekfperf", "Thoi gian xu ly EKF va do tuoi mau khi xuat", cmd_ekfperf);
	add("controlsim", "Kiem tra QCC: controlsim [status | test | quad | hex | rover]", cmd_controlsim);
	add("mission", "So waypoint da luu tu QCloudStation", cmd_mission);
	add("edge", "Controller mo phong, ngan sach CPU va kiem tra I/O", cmd_edge);
	add("gps", "Trang thai bo thu GPS va uoc luong", cmd_gps);
	add("orient", "Huong cam bien: orient | check | apply | set <phan> <0..23> | reset", orient_command);
	add("cal", "Hieu chuan: gyro | accel | mag [giay] | show | clear", cmd_cal);
	add("param", "Tham so EKF2: list | set <ten> <gia_tri> | reset", cmd_param);
	add("output", "Dich MAVLink: output <ip|broadcast> [cong]", cmd_output);
	add("camera", "Camera: status | url <rtsp://...|off> | bitrate <kbit/s>", cmd_camera);
	add("wifi", "Wi-Fi: wifi | wifi scan | wifi <ssid> [mat_khau] | wifi forget", cmd_wifi);
	add("tb", "ThingsBoard (gui thong tin thiet bi mot lan): tb | tb send | tb <token> | tb off", tbinfo_command);
	add("server", "Server doi bay + VPN: server | set | register | on | off", cloud_command);
	add("i2c", "Quet bus I2C", cmd_i2c);
	add("c6ota", "Nap firmware C6 tu phan vung ota_1", cmd_c6ota);
	add("log", "Chu ky in trang thai (giay), 0 = tat", cmd_log);
	add("reboot", "Khoi dong lai", cmd_reboot);
	add("webpass", "Khoi phuc mat khau Web UI: webpass reset", web_auth_console);
	return esp_console_start_repl(repl);
}
