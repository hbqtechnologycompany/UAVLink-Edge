#include "mission_planner.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
constexpr uint32_t kRetryMs = 1500;
constexpr unsigned kRetries = 5;
constexpr uint32_t kTransferIdleMs = kRetryMs * (kRetries + 1);
constexpr uint8_t kAutopilot = MAV_COMP_ID_AUTOPILOT1;
constexpr uint8_t kType = MAV_MISSION_TYPE_MISSION;

bool same_item(const mavlink_mission_item_int_t &a, const mavlink_mission_item_int_t &b)
{
	return std::memcmp(&a, &b, MAVLINK_MSG_ID_MISSION_ITEM_INT_LEN) == 0;
}

uint8_t validate(const mavlink_mission_item_int_t &item)
{
	if (item.command < 2) { return MAV_MISSION_UNSUPPORTED; }
	if (item.current > 1 || item.autocontinue > 1) { return MAV_MISSION_INVALID; }
	if (!std::isfinite(item.z)) { return MAV_MISSION_INVALID_PARAM7; }
	const float params[] = {item.param1, item.param2, item.param3, item.param4};
	for (unsigned i = 0; i < 4; ++i) {
		if (std::isinf(params[i])) { return MAV_MISSION_INVALID_PARAM1 + i; }
	}
	switch (item.frame) {
	case MAV_FRAME_MISSION: return MAV_MISSION_ACCEPTED;
	case MAV_FRAME_GLOBAL:
	case MAV_FRAME_GLOBAL_INT:
	case MAV_FRAME_GLOBAL_RELATIVE_ALT:
	case MAV_FRAME_GLOBAL_RELATIVE_ALT_INT:
	case MAV_FRAME_GLOBAL_TERRAIN_ALT:
	case MAV_FRAME_GLOBAL_TERRAIN_ALT_INT:
		if (item.x < -900000000 || item.x > 900000000) { return MAV_MISSION_INVALID_PARAM5_X; }
		if (item.y < -1800000000 || item.y > 1800000000) { return MAV_MISSION_INVALID_PARAM6_Y; }
		return MAV_MISSION_ACCEPTED;
	default: return MAV_MISSION_UNSUPPORTED_FRAME;
	}
}
} // namespace

size_t MissionPlan::storage_size() const
{
	return offsetof(MissionPlan, items) + count * sizeof(items[0]);
}

bool MissionPlanner::restore(const MissionPlan &plan, size_t size)
{
	if (plan.version != saved_.version || plan.count > kMissionCapacity || size != plan.storage_size()) { return false; }
	for (uint16_t i = 0; i < plan.count; ++i) {
		if (plan.items[i].seq != i || validate(plan.items[i]) != MAV_MISSION_ACCEPTED) { return false; }
	}
	saved_ = plan;
	++revision_;
	return true;
}

void MissionPlanner::disconnect()
{
	phase_ = Phase::Idle;
	uploaded_ = false;
}

bool MissionPlanner::for_this_vehicle(uint8_t system, uint8_t component) const
{
	return system == system_ && component == kAutopilot;
}

bool MissionPlanner::mission_type(uint8_t type, mavlink_message_t &reply) const
{
	if (type == kType) { return true; }
	ack(reply, MAV_MISSION_UNSUPPORTED, type);
	return false;
}

bool MissionPlanner::ack(mavlink_message_t &reply, uint8_t result, uint8_t type) const
{
	mavlink_status_t tx{};
	mavlink_msg_mission_ack_pack_status(system_, kAutopilot, &tx, &reply, kMissionGcsSystem,
	                                    kMissionGcsComponent, result, type, 0);
	return true;
}

bool MissionPlanner::request_next(mavlink_message_t &reply) const
{
	mavlink_status_t tx{};
	mavlink_msg_mission_request_int_pack_status(system_, kAutopilot, &tx, &reply, kMissionGcsSystem,
	                                            kMissionGcsComponent, next_, kType);
	return true;
}

bool MissionPlanner::finish_upload(uint32_t now_ms, mavlink_message_t &reply)
{
	phase_ = Phase::Idle;
	const bool changed = pending_.count != saved_.count ||
	                     !std::equal(pending_.items, pending_.items + pending_.count, saved_.items, same_item);
	if (changed && !store_(pending_)) { return ack(reply, MAV_MISSION_ERROR); }
	if (changed) { saved_ = pending_; ++revision_; }
	uploaded_ = pending_.count > 0;
	uploaded_ms_ = now_ms;
	return ack(reply, MAV_MISSION_ACCEPTED);
}

bool MissionPlanner::upload_count(uint16_t count, uint32_t now_ms, mavlink_message_t &reply)
{
	if (phase_ == Phase::Download) { return ack(reply, MAV_MISSION_DENIED); }
	if (phase_ == Phase::Upload) {
		return pending_.count == count ? request_next(reply) : ack(reply, MAV_MISSION_DENIED);
	}
	if (count > kMissionCapacity) { return ack(reply, MAV_MISSION_NO_SPACE); }
	pending_.count = count;
	uploaded_ = false;
	if (count == 0) { return finish_upload(now_ms, reply); }
	next_ = 0;
	retries_ = 0;
	activity_ms_ = now_ms;
	phase_ = Phase::Upload;
	return request_next(reply);
}

bool MissionPlanner::upload_item(const mavlink_mission_item_int_t &item, uint32_t now_ms, mavlink_message_t &reply)
{
	if (phase_ != Phase::Upload) {
		// The final item can be resent if the accepted ACK was dropped.
		if (uploaded_ && now_ms - uploaded_ms_ < kTransferIdleMs && item.seq + 1 == saved_.count &&
		    same_item(item, saved_.items[item.seq])) {
			return ack(reply, MAV_MISSION_ACCEPTED);
		}
		return false;
	}
	if (item.seq != next_) { return request_next(reply); }
	const uint8_t result = validate(item);
	if (result != MAV_MISSION_ACCEPTED) {
		phase_ = Phase::Idle;
		return ack(reply, result);
	}
	pending_.items[next_++] = item;
	if (next_ == pending_.count) { return finish_upload(now_ms, reply); }
	retries_ = 0;
	activity_ms_ = now_ms;
	return request_next(reply);
}

bool MissionPlanner::request_item(uint16_t seq, uint32_t now_ms, mavlink_message_t &reply)
{
	if (phase_ != Phase::Download) { return ack(reply, MAV_MISSION_DENIED); }
	if (seq >= saved_.count) {
		phase_ = Phase::Idle;
		return ack(reply, MAV_MISSION_INVALID_SEQUENCE);
	}
	activity_ms_ = now_ms;
	auto item = saved_.items[seq];
	item.target_system = kMissionGcsSystem;
	item.target_component = kMissionGcsComponent;
	mavlink_status_t tx{};
	mavlink_msg_mission_item_int_encode_status(system_, kAutopilot, &tx, &reply, &item);
	return true;
}

bool MissionPlanner::handle(const mavlink_message_t &msg, uint32_t now_ms, mavlink_message_t &reply)
{
	switch (msg.msgid) {
	case MAVLINK_MSG_ID_MISSION_COUNT: {
		mavlink_mission_count_t data{};
		mavlink_msg_mission_count_decode(&msg, &data);
		if (!for_this_vehicle(data.target_system, data.target_component)) { return false; }
		return !mission_type(data.mission_type, reply) || upload_count(data.count, now_ms, reply);
	}
	case MAVLINK_MSG_ID_MISSION_ITEM_INT: {
		mavlink_mission_item_int_t data{};
		mavlink_msg_mission_item_int_decode(&msg, &data);
		if (!for_this_vehicle(data.target_system, data.target_component)) { return false; }
		return !mission_type(data.mission_type, reply) || upload_item(data, now_ms, reply);
	}
	case MAVLINK_MSG_ID_MISSION_REQUEST_LIST: {
		mavlink_mission_request_list_t data{};
		mavlink_msg_mission_request_list_decode(&msg, &data);
		if (!for_this_vehicle(data.target_system, data.target_component)) { return false; }
		if (!mission_type(data.mission_type, reply)) { return true; }
		if (phase_ == Phase::Upload) { return ack(reply, MAV_MISSION_DENIED); }
		phase_ = saved_.count ? Phase::Download : Phase::Idle;
		uploaded_ = false;
		activity_ms_ = now_ms;
		mavlink_status_t tx{};
		mavlink_msg_mission_count_pack_status(system_, kAutopilot, &tx, &reply, kMissionGcsSystem,
		                                      kMissionGcsComponent, saved_.count, kType, 0);
		return true;
	}
	case MAVLINK_MSG_ID_MISSION_REQUEST_INT: {
		mavlink_mission_request_int_t data{};
		mavlink_msg_mission_request_int_decode(&msg, &data);
		if (!for_this_vehicle(data.target_system, data.target_component)) { return false; }
		return !mission_type(data.mission_type, reply) || request_item(data.seq, now_ms, reply);
	}
	case MAVLINK_MSG_ID_MISSION_CLEAR_ALL: {
		mavlink_mission_clear_all_t data{};
		mavlink_msg_mission_clear_all_decode(&msg, &data);
		if (!for_this_vehicle(data.target_system, data.target_component)) { return false; }
		return !mission_type(data.mission_type, reply) || upload_count(0, now_ms, reply);
	}
	case MAVLINK_MSG_ID_MISSION_ACK: {
		mavlink_mission_ack_t data{};
		mavlink_msg_mission_ack_decode(&msg, &data);
		if (for_this_vehicle(data.target_system, data.target_component) && data.mission_type == kType &&
		    (phase_ == Phase::Download || (phase_ == Phase::Upload && data.type != MAV_MISSION_ACCEPTED))) {
			phase_ = Phase::Idle;
		}
		return false;
	}
	default: return false;
	}
}

bool MissionPlanner::receive(const uint8_t *frame, size_t size, uint32_t now_ms, mavlink_message_t &reply)
{
	if (size < 12 || frame[0] != MAVLINK_STX || frame[5] != kMissionGcsSystem || frame[6] != kMissionGcsComponent) {
		return false;
	}
	mavlink_message_t parser_msg{}, msg{};
	mavlink_status_t parser{};
	for (size_t i = 0; i < size; ++i) {
		if (mavlink_frame_char_buffer(&parser_msg, &parser, frame[i], &msg, nullptr) == MAVLINK_FRAMING_OK && i + 1 == size) {
			return handle(msg, now_ms, reply);
		}
	}
	return false;
}

bool MissionPlanner::tick(uint32_t now_ms, mavlink_message_t &reply)
{
	if (uploaded_ && now_ms - uploaded_ms_ >= kTransferIdleMs) { uploaded_ = false; }
	if (phase_ == Phase::Download && now_ms - activity_ms_ >= kTransferIdleMs) { phase_ = Phase::Idle; }
	if (phase_ != Phase::Upload || now_ms - activity_ms_ < kRetryMs) { return false; }
	if (retries_ >= kRetries) {
		phase_ = Phase::Idle;
		return ack(reply, MAV_MISSION_OPERATION_CANCELLED);
	}
	++retries_;
	activity_ms_ = now_ms;
	return request_next(reply);
}
