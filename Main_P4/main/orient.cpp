#include "orient.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "calibration.h"
#include "cmdout.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "estimator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "imu.h"
#include "nvs.h"
#include "settings.h"

#define printf con_printf /* ket qua hien ca tren web */

namespace
{
/* roll, pitch, yaw (so lan 90 do). Thu tu nay trung voi danh sach trong web/settings.html. */
struct Rpy {
	int r, p, y;
};
constexpr int kCount = 24;
Rpy s_table[kCount];
int s_m[kCount][3][3]; /* ma tran R = Rz(yaw) Ry(pitch) Rx(roll) */

constexpr const char *kPartName[kRotParts] = {"imu0", "imu1", "mag", "board"};
uint8_t s_sel[kRotParts];
uint8_t s_pending[kRotParts];
bool s_have_pending;
/* Trang thai cho trang web. s_ok luu NVS: bit 1 = da chon mui + mat tren, 2 = IMU2, 4 = la ban. */
enum { kOkNose = 1, kOkImu = 2, kOkMag = 4 };
enum { kStNone, kStSame, kStDiff, kStUnsure };
uint8_t s_ok, s_st[2];
volatile int s_left;
volatile uint8_t s_pct[3];
float s_level[3]; /* huong "len" trong he chua xoay theo mach, ghi luc dat phang */
bool s_have_level;

portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
volatile bool s_collecting;
float s_ang[2][3], s_mag[3];
bool s_mag_seen;

void build_tables()
{
	static const int roll_pitch[6][2] = {{0, 0}, {2, 0}, {1, 0}, {3, 0}, {0, 1}, {0, 3}};
	static const int c4[4] = {1, 0, -1, 0}, s4[4] = {0, 1, 0, -1};
	int n = 0;
	for (const auto &rp : roll_pitch) {
		for (int y = 0; y < 4; y++, n++) {
			s_table[n] = {rp[0], rp[1], y};
			const int cr = c4[rp[0]], sr = s4[rp[0]], cp = c4[rp[1]], sp = s4[rp[1]], cy = c4[y], sy = s4[y];
			const int m[3][3] = {{cy * cp, cy * sp * sr - sy * cr, cy * sp * cr + sy * sr},
			                     {sy * cp, sy * sp * sr + cy * cr, sy * sp * cr - cy * sr},
			                     {-sp, cp * sr, cp * cr}};
			memcpy(s_m[n], m, sizeof(m));
		}
	}
}

void rotate(int k, const float in[3], float out[3])
{
	for (int i = 0; i < 3; i++) {
		out[i] = s_m[k][i][0] * in[0] + s_m[k][i][1] * in[1] + s_m[k][i][2] * in[2];
	}
}

/* Chi so cua R_a * R_b. */
int compose(int a, int b)
{
	int m[3][3] = {};
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			for (int k = 0; k < 3; k++) { m[i][j] += s_m[a][i][k] * s_m[b][k][j]; }
		}
	}
	for (int n = 0; n < kCount; n++) {
		if (memcmp(m, s_m[n], sizeof(m)) == 0) { return n; }
	}
	return 0;
}

void describe(int k, char *out, size_t cap)
{
	snprintf(out, cap, "#%d (roll %d, pitch %d, yaw %d)", k, s_table[k].r * 90, s_table[k].p * 90, s_table[k].y * 90);
}

esp_err_t save()
{
	nvs_handle_t h;
	esp_err_t err = nvs_open("orient", NVS_READWRITE, &h);
	if (err != ESP_OK) { return err; }
	err = nvs_set_blob(h, "sel", s_sel, sizeof(s_sel));
	if (err == ESP_OK) { err = nvs_set_u8(h, "ok", s_ok); }
	if (err == ESP_OK) { err = nvs_commit(h); }
	nvs_close(h);
	estimator_request_reset(); /* EKF bat dau lai voi huong moi */
	return err;
}

struct Window {
	float d0[3], d1[3]; /* goc quay cua hai IMU trong cua so */
	float m0[3], m1[3]; /* tu truong dau va cuoi */
};

/*
 * Do huong: xoay mach bang tay, so goc quay hai IMU do duoc (va bien thien tu truong) roi thu ca 24 huong.
 * Tu truong trong he than quay theo: dm = -dgoc x (m - lech_cung). Lech cung chua biet nen giai cung luc.
 */
void save_ok()
{
	nvs_handle_t h;
	if (nvs_open("orient", NVS_READWRITE, &h) == ESP_OK) {
		if (nvs_set_u8(h, "ok", s_ok) == ESP_OK) { nvs_commit(h); }
		nvs_close(h);
	}
}

/* Trung binh gia toc 1 giay, doi ve he truoc khi xoay theo mach. false neu dang lac. */
bool sample_up(float up[3])
{
	float sum[3] = {}, first[3] = {};
	for (int i = 0; i < 10; i++) {
		const EstimatorState s = estimator_state();
		const float n = sqrtf(s.accel[0] * s.accel[0] + s.accel[1] * s.accel[1] + s.accel[2] * s.accel[2]);
		if (n < 5.f) { return false; }
		for (int a = 0; a < 3; a++) {
			const float v = s.accel[a] / n;
			if (i == 0) { first[a] = v; }
			if (fabsf(v - first[a]) > 0.12f) { return false; }
			sum[a] += v;
		}
		vTaskDelay(pdMS_TO_TICKS(100));
	}
	const float n = sqrtf(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
	for (int a = 0; a < 3; a++) { sum[a] /= n; }
	for (int a = 0; a < 3; a++) { /* R^T: ma tran xoay nen chuyen vi la phep nguoc */
		const int k = s_sel[kRotBoard];
		up[a] = s_m[k][0][a] * sum[0] + s_m[k][1][a] * sum[1] + s_m[k][2][a] * sum[2];
	}
	return true;
}

/* Buoc 2: canh vua nhac len la mui. Tim huong dua "len luc dat phang" ve -Z va phan nghieng ve +X (FRD). */
int set_nose()
{
	float up2[3];
	if (!s_have_level) { printf("Lam buoc 1 (dat phang) truoc.\n"); return 1; }
	if (!sample_up(up2)) { printf("Mach dang lac, giu yen roi bam lai.\n"); return 1; }
	const float *u = s_level;
	const float dot = up2[0] * u[0] + up2[1] * u[1] + up2[2] * u[2];
	float f[3] = {up2[0] - dot * u[0], up2[1] - dot * u[1], up2[2] - dot * u[2]};
	const float n = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
	if (n < 0.34f) { printf("Chua thay nhac len. Nhac canh mui cao hon (khoang 45 do) roi bam lai.\n"); return 1; }
	for (float &v : f) { v /= n; }
	int best = 0;
	float score = -10.f;
	for (int k = 0; k < kCount; k++) {
		float ru[3], rf[3];
		rotate(k, u, ru);
		rotate(k, f, rf);
		if (rf[0] - ru[2] > score) {
			score = rf[0] - ru[2];
			best = k;
		}
	}
	if (score < 1.7f) { printf("Canh nhac len khong thang voi canh mach. Lam lai tu buoc 1.\n"); return 1; }
	s_sel[kRotBoard] = best;
	s_ok |= kOkNose;
	s_have_level = false;
	const esp_err_t err = save();
	printf("Da xac nhan mui va mat tren (%s).\n", esp_err_to_name(err));
	return err != ESP_OK;
}

int check(int seconds)
{
	const bool imu0 = imu_info(0).present, imu1 = imu_info(1).present;
	if (!imu0) { printf("can IMU0 de lam moc\n"); return 1; }
	const int max = seconds * 10;
	Window *w = (Window *)heap_caps_malloc(max * sizeof(Window), MALLOC_CAP_SPIRAM);
	if (!w) { printf("het RAM\n"); return 1; }

	printf("Xoay mach theo ca 3 truc (lat, nghieng, quay) trong %d giay...\n", seconds);
	portENTER_CRITICAL(&s_lock);
	memset(s_ang, 0, sizeof(s_ang));
	s_mag_seen = false;
	portEXIT_CRITICAL(&s_lock);
	s_collecting = true;

	int n = 0;
	float prev_m[3] = {};
	bool have_prev = false;
	float seen[3] = {};
	for (auto &p : s_pct) { p = 0; }
	for (int i = 0; i < seconds * 10; i++) {
		s_left = seconds - i / 10;
		vTaskDelay(pdMS_TO_TICKS(100));
		Window v = {};
		bool mag;
		portENTER_CRITICAL(&s_lock);
		memcpy(v.d0, s_ang[0], sizeof(v.d0));
		memcpy(v.d1, s_ang[1], sizeof(v.d1));
		memset(s_ang, 0, sizeof(s_ang));
		mag = s_mag_seen;
		memcpy(v.m1, s_mag, sizeof(v.m1));
		portEXIT_CRITICAL(&s_lock);
		memcpy(v.m0, prev_m, sizeof(v.m0));
		const bool pair = have_prev && mag;
		memcpy(prev_m, v.m1, sizeof(prev_m));
		have_prev = mag;
		if (!pair) { memset(v.m0, 0, sizeof(v.m0)); memset(v.m1, 0, sizeof(v.m1)); }
		const float turn = sqrtf(v.d0[0] * v.d0[0] + v.d0[1] * v.d0[1] + v.d0[2] * v.d0[2]);
		if (turn > 0.03f && n < max) { /* chi giu luc dang quay (> 17 do/s) */
			w[n++] = v;
			bool full = true;
			for (int a = 0; a < 3; a++) {
				seen[a] += v.d0[a] * v.d0[a];
				s_pct[a] = seen[a] >= 0.3f ? 100 : (uint8_t)(seen[a] * 333.f);
				full = full && s_pct[a] == 100;
			}
			if (full && n >= 100) { break; } /* da du, khong bat nguoi dung xoay tiep */
		}
	}
	s_collecting = false;
	s_left = 0;

	float energy[3] = {}, total = 0.f;
	for (int i = 0; i < n; i++) {
		for (int a = 0; a < 3; a++) { energy[a] += w[i].d0[a] * w[i].d0[a]; }
	}
	for (float e : energy) { total += e; }
	if (n < 30 || energy[0] < 0.08f * total || energy[1] < 0.08f * total || energy[2] < 0.08f * total) {
		printf("chua du chuyen dong (%d mau). Xoay quanh ca 3 truc, moi truc vai lan, roi do lai.\n", n);
		free(w);
		return 1;
	}

	memcpy(s_pending, s_sel, sizeof(s_sel));
	s_have_pending = false;
	s_st[0] = s_st[1] = kStUnsure;
	char text[48];

	if (imu1) {
		float err[kCount] = {}, ref = 0.f;
		for (int i = 0; i < n; i++) {
			for (int k = 0; k < kCount; k++) {
				float r[3];
				rotate(k, w[i].d1, r);
				for (int a = 0; a < 3; a++) { err[k] += (w[i].d0[a] - r[a]) * (w[i].d0[a] - r[a]); }
			}
			for (int a = 0; a < 3; a++) { ref += w[i].d0[a] * w[i].d0[a]; }
		}
		int best = 0, second = 1;
		for (int k = 1; k < kCount; k++) {
			if (err[k] < err[best]) { second = best; best = k; }
			else if (err[k] < err[second] || second == best) { second = k; }
		}
		const float fit = err[best] / ref;
		if (fit < 0.15f && err[second] > 2.f * err[best]) {
			s_pending[kRotImu1] = compose(s_sel[kRotImu0], best);
			describe(s_pending[kRotImu1], text, sizeof(text));
			printf("IMU2 so voi IMU1: %s (sai so %.0f%%)\n",
			       s_pending[kRotImu1] == s_sel[kRotImu1] ? "DA CUNG HUONG" : "DANG LECH, nen dat", fit * 100.f);
			if (s_pending[kRotImu1] != s_sel[kRotImu1]) { printf("  huong dung cho imu1: %s\n", text); }
			s_have_pending = true;
			s_st[0] = s_pending[kRotImu1] == s_sel[kRotImu1] ? kStSame : kStDiff;
			s_ok = s_st[0] == kStSame ? s_ok | kOkImu : s_ok & ~kOkImu;
		} else {
			printf("IMU2: khong ket luan duoc (sai so %.0f%%). Xoay cham hon va do lai.\n", fit * 100.f);
		}
	} else {
		printf("IMU2: khong co\n");
	}

	/* La ban: voi moi huong R, binh phuong toi thieu cho lech cung o:  [d]x o = dm + d x m */
	float res[kCount];
	int used = 0;
	for (int k = 0; k < kCount; k++) {
		float ata[3][3] = {}, atb[3] = {}, btb = 0.f, dm2 = 0.f;
		int cnt = 0;
		for (int i = 0; i < n; i++) {
			float a[3], b[3];
			rotate(k, w[i].m0, a);
			rotate(k, w[i].m1, b);
			if (a[0] == 0.f && a[1] == 0.f && a[2] == 0.f) { continue; }
			const float *d = w[i].d0;
			const float mid[3] = {(a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2};
			const float y[3] = {b[0] - a[0] + d[1] * mid[2] - d[2] * mid[1], b[1] - a[1] + d[2] * mid[0] - d[0] * mid[2],
			                    b[2] - a[2] + d[0] * mid[1] - d[1] * mid[0]};
			const float x[3][3] = {{0, -d[2], d[1]}, {d[2], 0, -d[0]}, {-d[1], d[0], 0}};
			for (int r = 0; r < 3; r++) {
				for (int c = 0; c < 3; c++) {
					for (int j = 0; j < 3; j++) { ata[r][c] += x[j][r] * x[j][c]; }
				}
				for (int j = 0; j < 3; j++) { atb[r] += x[j][r] * y[j]; }
				btb += y[r] * y[r];
				dm2 += (b[r] - a[r]) * (b[r] - a[r]);
			}
			cnt++;
		}
		used = cnt;
		/* giai 3x3 (Cramer) */
		const float det = ata[0][0] * (ata[1][1] * ata[2][2] - ata[1][2] * ata[2][1])
		                  - ata[0][1] * (ata[1][0] * ata[2][2] - ata[1][2] * ata[2][0])
		                  + ata[0][2] * (ata[1][0] * ata[2][1] - ata[1][1] * ata[2][0]);
		float o[3] = {};
		for (int c = 0; c < 3 && fabsf(det) > 1e-12f; c++) {
			float t[3][3];
			memcpy(t, ata, sizeof(t));
			for (int r = 0; r < 3; r++) { t[r][c] = atb[r]; }
			o[c] = (t[0][0] * (t[1][1] * t[2][2] - t[1][2] * t[2][1]) - t[0][1] * (t[1][0] * t[2][2] - t[1][2] * t[2][0])
			        + t[0][2] * (t[1][0] * t[2][1] - t[1][1] * t[2][0])) / det;
		}
		const float e = btb - (o[0] * atb[0] + o[1] * atb[1] + o[2] * atb[2]);
		res[k] = dm2 > 0.f ? e / dm2 : 1e9f;
	}
	if (used >= 30) {
		int best = 0, second = -1;
		for (int k = 1; k < kCount; k++) {
			if (res[k] < res[best]) { second = best; best = k; }
			else if (second < 0 || res[k] < res[second]) { second = k; }
		}
		if (res[best] < 0.5f && res[second] > 1.5f * res[best]) {
			s_pending[kRotMag] = compose(s_sel[kRotImu0], best);
			describe(s_pending[kRotMag], text, sizeof(text));
			printf("La ban so voi IMU1: %s (sai so %.0f%%)\n",
			       s_pending[kRotMag] == s_sel[kRotMag] ? "DA CUNG HUONG" : "DANG LECH, nen dat", res[best] * 100.f);
			if (s_pending[kRotMag] != s_sel[kRotMag]) { printf("  huong dung cho mag: %s\n", text); }
			s_have_pending = true;
			s_st[1] = s_pending[kRotMag] == s_sel[kRotMag] ? kStSame : kStDiff;
			s_ok = s_st[1] == kStSame ? s_ok | kOkMag : s_ok & ~kOkMag;
		} else {
			printf("La ban: khong ket luan duoc (sai so %.0f%%). Tranh xa sat thep, nam cham, laptop roi do lai.\n",
			       res[best] * 100.f);
		}
	} else {
		printf("La ban: khong co du so lieu\n");
	}
	free(w);
	save_ok();
	if (s_have_pending && memcmp(s_pending, s_sel, sizeof(s_sel)) != 0) { printf("Go 'orient apply' de luu.\n"); }
	return 0;
}

void show()
{
	for (int i = 0; i < kRotParts; i++) {
		char text[48];
		describe(s_sel[i], text, sizeof(text));
		printf("%-5s: %s\n", kPartName[i], s_sel[i] ? text : "#0 (mac dinh)");
	}
}
} // namespace

void orient_init(void)
{
	build_tables();
	nvs_handle_t h;
	if (nvs_open("orient", NVS_READONLY, &h) == ESP_OK) {
		size_t len = sizeof(s_sel);
		if (nvs_get_blob(h, "sel", s_sel, &len) != ESP_OK || len != sizeof(s_sel)) { memset(s_sel, 0, sizeof(s_sel)); }
		nvs_get_u8(h, "ok", &s_ok);
		nvs_close(h);
	}
	s_st[0] = s_ok & kOkImu ? kStSame : kStNone;
	s_st[1] = s_ok & kOkMag ? kStSame : kStNone;
	for (uint8_t &k : s_sel) {
		if (k >= kCount) { k = 0; }
	}
}

void orient_apply(int part, float v[3])
{
	const int a = s_sel[part], b = s_sel[kRotBoard];
	float t[3];
	if (a) {
		rotate(a, v, t);
		memcpy(v, t, sizeof(t));
	}
	if (b) {
		rotate(b, v, t);
		memcpy(v, t, sizeof(t));
	}
}

void orient_feed_gyro(int imu, const float rad_s[3], float dt)
{
	if (!s_collecting || imu > 1) { return; }
	portENTER_CRITICAL(&s_lock);
	for (int i = 0; i < 3; i++) { s_ang[imu][i] += rad_s[i] * dt; }
	portEXIT_CRITICAL(&s_lock);
}

void orient_feed_mag(const float gauss[3])
{
	if (!s_collecting) { return; }
	portENTER_CRITICAL(&s_lock);
	memcpy(s_mag, gauss, sizeof(s_mag));
	s_mag_seen = true;
	portEXIT_CRITICAL(&s_lock);
}

int orient_json(char *out, size_t cap)
{
	/* Da hieu chuan hay chua: khac gia tri mac dinh. 1 gyro, 2 gia toc, 4 la ban. */
	const Calibration c = settings_get_cal();
	int cal = 0;
	for (int i = 0; i < 3; i++) {
		cal |= (c.gyro_off[0][i] != 0.f) | (c.accel_off[0][i] != 0.f) << 1 | (c.mag_off[i] != 0.f) << 2;
	}
	/* Mat gia toc da ghi: doi tu he truc cua driver sang he sau khi xoay (bit: +x -x +y -y +z -z). */
	const int done = calibration_face_mask();
	int face = 0;
	for (int f = 0; f < 6; f++) {
		if (!(done & (1 << f))) { continue; }
		float v[3] = {};
		v[f / 2] = f & 1 ? -1.f : 1.f;
		orient_apply(kRotImu0, v);
		for (int a = 0; a < 3; a++) {
			if (v[a] > .5f) { face |= 1 << (2 * a); }
			if (v[a] < -.5f) { face |= 1 << (2 * a + 1); }
		}
	}
	return snprintf(out, cap, "{\"run\":%d,\"p\":[%u,%u,%u],\"ok\":%u,\"st\":[%u,%u],\"cal\":%d,\"face\":%d}", s_left, s_pct[0],
	                s_pct[1], s_pct[2], s_ok, s_st[0], s_st[1], cal, face);
}

int orient_command(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "show";
	if (strcmp(what, "show") == 0) {
		show();
		return 0;
	}
	if (strcmp(what, "check") == 0) {
		const int s = argc > 2 ? atoi(argv[2]) : 20;
		return check(s < 10 ? 10 : s > 60 ? 60 : s);
	}
	if (strcmp(what, "level") == 0) {
		s_have_level = sample_up(s_level);
		printf(s_have_level ? "Da ghi mat tren. Gio nhac canh mui len.\n" : "Mach dang lac, dat yen roi bam lai.\n");
		return s_have_level ? 0 : 1;
	}
	if (strcmp(what, "nose") == 0) { return set_nose(); }
	if (strcmp(what, "apply") == 0) {
		if (!s_have_pending) { printf("chua co ket qua do: chay 'orient check' truoc\n"); return 1; }
		memcpy(s_sel, s_pending, sizeof(s_sel));
		s_have_pending = false;
		if (s_st[0] == kStDiff) { s_st[0] = kStSame; s_ok |= kOkImu; }
		if (s_st[1] == kStDiff) { s_st[1] = kStSame; s_ok |= kOkMag; }
		printf("%s\n", esp_err_to_name(save()));
		show();
		return 0;
	}
	if (strcmp(what, "reset") == 0) {
		memset(s_sel, 0, sizeof(s_sel));
		s_ok = s_st[0] = s_st[1] = 0;
		printf("%s\n", esp_err_to_name(save()));
		return 0;
	}
	if (strcmp(what, "set") == 0 && argc == 4) {
		const int k = atoi(argv[3]);
		for (int i = 0; i < kRotParts; i++) {
			if (strcmp(argv[2], kPartName[i]) == 0 && k >= 0 && k < kCount) {
				s_sel[i] = k;
				/* Dat tay thi ket qua do cu khong con gia tri. */
				if (i == kRotImu0 || i == kRotImu1) { s_ok &= ~kOkImu; s_st[0] = kStNone; }
				if (i == kRotImu0 || i == kRotMag) { s_ok &= ~kOkMag; s_st[1] = kStNone; }
				if (i == kRotBoard) { s_ok &= ~kOkNose; }
				printf("%s\n", esp_err_to_name(save()));
				show();
				return 0;
			}
		}
	}
	printf("orient | orient level | orient nose | orient check [giay] | orient apply | orient set <imu0|imu1|mag|board> <0..23> | orient reset\n");
	return 1;
}
