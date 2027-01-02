#include "mission_service.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <new>

#include "cloud.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

namespace
{
constexpr char kNamespace[] = "uavlink";
constexpr char kKey[] = "mission1";
constexpr char kTag[] = "mission";
constexpr size_t kFrameSize = MAVLINK_MSG_ID_MISSION_ITEM_INT_LEN + MAVLINK_NUM_NON_PAYLOAD_BYTES + MAVLINK_SIGNATURE_BLOCK_LEN;

struct Frame {
	uint8_t bytes[kFrameSize];
	uint8_t size;
};

QueueHandle_t s_input, s_output;
std::atomic<uint16_t> s_count{};
portMUX_TYPE s_plan_lock = portMUX_INITIALIZER_UNLOCKED;
struct ControlPlan {
	uint32_t revision;
	uint16_t count;
	EdgeWaypoint points[kMissionCapacity];
};
ControlPlan s_plans[2]{};
unsigned s_active_plan;

bool store(const MissionPlan &plan)
{
	nvs_handle_t handle;
	esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
	if (err != ESP_OK) { return false; }
	err = nvs_set_blob(handle, kKey, &plan, plan.storage_size());
	if (err == ESP_OK) { err = nvs_commit(handle); }
	nvs_close(handle);
	if (err != ESP_OK) { ESP_LOGW(kTag, "NVS: %s", esp_err_to_name(err)); }
	return err == ESP_OK;
}

MissionPlanner s_planner(CONFIG_UAVLINK_MAV_SYSID, store);

EdgeWaypointFrame control_frame(uint8_t frame)
{
	switch (frame) {
	case MAV_FRAME_GLOBAL:
	case MAV_FRAME_GLOBAL_INT: return EdgeWaypointFrame::Global;
	case MAV_FRAME_GLOBAL_RELATIVE_ALT:
	case MAV_FRAME_GLOBAL_RELATIVE_ALT_INT: return EdgeWaypointFrame::Relative;
	default: return EdgeWaypointFrame::Unsupported;
	}
}

/* The writer builds the inactive bank. Readers only hold the lock for one item. */
void publish_plan()
{
	const auto &source = s_planner.plan();
	const unsigned next = 1 - s_active_plan;
	auto &dest = s_plans[next];
	dest.revision = s_planner.revision();
	dest.count = source.count;
	for (uint16_t i = 0; i < source.count; ++i) {
		const auto &p = source.items[i];
		dest.points[i] = {p.x, p.y, p.z, p.param1, p.param2, p.param4, control_frame(p.frame),
		                  p.command == MAV_CMD_NAV_WAYPOINT, p.autocontinue != 0};
	}
	portENTER_CRITICAL(&s_plan_lock);
	s_active_plan = next;
	portEXIT_CRITICAL(&s_plan_lock);
	s_count = dest.count;
}

void load()
{
	nvs_handle_t handle;
	if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) { return; }
	std::unique_ptr<MissionPlan> plan(new (std::nothrow) MissionPlan);
	if (plan) {
		size_t size = sizeof(MissionPlan);
		const esp_err_t err = nvs_get_blob(handle, kKey, plan.get(), &size);
		if (err == ESP_OK && !s_planner.restore(*plan, size)) { ESP_LOGW(kTag, "Invalid saved mission"); }
	}
	nvs_close(handle);
	publish_plan();
}

void worker(void *)
{
	load();
	Frame frame;
	mavlink_message_t reply{};
	for (;;) {
		const TickType_t wait = s_planner.needs_tick() ? pdMS_TO_TICKS(50) : portMAX_DELAY;
		const bool got = xQueueReceive(s_input, &frame, wait) == pdTRUE;
		if (!cloud_online()) {
			s_planner.disconnect();
			xQueueReset(s_output);
			continue;
		}
		const uint32_t now_ms = esp_timer_get_time() / 1000;
		const auto revision = s_planner.revision();
		if (got && s_planner.receive(frame.bytes, frame.size, now_ms, reply)) {
			if (revision != s_planner.revision()) { publish_plan(); }
			xQueueSend(s_output, &reply, 0);
		}
		if (s_planner.tick(now_ms, reply)) { xQueueSend(s_output, &reply, 0); }
	}
}
} // namespace

esp_err_t mission_start()
{
	s_input = xQueueCreate(8, sizeof(Frame));
	s_output = xQueueCreate(4, sizeof(mavlink_message_t));
	if (s_input && s_output && xTaskCreatePinnedToCore(worker, kTag, 4096, nullptr, 4, nullptr, 0) == pdPASS) {
		return ESP_OK;
	}
	if (s_input) { vQueueDelete(s_input); s_input = nullptr; }
	if (s_output) { vQueueDelete(s_output); s_output = nullptr; }
	return ESP_ERR_NO_MEM;
}

void mission_enqueue(const uint8_t *bytes, size_t size)
{
	if (!s_input || size > kFrameSize || size < 12 || bytes[0] != MAVLINK_STX ||
	    bytes[5] != kMissionGcsSystem || bytes[6] != kMissionGcsComponent || bytes[8] || bytes[9]) { return; }
	switch (bytes[7]) {
	case MAVLINK_MSG_ID_MISSION_ITEM_INT:
	case MAVLINK_MSG_ID_MISSION_COUNT:
	case MAVLINK_MSG_ID_MISSION_REQUEST_LIST:
	case MAVLINK_MSG_ID_MISSION_REQUEST_INT:
	case MAVLINK_MSG_ID_MISSION_CLEAR_ALL:
	case MAVLINK_MSG_ID_MISSION_ACK: {
		Frame frame{};
		std::memcpy(frame.bytes, bytes, size);
		frame.size = size;
		xQueueSend(s_input, &frame, 0);
		break;
	}
	}
}

bool mission_pop(mavlink_message_t &reply)
{
	return s_output && xQueueReceive(s_output, &reply, 0) == pdTRUE;
}

uint16_t mission_count() { return s_count.load(); }

EdgePlanItem mission_control_item(uint16_t index)
{
	portENTER_CRITICAL(&s_plan_lock);
	const auto &plan = s_plans[s_active_plan];
	const EdgePlanItem item{plan.revision, plan.count, index < plan.count ? plan.points[index] : EdgeWaypoint{}};
	portEXIT_CRITICAL(&s_plan_lock);
	return item;
}
