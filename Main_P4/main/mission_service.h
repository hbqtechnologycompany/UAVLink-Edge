#pragma once

#include "esp_err.h"
#include "edge_control.h"
#include "mission_planner.h"

esp_err_t mission_start();
void mission_enqueue(const uint8_t *frame, size_t size);
bool mission_pop(mavlink_message_t &reply);
uint16_t mission_count();
EdgePlanItem mission_control_item(uint16_t index);
