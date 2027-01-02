#pragma once

#include "edge_control.h"

EdgeStop edge_check_inputs(uint64_t now, const PilotPreview &pilot, const EdgeEstimate &state, bool autonomous);

struct EdgeBudget {
	uint32_t samples = 0, maximum_us = 0, over_budget = 0, missed = 0;
	uint32_t max_gap_us = 0;
	uint64_t total_us = 0;
	unsigned over_streak = 0;
	EdgeStop record(uint32_t work_us, uint64_t gap_us);
};

/* Bench model of the hardware authority interlock. Each IO link has its own lease. */
enum class EdgeIoPath : uint8_t { A, B };
struct EdgeIoReport { uint32_t seq; bool ready, inhibit; };

class EdgeIoInterlock {
public:
	static constexpr uint64_t kLeaseUs = 60000;
	void receive(EdgeIoPath from, const EdgeIoReport &report, uint64_t now);
	void reconnect(EdgeIoPath path);
	bool request(EdgeIoPath output, uint64_t now, bool software_permit);
	void stop() { enabled_ = false; }
	bool tick(uint64_t now, bool software_permit);
	EdgeIoPath owner() const { return owner_; }

private:
	struct Link { uint64_t seen = 0; uint32_t seq = 0; bool known = false, ready = false, inhibit = true; };
	bool healthy(uint64_t now) const;
	Link links_[2]{};
	EdgeIoPath owner_ = EdgeIoPath::A;
	bool enabled_ = false;
};
