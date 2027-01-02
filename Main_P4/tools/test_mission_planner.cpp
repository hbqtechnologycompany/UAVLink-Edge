#include "mission_planner.h"

#include <cassert>
#include <cmath>
#include <cstdio>

namespace
{
constexpr uint8_t kSystem = 42;
constexpr uint8_t kAutopilot = MAV_COMP_ID_AUTOPILOT1;
MissionPlan stored;
unsigned writes;
bool storage_available = true;

bool save(const MissionPlan &plan)
{
	if (!storage_available) { return false; }
	++writes;
	stored = plan;
	return true;
}

struct Link {
	MissionPlanner &planner;
	mavlink_message_t reply{};
	uint32_t now = 100;

	bool send(const mavlink_message_t &packet, bool corrupt = false)
	{
		uint8_t bytes[MAVLINK_MAX_PACKET_LEN];
		const auto n = mavlink_msg_to_send_buffer(bytes, &packet);
		if (corrupt) { bytes[n - 1] ^= 1; }
		const bool responded = planner.receive(bytes, n, now += 10, reply);
		if (responded) { assert(reply.sysid == kSystem && reply.compid == kAutopilot); }
		return responded;
	}

	bool tick(uint32_t advance) { return planner.tick(now += advance, reply); }

	void request(unsigned seq) const
	{
		assert(reply.msgid == MAVLINK_MSG_ID_MISSION_REQUEST_INT);
		mavlink_mission_request_int_t request{};
		mavlink_msg_mission_request_int_decode(&reply, &request);
		assert(request.target_system == kMissionGcsSystem && request.target_component == kMissionGcsComponent);
		assert(request.seq == seq && request.mission_type == MAV_MISSION_TYPE_MISSION);
	}

	void acknowledge(uint8_t result, uint8_t type = MAV_MISSION_TYPE_MISSION) const
	{
		assert(reply.msgid == MAVLINK_MSG_ID_MISSION_ACK);
		mavlink_mission_ack_t ack{};
		mavlink_msg_mission_ack_decode(&reply, &ack);
		assert(ack.target_system == kMissionGcsSystem && ack.target_component == kMissionGcsComponent);
		assert(ack.type == result && ack.mission_type == type);
	}

	void count(unsigned expected) const
	{
		assert(reply.msgid == MAVLINK_MSG_ID_MISSION_COUNT);
		mavlink_mission_count_t count{};
		mavlink_msg_mission_count_decode(&reply, &count);
		assert(count.target_system == kMissionGcsSystem && count.target_component == kMissionGcsComponent);
		assert(count.count == expected);
	}
};

mavlink_message_t count(uint16_t items, uint8_t target = kSystem, uint8_t sender = kMissionGcsComponent)
{
	mavlink_message_t m{};
	mavlink_msg_mission_count_pack(kMissionGcsSystem, sender, &m, target, kAutopilot, items, 0, 0);
	return m;
}

mavlink_message_t item(uint16_t seq, int32_t latitude = 105000000, float altitude = 25)
{
	mavlink_message_t m{};
	mavlink_msg_mission_item_int_pack(kMissionGcsSystem, kMissionGcsComponent, &m, kSystem, kAutopilot, seq,
	                                  MAV_FRAME_GLOBAL_RELATIVE_ALT, MAV_CMD_NAV_WAYPOINT, seq == 0, 1,
	                                  1, 2, 3, NAN, latitude, 1067000000, altitude, MAV_MISSION_TYPE_MISSION);
	return m;
}

mavlink_message_t list()
{
	mavlink_message_t m{};
	mavlink_msg_mission_request_list_pack(kMissionGcsSystem, kMissionGcsComponent, &m, kSystem, kAutopilot, 0);
	return m;
}

mavlink_message_t request(uint16_t seq)
{
	mavlink_message_t m{};
	mavlink_msg_mission_request_int_pack(kMissionGcsSystem, kMissionGcsComponent, &m, kSystem, kAutopilot, seq, 0);
	return m;
}

mavlink_message_t clear(uint8_t type = MAV_MISSION_TYPE_MISSION)
{
	mavlink_message_t m{};
	mavlink_msg_mission_clear_all_pack(kMissionGcsSystem, kMissionGcsComponent, &m, kSystem, kAutopilot, type);
	return m;
}
} // namespace

int main()
{
	MissionPlanner planner(kSystem, save);
	Link link{planner};
	assert(!planner.needs_tick());
	assert(!link.send(count(2, kSystem + 1)) && !link.send(count(2, kSystem, 173)));
	assert(!link.send(count(2), true));
	assert(link.send(count(kMissionCapacity + 1)));
	link.acknowledge(MAV_MISSION_NO_SPACE);
	assert(link.send(count(2)));
	assert(planner.needs_tick());
	link.request(0);
	assert(link.send(item(1)));
	link.request(0);
	assert(link.send(item(0)));
	link.request(1);
	assert(link.send(count(2)) && writes == 0);
	link.request(1);
	assert(link.send(item(1, 105000100)) && writes == 1 && planner.count() == 2);
	link.acknowledge(MAV_MISSION_ACCEPTED);
	assert(link.send(item(1, 105000100)) && writes == 1);
	link.acknowledge(MAV_MISSION_ACCEPTED);

	MissionPlanner reopened(kSystem, save);
	assert(!reopened.restore(stored, stored.storage_size() - 1));
	assert(reopened.restore(stored, stored.storage_size()));
	Link readback{reopened};
	assert(readback.send(list()));
	readback.count(2);
	assert(readback.send(clear()) && reopened.count() == 2);
	readback.acknowledge(MAV_MISSION_DENIED);
	assert(readback.send(count(1)) && reopened.count() == 2);
	readback.acknowledge(MAV_MISSION_DENIED);
	assert(readback.send(request(1)) && readback.reply.msgid == MAVLINK_MSG_ID_MISSION_ITEM_INT);
	mavlink_mission_item_int_t downloaded{};
	mavlink_msg_mission_item_int_decode(&readback.reply, &downloaded);
	assert(downloaded.target_system == 255 && downloaded.target_component == 190);
	assert(downloaded.x == 105000100 && downloaded.seq == 1 && downloaded.z == 25);
	assert(downloaded.frame == MAV_FRAME_GLOBAL_RELATIVE_ALT && downloaded.autocontinue == 1);
	assert(std::isnan(downloaded.param4));
	assert(readback.send(request(1)) && readback.reply.msgid == MAVLINK_MSG_ID_MISSION_ITEM_INT);
	mavlink_message_t completion{};
	mavlink_msg_mission_ack_pack(255, 190, &completion, kSystem, kAutopilot, MAV_MISSION_ACCEPTED, 0, 0);
	assert(!readback.send(completion));
	assert(!reopened.needs_tick());

	assert(link.send(count(2)) && link.send(item(0)));
	for (unsigned i = 0; i < 5; ++i) {
		assert(link.tick(1500));
		link.request(1);
	}
	assert(link.tick(1500) && planner.count() == 2 && writes == 1);
	link.acknowledge(MAV_MISSION_OPERATION_CANCELLED);
	assert(link.send(count(1)) && link.send(item(0, 910000000)) && planner.count() == 2);
	link.acknowledge(MAV_MISSION_INVALID_PARAM5_X);
	assert(link.send(count(2)) && link.send(item(0)));
	planner.disconnect();
	assert(!link.send(item(1)) && writes == 1);
	assert(link.send(clear(MAV_MISSION_TYPE_FENCE)) && planner.count() == 2);
	link.acknowledge(MAV_MISSION_UNSUPPORTED, MAV_MISSION_TYPE_FENCE);
	storage_available = false;
	assert(link.send(clear()) && planner.count() == 2);
	link.acknowledge(MAV_MISSION_ERROR);
	storage_available = true;
	assert(link.send(clear()) && planner.count() == 0 && writes == 2);
	link.acknowledge(MAV_MISSION_ACCEPTED);
	assert(link.send(clear()) && writes == 2);
	assert(link.send(list()));
	link.count(0);
	puts("QCloud Mission Planner upload, download, CRC/targets, retry, interrupted transaction and clear passed");
}
