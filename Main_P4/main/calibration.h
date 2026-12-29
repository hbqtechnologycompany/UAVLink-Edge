#pragma once

/* Cac thu tuc hieu chuan, chay trong task console. Tra ve 0 neu thanh cong. */
int calibrate_gyro();
int calibrate_accel(); /* goi 6 lan, moi lan mot mat */
int calibrate_mag(int seconds);
void calibration_print();
int calibration_face_mask(); /* cac mat da ghi cua lan hieu chuan gia toc dang lam */
