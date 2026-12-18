package gimbal

import (
	"math"
	"time"

	"github.com/bluenviron/gomavlib/v3/pkg/dialects/common"
)

// rateTimeout stops the gimbal when a rate command is not refreshed, so a lost
// uplink cannot leave it turning.
const rateTimeout = time.Second

// target is what the operator last asked for. NaN means "not specified".
type target struct {
	pitch, yaw, pitchRate, yawRate float64
	roll                           float64 // NaN holds the roll axis level (0 deg)
	at                             time.Time
}

func holdTarget() target {
	nan := math.NaN()
	return target{pitch: nan, yaw: nan, roll: nan, pitchRate: 0, yawRate: 0}
}

// targetFrom extracts degrees and degrees per second from a gimbal command.
func targetFrom(msg interface{}) (target, bool) {
	nan := math.NaN()
	t := target{pitch: nan, yaw: nan, roll: nan, pitchRate: nan, yawRate: nan}
	const radToDeg = 180 / math.Pi

	command := func(cmd common.MAV_CMD, p1, p2, p3, p4 float32) bool {
		switch cmd {
		case common.MAV_CMD_DO_GIMBAL_MANAGER_PITCHYAW:
			t.pitch, t.yaw = float64(p1), float64(p2)
			t.pitchRate, t.yawRate = float64(p3), float64(p4)
		case common.MAV_CMD_DO_MOUNT_CONTROL:
			t.pitch, t.roll, t.yaw = float64(p1), float64(p2), float64(p3)
		default:
			return false
		}
		return true
	}

	switch m := msg.(type) {
	case *common.MessageCommandLong:
		if !command(m.Command, m.Param1, m.Param2, m.Param3, m.Param4) {
			return t, false
		}
	case *common.MessageCommandInt:
		if !command(m.Command, m.Param1, m.Param2, m.Param3, m.Param4) {
			return t, false
		}
	case *common.MessageGimbalManagerSetPitchyaw:
		t.pitch, t.yaw = float64(m.Pitch)*radToDeg, float64(m.Yaw)*radToDeg
		t.pitchRate, t.yawRate = float64(m.PitchRate)*radToDeg, float64(m.YawRate)*radToDeg
	default:
		return t, false
	}
	usable := func(v float64) bool { return !math.IsNaN(v) && !math.IsInf(v, 0) }
	return t, usable(t.pitch) || usable(t.yaw) || usable(t.pitchRate) || usable(t.yawRate)
}

// packet encodes the target. An axis with an angle uses angle control,
// otherwise rate control (rate 0 holds position).
func (t target) packet(now time.Time) []byte {
	one := func(work uint8, angle, rate, low, high float64) axis {
		if !math.IsNaN(angle) && !math.IsInf(angle, 0) {
			return axis{work, ctlAngle, scaled(math.Max(low, math.Min(high, angle)), 0.01)}
		}
		if math.IsNaN(rate) || math.IsInf(rate, 0) || now.Sub(t.at) > rateTimeout {
			rate = 0
		}
		return axis{work, ctlRate, scaled(rate, 0.1)}
	}
	roll := 0.0
	if !math.IsNaN(t.roll) && !math.IsInf(t.roll, 0) {
		roll = math.Max(-RollLimit, math.Min(RollLimit, t.roll))
	}
	return buildPacket([3]axis{
		{lock, ctlAngle, scaled(roll, 0.01)},
		one(lock, t.pitch, t.pitchRate, PitchMin, PitchMax),
		one(follow, t.yaw, t.yawRate, -YawLimit, YawLimit),
	})
}
