#pragma once

#include <cstddef>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
#include "mavlink/common/mavlink.h"
#pragma GCC diagnostic pop

constexpr uint16_t kMissionCapacity = 128;
constexpr uint8_t kMissionGcsSystem = 255;
constexpr uint8_t kMissionGcsComponent = MAV_COMP_ID_MISSIONPLANNER;

struct MissionPlan {
	uint16_t version = 1;
	uint16_t count = 0;
	mavlink_mission_item_int_t items[kMissionCapacity]{};
	size_t storage_size() const;
};

/* MAVLink plan transfer only. A plan replaces the old one after storage succeeds. */
class MissionPlanner {
public:
	using Store = bool (*)(const MissionPlan &);
	explicit MissionPlanner(uint8_t system, Store store) : system_(system), store_(store) {}
	bool restore(const MissionPlan &plan, size_t size);
	uint16_t count() const { return saved_.count; }
	const MissionPlan &plan() const { return saved_; }
	uint32_t revision() const { return revision_; }
	bool needs_tick() const { return phase_ != Phase::Idle || uploaded_; }
	void disconnect();
	bool receive(const uint8_t *frame, size_t size, uint32_t now_ms, mavlink_message_t &reply);
	bool tick(uint32_t now_ms, mavlink_message_t &reply);

private:
	enum class Phase { Idle, Upload, Download };
	bool for_this_vehicle(uint8_t system, uint8_t component) const;
	bool mission_type(uint8_t type, mavlink_message_t &reply) const;
	bool handle(const mavlink_message_t &msg, uint32_t now_ms, mavlink_message_t &reply);
	bool upload_count(uint16_t count, uint32_t now_ms, mavlink_message_t &reply);
	bool upload_item(const mavlink_mission_item_int_t &item, uint32_t now_ms, mavlink_message_t &reply);
	bool finish_upload(uint32_t now_ms, mavlink_message_t &reply);
	bool request_item(uint16_t seq, uint32_t now_ms, mavlink_message_t &reply);
	bool ack(mavlink_message_t &reply, uint8_t result, uint8_t type = MAV_MISSION_TYPE_MISSION) const;
	bool request_next(mavlink_message_t &reply) const;

	uint8_t system_;
	Store store_;
	MissionPlan saved_{}, pending_{};
	Phase phase_ = Phase::Idle;
	uint16_t next_ = 0;
	unsigned retries_ = 0;
	uint32_t activity_ms_ = 0;
	uint32_t uploaded_ms_ = 0;
	uint32_t revision_ = 0;
	bool uploaded_ = false;
};
