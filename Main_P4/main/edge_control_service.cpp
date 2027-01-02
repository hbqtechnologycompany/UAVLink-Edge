#include "edge_control_service.h"

#include <atomic>
#include <cmath>

#include "edge_replay.h"
#include "esp_timer.h"
#include "estimator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gnss.h"
#include "mission_service.h"

namespace
{
constexpr TickType_t kPeriod = pdMS_TO_TICKS(kEdgePeriodUs / 1000);
static_assert(kPeriod > 0);
// HP0, above lwIP but below the system event and timer tasks. Keep all network,
// flash and blocking I/O outside the bounded control step.
constexpr UBaseType_t kPriority = CONFIG_LWIP_TCPIP_TASK_PRIO + 1;
static_assert(kPriority > 6 && kPriority < configMAX_PRIORITIES - 5);
StaticTask_t s_task;
StackType_t s_stack[3072 / sizeof(StackType_t)];
std::atomic<TaskHandle_t> s_worker{};
EdgeEvent s_events[kEdgeEventCount]{};
unsigned s_next_event, s_event_count;
portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
EdgeStatus s_status{};

EdgeEstimate estimate(bool position)
{
	const auto s = estimator_state();
	EdgeEstimate input{};
	input.attitude_us = s.time_us;
	input.ekf_switches = s.switches;
	input.healthy_mask = s.healthy_mask & (1u << s.primary);
	input.yaw = s.rpy[2];
	input.yaw_rate = s.rate[2];
	input.height = -s.pos[2];
	input.climb = -s.vel[2];
	input.tilt_ok = s.tilt_ok;
	input.yaw_ok = s.yaw_ok;
	input.height_ok = s.baro_used && std::isfinite(input.height);
	if (position) {
		const auto gps = gnss_info();
		input.gps_us = gps.nav.fix.time_us;
		input.lat = gps.nav.lat;
		input.lon = gps.nav.lon;
		input.vn = gps.nav.vn;
		input.ve = gps.nav.ve;
		input.position_ok = gps.nav.valid && gps.estimate == EstimatePhase::Navigation;
	}
	return input;
}

void publish(const EdgeStatus &status, uint64_t start, uint32_t work, uint64_t gap, EdgeStop event)
{
	portENTER_CRITICAL(&s_status_lock);
	s_status = status;
	if (event != EdgeStop::None) {
		const auto &o = status.output;
		s_events[s_next_event] = {uint32_t(start / 1000), work, uint32_t(gap), o.profile, o.mode,
		                          event, o.index, status.bench_active};
		s_next_event = (s_next_event + 1) % kEdgeEventCount;
		if (s_event_count < kEdgeEventCount) { ++s_event_count; }
	}
	portEXIT_CRITICAL(&s_status_lock);
}

void worker(void *)
{
	EdgeController controller;
	EdgeReplay replay;
	EdgeBudget budget;
	uint64_t last = 0;
	uint32_t stack_free = 0;
	TickType_t wake = xTaskGetTickCount();
	for (;;) {
		const bool running = controller.active() || replay.active();
		if (running && !xTaskDelayUntil(&wake, kPeriod)) { wake = xTaskGetTickCount(); }
		uint32_t request;
		const bool commanded = xTaskNotifyWait(0, UINT32_MAX, &request, running ? 0 : portMAX_DELAY) == pdTRUE;
		if (!running && !commanded) { continue; }
		const uint64_t start = esp_timer_get_time();
		if (commanded) {
			const auto cmd = static_cast<EdgeCommand>(request);
			const bool bench = replay.start(cmd, start);
			controller = {};
			controller.command(bench ? EdgeCommand::Manual : cmd);
			if (controller.active()) { budget = {}; }
			last = 0;
			wake = xTaskGetTickCount();
		}
		if (replay.expired(start)) {
			replay.stop();
			controller.command(EdgeCommand::Stop);
		}

		const uint64_t gap = last ? start - last : 0;
		last = start;
		PilotPreview pilot{};
		EdgeEstimate input{};
		if (replay.active()) {
			replay.inputs(start, controller, pilot, input);
		} else {
			pilot = control_preview_status();
			if (controller.active()) { input = estimate(controller.uses_position()); }
		}

		// Stage the next state. A late iteration must not consume a waypoint or change the origin.
		const auto now = esp_timer_get_time();
		const auto previous_mode = controller.output().mode;
		EdgeController candidate = controller;
		candidate.step(now, pilot, input, replay.active() ? EdgeReplay::waypoint : mission_control_item);
		bool permitted = replay.active() && replay.check_io(now, candidate.output().mode);
		const uint32_t work = esp_timer_get_time() - start;
		const bool over = work > kEdgeBudgetUs;
		const EdgeStop fault = controller.active() ? budget.record(work, gap) : EdgeStop::None;
		controller.finish(candidate, fault, over);
		if (over || fault != EdgeStop::None) { permitted = false; }

		EdgeStop event = fault;
		if (previous_mode != EdgeMode::Hold && controller.output().mode == EdgeMode::Hold) {
			event = controller.output().reason;
		} else if (event == EdgeStop::None && over && controller.active()) {
			event = EdgeStop::Budget;
		}
		// Stack scanning is diagnostic housekeeping, outside the setpoint deadline.
		if (budget.samples % 50 == 1 || commanded) { stack_free = uxTaskGetStackHighWaterMark(nullptr); }
		const EdgeStatus status{controller.output(), budget, replay.frames(), stack_free, replay.active(), permitted};
		publish(status, start, work, gap, event);
	}
}
} // namespace

esp_err_t edge_control_start(void)
{
	const auto task = xTaskCreateStaticPinnedToCore(worker, "edge_ctl", sizeof(s_stack), nullptr, kPriority,
	                                                s_stack, &s_task, 0);
	s_worker = task;
	return task ? ESP_OK : ESP_ERR_NO_MEM;
}

bool edge_control_request(EdgeCommand command)
{
	const auto task = s_worker.load();
	if (!task) { return false; }
	// A stop can replace any pending command. Later requests cannot overwrite that stop.
	const auto action = command == EdgeCommand::Stop ? eSetValueWithOverwrite : eSetValueWithoutOverwrite;
	return xTaskNotify(task, static_cast<uint32_t>(command), action) == pdPASS;
}

EdgeStatus edge_control_status()
{
	portENTER_CRITICAL(&s_status_lock);
	auto result = s_status;
	portEXIT_CRITICAL(&s_status_lock);
	if (result.output.mode == EdgeMode::Idle) { result.output.profile = control_preview_status().profile; }
	return result;
}

unsigned edge_control_events(EdgeEvent (&out)[kEdgeEventCount])
{
	portENTER_CRITICAL(&s_status_lock);
	const unsigned count = s_event_count;
	const unsigned first = (s_next_event + kEdgeEventCount - count) % kEdgeEventCount;
	for (unsigned i = 0; i < count; ++i) { out[i] = s_events[(first + i) % kEdgeEventCount]; }
	portEXIT_CRITICAL(&s_status_lock);
	return count;
}
