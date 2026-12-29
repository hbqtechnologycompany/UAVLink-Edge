package forwarder

import (
	"math"
	"testing"

	"DroneBridge/gimbal"
	"DroneBridge/mavlink_custom"
)

func ctl(action uint8, cam uint8, p, r, y float32) *mavlink_custom.MessageQccCameraControl {
	return &mavlink_custom.MessageQccCameraControl{RequestId: 7, CameraId: cam, Action: action,
		PitchDeg: p, RollDeg: r, YawDeg: y, TargetComponent: 100}
}

func TestQccDecide(t *testing.T) {
	uart := gimbal.Uplink{Mode: gimbal.PathUART, Limits: gimbal.DefaultLimits()}
	nan := float32(math.NaN())

	res, cmd := qccDecide(ctl(1, 0, -12.5, 10, 24), uart)
	if res != 1 || cmd == nil || cmd.Param1 != -12.5 || cmd.Param2 != 10 || cmd.Param3 != 24 {
		t.Fatalf("set angles: %d %+v", res, cmd)
	}
	// Roll beyond the configured limit is clamped, not refused.
	if _, c := qccDecide(ctl(1, 0, 0, 90, 0), uart); c == nil || c.Param2 != float32(uart.Limits.RollMax) {
		t.Fatalf("roll not clamped: %+v", c)
	}
	for name, c := range map[string]*mavlink_custom.MessageQccCameraControl{
		"nan":       ctl(1, 0, nan, 0, 0),
		"pitch>90":  ctl(1, 0, 91, 0, 0),
		"yaw>180":   ctl(1, 0, 0, 0, 181),
		"camera 2":  ctl(1, 2, 0, 0, 0),
		"bad actio": ctl(9, 0, 0, 0, 0),
	} {
		if res, cmd := qccDecide(c, uart); res != 2 || cmd != nil {
			t.Fatalf("%s: %d %v", name, res, cmd)
		}
	}
	if res, cmd := qccDecide(ctl(1, 1, 0, 0, 0), uart); res != 3 || cmd != nil {
		t.Fatalf("camera without gimbal: %d", res)
	}
	if res, _ := qccDecide(ctl(1, 0, 0, 0, 0), gimbal.Uplink{Mode: "off"}); res != 3 {
		t.Fatalf("gimbal off: %d", res)
	}
	busy := uart
	busy.Testing = true
	if res, _ := qccDecide(ctl(1, 0, 0, 0, 0), busy); res != 3 {
		t.Fatalf("test session: %d", res)
	}
	if res, cmd := qccDecide(ctl(2, 0, 0, 0, 0), uart); res != 3 || cmd != nil {
		t.Fatalf("tracking must be unavailable: %d", res)
	}
	if res, cmd := qccDecide(ctl(3, 0, 0, 0, 0), uart); res != 1 || cmd != nil {
		t.Fatalf("stop: %d", res)
	}
}

func TestQccStatus(t *testing.T) {
	fb := &gimbal.Feedback{Pitch: -12.5, Roll: 1, Yaw: 99, MotorYaw: 24}
	st := qccStatus(0, gimbal.Uplink{Mode: gimbal.PathUART, Feedback: fb}, 42, 1)
	if st.Capabilities != 1 || st.RequestId != 42 || st.Result != 1 || st.State != 0 ||
		st.PitchDeg != -12.5 || st.RollDeg != 1 || st.YawDeg != 24 {
		t.Fatalf("%+v", st)
	}
	if !math.IsNaN(float64(st.Left)) || !math.IsNaN(float64(st.Confidence)) {
		t.Fatal("box and confidence must be NaN without a tracker")
	}
	silent := qccStatus(0, gimbal.Uplink{Mode: gimbal.PathUART}, 0, 0)
	if silent.Capabilities != 1 || !math.IsNaN(float64(silent.PitchDeg)) {
		t.Fatalf("silent gimbal must give NaN angles: %+v", silent)
	}
	if aux := qccStatus(1, gimbal.Uplink{Mode: gimbal.PathUART, Feedback: fb}, 0, 0); aux.Capabilities != 0 {
		t.Fatalf("camera 1 has no gimbal: %+v", aux)
	}
	if off := qccStatus(0, gimbal.Uplink{Mode: "off"}, 0, 0); off.Capabilities != 0 {
		t.Fatalf("gimbal off: %+v", off)
	}
}
