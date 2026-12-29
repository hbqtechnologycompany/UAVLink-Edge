#include "calibration.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "env_sensors.h"
#include "estimator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "imu.h"
#include "settings.h"

#include "cmdout.h"
#define printf con_printf /* ket qua hien ca tren web */

namespace
{
constexpr double kOneG = 9.80665;

float s_face[kImuCount][6][3]; /* trung binh gia toc theo mat: +x -x +y -y +z -z */
uint8_t s_face_done;

/* Lay mau trong `ms`; tra ve false neu co IMU dang chuyen dong hoac thieu mau. */
bool collect_still(int ms, ImuStats st[kImuCount], bool present[kImuCount])
{
	imu_collect_start();
	vTaskDelay(pdMS_TO_TICKS(ms));
	imu_collect_stop(st);

	int count = 0;
	for (int n = 0; n < kImuCount; n++) {
		present[n] = imu_info(n).present;
		if (!present[n]) { continue; }
		if (st[n].n < (uint32_t)ms / 2) {
			printf("IMU%d: thieu mau (%u)\n", n, (unsigned)st[n].n);
			return false;
		}
		for (int i = 0; i < 3; i++) {
			const double g = st[n].gyro_sum[i] / st[n].n, a = st[n].accel_sum[i] / st[n].n;
			const double gv = st[n].gyro_sq[i] / st[n].n - g * g;
			const double av = st[n].accel_sq[i] / st[n].n - a * a;
			if (gv > 0.03 * 0.03 || av > 0.3 * 0.3) {
				printf("IMU%d bi rung/di chuyen, de yen roi thu lai\n", n);
				return false;
			}
		}
		count++;
	}
	if (count == 0) { printf("khong co IMU\n"); }
	return count > 0;
}

/* Giai he n x n bang khu Gauss co chon phan tu chinh. */
bool solve6(double a[6][7], double x[6])
{
	for (int c = 0; c < 6; c++) {
		int p = c;
		for (int r = c + 1; r < 6; r++) {
			if (fabs(a[r][c]) > fabs(a[p][c])) { p = r; }
		}
		if (fabs(a[p][c]) < 1e-9) { return false; }
		for (int k = 0; k < 7; k++) {
			const double t = a[c][k];
			a[c][k] = a[p][k];
			a[p][k] = t;
		}
		for (int r = 0; r < 6; r++) {
			if (r == c) { continue; }
			const double f = a[r][c] / a[c][c];
			for (int k = c; k < 7; k++) { a[r][k] -= f * a[c][k]; }
		}
	}
	for (int i = 0; i < 6; i++) { x[i] = a[i][6] / a[i][i]; }
	return true;
}

int save(const Calibration &cal)
{
	const esp_err_t err = settings_set_cal(cal);
	estimator_request_reset();
	printf("%s\n", err == ESP_OK ? "Da luu." : esp_err_to_name(err));
	return err != ESP_OK;
}
} // namespace

int calibrate_gyro()
{
	printf("De yen board, dang lay mau 5 giay...\n");
	ImuStats st[kImuCount];
	bool present[kImuCount];
	if (!collect_still(5000, st, present)) { return 1; }

	Calibration cal = settings_get_cal();
	for (int n = 0; n < kImuCount; n++) {
		if (!present[n]) { continue; }
		for (int i = 0; i < 3; i++) {
			const float off = st[n].gyro_sum[i] / st[n].n;
			if (fabsf(off) > 0.2f) {
				printf("IMU%d: offset %.3f rad/s qua lon\n", n, (double)off);
				return 1;
			}
			cal.gyro_off[n][i] = off;
		}
		printf("IMU%d gyro offset %.5f %.5f %.5f\n", n, (double)cal.gyro_off[n][0], (double)cal.gyro_off[n][1],
		       (double)cal.gyro_off[n][2]);
	}
	return save(cal);
}

int calibrate_accel()
{
	static const char *kFaces[6] = {"+x (mui chi len)", "-x (mui chi xuong)", "+y (canh phai chi len)",
	                                "-y (canh trai chi len)", "+z (up sap)", "-z (nam ngang, mat tren len)"
	                               };
	ImuStats st[kImuCount];
	bool present[kImuCount];
	printf("Giu yen 3 giay...\n");
	if (!collect_still(3000, st, present)) { return 1; }

	/* Gia toc ke do phan luc: truc chi len doc ra +g. */
	const int ref = present[0] ? 0 : 1;
	float mean[3];
	int axis = 0;
	for (int i = 0; i < 3; i++) {
		mean[i] = st[ref].accel_sum[i] / st[ref].n;
		if (fabsf(mean[i]) > fabsf(mean[axis])) { axis = i; }
	}
	if (fabsf(mean[axis]) < 0.9f * kOneG) {
		printf("Board chua thang theo mot truc (%.2f %.2f %.2f)\n", (double)mean[0], (double)mean[1],
		       (double)mean[2]);
		return 1;
	}
	const int face = axis * 2 + (mean[axis] < 0 ? 1 : 0);
	for (int n = 0; n < kImuCount; n++) {
		for (int i = 0; i < 3 && present[n]; i++) { s_face[n][face][i] = st[n].accel_sum[i] / st[n].n; }
	}
	s_face_done |= 1 << face;
	printf("Da ghi mat %s\n", kFaces[face]);
	if (s_face_done != 0x3F) {
		printf("Con lai:\n");
		for (int f = 0; f < 6; f++) {
			if (!(s_face_done & (1 << f))) { printf("  %s\n", kFaces[f]); }
		}
		printf("Xoay board roi go lai: cal accel\n");
		return 0;
	}
	s_face_done = 0;

	Calibration cal = settings_get_cal();
	for (int n = 0; n < kImuCount; n++) {
		if (!present[n]) { continue; }
		for (int i = 0; i < 3; i++) {
			const float pos = s_face[n][2 * i][i], neg = s_face[n][2 * i + 1][i];
			const float off = 0.5f * (pos + neg);
			const float scale = 2.f * (float)kOneG / (pos - neg);
			if (!(fabsf(off) < 1.5f && scale > 0.9f && scale < 1.1f)) {
				printf("IMU%d truc %d khong hop le (offset %.3f, scale %.3f), lam lai tu dau\n", n, i,
				       (double)off, (double)scale);
				return 1;
			}
			cal.accel_off[n][i] = off;
			cal.accel_scale[n][i] = scale;
		}
	}
	return save(cal);
}

int calibrate_mag(int seconds)
{
	if (!env_info().mag_ok) {
		printf("khong co la ban\n");
		return 1;
	}
	if (seconds < 20 || seconds > 180) { seconds = 60; }
	const int cap = seconds * 50;
	float (*buf)[3] = (float (*)[3])malloc(cap * sizeof(*buf));
	if (!buf) { return 1; }

	printf("Xoay board moi huong (du 6 mat, xoay quanh ca 3 truc) trong %d giay...\n", seconds);
	mag_collect_start(buf, cap);
	vTaskDelay(pdMS_TO_TICKS(seconds * 1000));
	const int n = mag_collect_stop();

	/* Khop elipsoid truc thang: a x^2 + b y^2 + c z^2 + d x + e y + f z = 1 */
	double m[6][7] = {};
	float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
	for (int k = 0; k < n; k++) {
		for (int i = 0; i < 3; i++) {
			lo[i] = fminf(lo[i], buf[k][i]);
			hi[i] = fmaxf(hi[i], buf[k][i]);
		}
	}
	/* Khop quanh tam du lieu: neu sat cung lon hon tu truong thi goc toa do nam ngoai elipsoid. */
	const double mid[3] = {0.5 * (lo[0] + hi[0]), 0.5 * (lo[1] + hi[1]), 0.5 * (lo[2] + hi[2])};
	for (int k = 0; k < n; k++) {
		const double x = buf[k][0] - mid[0], y = buf[k][1] - mid[1], z = buf[k][2] - mid[2];
		const double v[6] = {x * x, y * y, z * z, x, y, z};
		for (int r = 0; r < 6; r++) {
			for (int c = 0; c < 6; c++) { m[r][c] += v[r] * v[c]; }
			m[r][6] += v[r];
		}
	}

	double p[6], off[3], radius[3], g = 1.0;
	bool ok = n >= 500 && solve6(m, p) && p[0] > 0 && p[1] > 0 && p[2] > 0;
	for (int i = 0; ok && i < 3; i++) {
		ok = hi[i] - lo[i] > 0.6f; /* do phu: truong trai dat ~0.45 G, xoay du thi bien ~0.9 G */
		off[i] = -p[3 + i] / (2.0 * p[i]);
		g += p[3 + i] * p[3 + i] / (4.0 * p[i]);
	}
	double r_avg = 0;
	for (int i = 0; ok && i < 3; i++) {
		radius[i] = sqrt(g / p[i]);
		r_avg += radius[i] / 3.0;
	}
	Calibration cal = settings_get_cal();
	for (int i = 0; ok && i < 3; i++) {
		cal.mag_off[i] = mid[i] + off[i];
		cal.mag_scale[i] = r_avg / radius[i];
		ok = cal.mag_scale[i] > 0.7f && cal.mag_scale[i] < 1.3f;
	}
	double err = 0;
	for (int k = 0; ok && k < n; k++) {
		double r2 = 0;
		for (int i = 0; i < 3; i++) {
			const double d = (buf[k][i] - cal.mag_off[i]) * cal.mag_scale[i];
			r2 += d * d;
		}
		const double e = sqrt(r2) / r_avg - 1.0;
		err += e * e;
	}
	free(buf);
	if (ok) { ok = r_avg > 0.2 && r_avg < 0.9 && sqrt(err / n) < 0.1; }
	if (!ok) {
		printf("Hieu chuan la ban THAT BAI (%d mau, bien %.2f %.2f %.2f G). Xoay du huong, tranh xa sat thep.\n", n,
		       (double)(hi[0] - lo[0]), (double)(hi[1] - lo[1]), (double)(hi[2] - lo[2]));
		return 1;
	}
	printf("offset %.4f %.4f %.4f G, scale %.3f %.3f %.3f, truong %.3f G, sai so %.1f %%\n",
	       (double)cal.mag_off[0], (double)cal.mag_off[1], (double)cal.mag_off[2], (double)cal.mag_scale[0],
	       (double)cal.mag_scale[1], (double)cal.mag_scale[2], r_avg, 100.0 * sqrt(err / n));
	return save(cal);
}

int calibration_face_mask() { return s_face_done; }

void calibration_print()
{
	const Calibration c = settings_get_cal();
	for (int n = 0; n < kImuCount; n++) {
		printf("IMU%d gyro_off %.5f %.5f %.5f\n", n, (double)c.gyro_off[n][0], (double)c.gyro_off[n][1],
		       (double)c.gyro_off[n][2]);
		printf("IMU%d accel_off %.4f %.4f %.4f scale %.4f %.4f %.4f\n", n, (double)c.accel_off[n][0],
		       (double)c.accel_off[n][1], (double)c.accel_off[n][2], (double)c.accel_scale[n][0],
		       (double)c.accel_scale[n][1], (double)c.accel_scale[n][2]);
	}
	printf("mag off %.4f %.4f %.4f scale %.3f %.3f %.3f\n", (double)c.mag_off[0], (double)c.mag_off[1],
	       (double)c.mag_off[2], (double)c.mag_scale[0], (double)c.mag_scale[1], (double)c.mag_scale[2]);
}
