#pragma once

#include <stdbool.h>
#include <stddef.h>

/*
 * Chinh huong cam bien bang phan mem (khi linh kien han lech nhau so voi thiet ke).
 * Mac dinh trong driver giong PX4 (rc.board_sensors cua HBQ). O day la phan XOAY THEM, moi buoc 90 do,
 * ap SAU hieu chuan nen so hieu chuan da luu van dung.
 */
enum OrientPart { kRotImu0, kRotImu1, kRotMag, kRotBoard, kRotParts };

#ifdef __cplusplus
extern "C" {
#endif
void orient_init(void);
int orient_command(int argc, char **argv); /* orient | level | nose | check [giay] | apply | set <phan> <0..23> | reset */

/* Cho trang web: {"run":giay con lai,"p":[%% du 3 truc],"ok":bit (1 mui, 2 IMU2, 4 la ban),"st":[IMU2,la ban]}
 * st: 0 chua kiem, 1 cung huong, 2 lech cho ap dung, 3 khong ket luan. */
int orient_json(char *out, size_t cap);

/* Xoay theo cai dat cua cam bien roi cua ca mach. */
void orient_apply(int part, float v[3]);

/* Driver day mau vao (truoc khi xoay) trong luc do huong. */
void orient_feed_gyro(int imu, const float rad_s[3], float dt);
void orient_feed_mag(const float gauss[3]);
#ifdef __cplusplus
}
#endif
