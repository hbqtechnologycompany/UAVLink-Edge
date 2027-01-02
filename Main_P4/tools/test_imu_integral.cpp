#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "imu_integral.h"

static void recovery(unsigned samples)
{
	const float dt = 0.005f / samples;
	ImuIntegral filter;
	matrix::Vector3f angle, velocity;
	uint32_t us = 0;
	// Interrupt a window that contains motion on a different axis.
	for (unsigned i = 0; i < samples; ++i) {
		filter.put({8.f, 0.f, 0.f}, {0.f, 9.f, 0.f}, dt);
		assert(!filter.take(dt, angle, velocity, us));
	}
	filter.restart();
	for (unsigned i = 0; i <= samples * 2; ++i) {
		filter.put({0.f, 2.f, 0.f}, {0.f, 0.f, 4.f}, dt);
		const bool ready = filter.take(dt, angle, velocity, us);
		assert(ready == (i && i % samples == 0));
		if (!ready) { continue; }
		assert(us == 5000);
		assert(angle(0) == 0.f && angle(2) == 0.f && std::abs(angle(1) - 0.01f) < 1e-7f);
		assert(velocity(0) == 0.f && velocity(1) == 0.f && std::abs(velocity(2) - 0.02f) < 1e-7f);
	}
}

int main()
{
	recovery(10);
	recovery(8);
	puts("IMU 2 kHz and 1.6 kHz windows recover without mixing pre-gap samples");
}
