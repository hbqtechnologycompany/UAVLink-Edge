#pragma once

/* Waveshare ESP32-P4-NANO */

/* Ethernet IP101 (RMII). Cac chan data/clock dung mac dinh ESP32-P4 cua IDF. */
#define BOARD_ETH_PHY_ADDR      1
#define BOARD_ETH_PHY_RST_GPIO  51
#define BOARD_ETH_MDC_GPIO      31
#define BOARD_ETH_MDIO_GPIO     52

/*
 * ESP32-C6 noi qua SDIO: CLK=18 CMD=19 D0..D3=14..17, RESET=54.
 * Cac chan nay do esp_hosted cau hinh (menuconfig > ESP-Hosted config).
 */
