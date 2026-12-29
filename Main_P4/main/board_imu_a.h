#pragma once

/*
 * Module IMU HBQ_IMU_A (IMU_A_REV1.2), connector J1 BM20B(0.8)-34DP, noi vao
 * header P1 cua ESP32-P4-NANO. Doi chan trong menuconfig > UAVLink P4.
 *
 *  J1  net               P4 GPIO   P1 pin
 *  20  SPI2_SCK            20        13
 *  24  SPI2_MOSI           21        15
 *  22  SPI2_MISO           22        16
 *  33  SPI2_nCS1 (42688)   23         7
 *   4  SPI2_nCS2 (45686)   26        21
 *   5  I2C4_SDA             7         3
 *   7  I2C4_SCL             8         5
 *  32  3V3_SENSOR2        3V3         1
 *  16  3V3_SENSOR4        3V3        17
 *  GND (1,8,13,17,18,21,25,26,34)    9, 14, 20, 25
 *
 * IIS3DWB (rung dong) dung SPI3 rieng:
 *  10  SPI3_SCK             4        P1.12
 *  14  SPI3_MOSI            5        P1.11
 *  12  SPI3_MISO           33        P1.24
 *   2  SPI3_nCS1            2        P2.11
 *   6  3V3_SENSOR3        3V3
 *
 * DRDY khong can noi: firmware doc FIFO.
 *
 * KHONG noi J1.28 (5V heater) va J1.30 (HEATER).
 */
#define BOARD_IMU_SPI_HOST   SPI2_HOST
#define BOARD_VIB_SPI_HOST   SPI3_HOST

/* Dia chi I2C tren module (chan SDO/ADR chon bang dien tro 0R nen thu ca hai). */
#define BOARD_BMP581_ADDR    0x46
#define BOARD_BMP581_ADDR2   0x47
#define BOARD_IIS2MDC_ADDR   0x1E
#define BOARD_ICP20100_ADDR  0x63
#define BOARD_ICP20100_ADDR2 0x64
